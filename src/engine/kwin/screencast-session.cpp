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

#include "screencast-session.hpp"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <poll.h>

#include "log.hpp"
#include "output-selection.hpp"
#include "permission.hpp"

extern "C" {
#include <kde-output-order-v1.h>
#include <wayland-client.h>
#include <zkde-screencast-unstable-v1.h>
}

namespace obskwin {

namespace {

/// Give up on a stream request after this long without an answer.
constexpr auto kStreamRequestTimeout = std::chrono::seconds(5);

/// Highest protocol revision this plugin understands.
constexpr uint32_t kScreencastMaxVersion = 6;

/// wl_output revision required for the name/description events we rely on.
constexpr uint32_t kOutputMaxVersion = 4;

uint32_t protocol_from_cursor_mode(CursorMode mode)
{
	return mode == CursorMode::Embedded ? (uint32_t)ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_EMBEDDED
					    : (uint32_t)ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_HIDDEN;
}

void sync_done(void *data, wl_callback *, uint32_t)
{
	*static_cast<bool *>(data) = true;
}

constexpr wl_callback_listener kSyncListener = {
	.done = sync_done,
};

/// Bounded replacement for wl_display_roundtrip(): returns false when the
/// compositor fails to answer within the caller's deadline.
bool bounded_sync(struct wl_display *display, std::chrono::milliseconds timeout)
{
	auto *callback = wl_display_sync(display);
	if (!callback)
		return false;

	bool done = false;
	wl_callback_add_listener(callback, &kSyncListener, &done);

	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (!done && std::chrono::steady_clock::now() < deadline) {
		wl_display_flush(display);

		struct pollfd pfd = {};
		pfd.fd = wl_display_get_fd(display);
		pfd.events = POLLIN;

		const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
			deadline - std::chrono::steady_clock::now());
		if (remaining.count() <= 0)
			break;
		if (poll(&pfd, 1, (int)remaining.count()) > 0 && (pfd.revents & POLLIN)) {
			if (wl_display_dispatch(display) < 0)
				break;
		}
	}

	wl_callback_destroy(callback);
	return done;
}

} // namespace

struct KwinScreencast::Impl {
	struct wl_display *display = nullptr;
	struct wl_registry *registry = nullptr;
	struct kde_output_order_v1 *output_order = nullptr;
	struct zkde_screencast_unstable_v1 *screencast_manager = nullptr;
	struct zkde_screencast_stream_unstable_v1 *stream = nullptr;

	std::map<struct wl_output *, OutputInfo> outputs;
	std::vector<std::string> output_order_names;

	// State for the synchronous start_stream() handshake.
	bool saw_ready = false;
	bool saw_failed = false;
	bool saw_closed = false;
	uint32_t node_id = 0;
	uint64_t object_serial = 0;

	~Impl()
	{
		if (stream)
			zkde_screencast_stream_unstable_v1_close(stream);
		if (screencast_manager)
			zkde_screencast_unstable_v1_destroy(screencast_manager);
		if (output_order)
			kde_output_order_v1_destroy(output_order);
		for (auto &[output, info] : outputs)
			wl_output_destroy(output);
		if (registry)
			wl_registry_destroy(registry);
		if (display) {
			wl_display_flush(display);
			wl_display_disconnect(display);
		}
	}

	static void registry_global(void *data, struct wl_registry *reg, uint32_t name, const char *interface,
				    uint32_t version);
	static void registry_global_remove(void *data, struct wl_registry *reg, uint32_t name);
	static void output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y, int32_t pw, int32_t ph,
				    int32_t subpixel, const char *make, const char *model, int32_t transform);
	static void output_mode(void *data, struct wl_output *output, uint32_t flags, int32_t width, int32_t height,
				int32_t refresh);
	static void output_done(void *data, struct wl_output *output);
	static void output_scale(void *data, struct wl_output *output, int32_t factor);
	static void output_name(void *data, struct wl_output *output, const char *name);
	static void output_description(void *data, struct wl_output *output, const char *description);
	static void order_output(void *data, struct kde_output_order_v1 *order, const char *output_name);
	static void order_done(void *data, struct kde_output_order_v1 *order);
	static void stream_closed(void *data, struct zkde_screencast_stream_unstable_v1 *stream);
	static void stream_created(void *data, struct zkde_screencast_stream_unstable_v1 *stream, uint32_t node);
	static void stream_failed(void *data, struct zkde_screencast_stream_unstable_v1 *stream, const char *error);
	static void stream_serial(void *data, struct zkde_screencast_stream_unstable_v1 *stream, uint32_t serial_hi,
				  uint32_t serial_lo);

	size_t arrangement_index(const std::string &name) const
	{
		for (size_t i = 0; i < output_order_names.size(); i++) {
			if (output_order_names[i] == name)
				return i;
		}
		return SIZE_MAX; // Unordered outputs sort last.
	}
};

