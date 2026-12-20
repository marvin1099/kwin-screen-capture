/*
 * obs-kwin-capture - Direct KWin screen capture for OBS Studio
 * Copyright (C) 2026 Marvin1099
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as
 * published by the Free Software Foundation, version 3 of the License
 * only.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public
 * License along with this program. If not, see
 * <https://www.gnu.org/licenses/>.
 */

#include "kwin-source.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <obs-module.h>
#include <util/platform.h>

#include <QEventLoop>
#include <QMessageBox>
#include <QProgressDialog>
#include <QTimer>

#ifdef emit
#undef emit
#endif

#include "../engine/capture-session.hpp"
#include "../engine/ipc/helper-client.hpp"
#include "../engine/kwin/output-selection.hpp"
#include "../engine/kwin/permission.hpp"
#include "../engine/kwin/window-selection.hpp"
#include "../engine/log.hpp"
#include "../plugin-support.h"
#include "region-selector.hpp"

namespace {

using namespace std::chrono_literals;
using obskwin::CaptureSession;
using obskwin::CaptureRegion;
using obskwin::CaptureSettings;
using obskwin::CursorMode;
using obskwin::OutputInfo;
using obskwin::WindowInfo;
using obskwin::VideoFrameView;
using obskwin::VideoPixelFormat;
using obskwin::ipc::HelperClient;
using obskwin::kDrmFormatAbgr8888;
using obskwin::kDrmFormatArgb8888;
using obskwin::kDrmFormatXbgr2101010;
using obskwin::kDrmFormatXrgb2101010;
using obskwin::kDrmFormatXrgb8888;
using obskwin::kDrmModifierInvalid;

/// Delay before an automatic restart attempt after a failure.
constexpr auto kRetryDelay = 2s;

/// Source identifier registered with libobs.
constexpr const char kSourceId[] = "kwin_capture";

uint64_t now_ns()
{
	return os_gettime_ns();
}

uint64_t nanoseconds(std::chrono::nanoseconds value)
{
	return static_cast<uint64_t>(value.count());
}

/**
 * Probe the render context for DMA-BUF import abilities.
 *
 * Must run with the graphics context held. Fills the per-layout modifier
 * lists; a format absent from the device's import list stays empty, which
 * restricts it to shared memory during negotiation.
 */
void query_dmabuf_capabilities(CaptureSettings &settings)
{
	settings.allow_dmabuf = false;
	settings.bgrx_modifiers.clear();
	settings.bgra_modifiers.clear();
	settings.rgba_modifiers.clear();
	settings.xrgb210_modifiers.clear();
	settings.xbgr210_modifiers.clear();

	enum gs_dmabuf_flags flags = GS_DMABUF_FLAG_NONE;
	uint32_t *drm_formats = nullptr;
	size_t n_formats = 0;
	if (!gs_query_dmabuf_capabilities(&flags, &drm_formats, &n_formats)) {
		obskwin::log_info("[source] dmabuf import unsupported by the render device");
		return;
	}

	const auto available = [&](uint32_t fourcc) {
		for (size_t i = 0; i < n_formats; ++i) {
			if (drm_formats[i] == fourcc)
				return true;
		}
		return false;
	};

	const auto collect = [&](uint32_t fourcc, std::vector<uint64_t> &into) {
		if (!available(fourcc))
			return;
		uint64_t *modifiers = nullptr;
		size_t n_modifiers = 0;
		if (gs_query_dmabuf_modifiers_for_format(fourcc, &modifiers, &n_modifiers))
			into.assign(modifiers, modifiers + n_modifiers);
		bfree(modifiers);
		if ((flags & GS_DMABUF_FLAG_IMPLICIT_MODIFIERS_SUPPORTED) != 0)
			into.push_back(kDrmModifierInvalid);
	};

	// Diagnostic transport override: OBSKWIN_TRANSPORT=shm disables
	// DMA-BUF entirely; "linear" restricts negotiation to the linear
	// layout. Unset or "auto" uses whatever the device reports.
	const char *transport = getenv("OBSKWIN_TRANSPORT");
	if (transport && strcmp(transport, "shm") == 0) {
		obskwin::log_info("[source] transport override: shared memory only");
		bfree(drm_formats);
		return;
	}
	collect(kDrmFormatXrgb8888, settings.bgrx_modifiers);
	collect(kDrmFormatArgb8888, settings.bgra_modifiers);
	collect(kDrmFormatAbgr8888, settings.rgba_modifiers);
	collect(kDrmFormatXrgb2101010, settings.xrgb210_modifiers);
	collect(kDrmFormatXbgr2101010, settings.xbgr210_modifiers);
	bfree(drm_formats);

	if (transport && strcmp(transport, "linear") == 0) {
		const auto linear_only = [](std::vector<uint64_t> &mods) {
			std::vector<uint64_t> keep;
			for (uint64_t m : mods) {
				if (m == 0)
					keep.push_back(m);
			}
			mods.swap(keep);
		};
		linear_only(settings.bgrx_modifiers);
		linear_only(settings.bgra_modifiers);
		linear_only(settings.rgba_modifiers);
		linear_only(settings.xrgb210_modifiers);
		linear_only(settings.xbgr210_modifiers);
		obskwin::log_info("[source] transport override: linear dmabuf layouts only");
	}

	settings.allow_dmabuf = !settings.bgrx_modifiers.empty() || !settings.bgra_modifiers.empty() ||
				!settings.rgba_modifiers.empty() || !settings.xrgb210_modifiers.empty() ||
				!settings.xbgr210_modifiers.empty();
	obskwin::log_info(
		"[source] dmabuf capabilities: %s (%zu/%zu/%zu/%zu/%zu modifiers for BGRX/BGRA/RGBA/XRGB210/XBGR210)",
		settings.allow_dmabuf ? "usable" : "no matching formats", settings.bgrx_modifiers.size(),
		settings.bgra_modifiers.size(), settings.rgba_modifiers.size(), settings.xrgb210_modifiers.size(),
		settings.xbgr210_modifiers.size());
}

/**
 * @brief Per-source state.
 *
 * Lock discipline:
 *  - lock guards bookkeeping fields only.
 *  - render_lock guards the texture pointer and output size; all OpenGL
 *    operations run under the graphics context so they serialize with
 *    video_render regardless of the mutex.
 *  - The live session's frame callback runs on an engine thread and touches
 *    graphics plus the render state; exactly one session can be alive at a
 *    time and lifecycle changes always happen on OBS threads after joining
 *    workers, so its use stays serialized.
 */
struct KwinSource;

struct CallbackTarget {
	std::mutex mutex;
	KwinSource *source = nullptr;
	uint64_t generation = 0;
};

struct RegionSettings {
	bool enabled = false;
	CaptureRegion region;
	uint64_t precise_x = 0;
	uint64_t precise_y = 0;
	uint64_t precise_width = 0;
	uint64_t precise_height = 0;
	int32_t logical_width = 0;
	int32_t logical_height = 0;
	bool user_changed = false;
	bool rescale_on_resolution_change = false;
};

struct KwinSource {
	explicit KwinSource(obs_source_t *src) : source(src), callback_target(std::make_shared<CallbackTarget>())
	{
		callback_target->source = this;
	}

	obs_source_t *source;
	std::shared_ptr<CallbackTarget> callback_target;

	std::mutex lock;
	/// Serializes spawn/destroy so worker joins never race each other.
	std::mutex lifecycle_mutex;
	CaptureSettings settings;
	std::string output_selector;      ///< Saved UI choice; may be a Priority N alias.
	std::string captured_output_name; ///< Output resolved for the currently running capture.
	int32_t captured_output_width = 0;
	int32_t captured_output_height = 0;
	uint64_t next_output_size_check_ns = 0;
	std::unordered_map<std::string, obskwin::RegionSelection> enabled_regions_by_output;
	bool use_helper = false;                ///< Run the capture inside a helper process.
	bool properties_capture_window = false; ///< Draft mode while the properties dialog is open.
	std::string properties_output_selector;
	std::string properties_region_output;
	RegionSettings properties_region;
	WindowInfo properties_window_target;
	bool active = false;     ///< Between activate()/deactivate().
	uint64_t generation = 0; ///< Invalidates superseded start attempts.
	std::unique_ptr<CaptureSession> session;
	std::unique_ptr<HelperClient> helper;
	std::thread worker;
	bool worker_done = true;           ///< Set after a start attempt returns.
	bool session_dead = false;         ///< Engine reported fatal; drop at next tick.
	bool clear_render_pending = false; ///< Render texture must be released on the OBS thread.
	bool properties_refresh_pending = false;
	bool suppress_next_properties_refresh = false;
	bool window_capture_state_known = false;
	bool window_capture_available = false;
	std::string last_error;
	uint64_t retry_at_ns = 0;

	/// DMA-BUF support was queried from the render context once.
	bool caps_queried = false;

