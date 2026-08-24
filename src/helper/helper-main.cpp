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

/**
 * @file helper-main.cpp
 * @brief Headless capture broker between OBS and KWin.
 *
 * Runs as a child of OBS with one end of a SOCK_SEQPACKET socketpair.
 * Because the screencast request originates here, KWin's pid-based
 * "hide the requesting client's own windows" filter applies to this
 * process instead of OBS - which is exactly what lets OBS appear in its
 * own recording when enabled.
 *
 * The process serves any number of sequential captures: START runs one,
 * STOP/ERROR ends it, SHUTDOWN (or EOF) exits. Frames are forwarded as
 * protocol messages; DMA-BUF plane fds ride along as SCM_RIGHTS, CPU
 * frames are staged into a memfd ring shared once via SHM_POOL.
 */

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <memory>
#include <string>
#include <vector>

#include "../engine/capture-session.hpp"
#include "../engine/ipc/protocol.hpp"
#include "../engine/log.hpp"

namespace {

using namespace obskwin;

constexpr uint32_t kShmRingSlots = 4;

int g_socket = -1;

/// Send one packet; returns false on dead connection.
bool send_message(ipc::MessageType type, const void *payload, size_t size, const int *fds, uint32_t fd_count)
{
	ipc::MessageHeader header;
	header.type = static_cast<uint32_t>(type);
	header.size = static_cast<uint32_t>(size);

	uint8_t buffer[sizeof(ipc::MessageHeader) + ipc::kMaxMessageSize];
	memcpy(buffer, &header, sizeof(header));
	if (size > 0)
		memcpy(buffer + sizeof(header), payload, size);

	struct iovec iov = {buffer, sizeof(header) + size};
	alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(4 * sizeof(int))] = {};
	struct msghdr message = {};
	message.msg_iov = &iov;
	message.msg_iovlen = 1;

	if (fds && fd_count > 0) {
		message.msg_control = control;
		message.msg_controllen = CMSG_SPACE(fd_count * sizeof(int));
		struct cmsghdr *cmsg = CMSG_FIRSTHDR(&message);
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type = SCM_RIGHTS;
		cmsg->cmsg_len = CMSG_LEN(fd_count * sizeof(int));
		memcpy(CMSG_DATA(cmsg), fds, fd_count * sizeof(int));
	}

	return sendmsg(g_socket, &message, 0) >= 0;
}

/// Send an error with a human-readable reason attached.
void send_error(const char *text)
{
	ipc::ErrorPayload notice;
	notice.message_length = static_cast<uint16_t>(strlen(text));
	std::vector<uint8_t> body(sizeof(notice) + notice.message_length);
	memcpy(body.data(), &notice, sizeof(notice));
	memcpy(body.data() + sizeof(notice), text, notice.message_length);
	send_message(ipc::MessageType::Error, body.data(), body.size(), nullptr, 0);
}

/// Receive one packet; false on EOF/error or malformed input.
bool recv_message(ipc::MessageHeader &header, std::vector<uint8_t> &payload)
{
	uint8_t buffer[sizeof(ipc::MessageHeader) + ipc::kMaxMessageSize];
	struct iovec iov = {buffer, sizeof(buffer)};

	alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(4 * sizeof(int))];
	struct msghdr message = {};
	message.msg_iov = &iov;
	message.msg_iovlen = 1;
	message.msg_control = control;
	message.msg_controllen = sizeof(control);

	const ssize_t received = recvmsg(g_socket, &message, MSG_CMSG_CLOEXEC);
	if (received <= 0)
		return false;
	if ((message.msg_flags & MSG_TRUNC) != 0 || received < static_cast<ssize_t>(sizeof(ipc::MessageHeader)))
		return false;

	memcpy(&header, buffer, sizeof(header));
	if (header.magic != ipc::kProtocolMagic || header.version != ipc::kProtocolVersion ||
	    header.size != static_cast<uint32_t>(received) - sizeof(header))
		return false;

	payload.assign(header.size, 0);
	if (header.size > 0)
		memcpy(payload.data(), buffer + sizeof(header), header.size);

	// Close any ancillary data defensively; the only fd-bearing message
	// direction is helper -> client, so none should ever appear here.
	for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&message); cmsg; cmsg = CMSG_NXTHDR(&message, cmsg)) {
		if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS)
			continue;
		uint8_t *data = reinterpret_cast<uint8_t *>(CMSG_DATA(cmsg));
		const size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (size_t i = 0; i < count; ++i) {
			int fd = -1;
			memcpy(&fd, data + i * sizeof(int), sizeof(int));
			if (fd >= 0)
				close(fd);
		}
	}
	return true;
}