void KwinScreencast::Impl::registry_global(void *data, struct wl_registry *reg, uint32_t name, const char *interface,
					   uint32_t version)
{
	auto *self = static_cast<Impl *>(data);

	if (strcmp(interface, zkde_screencast_unstable_v1_interface.name) == 0) {
		const uint32_t bind_version = std::min(version, kScreencastMaxVersion);
		self->screencast_manager = static_cast<struct zkde_screencast_unstable_v1 *>(
			wl_registry_bind(reg, name, &zkde_screencast_unstable_v1_interface, bind_version));
		log_info("[kwin-screencast] bound zkde_screencast_unstable_v1 v%u", bind_version);
	} else if (strcmp(interface, kde_output_order_v1_interface.name) == 0) {
		self->output_order = static_cast<struct kde_output_order_v1 *>(
			wl_registry_bind(reg, name, &kde_output_order_v1_interface, 1));
	} else if (strcmp(interface, wl_output_interface.name) == 0) {
		const uint32_t bind_version = std::min(version, kOutputMaxVersion);
		auto *output = static_cast<struct wl_output *>(
			wl_registry_bind(reg, name, &wl_output_interface, bind_version));
		self->outputs.emplace(output, OutputInfo{});
	}
}

void KwinScreencast::Impl::registry_global_remove(void *, struct wl_registry *, uint32_t)
{
	// Outputs are not hot-unplugged while a session is being established.
}

void KwinScreencast::Impl::output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y, int32_t pw,
					   int32_t ph, int32_t subpixel, const char *make, const char *model,
					   int32_t transform)
{
	(void)pw;
	(void)ph;
	(void)subpixel;
	(void)make;
	(void)model;
	(void)transform;

	auto *self = static_cast<Impl *>(data);
	auto it = self->outputs.find(output);
	if (it != self->outputs.end()) {
		it->second.x = x;
		it->second.y = y;
	}
}

void KwinScreencast::Impl::output_mode(void *data, struct wl_output *output, uint32_t flags, int32_t width,
				       int32_t height, int32_t refresh)
{
	(void)refresh;

	if (!(flags & WL_OUTPUT_MODE_CURRENT))
		return;

	auto *self = static_cast<Impl *>(data);
	auto it = self->outputs.find(output);
	if (it != self->outputs.end()) {
		it->second.width = width;
		it->second.height = height;
	}
}

void KwinScreencast::Impl::output_done(void *, struct wl_output *) {}

void KwinScreencast::Impl::output_scale(void *, struct wl_output *, int32_t) {}

void KwinScreencast::Impl::output_name(void *data, struct wl_output *output, const char *name)
{
	auto *self = static_cast<Impl *>(data);
	auto it = self->outputs.find(output);
	if (it != self->outputs.end())
		it->second.name = name;
}

void KwinScreencast::Impl::output_description(void *data, struct wl_output *output, const char *description)
{
	auto *self = static_cast<Impl *>(data);
	auto it = self->outputs.find(output);
	if (it != self->outputs.end())
		it->second.description = description;
}

void KwinScreencast::Impl::order_output(void *data, struct kde_output_order_v1 *, const char *output_name)
{
	auto *self = static_cast<Impl *>(data);
	self->output_order_names.emplace_back(output_name);
}

void KwinScreencast::Impl::order_done(void *, struct kde_output_order_v1 *) {}

void KwinScreencast::Impl::stream_closed(void *data, struct zkde_screencast_stream_unstable_v1 *)
{
	auto *self = static_cast<Impl *>(data);
	self->saw_closed = true;
	self->saw_ready = false;
	log_warning("[kwin-screencast] stream closed by compositor");
}

void KwinScreencast::Impl::stream_created(void *data, struct zkde_screencast_stream_unstable_v1 *, uint32_t node)
{
	auto *self = static_cast<Impl *>(data);
	self->node_id = node;
	self->saw_failed = false;
	self->saw_ready = true;
	log_info("[kwin-screencast] stream created, pipewire node=%u", node);
}

void KwinScreencast::Impl::stream_failed(void *data, struct zkde_screencast_stream_unstable_v1 *, const char *error)
{
	auto *self = static_cast<Impl *>(data);
	self->saw_failed = true;
	self->saw_ready = false;
	log_error("[kwin-screencast] stream failed: %s", error ? error : "unknown error");
}