	// Render state, guarded by render_lock.
	std::mutex render_lock;
	gs_texture_t *texture = nullptr; ///< Currently displayed content.
	bool texture_is_dmabuf = false;
	VideoPixelFormat texture_format = VideoPixelFormat::BGRX;
	uint32_t texture_width = 0; ///< Current frame texture dimensions.
	uint32_t texture_height = 0;
	bool logged_dmabuf_success = false;
	bool logged_shm_upload = false;
	bool logged_first_render = false;
	uint32_t dmabuf_failures = 0;
};

std::string region_setting_key(const std::string &output_name, const char *field)
{
	static constexpr char hex[] = "0123456789abcdef";
	std::string key = "region_";
	if (output_name.empty()) {
		key += "default";
	} else {
		key.reserve(key.size() + output_name.size() * 2 + std::strlen(field) + 1);
		for (unsigned char byte : output_name) {
			key += hex[byte >> 4];
			key += hex[byte & 0x0f];
		}
	}
	key += '_';
	key += field;
	return key;
}

int32_t int32_setting(obs_data_t *settings, const std::string &key)
{
	const long long value = obs_data_get_int(settings, key.c_str());
	return static_cast<int32_t>(std::clamp<long long>(value, 0, std::numeric_limits<int32_t>::max()));
}

uint32_t uint32_setting(obs_data_t *settings, const std::string &key)
{
	const long long value = obs_data_get_int(settings, key.c_str());
	return static_cast<uint32_t>(std::clamp<long long>(value, 0, std::numeric_limits<uint32_t>::max()));
}

uint64_t precise_setting(obs_data_t *settings, const std::string &key)
{
	const long long value = obs_data_get_int(settings, key.c_str());
	return static_cast<uint64_t>(std::max<long long>(value, 0));
}

RegionSettings read_region_settings(obs_data_t *settings, const std::string &output_name,
				    obskwin::ui::LogicalScreenSize fallback_size = {})
{
	const std::string enabled_key = region_setting_key(output_name, "enabled");
	const std::string x_key = region_setting_key(output_name, "x");
	const std::string y_key = region_setting_key(output_name, "y");
	const std::string width_key = region_setting_key(output_name, "width");
	const std::string height_key = region_setting_key(output_name, "height");
	const std::string precise_x_key = region_setting_key(output_name, "precisex");
	const std::string precise_y_key = region_setting_key(output_name, "precisey");
	const std::string precise_width_key = region_setting_key(output_name, "precisewidth");
	const std::string precise_height_key = region_setting_key(output_name, "preciseheight");
	const std::string logical_width_key = region_setting_key(output_name, "logicalwidth");
	const std::string logical_height_key = region_setting_key(output_name, "logicalheight");
	const std::string user_changed_key = region_setting_key(output_name, "userchanged");
	const std::string rescale_key = region_setting_key(output_name, "rescale");
	RegionSettings result;
	result.enabled = obs_data_get_bool(settings, enabled_key.c_str());
	result.region.x = int32_setting(settings, x_key);
	result.region.y = int32_setting(settings, y_key);
	result.region.width = uint32_setting(settings, width_key);
	result.region.height = uint32_setting(settings, height_key);
	result.precise_x = precise_setting(settings, precise_x_key);
	result.precise_y = precise_setting(settings, precise_y_key);
	result.precise_width = precise_setting(settings, precise_width_key);
	result.precise_height = precise_setting(settings, precise_height_key);
	result.logical_width = int32_setting(settings, logical_width_key);
	result.logical_height = int32_setting(settings, logical_height_key);
	if (!obs_data_has_user_value(settings, width_key.c_str()) && fallback_size.width > 0)
		result.region.width = static_cast<uint32_t>(fallback_size.width);
	if (!obs_data_has_user_value(settings, height_key.c_str()) && fallback_size.height > 0)
		result.region.height = static_cast<uint32_t>(fallback_size.height);
	if (!obs_data_has_user_value(settings, precise_x_key.c_str()))
		result.precise_x = static_cast<uint64_t>(result.region.x) * obskwin::kRegionCoordinatePrecision;
	if (!obs_data_has_user_value(settings, precise_y_key.c_str()))
		result.precise_y = static_cast<uint64_t>(result.region.y) * obskwin::kRegionCoordinatePrecision;
	if (!obs_data_has_user_value(settings, precise_width_key.c_str()))
		result.precise_width = static_cast<uint64_t>(result.region.width) * obskwin::kRegionCoordinatePrecision;
	if (!obs_data_has_user_value(settings, precise_height_key.c_str()))
		result.precise_height =
			static_cast<uint64_t>(result.region.height) * obskwin::kRegionCoordinatePrecision;
	if (!obs_data_has_user_value(settings, logical_width_key.c_str()) && fallback_size.width > 0)
		result.logical_width = fallback_size.width;
	if (!obs_data_has_user_value(settings, logical_height_key.c_str()) && fallback_size.height > 0)
		result.logical_height = fallback_size.height;
	result.rescale_on_resolution_change = obs_data_get_bool(settings, rescale_key.c_str());
	if (obs_data_has_user_value(settings, user_changed_key.c_str())) {
		result.user_changed = obs_data_get_bool(settings, user_changed_key.c_str());
	} else {
		// Older plugin versions did not persist whether the numbers were a
		// manual crop or the "full monitor" reset state. Recover an obvious
		// custom crop, while treating exact full-output values as the reset
		// state so they continue to follow future mode changes.
		const bool has_saved_region = obs_data_has_user_value(settings, x_key.c_str()) ||
					      obs_data_has_user_value(settings, y_key.c_str()) ||
					      obs_data_has_user_value(settings, width_key.c_str()) ||
					      obs_data_has_user_value(settings, height_key.c_str());
		const bool differs_from_full = result.region.x != 0 || result.region.y != 0 ||
					       (fallback_size.width > 0 &&
						result.region.width != static_cast<uint32_t>(fallback_size.width)) ||
					       (fallback_size.height > 0 &&
						result.region.height != static_cast<uint32_t>(fallback_size.height)) ||
					       ((fallback_size.width <= 0 || fallback_size.height <= 0) &&
						(result.region.width == 0 || result.region.height == 0));
		result.user_changed = has_saved_region && differs_from_full;
	}
	return result;
}

void write_region_settings(obs_data_t *settings, const std::string &output_name, const RegionSettings &region)
{
	obs_data_set_bool(settings, region_setting_key(output_name, "enabled").c_str(), region.enabled);
	obs_data_set_int(settings, region_setting_key(output_name, "x").c_str(), region.region.x);
	obs_data_set_int(settings, region_setting_key(output_name, "y").c_str(), region.region.y);
	obs_data_set_int(settings, region_setting_key(output_name, "width").c_str(), region.region.width);
	obs_data_set_int(settings, region_setting_key(output_name, "height").c_str(), region.region.height);
	obs_data_set_int(settings, region_setting_key(output_name, "precisex").c_str(),
			 static_cast<long long>(region.precise_x));
	obs_data_set_int(settings, region_setting_key(output_name, "precisey").c_str(),
			 static_cast<long long>(region.precise_y));
	obs_data_set_int(settings, region_setting_key(output_name, "precisewidth").c_str(),
			 static_cast<long long>(region.precise_width));
	obs_data_set_int(settings, region_setting_key(output_name, "preciseheight").c_str(),
			 static_cast<long long>(region.precise_height));
	obs_data_set_int(settings, region_setting_key(output_name, "logicalwidth").c_str(), region.logical_width);
	obs_data_set_int(settings, region_setting_key(output_name, "logicalheight").c_str(), region.logical_height);
	obs_data_set_bool(settings, region_setting_key(output_name, "userchanged").c_str(), region.user_changed);
	obs_data_set_bool(settings, region_setting_key(output_name, "rescale").c_str(),
			  region.rescale_on_resolution_change);
}

std::optional<obskwin::ui::LogicalScreenSize> logical_size_for_output(const std::vector<OutputInfo> &outputs,
								      const std::string &output_name)
{
	if (auto screen_size = obskwin::ui::logical_screen_size(output_name))
		return screen_size;
	for (const OutputInfo &output : outputs) {
		if (output.name == output_name && output.logical_width > 0 && output.logical_height > 0) {
			return obskwin::ui::LogicalScreenSize{
				.width = output.logical_width,
				.height = output.logical_height,
			};
		}
	}
	return std::nullopt;
}

obskwin::RegionSelection to_region_selection(const RegionSettings &region)
{
	return obskwin::RegionSelection{
		.region = region.region,
		.precise_x = region.precise_x,
		.precise_y = region.precise_y,
		.precise_width = region.precise_width,
		.precise_height = region.precise_height,
		.logical_width = region.logical_width,
		.logical_height = region.logical_height,
		.user_changed = region.user_changed,
		.rescale_on_resolution_change = region.rescale_on_resolution_change,
	};
}

RegionSettings from_region_selection(const obskwin::RegionSelection &selection, bool enabled)
{
	return RegionSettings{
		.enabled = enabled,
		.region = selection.region,
		.precise_x = selection.precise_x,
		.precise_y = selection.precise_y,
		.precise_width = selection.precise_width,
		.precise_height = selection.precise_height,
		.logical_width = selection.logical_width,
		.logical_height = selection.logical_height,
		.user_changed = selection.user_changed,
		.rescale_on_resolution_change = selection.rescale_on_resolution_change,
	};
}

RegionSettings adjust_region_to_resolution(RegionSettings region,
					   const std::optional<obskwin::ui::LogicalScreenSize> &size)
{
	if (!size || size->width <= 0 || size->height <= 0)
		return region;
	if (!region.user_changed ||
	    (region.rescale_on_resolution_change && region.logical_width > 0 && region.logical_height > 0 &&
	     (region.logical_width != size->width || region.logical_height != size->height))) {
		const obskwin::RegionSelection adjusted =
			obskwin::region_selection_at_resolution(to_region_selection(region), size->width, size->height);
		region.region = adjusted.region;
		region.precise_x = adjusted.precise_x;
		region.precise_y = adjusted.precise_y;
		region.precise_width = adjusted.precise_width;
		region.precise_height = adjusted.precise_height;
		region.logical_width = adjusted.logical_width;
		region.logical_height = adjusted.logical_height;
	}
	return region;
}

std::optional<std::string> output_name_from_region_setting_key(std::string_view key)
{
	constexpr std::string_view prefix = "region_";
	if (!key.starts_with(prefix))
		return std::nullopt;
	const std::string_view remainder = key.substr(prefix.size());
	const size_t separator = remainder.rfind('_');
	if (separator == std::string_view::npos)
		return std::nullopt;

	const std::string_view encoded_name = remainder.substr(0, separator);
	const std::string_view field = remainder.substr(separator + 1);
	static constexpr std::array<std::string_view, 13> fields = {
		"enabled",
		"x",
		"y",
		"width",
		"height",
		"precisex",
		"precisey",
		"precisewidth",
		"preciseheight",
		"logicalwidth",
		"logicalheight",
		"userchanged",
		"rescale",
	};
	if (std::find(fields.begin(), fields.end(), field) == fields.end())
		return std::nullopt;
	if (encoded_name == "default")
		return std::string{};
	if (encoded_name.empty() || encoded_name.size() % 2 != 0)
		return std::nullopt;

	const auto hex_value = [](char value) -> int {
		if (value >= '0' && value <= '9')
			return value - '0';
		if (value >= 'a' && value <= 'f')
			return value - 'a' + 10;
		if (value >= 'A' && value <= 'F')
			return value - 'A' + 10;
		return -1;
	};
	std::string output_name;
	output_name.reserve(encoded_name.size() / 2);
	for (size_t i = 0; i < encoded_name.size(); i += 2) {
		const int high = hex_value(encoded_name[i]);
		const int low = hex_value(encoded_name[i + 1]);
		if (high < 0 || low < 0)
			return std::nullopt;
		output_name += static_cast<char>((high << 4) | low);
	}
	return output_name;
}

std::unordered_map<std::string, obskwin::RegionSelection>
read_enabled_regions_by_output(obs_data_t *settings, const std::vector<OutputInfo> &outputs)
{
	std::unordered_map<std::string, obskwin::RegionSelection> result;
	const auto add_if_enabled = [&result, settings, &outputs](const std::string &output_name) {
		// Keep the persisted crop unbounded here. Output geometry can change
		// between settings updates and capture retries; the attempt binds and
		// clips the crop against its fresh output snapshot.
		const auto size = logical_size_for_output(outputs, output_name);
		RegionSettings region =
			read_region_settings(settings, output_name, size.value_or(obskwin::ui::LogicalScreenSize{}));
		if (region.enabled)
			result.insert_or_assign(output_name, to_region_selection(region));
	};

	for (const OutputInfo &output : outputs)
		add_if_enabled(output.name);

	obs_data_item_t *item = obs_data_first(settings);
	while (item) {
		if (const char *name = obs_data_item_get_name(item)) {
			if (auto output_name = output_name_from_region_setting_key(name);
			    output_name && !result.contains(*output_name))
				add_if_enabled(*output_name);
		}
		if (!obs_data_item_next(&item))
			break;
	}
	obs_data_item_release(&item);
	return result;
}

std::optional<std::string> resolve_output_name(const std::vector<OutputInfo> &outputs, std::string_view selector)
{
	return obskwin::output_name_for_selector(outputs, selector);
}

bool same_window_target(const WindowInfo &left, const WindowInfo &right)
{
	return left.uuid == right.uuid && left.app_id == right.app_id && left.title == right.title;
}

/// Record a window-capture availability transition; caller holds self->lock.
void set_window_capture_available(KwinSource *self, bool available)
{
	if (self->window_capture_state_known && self->window_capture_available == available)
		return;
	self->window_capture_state_known = true;
	self->window_capture_available = available;
	self->properties_refresh_pending = true;
}

/**
 * Drop back to shared memory transport after repeated import failures.
 *
 * Runs on an engine thread, so like fatal errors this only records intent:
 * the owning thread performs the teardown and restart at the next tick,
 * and spawn_attempt() will copy the now dmabuf-less settings.
 */
void request_dmabuf_fallback(KwinSource *self)
{
	std::scoped_lock lock(self->lock);
	if (!self->active)
		return;
	self->settings.allow_dmabuf = false;
	self->last_error = "DMA-BUF import failed repeatedly; falling back to shared memory";
	self->retry_at_ns = now_ns();
	self->session_dead = true;
	self->clear_render_pending = true;
	self->properties_refresh_pending = true;
}

enum gs_color_format gs_format(VideoPixelFormat format)
{
	switch (format) {
	case VideoPixelFormat::BGRX:
		return GS_BGRX;
	case VideoPixelFormat::BGRA:
		return GS_BGRA;
	case VideoPixelFormat::RGBA:
		return GS_RGBA;
	case VideoPixelFormat::XRGB210:
	case VideoPixelFormat::XBGR210:
		// libobs has no x-form 10:10:10 entry; RGB10_A2 keeps the
		// 32-bit word width and full channel depth. Channel order
		// follows the imported DRM fourcc, not this hint.
		return GS_R10G10B10A2;
	}
	return GS_UNKNOWN;
}

// Sample the EGL import as OBS would when drawing it directly. A raw texture
// copy can bypass the imported image's component mapping.
void snapshot_dmabuf(gs_texture_t *destination, gs_texture_t *imported, uint32_t width, uint32_t height)
{
	gs_texture_t *previous_target = gs_get_render_target();
	gs_zstencil_t *previous_depth = gs_get_zstencil_target();
	const auto previous_space = gs_get_color_space();
	const bool previous_srgb = gs_framebuffer_srgb_enabled();

	gs_viewport_push();
	gs_projection_push();
	gs_matrix_push();
	gs_blend_state_push();
	gs_set_render_target(destination, nullptr);
	gs_enable_framebuffer_srgb(false);
	gs_set_viewport(0, 0, static_cast<int>(width), static_cast<int>(height));
	gs_ortho(0.0f, static_cast<float>(width), 0.0f, static_cast<float>(height), -100.0f, 100.0f);
	gs_matrix_identity();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);

	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_effect_set_texture(gs_effect_get_param_by_name(effect, "image"), imported);
	while (gs_effect_loop(effect, "Draw"))
		gs_draw_sprite(imported, 0, 0, 0);

