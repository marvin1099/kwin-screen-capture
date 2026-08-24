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

#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <obs-module.h>
#include <util/platform.h>

#include "../engine/capture-session.hpp"
#include "../engine/log.hpp"
#include "../plugin-support.h"

namespace {

using namespace std::chrono_literals;
using obskwin::CaptureSession;
using obskwin::CaptureSettings;
using obskwin::CursorMode;
using obskwin::OutputInfo;
using obskwin::VideoFrameView;
using obskwin::VideoPixelFormat;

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

enum video_format obs_format(VideoPixelFormat format)
{
	switch (format) {
	case VideoPixelFormat::BGRX:
		return VIDEO_FORMAT_BGRX;
	case VideoPixelFormat::BGRA:
		return VIDEO_FORMAT_BGRA;
	case VideoPixelFormat::RGBA:
		return VIDEO_FORMAT_RGBA;
	}
	return VIDEO_FORMAT_NONE;
}

/**
 * @brief Per-source state.
 *
 * Lock discipline:
 *  - lock guards bookkeeping fields only.
 *  - The live session's frame callback runs on an engine thread and touches
 *    the frame staging members without the lock; exactly one session can be
 *    alive at a time and lifecycle changes always happen on OBS threads
 *    after joining workers, so staging access stays serialized.
 */
struct KwinSource {
	explicit KwinSource(obs_source_t *src) : source(src) {}

	obs_source_t *source;

	std::mutex lock;
	/// Serializes spawn/destroy so worker joins never race each other.
	std::mutex lifecycle_mutex;
	CaptureSettings settings;
	bool active = false;     ///< Between activate()/deactivate().
	uint64_t generation = 0; ///< Invalidates superseded start attempts.
	std::unique_ptr<CaptureSession> session;
	std::thread worker;
	bool session_dead = false; ///< Engine reported fatal; drop at next tick.
	std::string last_error;
	uint64_t retry_at_ns = 0;

	// Frame staging (see lock discipline above).
	std::vector<uint8_t> buffer;
	struct obs_source_frame frame = {};