/** Shared-memory staging ring for frames that arrive as raw pointers. */
class ShmStager {
public:
	bool configure(uint32_t slot_size)
	{
		release();
		memfd_ = memfd_create("obskwin-shm-ring", MFD_CLOEXEC);
		if (memfd_ < 0)
			return false;
		map_size_ = static_cast<size_t>(kShmRingSlots) * slot_size;
		if (ftruncate(memfd_, static_cast<off_t>(map_size_)) != 0) {
			release();
			return false;
		}
		map_ = mmap(nullptr, map_size_, PROT_READ | PROT_WRITE, MAP_SHARED, memfd_, 0);
		if (map_ == MAP_FAILED) {
			map_ = nullptr;
			release();
			return false;
		}
		slot_size_ = slot_size;
		next_slot_ = 0;
		return true;
	}

	/// Copy @p view's pixels into the next ring slot; returns its index.
	uint8_t stage(const VideoFrameView &view)
	{
		auto *dst = static_cast<uint8_t *>(map_) + static_cast<size_t>(next_slot_) * slot_size_;
		const size_t row_bytes = std::min<size_t>(view.stride, slot_size_);
		const auto *src = static_cast<const uint8_t *>(view.data);
		for (uint32_t row = 0; row < view.height; ++row)
			memcpy(dst + static_cast<size_t>(row) * slot_size_,
			       src + static_cast<size_t>(row) * view.stride, row_bytes);
		const uint8_t slot = next_slot_;
		next_slot_ = (next_slot_ + 1) % kShmRingSlots;
		return slot;
	}

	int memfd() const { return memfd_; }
	uint32_t slot_size() const { return slot_size_; }

	void release()
	{
		if (map_)
			munmap(map_, map_size_);
		map_ = nullptr;
		map_size_ = 0;
		slot_size_ = 0;
		if (memfd_ >= 0) {
			close(memfd_);
			memfd_ = -1;
		}
	}

private:
	int memfd_ = -1;
	void *map_ = nullptr;
	size_t map_size_ = 0;
	uint32_t slot_size_ = 0;
	uint32_t next_slot_ = 0;
};

/** One running capture inside the helper. */
struct CaptureRun {
	CaptureSession session;
	ShmStager stager;
	bool shm_active = false;
	bool format_sent = false;
	bool stop_requested = false;
	bool failed = false; ///< Set by the fatal-error callback.

	// Frame pacing: the client acknowledges each frame once its pixels
	// are safely imported/uploaded. Blocking the producer until then
	// keeps exactly one buffer in flight, mirroring the direct mode's
	// consume-one-return-one rhythm - without it, a slow import lets
	// buffers pile up and the compositor starves.
	std::mutex ipc_mutex;
	std::condition_variable ipc_cv;
	bool ack_pending = false;
	bool ack_received = false;
	bool stopping = false;
};

/**
 * Block until the client consumed the frame just sent.
 *
 * Runs on the PipeWire data thread: stalling here is exactly the point -
 * the held buffer stays checked out and KWin's buffer circulation keeps
 * the direct mode's one-at-a-time cadence across the process boundary.
 */
