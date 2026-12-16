/*
 * obs-kwin-capture - Direct KWin screen capture for OBS Studio
 * Copyright (C) 2026 Marvin1099
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as
 * published by the Free Software Foundation, version 3 of the License
 * only.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

#include "../types.hpp"

namespace obskwin::ipc {

inline constexpr size_t kMaxFrameStorageSize = 512u * 1024u * 1024u;
inline constexpr uint32_t kMaxFrameDimension = 32768;

/**
 * Validate and calculate the storage required for a packed 32-bit frame.
 *
 * All currently supported PipeWire formats are packed four-byte pixels.
 * The returned size includes row padding, which lets the helper preserve
 * the stride when staging frames into shared memory.
 */
inline bool packed_frame_storage_size(uint32_t width, uint32_t height, uint32_t stride, size_t *size_out)
{
	constexpr uint32_t kBytesPerPixel = 4;
	if (width == 0 || height == 0 || width > kMaxFrameDimension || height > kMaxFrameDimension || stride == 0 ||
	    width > UINT32_MAX / kBytesPerPixel || stride < width * kBytesPerPixel ||
	    static_cast<size_t>(height) > std::numeric_limits<size_t>::max() / stride)
		return false;

	if (size_out)
		*size_out = static_cast<size_t>(stride) * height;
	return true;
}

/**
 * Copy a complete packed frame into one shared-memory slot.
 *
 * Both the source and destination must contain `stride * height` bytes.
 * In particular, row addresses advance by the stride, not by the full slot
 * size. The frame view remains non-owning and is used only during the copy.
 */
inline bool copy_packed_frame(uint8_t *destination, size_t destination_size, const VideoFrameView &view)
{
	size_t required = 0;
	if (!destination || !view.data || !packed_frame_storage_size(view.width, view.height, view.stride, &required) ||
	    destination_size < required)
		return false;

	const auto *source = static_cast<const uint8_t *>(view.data);
	for (uint32_t row = 0; row < view.height; ++row) {
		const size_t offset = static_cast<size_t>(row) * view.stride;
		memcpy(destination + offset, source + offset, view.stride);
	}
	return true;
}

} // namespace obskwin::ipc
