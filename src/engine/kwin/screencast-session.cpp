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
#include <set>
#include <tuple>
#include <utility>

#include "log.hpp"
#include "output-selection.hpp"
#include "permission.hpp"
#include "window-selection.hpp"

extern "C" {
#include <kde-output-order-v1.h>
#include <plasma-window-management.h>
#include <wayland-client.h>
#include <xdg-output-unstable-v1.h>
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
constexpr uint32_t kXdgOutputMaxVersion = 3;

/// Window discovery starts at this version because earlier versions do not
/// expose the UUID-based window events used by the screencast protocol.
constexpr uint32_t kWindowManagementMinVersion = 17;
constexpr uint32_t kWindowManagementMaxVersion = 20;
constexpr size_t kMaxWindowCount = 512;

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
	struct XdgOutputGeometry {
		int32_t x = 0;
		int32_t y = 0;
		int32_t width = 0;
		int32_t height = 0;
		bool position_received = false;
		bool size_received = false;
	};

	struct XdgOutputBinding {
		Impl *self = nullptr;
		struct wl_output *output = nullptr;
	};

	struct wl_display *display = nullptr;
	struct wl_registry *registry = nullptr;
	struct kde_output_order_v1 *output_order = nullptr;
	struct zxdg_output_manager_v1 *xdg_output_manager = nullptr;
	struct zkde_screencast_unstable_v1 *screencast_manager = nullptr;
	struct org_kde_plasma_window_management *window_manager = nullptr;
	struct zkde_screencast_stream_unstable_v1 *stream = nullptr;
	uint32_t screencast_version = 0;
	uint32_t window_manager_version = 0;

	std::map<struct wl_output *, OutputInfo> outputs;
	std::map<struct wl_output *, struct zxdg_output_v1 *> xdg_outputs;
	std::map<struct wl_output *, XdgOutputGeometry> xdg_output_geometries;
	std::map<struct wl_output *, XdgOutputBinding> xdg_output_bindings;
	std::vector<std::string> output_order_names;
	std::vector<std::string> window_uuids;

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
		if (window_manager)
			org_kde_plasma_window_management_destroy(window_manager);
		if (output_order)
			kde_output_order_v1_destroy(output_order);
		for (auto &[output, xdg_output] : xdg_outputs)
			zxdg_output_v1_destroy(xdg_output);
		if (xdg_output_manager)
			zxdg_output_manager_v1_destroy(xdg_output_manager);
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
	static void xdg_output_logical_position(void *data, struct zxdg_output_v1 *xdg_output, int32_t x, int32_t y);
	static void xdg_output_logical_size(void *data, struct zxdg_output_v1 *xdg_output, int32_t width,
					    int32_t height);
	static void xdg_output_done(void *data, struct zxdg_output_v1 *xdg_output);
	static void xdg_output_name(void *data, struct zxdg_output_v1 *xdg_output, const char *name);
	static void xdg_output_description(void *data, struct zxdg_output_v1 *xdg_output, const char *description);
	static void apply_xdg_output_geometry(Impl *self, struct wl_output *output);
	static void order_output(void *data, struct kde_output_order_v1 *order, const char *output_name);
	static void order_done(void *data, struct kde_output_order_v1 *order);
	static void window_show_desktop_changed(void *data, struct org_kde_plasma_window_management *manager,
						uint32_t state);
	static void window_legacy_added(void *data, struct org_kde_plasma_window_management *manager, uint32_t id);
	static void window_stacking_order(void *data, struct org_kde_plasma_window_management *manager,
					  struct wl_array *ids);
	static void window_stacking_order_uuids(void *data, struct org_kde_plasma_window_management *manager,
						const char *uuids);
	static void window_added(void *data, struct org_kde_plasma_window_management *manager, uint32_t id,
				 const char *uuid);
	static void window_stacking_order_changed(void *data, struct org_kde_plasma_window_management *manager);
	static void stream_closed(void *data, struct zkde_screencast_stream_unstable_v1 *stream);
	static void stream_created(void *data, struct zkde_screencast_stream_unstable_v1 *stream, uint32_t node);
	static void stream_failed(void *data, struct zkde_screencast_stream_unstable_v1 *stream, const char *error);
	static void stream_serial(void *data, struct zkde_screencast_stream_unstable_v1 *stream, uint32_t serial_hi,
				  uint32_t serial_lo);

	struct WindowQuery {
		struct org_kde_plasma_window *proxy = nullptr;
		WindowInfo info;
		bool mapped = true;
		bool initial_state = false;
	};

	static void query_title_changed(void *data, struct org_kde_plasma_window *window, const char *title);
	static void query_app_id_changed(void *data, struct org_kde_plasma_window *window, const char *app_id);
	static void query_state_changed(void *data, struct org_kde_plasma_window *window, uint32_t flags);
	static void query_virtual_desktop_changed(void *data, struct org_kde_plasma_window *window, int32_t number);
	static void query_themed_icon_changed(void *data, struct org_kde_plasma_window *window, const char *name);
	static void query_unmapped(void *data, struct org_kde_plasma_window *window);
	static void query_initial_state(void *data, struct org_kde_plasma_window *window);
	static void query_parent_window(void *data, struct org_kde_plasma_window *window,
					struct org_kde_plasma_window *parent);
	static void query_geometry(void *data, struct org_kde_plasma_window *window, int32_t x, int32_t y,
				   uint32_t width, uint32_t height);
	static void query_icon_changed(void *data, struct org_kde_plasma_window *window);
	static void query_pid_changed(void *data, struct org_kde_plasma_window *window, uint32_t pid);
	static void query_virtual_desktop_entered(void *data, struct org_kde_plasma_window *window, const char *id);
	static void query_virtual_desktop_left(void *data, struct org_kde_plasma_window *window, const char *id);
	static void query_application_menu(void *data, struct org_kde_plasma_window *window, const char *service_name,
					   const char *object_path);
	static void query_activity_entered(void *data, struct org_kde_plasma_window *window, const char *id);
	static void query_activity_left(void *data, struct org_kde_plasma_window *window, const char *id);
	static void query_resource_name_changed(void *data, struct org_kde_plasma_window *window,
						const char *resource_name);
	static void query_client_geometry(void *data, struct org_kde_plasma_window *window, int32_t x, int32_t y,
					  uint32_t width, uint32_t height);

	std::optional<KwinScreencast::StreamRequest> wait_for_stream(const std::string &target_name,
								     const OutputInfo &output);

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
		self->screencast_version = bind_version;
		log_info("[kwin-screencast] bound zkde_screencast_unstable_v1 v%u", bind_version);
	} else if (strcmp(interface, kde_output_order_v1_interface.name) == 0) {
		self->output_order = static_cast<struct kde_output_order_v1 *>(
			wl_registry_bind(reg, name, &kde_output_order_v1_interface, 1));
	} else if (strcmp(interface, org_kde_plasma_window_management_interface.name) == 0 &&
		   version >= kWindowManagementMinVersion) {
		self->window_manager_version = std::min(version, kWindowManagementMaxVersion);
		self->window_manager = static_cast<struct org_kde_plasma_window_management *>(wl_registry_bind(
			reg, name, &org_kde_plasma_window_management_interface, self->window_manager_version));
	} else if (strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
		const uint32_t bind_version = std::min(version, kXdgOutputMaxVersion);
		self->xdg_output_manager = static_cast<struct zxdg_output_manager_v1 *>(
			wl_registry_bind(reg, name, &zxdg_output_manager_v1_interface, bind_version));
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

	auto *self = static_cast<Impl *>(data);
	auto it = self->outputs.find(output);
	if (it != self->outputs.end()) {
		it->second.x = x;
		it->second.y = y;
		it->second.transform = transform;
		update_logical_output_size(it->second);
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
		update_logical_output_size(it->second);
	}
}

