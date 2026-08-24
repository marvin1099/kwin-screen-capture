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

#include <functional>
#include <memory>
#include <string>

#include "../capture-session.hpp"

namespace obskwin::ipc {

/**
 * @brief One capture run executed inside a spawned helper process.
 *
 * Mirrors the CaptureSession interface: start() blocks until the helper
 * has acknowledged the capture request (or failed), frames arrive through
 * @p on_frame on an internal reader thread, and fatal problems - helper
 * exit included - surface exactly once through @p on_error.
 *
 * DMA-BUF frames arrive as duplicated plane fds which stay open only for
 * the duration of the frame callback. Shared memory frames point into a
 * memfd ring published by the helper at format time; the ring keeps every
 * slot stable until the helper reuses it two slots later.
 *
 * The helper is killed when this object is destroyed. If OBS dies first,
 * the control socket closes with it and the helper exits on its own.
 */
class HelperClient {
public:
	using FrameCallback = std::function<void(const VideoFrameView &)>;
	using ErrorCallback = std::function<void(const std::string &)>;

	HelperClient();
	~HelperClient();

	HelperClient(const HelperClient &) = delete;
	HelperClient &operator=(const HelperClient &) = delete;

	/**
	 * @brief Spawn the helper and run the requested capture inside it.
	 *
	 * @param error_out Receives the failure reason when returning false.
	 */
	bool start(const CaptureSettings &settings, FrameCallback on_frame, ErrorCallback on_error,
		   std::string *error_out);

	/** Terminate the helper and release all resources; idempotent. */
	void stop();

private:
	struct Impl;
	std::shared_ptr<Impl> impl_;
};

} // namespace obskwin::ipc