void wait_frame_ack(CaptureRun &run)
{
	{
		std::lock_guard<std::mutex> lock(run.ipc_mutex);
		if (run.failed)
			return;
		run.ack_received = false;
		run.ack_pending = true;
	}
	bool acked = false;
	{
		std::unique_lock<std::mutex> lock(run.ipc_mutex);
		// Deliberately NOT waking on `stopping`: the frame just sent
		// references a buffer we are about to hand back to the
		// compositor. Returning it before the client finished
		// importing is what wedged EGL during teardowns. The client
		// always acknowledges consumed frames - even mid-stop, its
		// reader drains the socket before closing - so waiting here
		// is bounded and safe.
		run.ipc_cv.wait_for(lock, std::chrono::milliseconds(1500),
				    [&run] { return run.ack_received || run.failed; });
		acked = run.ack_received && !run.failed;
		run.ack_pending = false;
	}
	if (!acked && !run.failed) {
		log_warning("[ipc] client stopped acknowledging frames; ending capture");
		send_error("client stopped acknowledging frames");
		std::scoped_lock lock(run.ipc_mutex);
		run.failed = true;
		run.stop_requested = true;
	}
}
void forward_frame(CaptureRun &run, const VideoFrameView &view)
{
	if (!run.format_sent) {
		run.format_sent = true;
		ipc::FormatPayload format;
		format.width = view.width;
		format.height = view.height;
		format.pixel_format = static_cast<uint8_t>(view.format);

		if (view.dmabuf_planes > 0) {
			format.dmabuf_negotiated = 1;
			format.drm_format = view.drm_format;
			format.drm_modifier = view.drm_modifier;
			send_message(ipc::MessageType::Format, &format, sizeof(format), nullptr, 0);
			log_info("[ipc] helper stream is dma-buf backed");
		} else {
			const uint32_t slot_size = view.stride * view.height;
			if (!run.stager.configure(slot_size)) {
				log_error("[ipc] failed to create the shared memory ring");
				send_message(ipc::MessageType::Error, nullptr, 0, nullptr, 0);
				return;
			}
			run.shm_active = true;

			format.drm_format = view.drm_format;
			format.drm_modifier = view.drm_modifier;
			send_message(ipc::MessageType::Format, &format, sizeof(format), nullptr, 0);

			ipc::ShmPoolPayload pool;
			pool.slot_count = kShmRingSlots;
			pool.slot_size = run.stager.slot_size();
			pool.stride = view.stride;
			const int memfd = run.stager.memfd();
			send_message(ipc::MessageType::ShmPool, &pool, sizeof(pool), &memfd, 1);
			log_info("[ipc] helper stream stages cpu frames through a %u-slot ring", kShmRingSlots);
		}
	}

	ipc::FramePayload frame;
	frame.timestamp_ns = view.timestamp_ns;
	frame.width = view.width;
	frame.height = view.height;
	frame.stride = view.stride;
	frame.drm_format = view.drm_format;
	frame.drm_modifier = view.drm_modifier;

	if (view.dmabuf_planes > 0) {
		frame.is_dmabuf = 1;
		frame.plane_count = static_cast<uint8_t>(view.dmabuf_planes);
		// The engine keeps these fds open until our held buffer moves
		// on; duplicate so the copies we hand out are independent.
		int fds[4] = {-1, -1, -1, -1};
		uint32_t count = 0;
		for (uint32_t p = 0; p < view.dmabuf_planes && p < 4; ++p) {
			fds[p] = fcntl(view.dmabuf_fds[p], F_DUPFD_CLOEXEC, 3);
			if (fds[p] >= 0) {
				frame.dmabuf_strides[p] = view.dmabuf_strides[p];
				frame.dmabuf_offsets[p] = view.dmabuf_offsets[p];
				count = p + 1;
			}
		}
		frame.plane_count = static_cast<uint8_t>(count);
		if (!send_message(ipc::MessageType::Frame, &frame, sizeof(frame), fds, count))
			return;
		for (uint32_t p = 0; p < count; ++p)
			close(fds[p]);
		wait_frame_ack(run);
	} else if (run.shm_active) {
		frame.is_dmabuf = 0;
		frame.shm_slot = run.stager.stage(view);
		if (!send_message(ipc::MessageType::Frame, &frame, sizeof(frame), nullptr, 0))
			return;
		wait_frame_ack(run);
	}
}