void KwinScreencast::Impl::output_done(void *data, struct wl_output *output)
{
	apply_xdg_output_geometry(static_cast<Impl *>(data), output);
}

void KwinScreencast::Impl::output_scale(void *data, struct wl_output *output, int32_t factor)
{
	auto *self = static_cast<Impl *>(data);
	auto it = self->outputs.find(output);
	if (it != self->outputs.end()) {
		it->second.scale = std::max<int32_t>(1, factor);
		update_logical_output_size(it->second);
	}
}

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

void KwinScreencast::Impl::xdg_output_logical_position(void *data, struct zxdg_output_v1 *, int32_t x, int32_t y)
{
	auto *binding = static_cast<XdgOutputBinding *>(data);
	auto it = binding->self->xdg_output_geometries.find(binding->output);
	if (it == binding->self->xdg_output_geometries.end())
		return;
	it->second.x = x;
	it->second.y = y;
	it->second.position_received = true;
}

void KwinScreencast::Impl::xdg_output_logical_size(void *data, struct zxdg_output_v1 *, int32_t width,
						   int32_t height)
{
	auto *binding = static_cast<XdgOutputBinding *>(data);
	auto it = binding->self->xdg_output_geometries.find(binding->output);
	if (it == binding->self->xdg_output_geometries.end())
		return;
	it->second.width = width;
	it->second.height = height;
	it->second.size_received = true;
}