	gs_set_render_target_with_color_space(previous_target, previous_depth, previous_space);
	gs_enable_framebuffer_srgb(previous_srgb);
	gs_blend_state_pop();
	gs_matrix_pop();
	gs_projection_pop();
	gs_viewport_pop();
}

/**
 * Upload or import one delivered frame into the displayed texture.
 *
 * Called on the engine's frame thread with the OBS graphics context held:
 * every GL access below therefore serializes against video_render, which
 * lets us swap and destroy textures without ever racing a draw call.
 */
void present_frame(KwinSource *self, const VideoFrameView &view)
{
	const enum gs_color_format color = gs_format(view.format);
	if (color == GS_UNKNOWN || view.width == 0 || view.height == 0)
		return;

	if (view.dmabuf_planes > 0) {
		// GPU buffer path: import as a texture. The fds stay open
		// until the next process cycle - far beyond this synchronous
		// import and GPU-side copy into our own texture.
		const bool use_modifiers = view.drm_modifier != kDrmModifierInvalid;
		uint64_t modifiers[4];
		for (uint32_t p = 0; p < view.dmabuf_planes; ++p)
			modifiers[p] = view.drm_modifier;

		gs_texture_t *imported = gs_texture_create_from_dmabuf(view.width, view.height, view.drm_format, color,
								       view.dmabuf_planes, view.dmabuf_fds,
								       view.dmabuf_strides, view.dmabuf_offsets,
								       use_modifiers ? modifiers : nullptr);
		if (!imported) {
			const uint32_t failures = ++self->dmabuf_failures;
			if (failures == 1)
				obskwin::log_warning("[source] dmabuf import failed (modifier 0x%llx)",
						     (unsigned long long)view.drm_modifier);
			else if (failures == 5)
				request_dmabuf_fallback(self);
			return;
		}

		const auto storage_format = color == GS_R10G10B10A2 ? color : GS_RGBA;
		std::scoped_lock render(self->render_lock);
		const bool compatible = self->texture && self->texture_is_dmabuf && self->texture_format == view.format;
		if (!compatible || self->texture_width != view.width || self->texture_height != view.height) {
			// Do not retain the imported PipeWire buffer as the source
			// texture: PipeWire may recycle it while OBS is still drawing.
			// Snapshot it into a reusable OBS-owned render target instead.
			gs_texture_t *replacement =
				gs_texture_create(view.width, view.height, storage_format, 1, nullptr, GS_RENDER_TARGET);
			if (!replacement) {
				gs_texture_destroy(imported);
				const uint32_t failures = ++self->dmabuf_failures;
				if (failures == 1)
					obskwin::log_warning("[source] could not allocate owned DMA-BUF copy texture");
				else if (failures == 5)
					request_dmabuf_fallback(self);
				return;
			}

			gs_texture_destroy(self->texture);
			self->texture = replacement;
			self->texture_is_dmabuf = true;
			self->texture_format = view.format;
		}

		snapshot_dmabuf(self->texture, imported, view.width, view.height);
		gs_texture_destroy(imported);
		self->texture_width = view.width;
		self->texture_height = view.height;
		self->dmabuf_failures = 0;
		if (!self->logged_dmabuf_success) {
			self->logged_dmabuf_success = true;
			obskwin::log_info(
				"[source] dmabuf frame sampled into OBS-owned texture (modifier 0x%llx, %u plane/s)",
				(unsigned long long)view.drm_modifier, view.dmabuf_planes);
		}
		return;
	}

	// Shared memory path: upload the pixels into a reusable texture.
	std::scoped_lock render(self->render_lock);
	const bool stale = !self->texture || self->texture_is_dmabuf || self->texture_format != view.format ||
			   self->texture_width != view.width || self->texture_height != view.height;
	if (stale) {
		// GS_DYNAMIC is mandatory for later gs_texture_set_image
		// updates; without it libobs refuses to map the texture and
		// it stays zero-filled (fully transparent).
		gs_texture_t *replacement = gs_texture_create(view.width, view.height, color, 1, nullptr, GS_DYNAMIC);
		if (!replacement)
			return;
		gs_texture_destroy(self->texture);
		self->texture = replacement;
		self->texture_is_dmabuf = false;
		self->texture_format = view.format;
		self->texture_width = view.width;
		self->texture_height = view.height;
	}
	if (!self->logged_shm_upload) {
		self->logged_shm_upload = true;
		obskwin::log_info("[source] shm frame uploaded (%ux%u stride %u)", view.width, view.height,
				  view.stride);
	}
	gs_texture_set_image(self->texture, static_cast<const uint8_t *>(view.data), view.stride, false);
}

