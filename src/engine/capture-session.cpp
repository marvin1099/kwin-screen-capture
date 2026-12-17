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

#include "capture-session.hpp"

#include "log.hpp"

namespace obskwin {

std::vector<OutputInfo> CaptureSession::enumerate_outputs()
{
	// Output globals are public; do not create permissions or retry KWin's
	// private interface probe from OBS's synchronous properties callback.
	// Permission setup and retries happen on the capture worker at start().
	KwinScreencast probe;
	// Each roundtrip is capped at 250 ms so opening/refreshing OBS properties
	// cannot inherit the multi-second permission setup or capture timeouts.
	if (!probe.connect_to_compositor(false, 250)) {
		log_warning("[session] output probe: no Wayland compositor reachable "
			    "(is OBS running inside the Wayland session?)");
		return {};
	}
	return probe.list_outputs();
}

std::vector<WindowInfo> CaptureSession::enumerate_windows(std::string *error_out)
{
	KwinScreencast probe;
	if (!probe.connect_to_compositor(false, 250)) {
		if (error_out)
			*error_out = "cannot connect to the Wayland compositor";
		return {};
	}
	return probe.list_windows(error_out);
}

void CaptureSession::forward_error(const std::string &message)
{
	log_warning("[session] capture error: %s", message.c_str());

	ErrorCallback local;
	{
		std::scoped_lock lock(user_mutex_);
		local = user_error_;
	}
	if (local)
		local(message);
}

bool CaptureSession::start(const CaptureSettings &settings, FrameCallback on_frame, ErrorCallback on_error,
			   std::string *error_out)
{
	const auto fail = [this, &error_out](std::string reason) {
		stop();
		if (error_out)
			*error_out = reason;
		log_error("[session] start failed: %s", reason.c_str());
		return false;
	};

	stop();

	settings_ = settings;
	{
		std::scoped_lock lock(user_mutex_);
		user_error_ = on_error;
	}

	switch (KwinPermission::ensure()) {
	case KwinPermission::Status::CreatedTempEntry:
		log_warning("[session] created a fresh KWin permission entry; if capture is denied, "
			    "restart OBS once more");
		break;
	case KwinPermission::Status::Failed:
		log_warning("[session] permission setup failed; continuing optimistically");
		break;
	case KwinPermission::Status::Granted:
		break;
	}

	wayland_ = std::make_unique<KwinScreencast>();
	if (!wayland_->connect_to_compositor(true))
		return fail("cannot connect to the Wayland compositor");

	if (!wayland_->kwin_detected())
		return fail("compositor does not offer KWin screencasting; not a Plasma session?");

	std::string request_error;
	auto request = settings_.capture_window
			       ? wayland_->start_window_stream(settings_.window, settings_.cursor, &request_error)
			       : wayland_->start_stream(settings_.output_name, settings_.cursor,
							settings_.capture_region ? &settings_.region : nullptr);
	if (!request.has_value()) {
		if (request_error.empty())
			request_error = "KWin refused the screencast request";
		return fail(request_error);
	}

	ExternalEventSource wayland_events;
	wayland_events.fd = wayland_->monitor_fd();
	wayland_events.dispatch = [this](std::string *error) {
		return wayland_->pump_events(error);
	};

	if (!consumer_.start(
		    request->node_id, request->object_serial, settings_.format_capabilities(), wayland_events,
		    std::move(on_frame), [this](const std::string &message) { forward_error(message); }, error_out)) {
		stop();
		return false;
	}

	log_info("[session] capturing '%s' (node %u)", request->target_name.c_str(), request->node_id);
	return true;
}

void CaptureSession::stop()
{
	consumer_.stop();
	wayland_.reset();

	std::scoped_lock lock(user_mutex_);
	user_error_ = nullptr;
}

} // namespace obskwin