	// Temporary throughput diagnostics.
	uint64_t probe_frames = 0;
	uint64_t probe_changed = 0;
	uint32_t probe_hash = 0;
	bool probe_seeded = false;
};

void deliver_frame(KwinSource *self, const VideoFrameView &view)
{
	const size_t bytes_per_row = size_t{view.width} * 4;

	if (self->buffer.size() < size_t{view.stride} * view.height)
		self->buffer.resize(size_t{view.stride} * view.height);

	if (view.stride == bytes_per_row) {
		memcpy(self->buffer.data(), view.data, bytes_per_row * view.height);
	} else {
		// Pack tightly using the compositor-provided source stride.
		for (uint32_t y = 0; y < view.height; y++)
			memcpy(self->buffer.data() + y * bytes_per_row, view.data + y * view.stride, bytes_per_row);
	}

	struct obs_source_frame &frame = self->frame;
	frame.data[0] = self->buffer.data();
	frame.linesize[0] = static_cast<int32_t>(bytes_per_row);
	frame.width = view.width;
	frame.height = view.height;
	frame.format = obs_format(view.format);
	// Stamp with OBS's own monotonic clock: PipeWire buffer timestamps live
	// in the compositor graph domain and read as ancient samples to
	// libobs, which then silently drops every async frame (black source).
	frame.timestamp = now_ns();
	frame.full_range = true;

	uint32_t hash = 2166136261u;
	const size_t span = size_t{view.stride} * view.height;
	const uint8_t *pixels = static_cast<const uint8_t *>(view.data);
	for (size_t i = 0; i < span; i += 517) {
		hash ^= pixels[i];
		hash ^= pixels[i] >> 3;
		hash *= 16777619u;
	}
	if (!self->probe_seeded || hash != self->probe_hash) {
		self->probe_changed++;
		self->probe_hash = hash;
		self->probe_seeded = true;
	}
	if (++self->probe_frames % 300 == 0) {
		obskwin::log_info("[probe] %llu/%llu delivered frames carried new pixels",
				  (unsigned long long)self->probe_changed, (unsigned long long)self->probe_frames);
		self->probe_changed = 0;
		self->probe_frames = 0;
	}

	obs_source_output_video(self->source, &frame);
}

/**
 * Blocking start attempt executed on the worker thread. Results are only
 * committed if our generation is still current afterwards.
 */
void run_attempt(KwinSource *self, uint64_t generation, const CaptureSettings &attempt_settings)
{
	auto session = std::make_unique<CaptureSession>();
	std::string error;

	const bool ok = session->start(
		attempt_settings, [self](const VideoFrameView &view) { deliver_frame(self, view); },
		[self](const std::string &message) {
			// Fatal errors surface on engine threads where tearing
			// down would self-deadlock. Record the failure; the
			// owning thread drops the session at the next tick.
			std::scoped_lock lock(self->lock);
			self->last_error = message;
			self->retry_at_ns = now_ns();
			self->session_dead = true;
		},
		&error);

	std::scoped_lock lock(self->lock);
	if (generation != self->generation)
		return; // Superseded meanwhile; the session dies with us.

	if (ok) {
		self->session = std::move(session);
		self->last_error.clear();
	} else {
		self->last_error = error;
		self->retry_at_ns = now_ns() + nanoseconds(kRetryDelay);
	}
}

/** Launch a start attempt on the worker thread, joining any previous one. */
void spawn_attempt(KwinSource *self)
{
	// Joining must not happen under self->lock: the worker acquires that
	// lock to publish its result (and from error callbacks), so waiting
	// for it while holding it would deadlock.
	std::scoped_lock lifecycle(self->lifecycle_mutex);

	bool join_needed;
	{
		std::scoped_lock lock(self->lock);
		join_needed = self->worker.joinable();
	}
	if (join_needed)
		self->worker.join();

	std::scoped_lock lock(self->lock);
	if (!self->active)
		return;

	self->session.reset(); // Previous incarnation, if any.
	self->session_dead = false;
	self->generation++;
	const uint64_t generation = self->generation;
	const CaptureSettings attempt_settings = self->settings;

	self->worker = std::thread(
		[self, generation, attempt_settings]() { run_attempt(self, generation, attempt_settings); });
}

// ---------------------------------------------------------------------------
// obs_source_info callbacks
// ---------------------------------------------------------------------------

const char *get_name(void *)
{
	return obs_module_text("Name");
}

void *create(obs_data_t *, obs_source_t *source)
{
	// Screen capture must land on screen immediately; libobs' async
	// buffering exists for media playback pacing and adds up to seconds
	// of latency here.
	obs_source_set_async_unbuffered(source, true);
	return new KwinSource(source);
}

void destroy(void *data)
{
	auto *self = static_cast<KwinSource *>(data);
	{
		std::scoped_lock lock(self->lock);
		self->active = false;
		self->generation++; // Invalidate any running attempt.
	}
	std::scoped_lock lifecycle(self->lifecycle_mutex);
	if (self->worker.joinable())
		self->worker.join();

	self->session.reset();
	delete self;
}

void activate(void *data)
{
	auto *self = static_cast<KwinSource *>(data);
	{
		std::scoped_lock lock(self->lock);
		self->active = true;
	}
	spawn_attempt(self);
}

void deactivate(void *data)
{
	auto *self = static_cast<KwinSource *>(data);
	spawn_attempt(self); // With active=false this only joins and cleans up.

	std::scoped_lock lock(self->lock);
	self->last_error.clear();
}

void apply_settings(KwinSource *self, obs_data_t *settings)
{
	self->settings.output_name = obs_data_get_string(settings, "output");
	self->settings.cursor = obs_data_get_int(settings, "cursor_mode") == 1 ? CursorMode::Hidden
									       : CursorMode::Embedded;
}

void update(void *data, obs_data_t *settings)
{
	auto *self = static_cast<KwinSource *>(data);

	bool was_active;
	{
		std::scoped_lock lock(self->lock);
		apply_settings(self, settings);
		was_active = self->active;
	}

	if (was_active)
		spawn_attempt(self); // Restart with the fresh settings.
}

void video_tick(void *data, float)
{
	auto *self = static_cast<KwinSource *>(data);

	std::unique_lock lock(self->lock);

	if (!self->active)
		return;

	// Drop a poisoned session here on the owning thread rather than inside
	// the engine callback that reported the failure. Holding the lock is
	// safe: the one-shot error callback that set the flag has completed.
	if (self->session_dead && self->session) {
		self->session.reset();
		self->session_dead = false;
		return; // Restart on the next tick.
	}

	if (!self->session && !self->worker.joinable() && now_ns() >= self->retry_at_ns) {
		lock.unlock();
		spawn_attempt(self);
	}
}

obs_properties_t *get_properties(void *)
{
	obs_properties_t *props = obs_properties_create();

	obs_property_t *outputs = obs_properties_add_list(props, "output", obs_module_text("Display"),
							  OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_set_long_description(outputs, obs_module_text("Display.Tooltip"));

	const std::vector<OutputInfo> found = CaptureSession::enumerate_outputs();
	for (const OutputInfo &info : found) {
		std::string label = info.name;
		if (!info.description.empty())
			label += " (" + info.description + ")";
		label += "  " + std::to_string(info.width) + "x" + std::to_string(info.height);
		obs_property_list_add_string(outputs, label.c_str(), info.name.c_str());
	}

	if (found.empty()) {
		obs_property_t *status = obs_properties_add_text(props, "status", "", OBS_TEXT_INFO);
		obs_property_text_set_info_type(status, OBS_TEXT_INFO_WARNING);
		obs_property_set_long_description(status, obs_module_text("Status.NoDisplays"));
	}

	// Returning true makes the frontend rebuild this dialog via
	// get_properties(), which re-probes the output list above.
	obs_properties_add_button2(
		props, "refresh", obs_module_text("Refresh.Button"),
		[](obs_properties_t *, obs_property_t *, void *) { return true; }, nullptr);

	obs_property_t *cursor = obs_properties_add_list(props, "cursor_mode", obs_module_text("Cursor.Mode"),
							 OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(cursor, obs_module_text("Cursor.Mode.Embedded"), 0);
	obs_property_list_add_int(cursor, obs_module_text("Cursor.Mode.Hidden"), 1);

	obs_properties_add_text(props, "description", obs_module_text("Description"), OBS_TEXT_INFO);

	return props;
}

void get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "output", "");
	obs_data_set_default_int(settings, "cursor_mode", 0);
}

} // namespace

void kwin_capture_register_source(void)
{
	static struct obs_source_info info = {};

	info.id = kSourceId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO;
	info.get_name = get_name;
	info.create = create;
	info.destroy = destroy;
	info.activate = activate;
	info.deactivate = deactivate;
	info.update = update;
	info.video_tick = video_tick;
	info.get_properties = get_properties;
	info.get_defaults = get_defaults;
	info.icon_type = OBS_ICON_TYPE_CAMERA;

	obs_register_source(&info);
}
