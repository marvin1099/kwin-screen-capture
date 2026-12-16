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
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <optional>
#include <sys/resource.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <memory>
#include <string>
#include <vector>

#include "../engine/capture-session.hpp"
#include "../engine/ipc/frame-memory.hpp"
#include "../engine/ipc/protocol.hpp"
#include "../engine/ipc/start-payload.hpp"
#include "../engine/log.hpp"

namespace {

using namespace obskwin;

constexpr uint32_t kShmRingSlots = 4;

int g_socket = -1;

/// Close descriptors inherited from the multithreaded OBS host. This runs
/// immediately after exec, before the helper starts any threads or opens
/// graphics/Wayland resources, so directory enumeration has no fork-safety
/// or concurrent-open race.
bool sanitize_inherited_descriptors(int keep_fd)
{
	DIR *directory = opendir("/proc/self/fd");
	if (directory) {
		const int directory_fd = dirfd(directory);
		bool read_ok = true;
		for (;;) {
			errno = 0;
			const struct dirent *entry = readdir(directory);
			if (!entry) {
				read_ok = errno == 0;
				break;
			}
			char *end = nullptr;
			errno = 0;
			const long parsed = strtol(entry->d_name, &end, 10);
			if (errno != 0 || end == entry->d_name || *end != '\0' || parsed < 3 ||
			    parsed > std::numeric_limits<int>::max())
				continue;
			const int fd = static_cast<int>(parsed);
			if (fd != keep_fd && fd != directory_fd)
				close(fd);
		}
		closedir(directory);
		return read_ok;
	}

	struct rlimit limit = {};
	if (getrlimit(RLIMIT_NOFILE, &limit) != 0)
		return false;
	rlim_t maximum = limit.rlim_cur;
	if (maximum == RLIM_INFINITY) {
		const long open_max = sysconf(_SC_OPEN_MAX);
		if (open_max <= 0)
			return false;
		maximum = static_cast<rlim_t>(open_max);
	}
	if (maximum <= static_cast<rlim_t>(keep_fd))
		return false;
	for (rlim_t fd = 3; fd < maximum && fd <= static_cast<rlim_t>(std::numeric_limits<int>::max()); ++fd) {
		if (static_cast<int>(fd) != keep_fd)
			close(static_cast<int>(fd));
	}
	return true;
}

/// Send one packet; returns false on dead connection.
bool send_message(ipc::MessageType type, const void *payload, size_t size, const int *fds, uint32_t fd_count)
{
	if (size > ipc::kMaxMessageSize || fd_count > 4 || (size > 0 && !payload) || (fd_count > 0 && !fds))
		return false;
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

	return sendmsg(g_socket, &message, MSG_NOSIGNAL) >= 0;
}

/// Send an error with a human-readable reason attached.
void send_error(const char *text)
{
	ipc::ErrorPayload notice;
	notice.message_length = static_cast<uint16_t>(std::min(strlen(text), ipc::kMaxMessageSize - sizeof(notice)));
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

	alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(4 * sizeof(int))] = {};
	struct msghdr message = {};
	message.msg_iov = &iov;
	message.msg_iovlen = 1;
	message.msg_control = control;
	message.msg_controllen = sizeof(control);

	const ssize_t received = recvmsg(g_socket, &message, MSG_CMSG_CLOEXEC);
	bool unexpected_fds = false;
	for (struct cmsghdr *cmsg = received >= 0 ? CMSG_FIRSTHDR(&message) : nullptr; cmsg;
	     cmsg = CMSG_NXTHDR(&message, cmsg)) {
		if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS || cmsg->cmsg_len < CMSG_LEN(0))
			continue;
		unexpected_fds = true;
		uint8_t *data = reinterpret_cast<uint8_t *>(CMSG_DATA(cmsg));
		const size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (size_t i = 0; i < count; ++i) {
			int fd = -1;
			memcpy(&fd, data + i * sizeof(int), sizeof(int));
			if (fd >= 0)
				close(fd);
		}
	}
	if (received <= 0)
		return false;
	if (unexpected_fds || (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0 ||
	    received < static_cast<ssize_t>(sizeof(ipc::MessageHeader)))
		return false;

	memcpy(&header, buffer, sizeof(header));
	if (header.magic != ipc::kProtocolMagic || header.version != ipc::kProtocolVersion ||
	    header.size != static_cast<uint32_t>(received) - sizeof(header))
		return false;

	payload.assign(header.size, 0);
	if (header.size > 0)
		memcpy(payload.data(), buffer + sizeof(header), header.size);

	return true;
}

