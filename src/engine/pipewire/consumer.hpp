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

#include "../types.hpp"

namespace obskwin {

/**
 * @brief An external file descriptor integrated into the consumer's loop.
 *
 * Used to pump Wayland events from KWin on the same thread that delivers
 * PipeWire frames, avoiding a second capture thread.
 */
struct ExternalEventSource {
	int fd = -1; ///< File descriptor to watch; negative disables it.

	/**
	 * Invoked whenever fd is readable, on the consumer's loop thread.
	 * Returning false aborts the capture with the supplied error reason.
	 */
	std::function<bool(std::string *)> dispatch;
};

/**
 * @brief Consumes video frames from a PipeWire node created by KWin.
 *
 * Negotiates an SHM (memfd) software buffer path - DMA-BUF zero copy is a
 * future optimization. Frames are delivered synchronously through a
 * callback running on the consumer's internal loop thread; the receiving
 * side may safely block briefly (e.g. to memcpy) inside the callback.
 */
class PipeWireConsumer {
public:
	using FrameCallback = std::function<void(const VideoFrameView &)>;
	using ErrorCallback = std::function<void(const std::string &)>;

	PipeWireConsumer();
	~PipeWireConsumer();

	PipeWireConsumer(const PipeWireConsumer &) = delete;
	PipeWireConsumer &operator=(const PipeWireConsumer &) = delete;

	/**
	 * @brief Start streaming from a KWin-created capture node.
	 *
	 * @param node_id       PipeWire node id handed out by KWin.
	 * @param object_serial Stable serial from protocol v6+; 0 when unknown,
	 *                      in which case @p node_id targets the connection.
	 * @param external      Optional external event source to integrate.
	 * @param on_frame      Frame sink, invoked on the loop thread.
	 * @param on_error      Fatal error sink, invoked at most once.
	 * @param error_out     Receives the failure reason when returning false.
	 * @return true once the stream is connecting; runtime failures are
	 *         reported asynchronously through @p on_error afterwards.
	 */
	bool start(uint32_t node_id, uint64_t object_serial, const ExternalEventSource &external,
		   FrameCallback on_frame, ErrorCallback on_error, std::string *error_out);

	/**
	 * @brief Stop streaming and release all PipeWire resources.
	 *
	 * Safe to call from any thread; blocks until the loop has stopped.
	 */
	void stop();

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace obskwin