void KwinScreencast::Impl::stream_serial(void *data, struct zkde_screencast_stream_unstable_v1 *, uint32_t serial_hi,
					 uint32_t serial_lo)
{
	auto *self = static_cast<Impl *>(data);
	self->object_serial = ((uint64_t)serial_hi << 32) | serial_lo;
}

KwinScreencast::KwinScreencast() : impl_(std::make_unique<Impl>()) {}

KwinScreencast::~KwinScreencast() = default;

bool KwinScreencast::connect_to_compositor(bool setup_permissions, uint32_t sync_timeout_ms)
{
	if (impl_->display)
		return true; // Already connected.

	if (setup_permissions && KwinPermission::ensure() == KwinPermission::Status::Failed)
		log_warning("[kwin-screencast] permission setup failed; continuing and hoping for the best");

	const char *wayland_display = getenv("WAYLAND_DISPLAY");
	if (!wayland_display || !*wayland_display) {
		log_error("[kwin-screencast] WAYLAND_DISPLAY is not set; not running inside a Wayland session?");
		return false;
	}

	impl_->display = wl_display_connect(wayland_display);
	if (!impl_->display) {
		log_error("[kwin-screencast] cannot connect to Wayland display '%s'", wayland_display);
		return false;
	}

	static constexpr wl_registry_listener registry_listener = {
		.global = Impl::registry_global,
		.global_remove = Impl::registry_global_remove,
	};
	static constexpr wl_output_listener output_listener = {
		.geometry = Impl::output_geometry,
		.mode = Impl::output_mode,
		.done = Impl::output_done,
		.scale = Impl::output_scale,
		.name = Impl::output_name,
		.description = Impl::output_description,
	};
	static constexpr kde_output_order_v1_listener order_listener = {
		.output = Impl::order_output,
		.done = Impl::order_done,
	};

	impl_->registry = wl_display_get_registry(impl_->display);
	wl_registry_add_listener(impl_->registry, &registry_listener, impl_.get());

	// First roundtrip: advertise globals and bind them. The listener needs a
	// reference to itself for wl_outputs, so attach per-output listeners now.
	const auto sync_timeout = std::chrono::milliseconds(sync_timeout_ms);
	if (!bounded_sync(impl_->display, sync_timeout)) {
		log_error("[kwin-screencast] compositor did not answer the initial registry sync");
		return false;
	}
	for (auto &[output, info] : impl_->outputs)
		wl_output_add_listener(output, &output_listener, impl_.get());
	if (impl_->output_order)
		kde_output_order_v1_add_listener(impl_->output_order, &order_listener, impl_.get());

	// Second roundtrip: collect geometry/mode/name/order events.
	if (!bounded_sync(impl_->display, sync_timeout)) {
		log_error("[kwin-screencast] compositor did not answer the output info sync");
		return false;
	}

	return true;
}

bool KwinScreencast::kwin_detected() const
{
	return impl_->screencast_manager != nullptr;
}

std::vector<OutputInfo> KwinScreencast::list_outputs() const
{
	std::vector<OutputInfo> result;
	result.reserve(impl_->outputs.size());
	for (const auto &[output, info] : impl_->outputs)
		result.push_back(info);

	std::sort(result.begin(), result.end(), [this](const OutputInfo &a, const OutputInfo &b) {
		const size_t ia = impl_->arrangement_index(a.name);
		const size_t ib = impl_->arrangement_index(b.name);
		if (ia != ib)
			return ia < ib;
		if (a.x != b.x)
			return a.x < b.x;
		return a.y < b.y;
	});
	return result;
}