void KwinScreencast::Impl::xdg_output_done(void *data, struct zxdg_output_v1 *)
{
	auto *binding = static_cast<XdgOutputBinding *>(data);
	apply_xdg_output_geometry(binding->self, binding->output);
}

void KwinScreencast::Impl::apply_xdg_output_geometry(Impl *self, struct wl_output *output)
{
	const auto geometry = self->xdg_output_geometries.find(output);
	auto info = self->outputs.find(output);
	if (geometry == self->xdg_output_geometries.end() || info == self->outputs.end() ||
	    !geometry->second.position_received || !geometry->second.size_received)
		return;
	apply_logical_output_geometry(info->second, geometry->second.x, geometry->second.y, geometry->second.width,
				      geometry->second.height);
}

void KwinScreencast::Impl::xdg_output_name(void *, struct zxdg_output_v1 *, const char *) {}

void KwinScreencast::Impl::xdg_output_description(void *, struct zxdg_output_v1 *, const char *) {}

void KwinScreencast::Impl::order_output(void *data, struct kde_output_order_v1 *, const char *output_name)
{
	auto *self = static_cast<Impl *>(data);
	self->output_order_names.emplace_back(output_name);
}

void KwinScreencast::Impl::order_done(void *, struct kde_output_order_v1 *) {}

void KwinScreencast::Impl::window_show_desktop_changed(void *, struct org_kde_plasma_window_management *, uint32_t) {}

void KwinScreencast::Impl::window_legacy_added(void *, struct org_kde_plasma_window_management *, uint32_t) {}

void KwinScreencast::Impl::window_stacking_order(void *, struct org_kde_plasma_window_management *, struct wl_array *)
{
}

void KwinScreencast::Impl::window_stacking_order_uuids(void *, struct org_kde_plasma_window_management *, const char *)
{
}

void KwinScreencast::Impl::window_added(void *data, struct org_kde_plasma_window_management *, uint32_t,
					const char *uuid)
{
	auto *self = static_cast<Impl *>(data);
	if (!uuid || !*uuid || self->window_uuids.size() >= kMaxWindowCount)
		return;
	if (std::find(self->window_uuids.begin(), self->window_uuids.end(), uuid) == self->window_uuids.end())
		self->window_uuids.emplace_back(uuid);
}

void KwinScreencast::Impl::window_stacking_order_changed(void *, struct org_kde_plasma_window_management *) {}

void KwinScreencast::Impl::query_title_changed(void *data, struct org_kde_plasma_window *, const char *title)
{
	static_cast<WindowQuery *>(data)->info.title = title ? title : "";
}

void KwinScreencast::Impl::query_app_id_changed(void *data, struct org_kde_plasma_window *, const char *app_id)
{
	static_cast<WindowQuery *>(data)->info.app_id = app_id ? app_id : "";
}

