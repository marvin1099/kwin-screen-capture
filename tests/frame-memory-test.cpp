#include <array>
#include <algorithm>
#include <cstdint>
#include <iostream>

#include "engine/ipc/frame-memory.hpp"

namespace {

bool check(bool condition, const char *description)
{
	if (!condition)
		std::cerr << "frame-memory test failed: " << description << '\n';
	return condition;
}

} // namespace

int main()
{
	constexpr uint32_t width = 3;
	constexpr uint32_t height = 3;
	constexpr uint32_t stride = 16;
	constexpr std::array<uint8_t, stride * height> source = {
		1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16, 21, 22, 23, 24, 25, 26, 27, 28,
		29, 30, 31, 32, 33, 34, 35, 36, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56,
	};
	constexpr auto expected = source;
	std::array<uint8_t, stride * height + 2> destination;
	destination.fill(0xee);

	obskwin::VideoFrameView view;
	view.data = const_cast<uint8_t *>(source.data());
	view.width = width;
	view.height = height;
	view.stride = stride;

	size_t required = 0;
	if (!check(obskwin::ipc::packed_frame_storage_size(width, height, stride, &required),
		   "valid padded frame geometry is accepted") ||
	    !check(required == source.size(), "storage includes every padded row") ||
	    !check(obskwin::ipc::copy_packed_frame(destination.data(), source.size(), view),
		   "valid frame copies successfully") ||
	    !check(std::equal(expected.begin(), expected.end(), destination.begin()),
		   "rows retain their source stride and padding") ||
	    !check(destination[source.size()] == 0xee && destination[source.size() + 1] == 0xee,
		   "copy does not write beyond the frame slot") ||
	    !check(!obskwin::ipc::packed_frame_storage_size(0, height, stride, nullptr), "zero width is rejected") ||
	    !check(!obskwin::ipc::packed_frame_storage_size(width, height, width * 4 - 1, nullptr),
		   "stride shorter than a packed row is rejected") ||
	    !check(!obskwin::ipc::packed_frame_storage_size(obskwin::ipc::kMaxFrameDimension + 1, height,
							    (obskwin::ipc::kMaxFrameDimension + 1) * 4, nullptr),
		   "oversized dimensions are rejected") ||
	    !check(!obskwin::ipc::packed_frame_storage_size(UINT32_MAX, height, UINT32_MAX, nullptr),
		   "pixel-row size overflow is rejected"))
		return 1;

	destination.fill(0xee);
	if (!check(!obskwin::ipc::copy_packed_frame(destination.data(), source.size() - 1, view),
		   "undersized destination is rejected") ||
	    !check(destination[0] == 0xee, "invalid copy does not partially modify its destination") ||
	    !check(!obskwin::ipc::copy_packed_frame(nullptr, source.size(), view), "null destination is rejected"))
		return 1;

	view.data = nullptr;
	if (!check(!obskwin::ipc::copy_packed_frame(destination.data(), source.size(), view),
		   "null frame data is rejected"))
		return 1;

	return 0;
}