void deliver_frame(KwinSource *self, const VideoFrameView &view)
{
	// All GL work happens with the graphics context held so texture swaps
	// can never interleave with a video_render() draw call.
	obs_enter_graphics();
	present_frame(self, view);
	obs_leave_graphics();
}

/**
 * Blocking start attempt executed on the worker thread. Results are only
 * committed if our generation is still current afterwards.
 */
void run_attempt(KwinSource *self, uint64_t generation, CaptureSettings attempt_settings,
		 const std::string &output_selector,
		 const std::unordered_map<std::string, obskwin::RegionSelection> &enabled_regions_by_output,
		 bool use_helper, bool refresh_properties)
{
	int32_t attempt_output_width = 0;
	int32_t attempt_output_height = 0;
	if (!attempt_settings.capture_window) {
		const auto outputs = CaptureSession::enumerate_outputs();
		attempt_settings.output_name = obskwin::output_name_for_attempt(outputs, output_selector);
		const auto output =
			std::find_if(outputs.begin(), outputs.end(), [&attempt_settings](const OutputInfo &candidate) {
				return candidate.name == attempt_settings.output_name;
			});
		if (output != outputs.end()) {
			attempt_output_width = output->logical_width;
			attempt_output_height = output->logical_height;
		}
		if (const auto region = obskwin::region_for_output_attempt(outputs, attempt_settings.output_name,
									   enabled_regions_by_output)) {
			attempt_settings.capture_region = true;
			attempt_settings.region = *region;
		} else {
			attempt_settings.capture_region = false;
		}
	}

	auto session = std::make_unique<CaptureSession>();
	auto helper = std::make_unique<HelperClient>();
	std::string error;
	const auto target = self->callback_target;

	const auto on_frame = [target, generation](const VideoFrameView &view) {
		std::scoped_lock target_lock(target->mutex);
		KwinSource *source = target->source;
		if (!source || target->generation != generation)
			return;
		{
			std::scoped_lock lock(source->lock);
			if (!source->active || source->generation != generation)
				return;
			if (source->session_dead)
				return;
		}
		deliver_frame(source, view);
	};
	const auto on_error = [target, generation](const std::string &message) {
		// Fatal errors surface on engine threads where tearing down
		// would self-deadlock. Record the failure; the owning thread
		// drops the capture at the next tick.
		std::scoped_lock target_lock(target->mutex);
		KwinSource *source = target->source;
		if (!source || target->generation != generation)
			return;
		std::scoped_lock lock(source->lock);
		if (!source->active || source->generation != generation)
			return;
		source->last_error = message;
		source->retry_at_ns = now_ns();
		source->session_dead = true;
		source->clear_render_pending = true;
		source->properties_refresh_pending = true;
		if (source->settings.capture_window)
			set_window_capture_available(source, false);
	};

	bool ok;
	if (use_helper) {
		ok = helper->start(attempt_settings, on_frame, on_error, &error);
	} else {
		ok = session->start(attempt_settings, std::move(on_frame), std::move(on_error), &error);
	}

	std::scoped_lock lock(self->lock);
	if (generation != self->generation)
		return; // Superseded meanwhile; the capture dies with us.

	if (ok) {
		if (use_helper) {
			self->helper = std::move(helper);
			self->session.reset();
		} else {
			self->session = std::move(session);
			self->helper.reset();
		}
		// An asynchronous error may arrive before start() returns. Do
		// not erase it here; the owner thread will tear this attempt down.
		if (!self->session_dead) {
			self->last_error.clear();
			if (attempt_settings.capture_window)
				set_window_capture_available(self, true);
		}
		if (!attempt_settings.capture_window) {
			self->captured_output_name = attempt_settings.output_name;
			self->captured_output_width = attempt_output_width;
			self->captured_output_height = attempt_output_height;
			self->next_output_size_check_ns = now_ns() + nanoseconds(1s);
			if (refresh_properties)
				self->properties_refresh_pending = true;
		}
	} else {
		self->last_error = error;
		self->clear_render_pending = true;
		if (attempt_settings.capture_window)
			set_window_capture_available(self, false);
		else
			self->properties_refresh_pending = true;
		obskwin::log_warning("[source] attempt failed: %s", error.c_str());
		self->retry_at_ns = now_ns() + nanoseconds(kRetryDelay);
	}
}

/** Launch a start attempt on the worker thread, joining any previous one. */
void spawn_attempt(KwinSource *self, bool refresh_properties = true)
{
	// Joining must not happen under self->lock: the worker acquires that
	// lock to publish its result (and from error callbacks), so waiting
	// for it while holding it would deadlock.
	std::scoped_lock lifecycle(self->lifecycle_mutex);

	if (self->worker.joinable())
		self->worker.join();

	// Take the previous capture out of the source state so it can be
	// torn down WITHOUT self->lock held below: its reader thread reports
	// its last error through a callback that needs that lock, and the
	// teardown's joins would otherwise wait on each other forever.
	std::unique_ptr<CaptureSession> dead_session;
	std::unique_ptr<HelperClient> dead_helper;
	uint64_t generation = 0;
	CaptureSettings attempt_settings;
	bool use_helper = false;
	std::string output_selector;
	std::unordered_map<std::string, obskwin::RegionSelection> enabled_regions_by_output;
	{
		std::scoped_lock lock(self->lock);
		if (!self->active)
			return;
		if (self->settings.capture_window)
			set_window_capture_available(self, false);
		else if (refresh_properties)
			self->properties_refresh_pending = true;

		dead_session = std::move(self->session);
		dead_helper = std::move(self->helper);
		self->captured_output_name.clear();
		self->captured_output_width = 0;
		self->captured_output_height = 0;
		self->session_dead = false;
		self->generation++;
		generation = self->generation;
		attempt_settings = self->settings;
		use_helper = self->use_helper;
		output_selector = self->output_selector;
		enabled_regions_by_output = self->enabled_regions_by_output;
	}
	{
		std::scoped_lock target_lock(self->callback_target->mutex);
		self->callback_target->generation = generation;
	}
	dead_session.reset();
	dead_helper.reset();

	std::scoped_lock lock(self->lock);
	if (!self->active || generation != self->generation)
		return; // Superseded meanwhile; nothing was started.

	self->worker_done = false;
	self->worker = std::thread([self, generation, attempt_settings, output_selector,
				    enabled_regions_by_output = std::move(enabled_regions_by_output), use_helper,
				    refresh_properties]() {
		run_attempt(self, generation, attempt_settings, output_selector, enabled_regions_by_output, use_helper,
			    refresh_properties);
		std::scoped_lock lock(self->lock);
		self->worker_done = true;
	});
}

// ---------------------------------------------------------------------------
// obs_source_info callbacks
// ---------------------------------------------------------------------------

const char *get_name(void *)
{
	return obs_module_text("Name");
}

/** Release all render-side textures. Requires the graphics context held. */
void release_render_state(KwinSource *self)
{
	std::scoped_lock render(self->render_lock);
	gs_texture_destroy(self->texture);
	self->texture = nullptr;
	self->texture_width = 0;
	self->texture_height = 0;
}

void apply_settings(KwinSource *self, obs_data_t *settings);
bool synchronize_region_for_resolution(KwinSource *self, const std::string &output_name,
				       const obskwin::ui::LogicalScreenSize &size);

void *create(obs_data_t *settings, obs_source_t *source)
{
	auto *self = new KwinSource(source);
	// Saved properties must take effect on session load; update() only
	// fires when the user edits them.
	apply_settings(self, settings);
	return self;
}

void stop_capture(KwinSource *self, bool destroying)
{
	uint64_t generation;
	{
		std::scoped_lock lock(self->lock);
		self->active = false;
		generation = ++self->generation;
	}

	{
		std::scoped_lock target_lock(self->callback_target->mutex);
		self->callback_target->generation = generation;
		if (destroying)
			self->callback_target->source = nullptr;
	}

	std::unique_ptr<CaptureSession> dead_session;
	std::unique_ptr<HelperClient> dead_helper;
	{
		std::scoped_lock lifecycle(self->lifecycle_mutex);
		if (self->worker.joinable())
			self->worker.join();
		{
			std::scoped_lock lock(self->lock);
			dead_session = std::move(self->session);
			dead_helper = std::move(self->helper);
			self->captured_output_name.clear();
			self->captured_output_width = 0;
			self->captured_output_height = 0;
			self->session_dead = false;
			self->worker_done = true;
		}
		dead_session.reset();
		dead_helper.reset();
	}
}

void destroy(void *data)
{
	auto *self = static_cast<KwinSource *>(data);
	stop_capture(self, true);

	obs_enter_graphics();
	release_render_state(self);
	obs_leave_graphics();
	delete self;
}

/**
 * One-time DMA-BUF capability probe. Runs on OBS threads with the source
 * freshly activated; the graphics context provides the EGL display.
 */