void KwinScreencast::Impl::query_state_changed(void *, struct org_kde_plasma_window *, uint32_t) {}

void KwinScreencast::Impl::query_virtual_desktop_changed(void *, struct org_kde_plasma_window *, int32_t) {}

void KwinScreencast::Impl::query_themed_icon_changed(void *, struct org_kde_plasma_window *, const char *) {}

void KwinScreencast::Impl::query_unmapped(void *data, struct org_kde_plasma_window *)
{
	static_cast<WindowQuery *>(data)->mapped = false;
}

void KwinScreencast::Impl::query_initial_state(void *data, struct org_kde_plasma_window *)
{
	static_cast<WindowQuery *>(data)->initial_state = true;
}

void KwinScreencast::Impl::query_parent_window(void *, struct org_kde_plasma_window *, struct org_kde_plasma_window *)
{
}

void KwinScreencast::Impl::query_geometry(void *, struct org_kde_plasma_window *, int32_t, int32_t, uint32_t, uint32_t)
{
}

void KwinScreencast::Impl::query_icon_changed(void *, struct org_kde_plasma_window *) {}

void KwinScreencast::Impl::query_pid_changed(void *, struct org_kde_plasma_window *, uint32_t) {}

void KwinScreencast::Impl::query_virtual_desktop_entered(void *, struct org_kde_plasma_window *, const char *) {}

void KwinScreencast::Impl::query_virtual_desktop_left(void *, struct org_kde_plasma_window *, const char *) {}

void KwinScreencast::Impl::query_application_menu(void *, struct org_kde_plasma_window *, const char *, const char *) {}

void KwinScreencast::Impl::query_activity_entered(void *, struct org_kde_plasma_window *, const char *) {}

void KwinScreencast::Impl::query_activity_left(void *, struct org_kde_plasma_window *, const char *) {}

void KwinScreencast::Impl::query_resource_name_changed(void *, struct org_kde_plasma_window *, const char *) {}