std::optional<KwinScreencast::StreamRequest> KwinScreencast::start_stream(const std::string &output_name,
									  CursorMode cursor)
{
	if (!impl_->screencast_manager) {
		log_error("[kwin-screencast] compositor does not offer zkde_screencast_unstable_v1; "
			  "is this a Plasma Wayland session and does a permission entry exist for OBS?");
		return std::nullopt;
	}

	std::vector<struct wl_output *> output_handles;
	std::vector<OutputInfo> output_infos;
	output_handles.reserve(impl_->outputs.size());
	output_infos.reserve(impl_->outputs.size());
	for (auto &[output, info] : impl_->outputs) {
		output_handles.push_back(output);
		output_infos.push_back(info);
	}
	const auto selected = select_output_index(output_infos, impl_->output_order_names, output_name);
	if (!selected && !output_name.empty()) {
		log_error("[kwin-screencast] requested output '%s' is no longer available", output_name.c_str());
		return std::nullopt;
	}
	struct wl_output *chosen = selected ? output_handles[*selected] : nullptr;
	OutputInfo *chosen_info = selected ? &impl_->outputs.at(chosen) : nullptr;
	if (!chosen || !chosen_info || chosen_info->width == 0 || chosen_info->height == 0) {
		log_error("[kwin-screencast] no usable output found (requested '%s')", output_name.c_str());
		return std::nullopt;
	}

	impl_->saw_ready = false;
	impl_->saw_failed = false;
	impl_->saw_closed = false;
	impl_->node_id = 0;
	impl_->object_serial = 0;

	static constexpr zkde_screencast_stream_unstable_v1_listener stream_listener = {
		.closed = Impl::stream_closed,
		.created = Impl::stream_created,
		.failed = Impl::stream_failed,
		.serial = Impl::stream_serial,
	};

	impl_->stream = zkde_screencast_unstable_v1_stream_output(impl_->screencast_manager, chosen,
								  protocol_from_cursor_mode(cursor));
	zkde_screencast_stream_unstable_v1_add_listener(impl_->stream, &stream_listener, impl_.get());
	log_info("[kwin-screencast] stream_output sent for '%s', waiting for created/failed/closed",
		 chosen_info->name.c_str());

	// Wait synchronously for created/failed/closed.
	const auto deadline = std::chrono::steady_clock::now() + kStreamRequestTimeout;
	while (!impl_->saw_ready && !impl_->saw_failed && !impl_->saw_closed &&
	       std::chrono::steady_clock::now() < deadline) {
		wl_display_flush(impl_->display);

		struct pollfd pfd = {};
		pfd.fd = wl_display_get_fd(impl_->display);
		pfd.events = POLLIN;

		const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
			deadline - std::chrono::steady_clock::now());
		if (remaining.count() <= 0)
			break;
		const int polled = poll(&pfd, 1, (int)remaining.count());
		if (polled > 0 && (pfd.revents & POLLIN)) {
			if (wl_display_dispatch(impl_->display) < 0) {
				log_error("[kwin-screencast] dispatch failed while waiting for stream");
				zkde_screencast_stream_unstable_v1_close(impl_->stream);
				impl_->stream = nullptr;
				return std::nullopt;
			}
		}
	}

	if (!impl_->saw_ready) {
		log_error("[kwin-screencast] stream request timed out or was rejected for '%s'",
			  chosen_info->name.c_str());
		zkde_screencast_stream_unstable_v1_close(impl_->stream);
		impl_->stream = nullptr;
		return std::nullopt;
	}

	StreamRequest request;
	request.node_id = impl_->node_id;
	request.object_serial = impl_->object_serial;
	request.output = *chosen_info;
	return request;
}

int KwinScreencast::monitor_fd() const
{
	return impl_->display ? wl_display_get_fd(impl_->display) : -1;
}

bool KwinScreencast::pump_events(std::string *error)
{
	if (!impl_->display) {
		if (error)
			*error = "no Wayland connection";
		return false;
	}

	const auto terminated = [&]() -> bool {
		return impl_->saw_closed || impl_->saw_failed;
	};

	if (terminated()) {
		if (error)
			*error = "capture stream terminated by compositor";
		return false;
	}

	// prepare_read() only reserves the read side; it does not fetch socket
	// data. Drain queued events until a read can be prepared, then consume
	// the bytes that made the external fd readable.
	while (wl_display_prepare_read(impl_->display) != 0) {
		if (wl_display_dispatch_pending(impl_->display) < 0) {
			if (error)
				*error = "Wayland connection error";
			return false;
		}
		if (terminated()) {
			if (error)
				*error = "capture stream terminated by compositor";
			return false;
		}
	}

	if (wl_display_flush(impl_->display) < 0 && errno != EAGAIN) {
		wl_display_cancel_read(impl_->display);
		if (error)
			*error = "failed to flush Wayland requests";
		return false;
	}

	struct pollfd pfd = {};
	pfd.fd = wl_display_get_fd(impl_->display);
	pfd.events = POLLIN;
	const int ready = poll(&pfd, 1, 0);
	if (ready < 0) {
		const int poll_error = errno;
		wl_display_cancel_read(impl_->display);
		if (poll_error == EINTR)
			return true;
		if (error)
			*error = "failed to poll Wayland connection";
		return false;
	}

	if (ready == 0 || !(pfd.revents & POLLIN)) {
		wl_display_cancel_read(impl_->display);
		if (ready > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
			if (error)
				*error = "Wayland connection closed unexpectedly";
			return false;
		}
		return true;
	}

	if (wl_display_read_events(impl_->display) < 0 || wl_display_dispatch_pending(impl_->display) < 0) {
		if (error)
			*error = "Wayland connection error";
		return false;
	}

	if (terminated()) {
		if (error)
			*error = "capture stream terminated by compositor";
		return false;
	}
	return true;
}

} // namespace obskwin