/** Execute one capture described by @p payload; true while it ran cleanly. */
bool run_capture(const std::vector<uint8_t> &payload, CaptureRun &run)
{
	if (payload.size() < sizeof(ipc::StartPayload)) {
		send_message(ipc::MessageType::Error, nullptr, 0, nullptr, 0);
		return false;
	}

	ipc::StartPayload request;
	memcpy(&request, payload.data(), sizeof(request));

	size_t at = sizeof(request);
	std::string output_name;
	if (at + request.output_name_length <= payload.size()) {
		output_name.assign(reinterpret_cast<const char *>(payload.data()) + at, request.output_name_length);
		at += request.output_name_length;
	}

	CaptureSettings settings;
	settings.output_name = output_name;
	settings.cursor = request.cursor_embedded ? CursorMode::Embedded : CursorMode::Hidden;

	const auto read_modifiers = [&](std::vector<uint64_t> &into) -> bool {
		if (at + sizeof(uint32_t) > payload.size())
			return false;
		uint32_t count = 0;
		memcpy(&count, payload.data() + at, sizeof(count));
		at += sizeof(count);
		if (count > 256 || at + count * sizeof(uint64_t) > payload.size())
			return false;
		into.resize(count);
		if (count > 0)
			memcpy(into.data(), payload.data() + at, count * sizeof(uint64_t));
		at += count * sizeof(uint64_t);
		return true;
	};

	if (!read_modifiers(settings.bgrx_modifiers) || !read_modifiers(settings.bgra_modifiers) ||
	    !read_modifiers(settings.rgba_modifiers) || !read_modifiers(settings.xrgb210_modifiers) ||
	    !read_modifiers(settings.xbgr210_modifiers)) {
		send_message(ipc::MessageType::Error, nullptr, 0, nullptr, 0);
		return false;
	}
	settings.allow_dmabuf = request.allow_dmabuf != 0;

	std::string error;
	const bool ok = run.session.start(
		settings, [&run](const VideoFrameView &view) { forward_frame(run, view); },
		[&run](const std::string &message) {
			log_warning("[ipc] capture error in helper: %s", message.c_str());
			ipc::ErrorPayload notice;
			const char *text = message.c_str();
			notice.message_length = static_cast<uint16_t>(strlen(text));
			std::vector<uint8_t> body(sizeof(notice) + notice.message_length);
			memcpy(body.data(), &notice, sizeof(notice));
			memcpy(body.data() + sizeof(notice), text, notice.message_length);
			send_message(ipc::MessageType::Error, body.data(), body.size(), nullptr, 0);
			run.stop_requested = true;
			run.failed = true;
		},
		&error);

	if (!ok) {
		const char *text = error.empty() ? "capture could not be started" : error.c_str();
		ipc::ErrorPayload notice;
		notice.message_length = static_cast<uint16_t>(strlen(text));
		std::vector<uint8_t> body(sizeof(notice) + notice.message_length);
		memcpy(body.data(), &notice, sizeof(notice));
		memcpy(body.data() + sizeof(notice), text, notice.message_length);
		send_message(ipc::MessageType::Error, body.data(), body.size(), nullptr, 0);
		return false;
	}

	log_info("[ipc] helper capture started");
	while (!run.stop_requested) {
		// Poll the socket non-blockingly-ish: frames arrive through
		// the session callbacks on engine threads, and a STOP must
		// interrupt promptly. A short sleep loop keeps things simple
		// and dependency-free.
		ipc::MessageHeader header;
		std::vector<uint8_t> message_payload;
		fd_set read_fds;
		FD_ZERO(&read_fds);
		FD_SET(g_socket, &read_fds);
		timeval timeout = {.tv_sec = 0, .tv_usec = 100 * 1000};
		if (select(g_socket + 1, &read_fds, nullptr, nullptr, &timeout) > 0) {
			if (!recv_message(header, message_payload))
				break; // Client vanished; tear down below.
			const auto type = static_cast<ipc::MessageType>(header.type);
			switch (type) {
			case ipc::MessageType::Ack: {
				std::scoped_lock lock(run.ipc_mutex);
				run.ack_received = true;
				run.ipc_cv.notify_all();
				break;
			}
			case ipc::MessageType::Stop:
			case ipc::MessageType::Shutdown: {
				std::scoped_lock lock(run.ipc_mutex);
				run.stopping = true;
				run.stop_requested = true;
				run.ipc_cv.notify_all();
				break;
			}
			default:
				break;
			}
			if (run.stop_requested)
				break;
		}
	}

	run.session.stop();
	run.stager.release();
	log_info("[ipc] helper capture ended");
	return !run.failed;
}

} // namespace

int main(int argc, char **argv)
{
	long socket_argument = -1;
	for (int i = 1; i < argc; ++i) {
		if (strncmp(argv[i], "--socket=", 9) == 0)
			socket_argument = strtol(argv[i] + 9, nullptr, 10);
	}
	if (socket_argument < 0) {
		fprintf(stderr, "usage: obs-kwin-capture-helper --socket=<fd>\n");
		return 2;
	}
	g_socket = static_cast<int>(socket_argument);

	// Engine logs go to stderr; OBS captures them into its log file when
	// launched from a terminal, and they aid standalone debugging.
	set_log_sink(nullptr);

	signal(SIGPIPE, SIG_IGN);

	ipc::MessageHeader header;
	std::vector<uint8_t> payload;

	if (!send_message(ipc::MessageType::Welcome, nullptr, 0, nullptr, 0))
		return 1;

	log_info("[ipc] helper serving requests");

	for (;;) {
		if (!recv_message(header, payload)) {
			log_info("[ipc] control connection ended; helper exiting");
			break; // EOF or protocol failure.
		}

		switch (static_cast<ipc::MessageType>(header.type)) {
		case ipc::MessageType::Start: {
			auto run = std::make_unique<CaptureRun>();
			const bool clean = run_capture(payload, *run);
			if (!clean) {
				// Error already reported; exit so the client can respawn.
				log_info("[ipc] capture failed; helper exiting");
				return 0;
			}
			log_info("[ipc] capture finished cleanly");
			break;
		}
		case ipc::MessageType::Stop:
			break; // Nothing active.
		case ipc::MessageType::Shutdown:
			log_info("[ipc] shutdown requested; helper exiting");
			return 0;
		default:
			break;
		}
	}

	return 0;
}