void KwinScreencast::Impl::query_client_geometry(void *, struct org_kde_plasma_window *, int32_t, int32_t, uint32_t,
						 uint32_t)
{
}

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
	static constexpr zxdg_output_v1_listener xdg_output_listener = {
		.logical_position = Impl::xdg_output_logical_position,
		.logical_size = Impl::xdg_output_logical_size,
		.done = Impl::xdg_output_done,
		.name = Impl::xdg_output_name,
		.description = Impl::xdg_output_description,
	};
	static constexpr kde_output_order_v1_listener order_listener = {
		.output = Impl::order_output,
		.done = Impl::order_done,
	};
	static constexpr org_kde_plasma_window_management_listener window_manager_listener = {
		.show_desktop_changed = Impl::window_show_desktop_changed,
		.window = Impl::window_legacy_added,
		.stacking_order_changed = Impl::window_stacking_order,
		.stacking_order_uuid_changed = Impl::window_stacking_order_uuids,
		.window_with_uuid = Impl::window_added,
		.stacking_order_changed_2 = Impl::window_stacking_order_changed,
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
	if (impl_->xdg_output_manager) {
		for (auto &[output, info] : impl_->outputs) {
			auto *xdg_output = zxdg_output_manager_v1_get_xdg_output(impl_->xdg_output_manager, output);
			if (!xdg_output)
				continue;
			impl_->xdg_outputs.emplace(output, xdg_output);
			impl_->xdg_output_geometries.emplace(output, Impl::XdgOutputGeometry{});
			auto [binding, inserted] =
				impl_->xdg_output_bindings.emplace(output, Impl::XdgOutputBinding{impl_.get(), output});
			(void)inserted;
			zxdg_output_v1_add_listener(xdg_output, &xdg_output_listener, &binding->second);
		}
	}
	if (impl_->output_order)
		kde_output_order_v1_add_listener(impl_->output_order, &order_listener, impl_.get());
	if (impl_->window_manager)
		org_kde_plasma_window_management_add_listener(impl_->window_manager, &window_manager_listener,
							      impl_.get());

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

std::vector<WindowInfo> KwinScreencast::list_windows(std::string *error_out) const
{
	if (error_out)
		error_out->clear();
	const auto fail = [error_out](const char *message) {
		if (error_out)
			*error_out = message;
		return std::vector<WindowInfo>{};
	};
	if (!impl_->window_manager || impl_->window_manager_version < kWindowManagementMinVersion)
		return fail("KWin does not expose a compatible Plasma window-management interface");

	static constexpr org_kde_plasma_window_listener window_listener = {
		.title_changed = Impl::query_title_changed,
		.app_id_changed = Impl::query_app_id_changed,
		.state_changed = Impl::query_state_changed,
		.virtual_desktop_changed = Impl::query_virtual_desktop_changed,
		.themed_icon_name_changed = Impl::query_themed_icon_changed,
		.unmapped = Impl::query_unmapped,
		.initial_state = Impl::query_initial_state,
		.parent_window = Impl::query_parent_window,
		.geometry = Impl::query_geometry,
		.icon_changed = Impl::query_icon_changed,
		.pid_changed = Impl::query_pid_changed,
		.virtual_desktop_entered = Impl::query_virtual_desktop_entered,
		.virtual_desktop_left = Impl::query_virtual_desktop_left,
		.application_menu = Impl::query_application_menu,
		.activity_entered = Impl::query_activity_entered,
		.activity_left = Impl::query_activity_left,
		.resource_name_changed = Impl::query_resource_name_changed,
		.client_geometry = Impl::query_client_geometry,
	};

	std::vector<Impl::WindowQuery> queries;
	queries.reserve(impl_->window_uuids.size());
	for (const std::string &uuid : impl_->window_uuids) {
		queries.emplace_back();
		Impl::WindowQuery &query = queries.back();
		query.info.uuid = uuid;
		query.proxy = org_kde_plasma_window_management_get_window_by_uuid(impl_->window_manager, uuid.c_str());
		if (!query.proxy) {
			queries.pop_back();
			continue;
		}
		org_kde_plasma_window_add_listener(query.proxy, &window_listener, &query);
	}

	if (!bounded_sync(impl_->display, std::chrono::milliseconds(250))) {
		for (Impl::WindowQuery &query : queries) {
			if (query.proxy)
				org_kde_plasma_window_destroy(query.proxy);
		}
		return fail("KWin did not answer the window-list request");
	}

	std::vector<WindowInfo> result;
	result.reserve(queries.size());
	for (Impl::WindowQuery &query : queries) {
		if (query.proxy)
			org_kde_plasma_window_destroy(query.proxy);
		if (!query.initial_state || !query.mapped)
			continue;
		if (query.info.app_id.empty() && query.info.title.empty())
			continue;
		if (query.info.uuid.size() > kMaxWindowIdentityFieldBytes ||
		    query.info.app_id.size() > kMaxWindowIdentityFieldBytes ||
		    query.info.title.size() > kMaxWindowIdentityFieldBytes)
			continue;
		result.push_back(std::move(query.info));
	}

	std::sort(result.begin(), result.end(), [](const WindowInfo &a, const WindowInfo &b) {
		return std::tie(a.app_id, a.title, a.uuid) < std::tie(b.app_id, b.title, b.uuid);
	});
	return result;
}

std::optional<KwinScreencast::StreamRequest> KwinScreencast::Impl::wait_for_stream(const std::string &target_name,
										   const OutputInfo &output)
{
	if (!stream) {
		log_error("[kwin-screencast] KWin did not create a stream object for '%s'", target_name.c_str());
		return std::nullopt;
	}

	saw_ready = false;
	saw_failed = false;
	saw_closed = false;
	node_id = 0;
	object_serial = 0;

	static constexpr zkde_screencast_stream_unstable_v1_listener stream_listener = {
		.closed = Impl::stream_closed,
		.created = Impl::stream_created,
		.failed = Impl::stream_failed,
		.serial = Impl::stream_serial,
	};
	if (zkde_screencast_stream_unstable_v1_add_listener(stream, &stream_listener, this) < 0) {
		zkde_screencast_stream_unstable_v1_close(stream);
		stream = nullptr;
		return std::nullopt;
	}

	log_info("[kwin-screencast] stream request sent for '%s', waiting for created/failed/closed",
		 target_name.c_str());

	const auto deadline = std::chrono::steady_clock::now() + kStreamRequestTimeout;
	while (!saw_ready && !saw_failed && !saw_closed && std::chrono::steady_clock::now() < deadline) {
		wl_display_flush(display);

		struct pollfd pfd = {};
		pfd.fd = wl_display_get_fd(display);
		pfd.events = POLLIN;

		const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
			deadline - std::chrono::steady_clock::now());
		if (remaining.count() <= 0)
			break;
		const int polled = poll(&pfd, 1, static_cast<int>(remaining.count()));
		if (polled > 0 && (pfd.revents & POLLIN) && wl_display_dispatch(display) < 0) {
			log_error("[kwin-screencast] dispatch failed while waiting for stream '%s'",
				  target_name.c_str());
			zkde_screencast_stream_unstable_v1_close(stream);
			stream = nullptr;
			return std::nullopt;
		}
	}

	if (!saw_ready) {
		log_error("[kwin-screencast] stream request timed out or was rejected for '%s'", target_name.c_str());
		zkde_screencast_stream_unstable_v1_close(stream);
		stream = nullptr;
		return std::nullopt;
	}

	KwinScreencast::StreamRequest request;
	request.node_id = node_id;
	request.object_serial = object_serial;
	request.output = output;
	request.target_name = target_name;
	return request;
}

