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

/**
 * @file protocol.hpp
 * @brief Wire protocol between the plugin and its capture helper process.
 *
 * Both ends are our own binaries on the same host, so messages use the
 * native struct layout with fixed-width fields; @ref kProtocolMagic and
 * @ref kProtocolVersion guard against mismatched pairs. Transport is a
 * SOCK_SEQPACKET Unix socket: every message is exactly one packet, and
 * ancillary data (SCM_RIGHTS) attaches file descriptors to individual
 * packets.
 *
 * Conversation:
 *   helper -> WELCOME          (sent immediately after exec)
 *   client -> START            (capture parameters incl. GPU modifier lists)
 *   helper -> FORMAT           (negotiated stream description)
 *   helper -> SHM_POOL         (memfd ring, only when transport is shared memory)
 *   helper -> FRAME ...        (one per delivered frame; dmabuf frames carry fds)
 *   client -> ACK              (once per frame, after its pixels are consumed)
 *   either -> ERROR / STOP / SHUTDOWN
 *
 * A fresh START may follow an ERROR or STOP to run another capture in the
 * same helper process.
 */

#include <cstddef>
#include <cstdint>

namespace obskwin::ipc {

constexpr uint32_t kProtocolMagic = 0x4f42534b; // "OBSK"
constexpr uint32_t kProtocolVersion = 4;

/// Upper bound for one framed message payload, strings included.
constexpr size_t kMaxMessageSize = 65536;

enum class MessageType : uint32_t {
	// Client -> helper.
	Start = 2,
	Stop = 3,
	Shutdown = 4,
	Ack = 10,

	// Helper -> client.
	Welcome = 5,
	Format = 6,
	ShmPool = 7,
	Frame = 8,
	Error = 9,
};

#pragma pack(push, 1)

struct MessageHeader {
	uint32_t magic = kProtocolMagic;
	uint32_t version = kProtocolVersion;
	uint32_t type = 0; ///< MessageType as raw value.
	uint32_t size = 0; ///< Payload bytes following this header.
};

/// Client -> helper: opens the conversation.
struct HelloPayload {};

/// Helper -> client: acknowledges protocol compatibility.
struct WelcomePayload {};

/// Client -> helper: begin one capture.
struct StartPayload {
	uint8_t cursor_embedded = 0; ///< 1 = render cursor into frames.
	uint8_t allow_dmabuf = 0;    ///< 1 = modifier lists below are valid.
	uint8_t capture_window = 0;  ///< 1 = window selector; 0 = output selector.
	uint8_t capture_region = 0;  ///< 1 = crop the selected output to region_*.
	uint32_t output_name_length = 0; ///< Bytes of the name appended here.
	uint32_t window_uuid_length = 0; ///< Compositor UUID; refreshed after reconnect.
	uint32_t window_app_id_length = 0;
	uint32_t window_title_length = 0;
	int32_t region_x = 0;       ///< Logical output-relative origin.
	int32_t region_y = 0;
	uint32_t region_width = 0;
	uint32_t region_height = 0;

	// Target strings follow in output/UUID/app-id/title order. Modifier lists
	// follow, each as uint32 count + count * uint64, in order BGRX, BGRA,
	// RGBA, XRGB210, XBGR210. Counts may be zero.
};

/// Client -> helper: end the current capture (helper stays alive).
struct StopPayload {};

/// Client -> helper: exit the helper process.
struct ShutdownPayload {};

/// Helper -> client: negotiated PipeWire stream description.
struct FormatPayload {
	uint32_t width = 0;
	uint32_t height = 0;
	uint8_t pixel_format = 0; ///< VideoPixelFormat as raw value.
	uint8_t dmabuf_negotiated = 0;
	uint8_t reserved[2] = {};
	uint32_t drm_format = 0;   ///< DRM fourcc of buffer layout.
	uint64_t drm_modifier = 0; ///< Negotiated layout modifier.
};

/// Helper -> client: introduces the shared-memory ring used for CPU frames.
/// The memfd arrives as SCM_RIGHTS ancillary data on this packet.
struct ShmPoolPayload {
	uint32_t slot_count = 0; ///< Number of slots in the ring.
	uint32_t slot_size = 0;  ///< Bytes per slot (stride * height).
	uint32_t stride = 0;     ///< Row stride of frames placed in slots.
};

/// Helper -> client: one captured frame.
struct FramePayload {
	uint64_t timestamp_ns = 0;

	// DMA-BUF frames carry their plane fds as ancillary data on this
	// packet; shared memory frames reference a SHM_POOL slot instead.
	uint8_t is_dmabuf = 0;
	uint8_t plane_count = 0; ///< DmaBuf planes (<=4); unused otherwise.
	uint8_t shm_slot = 0;    ///< Ring slot index for shared memory frames.
	uint8_t reserved = 0;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t stride = 0; ///< Shared memory row stride.
	uint32_t drm_format = 0;
	uint64_t drm_modifier = 0;
	uint32_t dmabuf_strides[4] = {};
	uint32_t dmabuf_offsets[4] = {};
};

/// Either side: human readable failure notice.
/// A uint16 length + UTF-8 bytes trail the fixed part.
struct ErrorPayload {
	uint16_t message_length = 0;
};

#pragma pack(pop)

} // namespace obskwin::ipc