void ensure_capabilities(KwinSource *self)
{
	bool needed;
	{
		std::scoped_lock lock(self->lock);
		needed = !self->caps_queried;
		self->caps_queried = true;
	}
	if (!needed)
		return;

	obs_enter_graphics();
	std::scoped_lock lock(self->lock);
	query_dmabuf_capabilities(self->settings);
	obs_leave_graphics();
}

void activate(void *data)
{
	auto *self = static_cast<KwinSource *>(data);
	ensure_capabilities(self);
	std::string output_name;
	bool capture_window = false;
	{
		std::scoped_lock lock(self->lock);
		self->active = true;
		output_name = self->settings.output_name;
		capture_window = self->settings.capture_window;
	}
	if (!capture_window) {
		const auto outputs = CaptureSession::enumerate_outputs();
		const auto output =
			std::find_if(outputs.begin(), outputs.end(),
				     [&output_name](const OutputInfo &item) { return item.name == output_name; });
		if (output != outputs.end() && output->logical_width > 0 && output->logical_height > 0) {
			const obskwin::ui::LogicalScreenSize size{
				.width = output->logical_width,
				.height = output->logical_height,
			};
			if (synchronize_region_for_resolution(self, output_name, size))
				return;
		}
	}
	spawn_attempt(self);
}

void deactivate(void *data)
{
	auto *self = static_cast<KwinSource *>(data);
	stop_capture(self, false);

	obs_enter_graphics();
	release_render_state(self);
	obs_leave_graphics();

	{
		std::scoped_lock lock(self->lock);
		self->last_error.clear();
		self->properties_refresh_pending = false;
	}
	// video_tick() stops processing once inactive, so refresh directly here
	// to update status rows in an already-open properties dialog.
	obs_source_update_properties(self->source);
}

void apply_settings(KwinSource *self, obs_data_t *settings)
{
	self->settings.capture_window = obs_data_get_bool(settings, "capture_window");
	self->properties_capture_window = self->settings.capture_window;
	const char *output_selector = obs_data_get_string(settings, "output");
	self->output_selector = output_selector ? output_selector : "";
	self->properties_output_selector = self->output_selector;
	const std::vector<OutputInfo> outputs = CaptureSession::enumerate_outputs();
	self->settings.output_name = obskwin::output_name_for_attempt(outputs, self->output_selector);
	self->properties_region_output = self->settings.output_name;
	const auto output_size = logical_size_for_output(outputs, self->settings.output_name);
	RegionSettings region = read_region_settings(settings, self->settings.output_name,
						     output_size.value_or(obskwin::ui::LogicalScreenSize{}));
	obskwin::RegionSelection region_selection = to_region_selection(region);
	const obskwin::ui::LogicalScreenSize logical_size =
		output_size.value_or(obskwin::ui::LogicalScreenSize{});
	if (obskwin::normalize_region_selection_settings(region_selection, logical_size.width, logical_size.height)) {
		region = from_region_selection(region_selection, region.enabled);
		write_region_settings(settings, self->settings.output_name, region);
	}
	const RegionSettings effective_region = adjust_region_to_resolution(region, output_size);
	self->settings.capture_region = !self->settings.capture_window && region.enabled &&
					effective_region.region.width > 0 && effective_region.region.height > 0;
	self->settings.region = effective_region.region;
	self->enabled_regions_by_output = read_enabled_regions_by_output(settings, outputs);
	self->properties_region = region;
	const char *window_target = obs_data_get_string(settings, "window_target");
	const auto decoded_window = obskwin::decode_window_target(window_target ? window_target : "");
	self->settings.window = decoded_window.value_or(WindowInfo{});
	self->properties_window_target = self->settings.window;
	self->settings.cursor = obs_data_get_bool(settings, "capture_cursor") ? CursorMode::Embedded
									      : CursorMode::Hidden;
	const bool use_helper = obs_data_get_bool(settings, "use_helper");
	if (use_helper != self->use_helper) {
		self->use_helper = use_helper;
		obskwin::log_info("[source] helper process mode %s", use_helper ? "enabled" : "disabled");
	}
}

void update(void *data, obs_data_t *settings)
{
	auto *self = static_cast<KwinSource *>(data);

	bool was_active;
	bool refresh_properties = true;
	{
		std::scoped_lock lock(self->lock);
		apply_settings(self, settings);
		was_active = self->active;
		if (self->suppress_next_properties_refresh) {
			self->suppress_next_properties_refresh = false;
			self->properties_refresh_pending = false;
			refresh_properties = false;
		}
	}

	if (was_active)
		spawn_attempt(self, refresh_properties); // Restart with the fresh settings.
}

void video_tick(void *data, float)
{
	auto *self = static_cast<KwinSource *>(data);

	// All teardowns below join engine threads whose callbacks publish
	// through self->lock, so this function never holds that lock while
	// waiting on them.
	// Drop a poisoned capture here on the owning thread rather than
	// inside the engine callback that reported the failure. The reset
	// runs WITHOUT the lock: teardown joins threads whose error
	// callbacks need that same lock to finish publishing.
	std::unique_ptr<CaptureSession> dead_session;
	std::unique_ptr<HelperClient> dead_helper;
	bool had_dead_capture = false;
	bool clear_render = false;
	bool refresh_properties = false;
	bool check_output_size = false;
	std::string captured_output_name;
	int32_t captured_output_width = 0;
	int32_t captured_output_height = 0;
	obs_source_t *source = nullptr;
	{
		std::scoped_lock lock(self->lock);
		if (!self->active)
			return;

		clear_render = self->clear_render_pending;
		self->clear_render_pending = false;
		refresh_properties = self->properties_refresh_pending;
		self->properties_refresh_pending = false;
		source = self->source;
		if (self->session_dead && (self->session || self->helper)) {
			dead_session = std::move(self->session);
			dead_helper = std::move(self->helper);
			self->session_dead = false;
			had_dead_capture = true;
		}
		if (!had_dead_capture && !self->settings.capture_window && self->settings.capture_region &&
		    !self->session_dead && (self->session || self->helper) && !self->captured_output_name.empty() &&
		    now_ns() >= self->next_output_size_check_ns) {
			self->next_output_size_check_ns = now_ns() + nanoseconds(1s);
			check_output_size = true;
			captured_output_name = self->captured_output_name;
			captured_output_width = self->captured_output_width;
			captured_output_height = self->captured_output_height;
		}
	}
	dead_session.reset();
	dead_helper.reset();
	if (clear_render) {
		obs_enter_graphics();
		release_render_state(self);
		obs_leave_graphics();
	}
	if (refresh_properties && source)
		obs_source_update_properties(source);
	if (had_dead_capture)
		return; // Restart on the next tick.

	if (check_output_size) {
		const auto outputs = CaptureSession::enumerate_outputs();
		const auto output =
			std::find_if(outputs.begin(), outputs.end(), [&captured_output_name](const OutputInfo &item) {
				return item.name == captured_output_name;
			});
		const bool output_missing = output == outputs.end();
		const bool size_changed = output_missing || output->logical_width != captured_output_width ||
					  output->logical_height != captured_output_height;
		if (!output_missing && output->logical_width > 0 && output->logical_height > 0) {
			const obskwin::ui::LogicalScreenSize size{
				.width = output->logical_width,
				.height = output->logical_height,
			};
			if (synchronize_region_for_resolution(self, captured_output_name, size))
				return;
		}
		if (size_changed) {
			spawn_attempt(self);
			return;
		}
	}

	bool respawn_now = false;
	{
		std::scoped_lock lock(self->lock);
		respawn_now = !self->session && !self->helper && self->worker_done && now_ns() >= self->retry_at_ns;
	}
	if (respawn_now)
		spawn_attempt(self);
}

std::string format_window_label(const WindowInfo &window)
{
	std::string label = window.title;
	if (label.empty())
		label = window.app_id;
	if (!window.app_id.empty() && !window.title.empty())
		label += " (" + window.app_id + ")";
	if (label.empty())
		label = window.uuid;
	return label;
}

void remember_region_draft(KwinSource *self, obs_data_t *settings, const std::string &output_name)
{
	const auto size = obskwin::ui::logical_screen_size(output_name);
	const RegionSettings region =
		read_region_settings(settings, output_name, size.value_or(obskwin::ui::LogicalScreenSize{}));
	std::scoped_lock lock(self->lock);
	self->properties_region_output = output_name;
	self->properties_region = region;
}