std::optional<KwinScreencast::StreamRequest> KwinScreencast::start_stream(const std::string &output_name,
									  CursorMode cursor,
									  const CaptureRegion *region)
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

	if (region) {
		if (impl_->screencast_version < 3) {
			log_error("[kwin-screencast] compositor does not support region streams");
			return std::nullopt;
		}
		const auto workspace_region = translate_region_to_workspace(*chosen_info, *region);
		if (!workspace_region) {
			log_error("[kwin-screencast] requested region is invalid or exceeds KWin's coordinate limits");
			return std::nullopt;
		}
		const double requested_scale = region_stream_scale(impl_->screencast_version, chosen_info->scale);
		const wl_fixed_t scale = wl_fixed_from_double(requested_scale);
		impl_->stream = zkde_screencast_unstable_v1_stream_region(
			impl_->screencast_manager, workspace_region->x, workspace_region->y, workspace_region->width,
			workspace_region->height, scale, protocol_from_cursor_mode(cursor));
	} else {
		impl_->stream = zkde_screencast_unstable_v1_stream_output(impl_->screencast_manager, chosen,
									  protocol_from_cursor_mode(cursor));
	}
	return impl_->wait_for_stream(chosen_info->name, *chosen_info);
}

std::optional<KwinScreencast::StreamRequest>
KwinScreencast::start_window_stream(const WindowInfo &window, CursorMode cursor, std::string *error_out)
{
	if (!impl_->screencast_manager) {
		if (error_out)
			*error_out = "KWin screencasting is unavailable";
		return std::nullopt;
	}

	std::vector<WindowInfo> windows = list_windows(error_out);
	if (error_out && !error_out->empty())
		return std::nullopt;
	const auto selected = select_window_index(windows, window);
	if (!selected) {
		if (error_out)
			*error_out = "selected window is not opened; waiting for it to reappear";
		log_warning("[kwin-screencast] selected window is not currently open");
		return std::nullopt;
	}

	const WindowInfo &chosen = windows[*selected];
	impl_->stream = zkde_screencast_unstable_v1_stream_window(impl_->screencast_manager, chosen.uuid.c_str(),
								  protocol_from_cursor_mode(cursor));
	const std::string target_name = !chosen.title.empty() ? chosen.title
							      : (!chosen.app_id.empty() ? chosen.app_id : chosen.uuid);
	return impl_->wait_for_stream(target_name, {});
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
