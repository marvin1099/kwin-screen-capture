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
#include <vector>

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
 * @brief DMA-BUF import abilities of the host graphics stack.
 *
 * Populated by the source layer on the graphics thread via
 * gs_query_dmabuf_capabilities()/gs_query_dmabuf_modifiers_for_format().
 * An empty modifier list for a format restricts that format to shared
 * memory; when allow_dmabuf is false all lists are ignored entirely.
 */
struct StreamFormatCapabilities {
	bool allow_dmabuf = false;
	std::vector<uint64_t> bgrx_modifiers;    ///< DRM_FORMAT_XRGB8888 layouts.
	std::vector<uint64_t> bgra_modifiers;    ///< DRM_FORMAT_ARGB8888 layouts.
	std::vector<uint64_t> rgba_modifiers;    ///< DRM_FORMAT_ABGR8888 layouts.
	std::vector<uint64_t> xrgb210_modifiers; ///< DRM_FORMAT_XRGB2101010 layouts.
	std::vector<uint64_t> xbgr210_modifiers; ///< DRM_FORMAT_XBGR2101010 layouts.
};

/**
 * @brief Consumes video frames from a PipeWire node created by KWin.
 *
 * Negotiates the best transport the compositor offers - DMA-BUF GPU
 * buffers when the modifier lists allow it, memfd shared memory otherwise.
 * Frames are delivered synchronously through a callback running on the
 * consumer's internal loop thread; the receiving side may safely block
 * briefly (e.g. to upload pixels to the GPU) inside the callback.
 */
class PipeWireConsumer {
public:
	using FrameCallback = std::function<void(const VideoFrameView &)>;
	using ErrorCallback = std::function<void(const std::string &)>;
	using FormatCallback = std::function<void(uint32_t, uint32_t)>;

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
	 * @param caps          Graphics-side DMA-BUF import capabilities.
	 * @param external      Optional external event source to integrate.
	 * @param on_frame      Frame sink, invoked on the loop thread.
	 * @param on_format     Invoked on the loop thread when PipeWire reports new stream dimensions,
	 *                      before frames from the replacement pool are delivered.
	 * @param on_error      Fatal error sink, invoked at most once.
	 * @param error_out     Receives the failure reason when returning false.
	 * @return true once the stream is connecting; runtime failures are
	 *         reported asynchronously through @p on_error afterwards.
	 */
	bool start(uint32_t node_id, uint64_t object_serial, const StreamFormatCapabilities &caps,
		   const ExternalEventSource &external, FrameCallback on_frame, FormatCallback on_format,
		   ErrorCallback on_error, std::string *error_out);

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