bool output_modified(void *data, obs_properties_t *, obs_property_t *, obs_data_t *settings)
{
	auto *self = static_cast<KwinSource *>(data);
	if (!self)
		return true;
	const char *selected = obs_data_get_string(settings, "output");
	const std::string selector = selected ? selected : "";
	const auto outputs = CaptureSession::enumerate_outputs();
	const auto resolved = resolve_output_name(outputs, selector);
	const std::string output_name =
		resolved ? *resolved : (obskwin::is_priority_output_selector(selector) ? std::string{} : selector);

	if (!output_name.empty()) {
		const auto size = logical_size_for_output(outputs, output_name);
		RegionSettings defaults;
		if (size) {
			defaults.region.width = static_cast<uint32_t>(size->width);
			defaults.region.height = static_cast<uint32_t>(size->height);
		} else {
			const auto info =
				std::find_if(outputs.begin(), outputs.end(), [&output_name](const OutputInfo &output) {
					return output.name == output_name;
				});
			if (info != outputs.end()) {
				defaults.region.width = static_cast<uint32_t>(std::max(0, info->logical_width));
				defaults.region.height = static_cast<uint32_t>(std::max(0, info->logical_height));
				defaults.logical_width = std::max(0, info->logical_width);
				defaults.logical_height = std::max(0, info->logical_height);
			}
		}
		if (size) {
			defaults.logical_width = size->width;
			defaults.logical_height = size->height;
		}
		for (const char *field : {"x", "y", "width", "height"}) {
			const std::string key = region_setting_key(output_name, field);
			if (!obs_data_has_user_value(settings, key.c_str())) {
				const long long value =
					std::strcmp(field, "width") == 0
						? defaults.region.width
						: (std::strcmp(field, "height") == 0 ? defaults.region.height : 0);
				obs_data_set_default_int(settings, key.c_str(), value);
			}
		}
		const std::string enabled_key = region_setting_key(output_name, "enabled");
		if (!obs_data_has_user_value(settings, enabled_key.c_str()))
			obs_data_set_default_bool(settings, enabled_key.c_str(), false);
		for (const char *field : {"userchanged", "rescale"}) {
			const std::string key = region_setting_key(output_name, field);
			if (!obs_data_has_user_value(settings, key.c_str()))
				obs_data_set_default_bool(settings, key.c_str(), false);
		}
		for (const char *field : {"logicalwidth", "logicalheight"}) {
			const std::string key = region_setting_key(output_name, field);
			if (!obs_data_has_user_value(settings, key.c_str())) {
				const long long value = std::strcmp(field, "logicalwidth") == 0
								? defaults.logical_width
								: defaults.logical_height;
				obs_data_set_default_int(settings, key.c_str(), value);
			}
		}
	}

	{
		std::scoped_lock lock(self->lock);
		self->properties_output_selector = selector;
		self->properties_region_output = output_name;
	}
	remember_region_draft(self, settings, output_name);
	return true;
}

bool window_target_modified(void *data, obs_properties_t *, obs_property_t *, obs_data_t *settings)
{
	auto *self = static_cast<KwinSource *>(data);
	if (!self)
		return true;
	const char *target = obs_data_get_string(settings, "window_target");
	const auto decoded = obskwin::decode_window_target(target ? target : "");
	{
		std::scoped_lock lock(self->lock);
		self->properties_window_target = decoded.value_or(WindowInfo{});
	}
	return true;
}

bool region_values_modified(void *data, obs_properties_t *, obs_property_t *property, obs_data_t *settings)
{
	auto *self = static_cast<KwinSource *>(data);
	if (!self)
		return false;
	std::string output_name;
	{
		std::scoped_lock lock(self->lock);
		output_name = self->properties_region_output;
	}
	const auto size = logical_size_for_output(CaptureSession::enumerate_outputs(), output_name);
	RegionSettings region =
		read_region_settings(settings, output_name, size.value_or(obskwin::ui::LogicalScreenSize{}));
	if (size && (!region.user_changed || region.rescale_on_resolution_change))
		region = adjust_region_to_resolution(region, size);
	const char *changed_key = property ? obs_property_name(property) : nullptr;
	for (const char *field : {"x", "y", "width", "height"}) {
		const std::string key = region_setting_key(output_name, field);
		if (!changed_key || key != changed_key)
			continue;
		if (std::strcmp(field, "x") == 0) {
			region.region.x = int32_setting(settings, key);
			region.precise_x = static_cast<uint64_t>(region.region.x) * obskwin::kRegionCoordinatePrecision;
		} else if (std::strcmp(field, "y") == 0) {
			region.region.y = int32_setting(settings, key);
			region.precise_y = static_cast<uint64_t>(region.region.y) * obskwin::kRegionCoordinatePrecision;
		} else if (std::strcmp(field, "width") == 0) {
			region.region.width = uint32_setting(settings, key);
			region.precise_width =
				static_cast<uint64_t>(region.region.width) * obskwin::kRegionCoordinatePrecision;
		} else {
			region.region.height = uint32_setting(settings, key);
			region.precise_height =
				static_cast<uint64_t>(region.region.height) * obskwin::kRegionCoordinatePrecision;
		}
		break;
	}
	if (size) {
		region.logical_width = size->width;
		region.logical_height = size->height;
	}
	region.user_changed = true;
	write_region_settings(settings, output_name, region);
	remember_region_draft(self, settings, output_name);
	{
		std::scoped_lock lock(self->lock);
		self->suppress_next_properties_refresh = true;
	}
	return false;
}

bool region_enabled_modified(void *data, obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	auto *self = static_cast<KwinSource *>(data);
	if (!self)
		return false;
	std::string output_name;
	bool capture_window = false;
	{
		std::scoped_lock lock(self->lock);
		output_name = self->properties_region_output;
		capture_window = self->properties_capture_window;
	}
	const auto size = logical_size_for_output(CaptureSession::enumerate_outputs(), output_name);
	RegionSettings region =
		read_region_settings(settings, output_name, size.value_or(obskwin::ui::LogicalScreenSize{}));
	if (region.enabled)
		region = adjust_region_to_resolution(region, size);
	write_region_settings(settings, output_name, region);
	remember_region_draft(self, settings, output_name);
	const bool visible = region.enabled && !capture_window;
	if (props) {
		obs_property_set_visible(obs_properties_get(props, "select_region"), visible);
		obs_property_set_visible(obs_properties_get(props, "reset_region"), visible);
		obs_property_set_visible(obs_properties_get(props, region_setting_key(output_name, "rescale").c_str()),
					 visible);
		for (const char *field : {"x", "y", "width", "height"}) {
			obs_property_set_visible(
				obs_properties_get(props, region_setting_key(output_name, field).c_str()), visible);
		}
	}
	// OBS rebuilds widgets from this updated properties object when this returns true.
	return true;
}

bool region_rescale_modified(void *data, obs_properties_t *, obs_property_t *, obs_data_t *settings)
{
	auto *self = static_cast<KwinSource *>(data);
	if (!self)
		return true;
	std::string output_name;
	{
		std::scoped_lock lock(self->lock);
		output_name = self->properties_region_output;
	}
	const auto size = logical_size_for_output(CaptureSession::enumerate_outputs(), output_name);
	RegionSettings region =
		read_region_settings(settings, output_name, size.value_or(obskwin::ui::LogicalScreenSize{}));
	if (size && (!region.user_changed || region.rescale_on_resolution_change))
		region = adjust_region_to_resolution(region, size);
	write_region_settings(settings, output_name, region);
	remember_region_draft(self, settings, output_name);
	return true;
}

bool persist_region_settings(KwinSource *self, const std::string &selector, const std::string &output_name,
			     const RegionSettings &region)
{
	obs_data_t *settings = obs_source_get_settings(self->source);
	if (!settings)
		return false;
	obs_data_set_string(settings, "output", selector.c_str());
	write_region_settings(settings, output_name, region);
	{
		std::scoped_lock lock(self->lock);
		self->properties_output_selector = selector;
		self->properties_region_output = output_name;
		self->properties_region = region;
	}
	obs_source_update(self->source, settings);
	obs_data_release(settings);
	return true;
}

bool same_region_settings(const RegionSettings &left, const RegionSettings &right)
{
	return left.enabled == right.enabled && left.region.x == right.region.x && left.region.y == right.region.y &&
	       left.region.width == right.region.width && left.region.height == right.region.height &&
	       left.precise_x == right.precise_x && left.precise_y == right.precise_y &&
	       left.precise_width == right.precise_width && left.precise_height == right.precise_height &&
	       left.logical_width == right.logical_width && left.logical_height == right.logical_height &&
	       left.user_changed == right.user_changed &&
	       left.rescale_on_resolution_change == right.rescale_on_resolution_change;
}

bool synchronize_region_for_resolution(KwinSource *self, const std::string &output_name,
				       const obskwin::ui::LogicalScreenSize &size)
{
	obs_data_t *settings = obs_source_get_settings(self->source);
	if (!settings)
		return false;
	const RegionSettings previous = read_region_settings(settings, output_name, size);
	const RegionSettings adjusted = adjust_region_to_resolution(previous, size);
	if (same_region_settings(previous, adjusted)) {
		obs_data_release(settings);
		return false;
	}

	write_region_settings(settings, output_name, adjusted);
	{
		std::scoped_lock lock(self->lock);
		self->properties_region_output = output_name;
		self->properties_region = adjusted;
	}
	obs_source_update(self->source, settings);
	obs_data_release(settings);
	return true;
}

obskwin::KwinPermission::Status ensure_screenshot_permission()
{
	auto permission = std::async(std::launch::async, [] { return obskwin::KwinPermission::ensure_screenshot(); });
	QProgressDialog progress(QString::fromUtf8(obs_module_text("Region.PermissionPreparing")), QString(), 0, 0);
	progress.setWindowModality(Qt::ApplicationModal);
	progress.setCancelButton(nullptr);
	progress.setMinimumDuration(0);
	progress.show();

	QEventLoop loop;
	QTimer poll;
	QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
		if (permission.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
			loop.quit();
	});
	poll.start(50);
	loop.exec();
	poll.stop();
	progress.close();
	return permission.get();
}

