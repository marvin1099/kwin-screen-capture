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
	int32_t scale = 1;       ///< wl_output integer scale.
	int32_t transform = 0;   ///< wl_output transform enum value.
	int32_t logical_width = 0;
	int32_t logical_height = 0;
};

/**
 * @brief A screen region in logical coordinates relative to one output.
 */
struct CaptureRegion {
	int32_t x = 0;
	int32_t y = 0;
	uint32_t width = 0;
	uint32_t height = 0;
};

constexpr uint64_t kRegionCoordinatePrecision = 100000;

/**
 * @brief A saved output-relative selection and the logical resolution it was
 * authored against.
 */
struct RegionSelection {
	CaptureRegion region;
	uint64_t precise_x = 0;
	uint64_t precise_y = 0;
	uint64_t precise_width = 0;
	uint64_t precise_height = 0;
	int32_t logical_width = 0;
	int32_t logical_height = 0;
	bool user_changed = false;
	bool rescale_on_resolution_change = false;
};

/**
 * @brief A KWin-managed application window.
 *
 * The UUID is valid only for the current lifetime of the window. The
 * application id and title provide a persistent selector across restarts.
 */
struct WindowInfo {
	std::string uuid;
	std::string app_id;
	std::string title;
};

/**
 * @brief Pixel formats the engine may hand to consumers.
 *
 * Values map 1:1 onto libobs video_format entries used by the source layer.
 */
enum class VideoPixelFormat {
	BGRX,    ///< VIDEO_FORMAT_BGRX - 4 bytes/px, byte order B,G,R,x.
	BGRA,    ///< VIDEO_FORMAT_BGRA - 4 bytes/px, byte order B,G,R,A.
	RGBA,    ///< VIDEO_FORMAT_RGBA - 4 bytes/px, byte order R,G,B,A.
	XRGB210, ///< 2:10:10:10 packed word, x:R:G:B little-endian.
	XBGR210, ///< 2:10:10:10 packed word, x:B:G:R little-endian.
};

/// DRM fourcc code ('XRGB8888' etc.) identifying a single-plane layout.
constexpr uint32_t drm_fourcc(char a, char b, char c, char d)
{
	return static_cast<uint32_t>(static_cast<uint8_t>(a)) | static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8 |
	       static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16 |
	       static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24;
}

// Byte-order equivalents of our pixel formats (little-endian words):
//   XRGB8888 -> bytes B G R x, ARGB8888 -> B G R A, ABGR8888 -> R G B A,
//   XRGB2101010 / XBGR2101010 -> same byte order at 2:10:10:10 depth.
constexpr uint32_t kDrmFormatXrgb8888 = drm_fourcc('X', 'R', '2', '4');
constexpr uint32_t kDrmFormatArgb8888 = drm_fourcc('A', 'R', '2', '4');
constexpr uint32_t kDrmFormatAbgr8888 = drm_fourcc('A', 'B', '2', '4');
constexpr uint32_t kDrmFormatXrgb2101010 = drm_fourcc('X', 'R', '3', '0');
constexpr uint32_t kDrmFormatXbgr2101010 = drm_fourcc('X', 'B', '3', '0');

/// Sentinel modifier meaning "no explicit modifier" (implicit layout).
constexpr uint64_t kDrmModifierInvalid = (1ULL << 56) - 1;

/**
 * @brief Non-owning view of one captured frame delivered by the engine.
 *
 * The underlying memory stays valid only for the duration of the callback
 * that receives this view; consumers must copy if they retain data.
 *
 * Two transports exist:
 *  - Shared memory: @p data points at mapped pixels (@p stride valid,
 *    dmabuf_planes == 0).
 *  - DMA-BUF: @p data is null and @p dmabuf_planes carries one fd per
 *    plane; fds stay open only during the callback as well.
 */
struct VideoFrameView {
	void *data = nullptr;
	uint32_t stride = 0; ///< Bytes per row; may exceed width*bytes-per-px.
	uint32_t width = 0;
	uint32_t height = 0;
	VideoPixelFormat format = VideoPixelFormat::BGRX;
	uint64_t timestamp_ns = 0; ///< Monotonic-clock presentation timestamp.

	uint32_t dmabuf_planes = 0;
	int32_t dmabuf_fds[4] = {-1, -1, -1, -1};
	uint32_t dmabuf_strides[4] = {};
	uint32_t dmabuf_offsets[4] = {};
	uint32_t drm_format = 0;   ///< DRM fourcc of the buffer layout.
	uint64_t drm_modifier = 0; ///< Negotiated layout modifier.
};

} // namespace obskwin
