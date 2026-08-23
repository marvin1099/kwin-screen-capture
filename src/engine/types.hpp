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
#include <string>
#include <vector>

namespace obskwin {

/**
 * @brief How the cursor should be represented in captured frames.
 */
enum class CursorMode {
	Hidden,   ///< No cursor in the stream.
	Embedded, ///< Cursor rendered into the frame by the compositor.
};

/**
 * @brief A monitor (Wayland output) exposed by KWin.
 */
struct OutputInfo {
	std::string name;        ///< Stable connector-style name (e.g. "DP-1").
	std::string description; ///< Human readable make/model string.
	int32_t x = 0;           ///< Layout position X (compositor coordinates).
	int32_t y = 0;           ///< Layout position Y (compositor coordinates).
	int32_t width = 0;       ///< Current mode width in pixels.
	int32_t height = 0;      ///< Current mode height in pixels.
};

/**
 * @brief Pixel formats the engine may hand to consumers.
 *
 * Values map 1:1 onto libobs video_format entries used by the source layer.
 */
enum class VideoPixelFormat {
	BGRX, ///< VIDEO_FORMAT_BGRX - 4 bytes/px, byte order B,G,R,x.
	BGRA, ///< VIDEO_FORMAT_BGRA - 4 bytes/px, byte order B,G,R,A.
	RGBA, ///< VIDEO_FORMAT_RGBA - 4 bytes/px, byte order R,G,B,A.
};

/**
 * @brief Non-owning view of one captured frame delivered by the engine.
 *
 * The underlying memory stays valid only for the duration of the callback
 * that receives this view; consumers must copy if they retain data.
 */
struct VideoFrameView {
	const uint8_t *data = nullptr;
	uint32_t stride = 0;       ///< Bytes per row; may exceed width*bytes-per-px.
	uint32_t width = 0;
	uint32_t height = 0;
	VideoPixelFormat format = VideoPixelFormat::BGRX;
	uint64_t timestamp_ns = 0; ///< Monotonic-clock presentation timestamp.
};

} // namespace obskwin