bool select_region_clicked(obs_properties_t *, obs_property_t *, void *data)
{
	auto *self = static_cast<KwinSource *>(data);
	if (!self)
		return false;
	std::string output_name;
	std::string selector;
	RegionSettings current_region;
	{
		std::scoped_lock lock(self->lock);
		output_name = self->properties_region_output;
		selector = self->properties_output_selector;
		current_region = self->properties_region;
	}
	if (output_name.empty()) {
		QMessageBox::warning(nullptr, QString::fromUtf8(obs_module_text("Region.Select")),
				     QString::fromUtf8(obs_module_text("Region.NoMonitor")));
		return false;
	}

	if (ensure_screenshot_permission() == obskwin::KwinPermission::Status::Failed) {
		QMessageBox::warning(nullptr, QString::fromUtf8(obs_module_text("Region.Select")),
				     QString::fromUtf8(obs_module_text("Region.PermissionFailed")));
		return false;
	}

	std::string error;
	auto region = obskwin::ui::select_region(output_name, &error);
	if (!region) {
		if (!error.empty())
			QMessageBox::warning(nullptr, QString::fromUtf8(obs_module_text("Region.Select")),
					     QString::fromStdString(error));
		return false; // Escape/cancel leaves the current region untouched.
	}

	const auto size = logical_size_for_output(CaptureSession::enumerate_outputs(), output_name);
	RegionSettings value = current_region;
	value.enabled = true;
	value.region = *region;
	value.precise_x = static_cast<uint64_t>(std::max(0, region->x)) * obskwin::kRegionCoordinatePrecision;
	value.precise_y = static_cast<uint64_t>(std::max(0, region->y)) * obskwin::kRegionCoordinatePrecision;
	value.precise_width = static_cast<uint64_t>(region->width) * obskwin::kRegionCoordinatePrecision;
	value.precise_height = static_cast<uint64_t>(region->height) * obskwin::kRegionCoordinatePrecision;
	value.user_changed = true;
	if (size) {
		value.logical_width = size->width;
		value.logical_height = size->height;
	}
	return persist_region_settings(self, selector, output_name, value);
}

bool reset_region_clicked(obs_properties_t *, obs_property_t *, void *data)
{
	auto *self = static_cast<KwinSource *>(data);
	if (!self)
		return false;
	std::string output_name;
	std::string selector;
	RegionSettings current_region;
	{
		std::scoped_lock lock(self->lock);
		output_name = self->properties_region_output;
		selector = self->properties_output_selector;
		current_region = self->properties_region;
	}
	const auto outputs = CaptureSession::enumerate_outputs();
	const auto size = logical_size_for_output(outputs, output_name);
	if (!size || size->width <= 0 || size->height <= 0) {
		QMessageBox::warning(nullptr, QString::fromUtf8(obs_module_text("Region.Reset")),
				     QString::fromUtf8(obs_module_text("Region.NoMonitor")));
		return false;
	}

	RegionSettings value = current_region;
	// Reset the selection without changing the separate Capture region toggle.
	value.region = {
		.x = 0,
		.y = 0,
		.width = static_cast<uint32_t>(size->width),
		.height = static_cast<uint32_t>(size->height),
	};
	value.precise_x = 0;
	value.precise_y = 0;
	value.precise_width = static_cast<uint64_t>(size->width) * obskwin::kRegionCoordinatePrecision;
	value.precise_height = static_cast<uint64_t>(size->height) * obskwin::kRegionCoordinatePrecision;
	value.logical_width = size->width;
	value.logical_height = size->height;
	value.user_changed = false;
	return persist_region_settings(self, selector, output_name, value);
}

bool capture_window_modified(void *data, obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	const bool capture_window = obs_data_get_bool(settings, "capture_window");
	if (data) {
		auto *self = static_cast<KwinSource *>(data);
		std::scoped_lock lock(self->lock);
		self->properties_capture_window = capture_window;
	}
	obs_property_t *output_status = obs_properties_get(props, "output_status");
	obs_property_t *window_status = obs_properties_get(props, "window_status");
	const char *output_status_text = output_status ? obs_property_description(output_status) : nullptr;
	const char *window_status_text = window_status ? obs_property_description(window_status) : nullptr;
	obs_property_set_visible(obs_properties_get(props, "output"), !capture_window);
	obs_property_set_visible(output_status, !capture_window && output_status_text && *output_status_text);
	obs_property_set_visible(obs_properties_get(props, "window_target"), capture_window);
	obs_property_set_visible(window_status, capture_window && window_status_text && *window_status_text);
	obs_property_set_visible(obs_properties_get(props, "use_helper"), !capture_window);
	// OBS rebuilds the property widgets when this returns true. The draft
	// mode above lets get_properties() preserve the user's unsaved toggle.
	return true;
}

obs_property_t *add_info_status(obs_properties_t *props, const char *key, const char *text, bool warning)
{
	obs_property_t *status = obs_properties_add_text(props, key, text, OBS_TEXT_INFO);
	if (warning)
		obs_property_text_set_info_type(status, OBS_TEXT_INFO_WARNING);
	return status;
}

