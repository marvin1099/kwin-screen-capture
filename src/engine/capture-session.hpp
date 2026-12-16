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
#include <mutex>
#include <string>
#include <vector>

#include "kwin/permission.hpp"
#include "kwin/screencast-session.hpp"
#include "pipewire/consumer.hpp"
#include "types.hpp"

namespace obskwin {

/**
 * @brief User-facing configuration of one capture.
 */
struct CaptureSettings {
	bool capture_window = false;
	std::string output_name; ///< Exact output name; empty selects the first.
	WindowInfo window;       ///< UUID plus persistent application/title selector.
	CursorMode cursor = CursorMode::Embedded;

	/// Graphics-side DMA-BUF import abilities; queried once per process
	/// from the OBS render context. allow_dmabuf doubles as the runtime
	/// kill switch when imports keep failing.
	bool allow_dmabuf = false;
	std::vector<uint64_t> bgrx_modifiers;
	std::vector<uint64_t> bgra_modifiers;
	std::vector<uint64_t> rgba_modifiers;
	std::vector<uint64_t> xrgb210_modifiers;
	std::vector<uint64_t> xbgr210_modifiers;

	StreamFormatCapabilities format_capabilities() const
	{
		StreamFormatCapabilities caps;
		caps.allow_dmabuf = allow_dmabuf;
		caps.bgrx_modifiers = bgrx_modifiers;
		caps.bgra_modifiers = bgra_modifiers;
		caps.rgba_modifiers = rgba_modifiers;
		caps.xrgb210_modifiers = xrgb210_modifiers;
		caps.xbgr210_modifiers = xbgr210_modifiers;
		return caps;
	}
};

/**
 * @brief One active capture run: permission, Wayland session, PipeWire.
 *
 * Lifecycle:
 *  - start() performs the blocking handshake (may take ~3s the very first
 *    time a KWin permission entry has to be created).
 *  - Frames arrive through the frame callback on an internal thread; the
 *    view passed to it is valid only during the call.
 *  - Any fatal capture error tears the session down automatically and
 *    reports exactly once through the error callback.
 *
 * Thread-safety: start()/stop() belong to the owning thread; callbacks may
 * fire concurrently from engine threads.
 */
class CaptureSession {
public:
	using FrameCallback = std::function<void(const VideoFrameView &)>;
	using FormatCallback = std::function<void(uint32_t, uint32_t)>;
	using ErrorCallback = std::function<void(const std::string &)>;

	CaptureSession() = default;
	~CaptureSession() { stop(); }

	CaptureSession(const CaptureSession &) = delete;
	CaptureSession &operator=(const CaptureSession &) = delete;

	/** Outputs currently exposed by KWin (fresh probe connection). */
	static std::vector<OutputInfo> enumerate_outputs();

	/** Windows currently exposed by KWin (fresh probe connection). */
	static std::vector<WindowInfo> enumerate_windows(std::string *error_out = nullptr);

	/**
	 * @brief Begin capturing the configured target.
	 *
	 * @param error_out Receives the failure reason when returning false.
	 * @param on_format Receives PipeWire stream dimensions as soon as they are negotiated.
	 */
	bool start(const CaptureSettings &settings, FrameCallback on_frame, ErrorCallback on_error,
		   std::string *error_out, FormatCallback on_format = {});

	/** Stop capturing and release all resources; idempotent. */
	void stop();

private:
	/**
	 * Forward a fatal engine error to the owner without tearing down:
	 * this may run on an engine thread where joining ourselves would
	 * deadlock. The owner decides when to stop()/restart().
	 */
	void forward_error(const std::string &message);

	CaptureSettings settings_;
	std::unique_ptr<KwinScreencast> wayland_;
	PipeWireConsumer consumer_;

	std::mutex user_mutex_;
	ErrorCallback user_error_;
};

} // namespace obskwin
