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

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "types.hpp"

namespace obskwin {

/**
 * @brief Direct KWin screencast session over Wayland.
 *
 * Owns a private wl_display connection, binds KWin's private
 * zkde_screencast_unstable_v1 extension (plus kde_output_order_v1,
 * plasma_window_management, and the outputs), enumerates monitors/windows
 * and requests PipeWire-backed capture streams. No xdg-desktop-portal involved.
 *
 * Threading contract:
 *  - connect_to_compositor() / start_stream() run on the caller's thread.
 *  - After start_stream() succeeds, pump_events() must be invoked
 *    exclusively from one thread (typically the PipeWire loop via
 *    monitor_fd()) until the session is destroyed.
 */
class KwinScreencast {
public:
	KwinScreencast();
	~KwinScreencast();

	KwinScreencast(const KwinScreencast &) = delete;
	KwinScreencast &operator=(const KwinScreencast &) = delete;

	/**
	 * @brief Connect to the compositor and enumerate outputs.
	 *
	 * @param setup_permissions Run the .desktop permission helper first.
	 * @return true on success; false if no Wayland display is reachable.
	 */
	bool connect_to_compositor(bool setup_permissions, uint32_t sync_timeout_ms = 3000);

	/// Whether the compositor advertises KWin's screencast extension.
	bool kwin_detected() const;

	/**
	 * @brief Outputs known to KWin, ordered by user-visible arrangement.
	 */
	std::vector<OutputInfo> list_outputs() const;

	/** Current KWin windows, with compositor UUIDs and persistent identities. */
	std::vector<WindowInfo> list_windows(std::string *error_out = nullptr) const;

	/**
	 * @brief Result of a successful start_stream().
	 */
	struct StreamRequest {
		uint32_t node_id = 0;       ///< PipeWire node id streaming this output.
		uint64_t object_serial = 0; ///< Stable serial (protocol v6+); 0 when absent.
		OutputInfo output;
		std::string target_name;
	};

	/**
	 * @brief Request a capture stream for one output.
	 *
	 * Blocks until KWin confirms the stream (created event), reports failure,
	 * or a timeout elapses. On success the returned node_id can be consumed
	 * by the PipeWire layer immediately.
	 *
	 * @param output_name Exact output name; empty picks the first output.
	 * @param cursor Cursor rendering mode requested from the compositor.
	 * @return std::nullopt on error (diagnostics are logged).
	 */
	std::optional<StreamRequest> start_stream(const std::string &output_name, CursorMode cursor,
						  const CaptureRegion *region = nullptr);

	/**
	 * @brief Request capture of the selected application window.
	 *
	 * Resolves the saved UUID/app-id/title to a current window UUID on every
	 * attempt so the selection survives the window being closed and reopened.
	 */
	std::optional<StreamRequest> start_window_stream(const WindowInfo &window, CursorMode cursor,
							 std::string *error_out = nullptr);

	/**
	 * @brief File descriptor carrying Wayland events during an active stream.
	 *
	 * Intended to be registered with an external event loop that calls
	 * pump_events() whenever it becomes readable. Returns -1 before connect.
	 */
	int monitor_fd() const;

	/**
	 * @brief Dispatch pending Wayland events.
	 *
	 * Must only be called after start_stream() succeeded, and only ever from
	 * the single thread designated in the threading contract.
	 *
	 * @param error Receives a human readable reason when returning false.
	 * @return false if the connection died or the compositor closed/failed
	 *         the stream; further pumping is pointless afterwards.
	 */
	bool pump_events(std::string *error);

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace obskwin