obs_properties_t *get_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();

	bool capture_window = false;
	bool window_capture_live = false;
	bool screen_capture_live = false;
	std::string selected_output_selector;
	std::string configured_output_selector;
	std::string active_output_name;
	std::string selected_region_output;
	RegionSettings selected_region;
	WindowInfo selected_window;
	if (data) {
		auto *self = static_cast<KwinSource *>(data);
		std::scoped_lock lock(self->lock);
		capture_window = self->properties_capture_window;
		window_capture_live = self->active && self->settings.capture_window &&
				      self->window_capture_state_known && self->window_capture_available &&
				      same_window_target(self->settings.window, self->properties_window_target);
		screen_capture_live = self->active && !self->settings.capture_window && !self->session_dead &&
				      (self->session || self->helper);
		selected_output_selector = self->properties_output_selector;
		configured_output_selector = self->output_selector;
		active_output_name = self->captured_output_name;
		selected_region_output = self->properties_region_output;
		selected_region = self->properties_region;
		selected_window = self->properties_window_target;
	}

	obs_property_t *window_toggle =
		obs_properties_add_bool(props, "capture_window", obs_module_text("Capture.Window"));
	obs_property_set_long_description(window_toggle, obs_module_text("Capture.Window.Tooltip"));
	obs_property_set_modified_callback2(window_toggle, capture_window_modified, data);

	// Returning true makes the frontend rebuild this dialog via
	// get_properties(), which re-probes the output and window lists below.
	obs_property_t *refresh = obs_properties_add_button2(
		props, "refresh", obs_module_text("Refresh.Button"),
		[](obs_properties_t *, obs_property_t *, void *) { return true; }, nullptr);
	obs_property_set_long_description(refresh, obs_module_text("Refresh.Tooltip"));

	obs_property_t *outputs = obs_properties_add_list(props, "output", obs_module_text("Display"),
							  OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_set_long_description(outputs, obs_module_text("Display.Tooltip"));
	const std::vector<OutputInfo> found = CaptureSession::enumerate_outputs();
	for (size_t i = 0; i < std::max<size_t>(1, found.size()); ++i) {
		char label[128] = {};
		std::snprintf(label, sizeof(label), obs_module_text("Display.Priority"), static_cast<int>(i + 1));
		const std::string selector =
			i == 0 ? "" : std::string(obskwin::kPriorityOutputPrefix) + std::to_string(i + 1);
		obs_property_list_add_string(outputs, label, selector.c_str());
	}
	if (obskwin::is_priority_output_selector(selected_output_selector)) {
		const std::string priority = selected_output_selector.substr(obskwin::kPriorityOutputPrefix.size());
		const auto mapped = resolve_output_name(found, selected_output_selector);
		if (!mapped) {
			std::string label = obs_module_text("Display.PrioritySelected");
			const size_t marker = label.find("%s");
			if (marker != std::string::npos)
				label.replace(marker, 2, priority);
			obs_property_list_add_string(outputs, label.c_str(), selected_output_selector.c_str());
		}
	}
	const auto selected_monitor_value = resolve_output_name(found, selected_output_selector);
	const std::string selected_monitor = selected_monitor_value.value_or(
		obskwin::is_priority_output_selector(selected_output_selector) ? std::string{}
									       : selected_output_selector);
	const bool output_present =
		std::any_of(found.begin(), found.end(),
			    [&selected_monitor](const OutputInfo &info) { return info.name == selected_monitor; });
	if (!selected_monitor.empty() && !output_present) {
		obs_property_list_add_string(outputs, selected_monitor.c_str(), selected_monitor.c_str());
	}
	for (const OutputInfo &info : found) {
		std::string label = info.name;
		if (!info.description.empty())
			label += " (" + info.description + ")";
		label += "  " + std::to_string(info.width) + "x" + std::to_string(info.height);
		obs_property_list_add_string(outputs, label.c_str(), info.name.c_str());
	}
	obs_property_set_modified_callback2(outputs, output_modified, data);

	const auto region_size = logical_size_for_output(found, selected_monitor);
	RegionSettings current_region;
	if (data && selected_region_output == selected_monitor) {
		current_region = selected_region;
	} else if (data) {
		auto *current_settings = obs_source_get_settings(static_cast<KwinSource *>(data)->source);
		if (current_settings) {
			current_region = read_region_settings(current_settings, selected_monitor,
							      region_size.value_or(obskwin::ui::LogicalScreenSize{}));
			obs_data_release(current_settings);
		}
	}
	if (data) {
		auto *self = static_cast<KwinSource *>(data);
		std::scoped_lock lock(self->lock);
		self->properties_region_output = selected_monitor;
		self->properties_region = current_region;
	}

	const bool no_displays = found.empty() && selected_output_selector.empty();
	const bool output_status_warning = !output_present;
	const bool screen_target_is_live = screen_capture_live &&
					   selected_output_selector == configured_output_selector &&
					   !selected_monitor.empty() && selected_monitor == active_output_name;
	const char *output_status_text =
		no_displays ? obs_module_text("Status.NoDisplays")
			    : (!output_present ? obs_module_text("Status.MonitorDisconnected")
					       : (screen_target_is_live ? obs_module_text("Status.CapturingMonitor")
									: obs_module_text("Status.ReadyMonitor")));
	obs_property_t *output_status =
		add_info_status(props, "output_status", output_status_text, output_status_warning);
	obs_property_set_visible(output_status, !capture_window);
	if (no_displays)
		obs_property_set_long_description(output_status, obs_module_text("Status.NoDisplays.Tooltip"));

	obs_property_t *window_target = obs_properties_add_list(props, "window_target", obs_module_text("Window"),
								OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_set_long_description(window_target, obs_module_text("Window.Tooltip"));
	obs_property_set_modified_callback2(window_target, window_target_modified, data);
	obs_property_list_add_string(window_target, obs_module_text("Window.Select"), "");

	std::string window_list_error;
	const std::vector<WindowInfo> windows = CaptureSession::enumerate_windows(&window_list_error);
	const auto selected_window_index = obskwin::select_window_index(windows, selected_window);
	std::unordered_map<std::string, size_t> duplicate_labels;
	for (const WindowInfo &window : windows)
		++duplicate_labels[format_window_label(window)];
	bool selected_window_present = false;
	for (size_t i = 0; i < windows.size(); ++i) {
		const WindowInfo &window = windows[i];
		const bool selected = selected_window_index && *selected_window_index == i;
		const std::string key = obskwin::encode_window_target(selected ? selected_window : window);
		std::string label = format_window_label(window);
		if (duplicate_labels[label] > 1)
			label += " [" + window.uuid.substr(0, std::min<size_t>(8, window.uuid.size())) + "]";
		obs_property_list_add_string(window_target, label.c_str(), key.c_str());
		selected_window_present |= selected;
	}
	const bool has_selected_window = !selected_window.uuid.empty() || !selected_window.app_id.empty() ||
					 !selected_window.title.empty();
	if (has_selected_window && !selected_window_present) {
		// Keep the saved target in the list without mixing its availability
		// state into the label; that state is shown in the status row below.
		const std::string label = format_window_label(selected_window);
		const std::string key = obskwin::encode_window_target(selected_window);
		obs_property_list_add_string(window_target, label.c_str(), key.c_str());
	}
	const bool window_list_unavailable = !window_list_error.empty();
	const bool no_windows = windows.empty() && !has_selected_window && !window_list_unavailable;
	const char *window_status_text = "";
	bool window_status_warning = false;
	if (window_capture_live) {
		window_status_text = obs_module_text("Status.CapturingWindow");
	} else if (selected_window_present) {
		window_status_text = obs_module_text("Status.ReadyWindow");
	} else if (window_list_unavailable) {
		window_status_text = obs_module_text("Status.WindowListUnavailable");
		window_status_warning = true;
	} else if (has_selected_window) {
		window_status_text = obs_module_text("Status.WindowClosed");
		window_status_warning = true;
	} else if (no_windows) {
		window_status_text = obs_module_text("Status.NoWindows");
		window_status_warning = true;
	}
	obs_property_t *window_status =
		add_info_status(props, "window_status", window_status_text, window_status_warning);
	obs_property_set_visible(window_status, capture_window && *window_status_text);
	if (window_list_unavailable)
		obs_property_set_long_description(window_status, window_list_error.c_str());

	obs_property_set_visible(outputs, !capture_window);
	obs_property_set_visible(output_status, !capture_window);
	obs_property_set_visible(window_target, capture_window);
	obs_property_set_visible(window_status, capture_window && *window_status_text);

	obs_property_t *cursor = obs_properties_add_bool(props, "capture_cursor", obs_module_text("Capture.Cursor"));
	obs_property_set_long_description(cursor, obs_module_text("Cursor.Tooltip"));

	obs_property_t *helper = obs_properties_add_bool(props, "use_helper", obs_module_text("Capture.OBS"));
	obs_property_set_long_description(helper, obs_module_text("Helper.Tooltip"));
	obs_property_set_visible(helper, !capture_window);

	const std::string region_enabled_key = region_setting_key(selected_monitor, "enabled");
	obs_property_t *capture_region =
		obs_properties_add_bool(props, region_enabled_key.c_str(), obs_module_text("Region.Enabled"));
	obs_property_set_long_description(capture_region, obs_module_text("Region.Enabled.Tooltip"));
	obs_property_set_modified_callback2(capture_region, region_enabled_modified, data);
	const bool show_region_controls = !capture_window && current_region.enabled;
	obs_property_set_visible(capture_region, !capture_window);
	const std::string region_rescale_key = region_setting_key(selected_monitor, "rescale");
	obs_property_t *rescale_region =
		obs_properties_add_bool(props, region_rescale_key.c_str(), obs_module_text("Region.Rescale"));
	obs_property_set_long_description(rescale_region, obs_module_text("Region.Rescale.Tooltip"));
	obs_property_set_modified_callback2(rescale_region, region_rescale_modified, data);
	obs_property_set_visible(rescale_region, show_region_controls);
	obs_property_t *select_region = obs_properties_add_button2(
		props, "select_region", obs_module_text("Region.Select"), select_region_clicked, data);
	obs_property_t *reset_region = obs_properties_add_button2(
		props, "reset_region", obs_module_text("Region.Reset"), reset_region_clicked, data);
	obs_property_set_visible(select_region, show_region_controls);
	obs_property_set_visible(reset_region, show_region_controls);

	const int max_coordinate = std::numeric_limits<int32_t>::max();
	const std::array<std::pair<const char *, const char *>, 4> region_fields = {{
		{"x", "Region.X"},
		{"y", "Region.Y"},
		{"width", "Region.Width"},
		{"height", "Region.Height"},
	}};
	for (const auto &[field, label] : region_fields) {
		const std::string key = region_setting_key(selected_monitor, field);
		const int minimum = std::strcmp(field, "x") == 0 || std::strcmp(field, "y") == 0 ? 0 : 1;
		obs_property_t *coordinate =
			obs_properties_add_int(props, key.c_str(), obs_module_text(label), minimum, max_coordinate, 1);
		obs_property_set_long_description(coordinate, obs_module_text("Region.Tooltip"));
		obs_property_set_modified_callback2(coordinate, region_values_modified, data);
		obs_property_set_visible(coordinate, show_region_controls);
	}

	return props;
}

void get_defaults(obs_data_t *settings)
{
	obs_data_set_default_bool(settings, "capture_window", false);
	obs_data_set_default_string(settings, "output", "");
	obs_data_set_default_string(settings, "window_target", "");
	obs_data_set_default_bool(settings, "capture_cursor", true);
	obs_data_set_default_bool(settings, "use_helper", false);

	for (const OutputInfo &output : CaptureSession::enumerate_outputs()) {
		const auto size = logical_size_for_output({output}, output.name);
		const int width = size ? size->width : std::max(0, output.logical_width);
		const int height = size ? size->height : std::max(0, output.logical_height);
		obs_data_set_default_bool(settings, region_setting_key(output.name, "enabled").c_str(), false);
		obs_data_set_default_int(settings, region_setting_key(output.name, "x").c_str(), 0);
		obs_data_set_default_int(settings, region_setting_key(output.name, "y").c_str(), 0);
		obs_data_set_default_int(settings, region_setting_key(output.name, "width").c_str(), width);
		obs_data_set_default_int(settings, region_setting_key(output.name, "height").c_str(), height);
		obs_data_set_default_int(settings, region_setting_key(output.name, "logicalwidth").c_str(), width);
		obs_data_set_default_int(settings, region_setting_key(output.name, "logicalheight").c_str(), height);
		obs_data_set_default_bool(settings, region_setting_key(output.name, "userchanged").c_str(), false);
		obs_data_set_default_bool(settings, region_setting_key(output.name, "rescale").c_str(), false);
	}
}

void video_render(void *data, gs_effect_t *)
{
	auto *self = static_cast<KwinSource *>(data);

	gs_texture_t *texture;
	uint32_t texture_width;
	uint32_t texture_height;
	{
		std::scoped_lock render(self->render_lock);
		texture = self->texture;
		texture_width = self->texture_width;
		texture_height = self->texture_height;
	}
	if (!texture)
		return;

	if (!self->logged_first_render) {
		self->logged_first_render = true;
		obskwin::log_info("[source] first video_render: texture=%p size=%ux%u", (void *)texture,
				  texture_width, texture_height);
	}

	// CUSTOM_DRAW sources are called with a null effect by libobs and are
	// expected to fetch their own.
	gs_effect_t *default_effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *image = gs_effect_get_param_by_name(default_effect, "image");
	gs_effect_set_texture(image, texture);

	// Screen content is opaque by definition, but the X/alpha byte of the
	// compositor's buffers reads as 0 - default SRCALPHA blending would
	// render every frame invisible. Draw with a source-only blend.
	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);

	while (gs_effect_loop(default_effect, "Draw"))
		gs_draw_sprite(texture, 0, 0, 0);

	gs_blend_state_pop();
}

uint32_t get_width(void *data)
{
	auto *self = static_cast<KwinSource *>(data);
	std::scoped_lock render(self->render_lock);
	return self->texture_width;
}

uint32_t get_height(void *data)
{
	auto *self = static_cast<KwinSource *>(data);
	std::scoped_lock render(self->render_lock);
	return self->texture_height;
}

} // namespace

void kwin_capture_register_source(void)
{
	static struct obs_source_info info = {};

	info.id = kSourceId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	// CUSTOM_DRAW without ASYNC_VIDEO selects synchronous rendering; the
	// explicit VIDEO flag is what makes libobs route the source through
	// the video mix at all.
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW;
	info.get_name = get_name;
	info.create = create;
	info.destroy = destroy;
	info.activate = activate;
	info.deactivate = deactivate;
	info.update = update;
	info.video_tick = video_tick;
	info.video_render = video_render;
	info.get_width = get_width;
	info.get_height = get_height;
	info.get_properties = get_properties;
	info.get_defaults = get_defaults;
	info.icon_type = OBS_ICON_TYPE_CAMERA;

	obs_register_source(&info);
}