/** Shared-memory staging ring for frames that arrive as raw pointers. */
class ShmStager {
public:
	~ShmStager() { release(); }

	bool configure(uint32_t slot_size)
	{
		release();
		if (slot_size == 0 ||
		    static_cast<size_t>(slot_size) > std::numeric_limits<size_t>::max() / kShmRingSlots)
			return false;
		memfd_ = memfd_create("obskwin-shm-ring", MFD_CLOEXEC);
		if (memfd_ < 0)
			return false;
		map_size_ = static_cast<size_t>(kShmRingSlots) * slot_size;
		if (map_size_ > static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
			release();
			return false;
		}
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
	std::optional<uint8_t> stage(const VideoFrameView &view)
	{
		if (!map_ || next_slot_ >= kShmRingSlots)
			return std::nullopt;
		auto *dst = static_cast<uint8_t *>(map_) + static_cast<size_t>(next_slot_) * slot_size_;
		if (!ipc::copy_packed_frame(dst, slot_size_, view))
			return std::nullopt;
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
	uint32_t shm_stride = 0;
	bool format_sent = false;
	uint32_t format_width = 0;
	uint32_t format_height = 0;
	uint32_t format_stride = 0;
	VideoPixelFormat pixel_format = VideoPixelFormat::BGRX;
	uint32_t drm_format = 0;
	uint64_t drm_modifier = 0;
	bool format_is_dmabuf = false;
	std::atomic<bool> stop_requested{false};
	std::atomic<bool> failed{false}; ///< Set by the fatal-error callback.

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

void fail_capture(CaptureRun &run, const char *reason)
{
	send_error(reason);
	{
		std::scoped_lock lock(run.ipc_mutex);
		run.failed.store(true);
		run.stop_requested.store(true);
	}
	run.ipc_cv.notify_all();
}

bool begin_frame_ack(CaptureRun &run)
{
	std::scoped_lock lock(run.ipc_mutex);
	if (run.failed.load() || run.stop_requested.load() || run.stopping)
		return false;
	run.ack_pending = true;
	run.ack_received = false;
	return true;
}

/**
 * Block until the client consumed the frame just sent.
 *
 * Runs on the PipeWire data thread: stalling here is exactly the point -
 * the held buffer stays checked out and KWin's buffer circulation keeps
 * the direct mode's one-at-a-time cadence across the process boundary.
 */
void wait_frame_ack(CaptureRun &run)
{
	bool acked = false;
	bool timed_out = false;
	{
		std::unique_lock<std::mutex> lock(run.ipc_mutex);
		// Deliberately NOT waking on `stopping`: the frame just sent
		// references a buffer we are about to hand back to the
		// compositor. Returning it before the client finished
		// importing is what wedged EGL during teardowns. The client
		// always acknowledges consumed frames - even mid-stop, its
		// reader drains the socket before closing - so waiting here
		// is bounded and safe.
		const bool completed = run.ipc_cv.wait_for(lock, std::chrono::milliseconds(1500),
							   [&run] { return run.ack_received || run.failed.load(); });
		acked = completed && run.ack_received && !run.failed.load();
		timed_out = !completed && !run.failed.load();
		run.ack_pending = false;
		if (acked && run.stopping)
			run.stop_requested.store(true);
	}
	if (timed_out) {
		log_warning("[ipc] client stopped acknowledging frames; ending capture");
		fail_capture(run, "client stopped acknowledging frames");
	}
}

bool send_format(CaptureRun &run, const VideoFrameView &view)
{
	const bool is_dmabuf = view.dmabuf_planes > 0;
	const bool changed = !run.format_sent || run.format_width != view.width || run.format_height != view.height ||
			     run.format_stride != view.stride || run.pixel_format != view.format ||
			     run.drm_format != view.drm_format || run.drm_modifier != view.drm_modifier ||
			     run.format_is_dmabuf != is_dmabuf;
	if (!changed)
		return true;

	ipc::FormatPayload format;
	format.width = view.width;
	format.height = view.height;
	format.pixel_format = static_cast<uint8_t>(view.format);
	format.dmabuf_negotiated = is_dmabuf ? 1 : 0;
	format.drm_format = view.drm_format;
	format.drm_modifier = view.drm_modifier;
	if (!send_message(ipc::MessageType::Format, &format, sizeof(format), nullptr, 0))
		return false;

	run.format_sent = true;
	run.format_width = view.width;
	run.format_height = view.height;
	run.format_stride = view.stride;
	run.pixel_format = view.format;
	run.drm_format = view.drm_format;
	run.drm_modifier = view.drm_modifier;
	run.format_is_dmabuf = is_dmabuf;
	return true;
}

void forward_frame(CaptureRun &run, const VideoFrameView &view)
{
	if (run.stop_requested.load() || run.failed.load())
		return;

	size_t required_size = 0;
	const bool is_dmabuf = view.dmabuf_planes > 0;
	if (!ipc::packed_frame_storage_size(view.width, view.height, is_dmabuf ? view.dmabuf_strides[0] : view.stride,
					    &required_size) ||
	    required_size > ipc::kMaxFrameStorageSize ||
	    (!is_dmabuf && required_size > std::numeric_limits<uint32_t>::max()) ||
	    (is_dmabuf && (view.dmabuf_planes != 1 || view.dmabuf_fds[0] < 0))) {
		fail_capture(run, "invalid shared-memory frame geometry");
		return;
	}

	const bool needs_pool = !is_dmabuf && (!run.shm_active || required_size != run.stager.slot_size() ||
					       view.stride != run.shm_stride);
	if (needs_pool && !run.stager.configure(static_cast<uint32_t>(required_size))) {
		fail_capture(run, "failed to create the shared memory ring");
		return;
	}

	if (!send_format(run, view)) {
		fail_capture(run, "failed to send the negotiated frame format");
		return;
	}

	if (is_dmabuf) {
		run.stager.release();
		run.shm_active = false;
		run.shm_stride = 0;
	} else if (needs_pool) {
		run.shm_active = true;
		run.shm_stride = view.stride;
		ipc::ShmPoolPayload pool;
		pool.slot_count = kShmRingSlots;
		pool.slot_size = run.stager.slot_size();
		pool.stride = view.stride;
		const int memfd = run.stager.memfd();
		if (!send_message(ipc::MessageType::ShmPool, &pool, sizeof(pool), &memfd, 1)) {
			fail_capture(run, "failed to send the shared memory ring");
			return;
		}
		log_info("[ipc] helper stages cpu frames through a %u-slot ring", kShmRingSlots);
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
			if (fds[p] < 0) {
				for (uint32_t q = 0; q < count; ++q)
					close(fds[q]);
				fail_capture(run, "failed to duplicate a DMA-BUF plane");
				return;
			}
			frame.dmabuf_strides[p] = view.dmabuf_strides[p];
			frame.dmabuf_offsets[p] = view.dmabuf_offsets[p];
			count = p + 1;
		}
		frame.plane_count = static_cast<uint8_t>(count);
		if (!begin_frame_ack(run)) {
			for (uint32_t p = 0; p < count; ++p)
				close(fds[p]);
			return;
		}
		if (!send_message(ipc::MessageType::Frame, &frame, sizeof(frame), fds, count)) {
			for (uint32_t p = 0; p < count; ++p)
				close(fds[p]);
			fail_capture(run, "failed to send a DMA-BUF frame");
			return;
		}
		for (uint32_t p = 0; p < count; ++p)
			close(fds[p]);
		wait_frame_ack(run);
	} else if (run.shm_active) {
		frame.is_dmabuf = 0;
		const auto slot = run.stager.stage(view);
		if (!slot) {
			fail_capture(run, "shared-memory frame did not fit its ring slot");
			return;
		}
		frame.shm_slot = *slot;
		if (!begin_frame_ack(run))
			return;
		if (!send_message(ipc::MessageType::Frame, &frame, sizeof(frame), nullptr, 0)) {
			fail_capture(run, "failed to send a shared-memory frame");
			return;
		}
		wait_frame_ack(run);
	}
}

/** Execute one capture described by @p payload; true while it ran cleanly. */
bool run_capture(const std::vector<uint8_t> &payload, CaptureRun &run)
{
	std::string parse_error;
	const auto settings = ipc::decode_start_payload(payload, &parse_error);
	if (!settings) {
		send_error(parse_error.c_str());
		return false;
	}

	std::string error;
	const bool ok = run.session.start(
		*settings, [&run](const VideoFrameView &view) { forward_frame(run, view); },
		[&run](const std::string &message) {
			log_warning("[ipc] capture error in helper: %s", message.c_str());
			fail_capture(run, message.c_str());
		},
		&error);

	if (!ok) {
		send_error(error.empty() ? "capture could not be started" : error.c_str());
		return false;
	}

	log_info("[ipc] helper capture started");
	bool control_lost = false;
	while (!run.stop_requested.load()) {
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
		const int ready = select(g_socket + 1, &read_fds, nullptr, nullptr, &timeout);
		if (ready < 0 && errno != EINTR) {
			control_lost = true;
			break;
		}
		if (ready > 0) {
			if (!recv_message(header, message_payload))
				control_lost = true;
			if (control_lost)
				break; // Client vanished or sent a malformed packet.
			const auto type = static_cast<ipc::MessageType>(header.type);
			switch (type) {
			case ipc::MessageType::Ack: {
				if (header.size != 0)
					return false;
				std::scoped_lock lock(run.ipc_mutex);
				if (run.ack_pending) {
					run.ack_received = true;
					run.ack_pending = false;
					if (run.stopping)
						run.stop_requested.store(true);
				}
				run.ipc_cv.notify_all();
				break;
			}
			case ipc::MessageType::Stop:
			case ipc::MessageType::Shutdown: {
				if (header.size != 0)
					return false;
				std::scoped_lock lock(run.ipc_mutex);
				run.stopping = true;
				if (!run.ack_pending)
					run.stop_requested.store(true);
				run.ipc_cv.notify_all();
				break;
			}
			default:
				control_lost = true;
				break;
			}
			if (control_lost)
				break;
			if (run.stop_requested.load())
				break;
		}
	}

	run.session.stop();
	run.stager.release();
	log_info("[ipc] helper capture ended");
	return !run.failed.load() && !control_lost;
}

} // namespace

int main(int argc, char **argv)
{
	long socket_argument = -1;
	for (int i = 1; i < argc; ++i) {
		if (strncmp(argv[i], "--socket=", 9) == 0) {
			char *end = nullptr;
			errno = 0;
			socket_argument = strtol(argv[i] + 9, &end, 10);
			if (errno != 0 || end == argv[i] + 9 || (end && *end != '\0'))
				socket_argument = -1;
		}
	}
	// The parent passes one end of a freshly created socketpair; anything
	// below 3 would collide with the standard streams and any invalid
	// descriptor means the spawn contract is broken.
	if (socket_argument < 3 || socket_argument > std::numeric_limits<int>::max() ||
	    fcntl(static_cast<int>(socket_argument), F_GETFD) == -1) {
		fprintf(stderr, "usage: obs-kwin-capture-helper --socket=<fd>\n");
		return 2;
	}
	g_socket = static_cast<int>(socket_argument);
	if (!sanitize_inherited_descriptors(g_socket)) {
		fprintf(stderr, "failed to sanitize inherited file descriptors\n");
		return 1;
	}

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
			if (header.size != 0)
				return 1;
			break; // Nothing active.
		case ipc::MessageType::Shutdown:
			if (header.size != 0)
				return 1;
			log_info("[ipc] shutdown requested; helper exiting");
			return 0;
		default:
			return 1;
		}
	}

	return 0;
}
