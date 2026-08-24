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

#include "helper-client.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <optional>
#include <poll.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "../log.hpp"
#include "protocol.hpp"

namespace obskwin::ipc {

namespace {

/// Socket receive timeout during handshake/start phases; the streaming
/// phase blocks without timeout and relies on shutdown() to unblock.
constexpr int kHandshakeTimeoutMs = 8000;

std::string errno_text()
{
	return std::string(strerror(errno));
}

/**
 * Absolute directory containing the module that hosts this code - the
 * plugin .so when running inside OBS. The helper executable is installed
 * next to it.
 */
std::optional<std::filesystem::path> helper_binary_path()
{
	Dl_info info = {};
	if (dladdr(reinterpret_cast<void *>(&helper_binary_path), &info) == 0 || !info.dli_fname)
		return std::nullopt;
	std::error_code ec;
	auto dir = std::filesystem::canonical(info.dli_fname, ec);
	if (ec)
		return std::nullopt;
	return dir.parent_path() / "obs-kwin-capture-helper";
}

/**
 * One received message: payload bytes plus any SCM_RIGHTS descriptors.
 * Owned fds are released by close_fds() on scope exit unless claimed.
 */
struct ReceivedMessage {
	MessageHeader header = {};
	std::vector<uint8_t> payload;
	int fds[4] = {-1, -1, -1, -1};
	uint32_t fd_count = 0;

	void close_fds()
	{
		for (uint32_t i = 0; i < fd_count; ++i) {
			if (fds[i] >= 0)
				::close(fds[i]);
			fds[i] = -1;
		}
		fd_count = 0;
	}
};

/// Shared-memory ring holding CPU frames staged by the helper.
struct ShmMapping {
	int memfd = -1;
	void *map = nullptr;
	size_t map_size = 0;
	uint32_t slot_count = 0;
	uint32_t slot_size = 0;
	uint32_t stride = 0;

	~ShmMapping()
	{
		if (map)
			munmap(map, map_size);
		if (memfd >= 0)
			::close(memfd);
	}
};

/**
 * Translate a DRM fourcc into our pixel enum; nullopt for anything the
 * protocol does not define.
 */
std::optional<VideoPixelFormat> map_drm_format(uint32_t fourcc)
{
	switch (fourcc) {
	case kDrmFormatXrgb8888:
		return VideoPixelFormat::BGRX;
	case kDrmFormatArgb8888:
		return VideoPixelFormat::BGRA;
	case kDrmFormatAbgr8888:
		return VideoPixelFormat::RGBA;
	case kDrmFormatXrgb2101010:
		return VideoPixelFormat::XRGB210;
	case kDrmFormatXbgr2101010:
		return VideoPixelFormat::XBGR210;
	}
	return std::nullopt;
}

/// Blocking receive with optional timeout; false on EOF/error/timeout.
bool recv_message(int socket_fd, ReceivedMessage &out, bool use_timeout, uint32_t timeout_ms, std::string *error_out)
{
	if (use_timeout) {
		struct pollfd pfd = {.fd = socket_fd, .events = POLLIN, .revents = 0};
		const int ready = poll(&pfd, 1, static_cast<int>(timeout_ms));
		if (ready == 0) {
			if (error_out)
				*error_out = "helper did not answer in time";
			return false;
		}
		if (ready < 0) {
			if (error_out)
				*error_out = "socket poll failed: " + errno_text();
			return false;
		}
	}

	std::vector<uint8_t> control(CMSG_SPACE(4 * sizeof(int)));
	// SOCK_SEQPACKET keeps message boundaries: header and payload arrive
	// together in one recvmsg as long as our buffers cover the packet.
	uint8_t buffer[sizeof(MessageHeader) + kMaxMessageSize];
	struct iovec iov = {buffer, sizeof(buffer)};

	struct msghdr message = {};
	message.msg_iov = &iov;
	message.msg_iovlen = 1;
	message.msg_control = control.data();
	message.msg_controllen = control.size();

	const ssize_t received = recvmsg(socket_fd, &message, MSG_CMSG_CLOEXEC);
	if (received < 0) {
		if (error_out)
			*error_out = "socket receive failed: " + errno_text();
		return false;
	}
	if (received == 0) {
		if (error_out)
			*error_out = "helper closed the connection";
		return false;
	}
	if ((message.msg_flags & MSG_TRUNC) != 0 || static_cast<size_t>(received) < sizeof(MessageHeader)) {
		if (error_out)
			*error_out = "malformed or incompatible message from helper";
		return false;
	}

	memcpy(&out.header, buffer, sizeof(MessageHeader));
	if (out.header.magic != kProtocolMagic || out.header.version != kProtocolVersion ||
	    out.header.size != static_cast<uint32_t>(received) - sizeof(MessageHeader)) {
		out.close_fds();
		if (error_out)
			*error_out = "malformed or incompatible message from helper";
		return false;
	}

	out.payload.assign(out.header.size, 0);
	if (out.header.size > 0)
		memcpy(out.payload.data(), buffer + sizeof(MessageHeader), out.header.size);

	// Collect ancillary descriptors; anything beyond our fixed capacity
	// is closed immediately - the kernel duplicated them into our table
	// on receive, so ignoring them would leak.
	for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&message); cmsg; cmsg = CMSG_NXTHDR(&message, cmsg)) {
		if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS)
			continue;
		const uint8_t *data = reinterpret_cast<const uint8_t *>(CMSG_DATA(cmsg));
		const size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (size_t i = 0; i < count; ++i) {
			int fd = -1;
			memcpy(&fd, data + i * sizeof(int), sizeof(int));
			if (out.fd_count < 4)
				out.fds[out.fd_count++] = fd;
			else if (fd >= 0)
				close(fd);
		}
	}

	return true;
}

} // namespace

struct HelperClient::Impl {
	int socket_fd = -1;
	pid_t child_pid = -1;
	std::thread reader;

	FrameCallback on_frame;
	ErrorCallback on_error;
	bool error_reported = false;
	bool running = false;

	// Shared memory ring for CPU frames. Owned through a shared pointer
	// behind an atomic: the reader keeps its copy alive across frame
	// dispatch, so stop() can drop the client's reference without ever
	// unmapping memory a detached reader may still touch.
	std::atomic<std::shared_ptr<const ShmMapping>> shm;

	bool send_message(MessageType type, const void *payload, size_t size, const int *fds, uint32_t fd_count,
			  std::string *error_out)
	{
		if (size > kMaxMessageSize || fd_count > 4) {
			if (error_out)
				*error_out = "message exceeds protocol limits";
			return false;
		}
		MessageHeader header;
		header.type = static_cast<uint32_t>(type);
		header.size = static_cast<uint32_t>(size);

		uint8_t buffer[sizeof(MessageHeader) + kMaxMessageSize];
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

		if (sendmsg(socket_fd, &message, 0) < 0) {
			if (error_out)
				*error_out = "socket send failed: " + errno_text();
			return false;
		}
		return true;
	}

	void report_error(const std::string &message)
	{
		log_warning("[ipc] connection error: %s", message.c_str());
		ErrorCallback local;
		{
			std::scoped_lock lock(state_mutex);
			if (error_reported || !on_error)
				return;
			error_reported = true;
			local = on_error;
		}
		local(message);
	}

	std::mutex state_mutex;

	/// Reader loop: forwards frames until the socket dies or stop() runs.
	void read_loop();
};

void HelperClient::Impl::read_loop()
{
	for (;;) {
		ReceivedMessage received;
		std::string error;
		if (!recv_message(socket_fd, received, false, 0, &error)) {
			report_error(error.empty() ? "helper connection lost" : error);
			return;
		}

		switch (static_cast<MessageType>(received.header.type)) {
		case MessageType::Frame: {
			if (received.header.size < sizeof(FramePayload))
				break;
			FramePayload frame;
			memcpy(&frame, received.payload.data(), sizeof(frame));

			VideoFrameView view;
			view.timestamp_ns = frame.timestamp_ns;
			view.width = frame.width;
			view.height = frame.height;
			view.drm_format = frame.drm_format;
			view.drm_modifier = frame.drm_modifier;

			FrameCallback local;
			{
				std::scoped_lock lock(state_mutex);
				local = on_frame;
			}

			if (frame.is_dmabuf) {
				// The DRM fourcc identifies the pixel layout;
				// FramePayload stays compact by not repeating
				// the enum sent in FORMAT.
				const auto mapped = map_drm_format(view.drm_format);
				if (!mapped) {
					log_warning("[ipc] helper sent an unknown dmabuf layout 0x%08x",
						    view.drm_format);
					received.close_fds();
					report_error("helper sent an unknown pixel format");
					return;
				}
				view.format = *mapped;

				const uint32_t planes = std::min<uint32_t>(frame.plane_count, 4);
				if (static_cast<uint32_t>(received.fd_count) < planes) {
					log_warning("[ipc] helper sent fewer plane fds than declared");
					received.close_fds();
					break;
				}
				for (uint32_t p = 0; p < planes; ++p) {
					view.dmabuf_fds[p] = received.fds[p];
					received.fds[p] = -1; // Ownership moved into the view.
					view.dmabuf_strides[p] = frame.dmabuf_strides[p];
					view.dmabuf_offsets[p] = frame.dmabuf_offsets[p];
				}
				view.dmabuf_planes = planes;
				received.close_fds(); // Any unclaimed leftovers.

				if (local)
					local(view);
				// The import duplicates what it needs internally;
				// our handles are closed after the callback.
				for (uint32_t p = 0; p < planes; ++p) {
					if (view.dmabuf_fds[p] >= 0)
						::close(view.dmabuf_fds[p]);
				}
			} else {
				const auto mapping = shm.load();
				if (!mapping || frame.shm_slot >= mapping->slot_count)
					break;
				const auto mapped = map_drm_format(view.drm_format);
				if (!mapped) {
					log_warning("[ipc] helper sent an unknown shm layout 0x%08x", view.drm_format);
					report_error("helper sent an unknown pixel format");
					return;
				}
				view.format = *mapped;
				// Reject declarations that would read past this
				// slot; acknowledge so the producer's pacing can
				// continue with the next frame.
				if (frame.stride == 0 || view.height == 0 ||
				    static_cast<uint64_t>(frame.stride) * view.height > mapping->slot_size) {
					log_warning("[ipc] helper frame exceeds shared memory slot bounds");
					send_message(MessageType::Ack, nullptr, 0, nullptr, 0, nullptr);
					break;
				}
				view.stride = frame.stride;
				view.data = static_cast<uint8_t *>(mapping->map) +
					    static_cast<size_t>(frame.shm_slot) * mapping->slot_size;
				if (local)
					local(view);
			}
			// Release the producer's buffer only after our pixels
			// are safely in a texture; this keeps one buffer in
			// flight and the compositor's circulation flowing.
			send_message(MessageType::Ack, nullptr, 0, nullptr, 0, nullptr);
			break;
		}
		case MessageType::ShmPool: {
			if (received.header.size < sizeof(ShmPoolPayload) || received.fd_count < 1) {
				received.close_fds();
				break;
			}
			ShmPoolPayload pool;
			memcpy(&pool, received.payload.data(), sizeof(pool));

			auto mapping = std::make_shared<ShmMapping>();
			mapping->memfd = received.fds[0];
			received.fds[0] = -1;
			received.close_fds();

			mapping->map_size = static_cast<size_t>(pool.slot_count) * pool.slot_size;

			// The peer sizes its memfd to exactly this layout.
			// Verify before mapping: touching pages past EOF would
			// raise SIGBUS, and a zero-sized request is invalid.
			struct stat st = {};
			if (pool.slot_count == 0 || pool.slot_size == 0 || fstat(mapping->memfd, &st) != 0 ||
			    static_cast<uint64_t>(st.st_size) < static_cast<uint64_t>(mapping->map_size)) {
				log_warning("[ipc] rejecting malformed or undersized shared memory pool");
				break;
			}

			mapping->map = mmap(nullptr, mapping->map_size, PROT_READ, MAP_SHARED, mapping->memfd, 0);
			if (mapping->map == MAP_FAILED) {
				log_warning("[ipc] failed to map shared memory ring");
				break;
			}
			mapping->slot_count = pool.slot_count;
			mapping->slot_size = pool.slot_size;
			mapping->stride = pool.stride;
			// Swap in the new ring; any previous one is unmapped
			// once the reader has finished with it.
			shm.store(std::shared_ptr<const ShmMapping>(std::move(mapping)));
			break;
		}
		case MessageType::Error: {
			std::string text("helper reported an error");
			if (received.header.size >= sizeof(ErrorPayload)) {
				ErrorPayload payload;
				memcpy(&payload, received.payload.data(), sizeof(payload));
				const size_t offset = sizeof(payload);
				const size_t available =
					std::min<size_t>(payload.message_length, received.header.size - offset);
				text.assign(reinterpret_cast<const char *>(received.payload.data()) + offset,
					    available);
			}
			log_warning("[ipc] helper error: %s", text.c_str());
			report_error(text);
			return;
		}
		case MessageType::Welcome:
		case MessageType::Format:
			// Handshake messages are consumed by start(); late
			// copies are ignored.
			break;
		default:
			break;
		}
	}
}

HelperClient::HelperClient() : impl_(std::make_shared<Impl>()) {}

HelperClient::~HelperClient()
{
	stop();
}

bool HelperClient::start(const CaptureSettings &settings, FrameCallback on_frame, ErrorCallback on_error,
			 std::string *error_out)
{
	const auto fail = [this, &error_out](std::string reason) {
		if (error_out)
			*error_out = reason;
		log_error("[ipc] start failed: %s", reason.c_str());
		stop();
		return false;
	};

	stop();

	const auto binary = helper_binary_path();
	if (!binary.has_value())
		return fail("cannot locate obs-kwin-capture-helper next to the plugin");
	std::error_code path_error;
	if (!std::filesystem::exists(*binary, path_error) || path_error)
		return fail("obs-kwin-capture-helper is not installed next to the plugin");
	log_info("[ipc] launching %s", binary->c_str());

	// Bidirectional seqpacket pair; the child keeps one end.
	int pair[2] = {-1, -1};
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0)
		return fail("socketpair failed: " + errno_text());

	// The child's end must survive exec: drop CLOEXEC after fork (the
	// parent's end keeps it).
	int child_fd = pair[1];

	pid_t pid = fork();
	if (pid < 0) {
		const std::string reason = "fork failed: " + errno_text();
		close(pair[0]);
		close(pair[1]);
		return fail(reason);
	}

	if (pid == 0) {
		// Child: sanitize inherited state and exec the helper.
		//
		// Deliberately NO PR_SET_PDEATHSIG here: it fires when the
		// forking THREAD exits, which happens routinely right after
		// the start attempt commits. Orphan detection instead rides
		// on the socket - when OBS dies, its end closes and the
		// helper's control read fails, ending the process.

#ifdef __linux__
		// Move the socket out of the way, then drop every other
		// inherited descriptor: the helper must not keep references
		// to OBS's Wayland, PipeWire, or GPU handles after exec.
		const int transferred = fcntl(child_fd, F_DUPFD, 3);
		if (transferred >= 0) {
			close(child_fd);
			child_fd = transferred;
			close_range(3, static_cast<unsigned int>(transferred) - 1, 0);
			close_range(static_cast<unsigned int>(transferred) + 1, ~0U, 0);
		}
#endif

		const int flags = fcntl(child_fd, F_GETFD);
		if (flags >= 0)
			fcntl(child_fd, F_SETFD, flags & ~FD_CLOEXEC);

		char fd_argument[32];
		snprintf(fd_argument, sizeof(fd_argument), "--socket=%d", child_fd);
		char argument_0[512];
		strncpy(argument_0, binary->c_str(), sizeof(argument_0) - 1);
		argument_0[sizeof(argument_0) - 1] = '\0';

		char *const argv[] = {argument_0, fd_argument, nullptr};
		execv(binary->c_str(), argv);
		_exit(127);
	}

	close(pair[1]);
	impl_->socket_fd = pair[0];
	impl_->child_pid = pid;
	log_info("[ipc] spawned helper process %d", static_cast<int>(pid));

	{
		std::scoped_lock lock(impl_->state_mutex);
		impl_->on_frame = std::move(on_frame);
		impl_->on_error = std::move(on_error);
		impl_->error_reported = false;
		impl_->running = true;
	}
	// The reader thread must not exist yet: it would compete with the
	// blocking handshake below for the handshake packets.

	// ---- Handshake ----
	ReceivedMessage reply;
	if (!recv_message(impl_->socket_fd, reply, true, kHandshakeTimeoutMs, error_out))
		return fail(*error_out);
	if (static_cast<MessageType>(reply.header.type) != MessageType::Welcome)
		return fail("unexpected first message from helper");
	log_info("[ipc] helper %d greeted", static_cast<int>(pid));

	// ---- Start request ----
	std::vector<uint8_t> payload(sizeof(StartPayload));
	StartPayload request;
	request.cursor_embedded = settings.cursor == CursorMode::Embedded ? 1 : 0;
	request.allow_dmabuf = settings.allow_dmabuf ? 1 : 0;
	request.output_name_length = static_cast<uint32_t>(settings.output_name.size());

	payload.resize(sizeof(request) + settings.output_name.size());
	memcpy(payload.data(), &request, sizeof(request));
	if (!settings.output_name.empty())
		memcpy(payload.data() + sizeof(request), settings.output_name.data(), settings.output_name.size());

	const auto append_modifiers = [&payload](const std::vector<uint64_t> &modifiers) {
		uint32_t count = static_cast<uint32_t>(modifiers.size());
		size_t at = payload.size();
		payload.resize(at + sizeof(count) + modifiers.size() * sizeof(uint64_t));
		memcpy(payload.data() + at, &count, sizeof(count));
		at += sizeof(count);
		if (!modifiers.empty())
			memcpy(payload.data() + at, modifiers.data(), modifiers.size() * sizeof(uint64_t));
	};
	append_modifiers(settings.bgrx_modifiers);
	append_modifiers(settings.bgra_modifiers);
	append_modifiers(settings.rgba_modifiers);
	append_modifiers(settings.xrgb210_modifiers);
	append_modifiers(settings.xbgr210_modifiers);

	if (!impl_->send_message(MessageType::Start, payload.data(), payload.size(), nullptr, 0, error_out))
		return fail(*error_out);

	// ---- Format reply (SHM pools arrive through the reader thread) ----
	reply = ReceivedMessage{};
	if (!recv_message(impl_->socket_fd, reply, true, kHandshakeTimeoutMs, error_out))
		return fail(*error_out);
	if (static_cast<MessageType>(reply.header.type) == MessageType::Error) {
		std::string text("helper refused the capture");
		if (reply.header.size >= sizeof(ErrorPayload)) {
			ErrorPayload payload;
			memcpy(&payload, reply.payload.data(), sizeof(payload));
			const size_t available =
				std::min<size_t>(payload.message_length, reply.header.size - sizeof(payload));
			text.assign(reinterpret_cast<const char *>(reply.payload.data()) + sizeof(payload), available);
		}
		return fail(text);
	}
	if (static_cast<MessageType>(reply.header.type) != MessageType::Format ||
	    reply.header.size < sizeof(FormatPayload))
		return fail("helper sent no format description");

	// Handshake complete - now frames (and any late errors) flow through
	// the dedicated reader thread.
	impl_->reader = std::thread([impl = impl_]() { impl->read_loop(); });

	log_info("[ipc] helper %d capturing '%s'", static_cast<int>(impl_->child_pid), settings.output_name.c_str());
	return true;
}

void HelperClient::stop()
{
	if (!impl_)
		return;

	const int socket_fd = impl_->socket_fd;
	bool drained = false;

	if (socket_fd >= 0) {
		// Ask the helper to end the capture and exit. Waiting for its
		// EOF lets it drain PipeWire and return held buffers BEFORE we
		// tear anything down; killing early can leave an import stuck
		// on a buffer whose producer just vanished.
		impl_->send_message(MessageType::Stop, nullptr, 0, nullptr, 0, nullptr);
		impl_->send_message(MessageType::Shutdown, nullptr, 0, nullptr, 0, nullptr);

		constexpr auto kDrainTimeout = std::chrono::milliseconds(3000);
		const auto deadline = std::chrono::steady_clock::now() + kDrainTimeout;
		struct pollfd pfd = {.fd = socket_fd, .events = POLLIN, .revents = 0};
		while (std::chrono::steady_clock::now() < deadline) {
			const int ready = poll(&pfd, 1, 50);
			if (ready < 0) {
				if (errno == EINTR)
					continue;
				break;
			}
			if (ready > 0) {
				char sink[64];
				const ssize_t n = recv(socket_fd, sink, sizeof(sink), MSG_DONTWAIT);
				if (n == 0) {
					drained = true;
					break;
				}
				continue; // Stray bytes; keep waiting for EOF.
			}
		}
		shutdown(socket_fd, SHUT_RDWR); // Unblock the reader regardless.
	}

	if (impl_->reader.joinable()) {
		if (drained) {
			impl_->reader.join();
		} else {
			// The reader may be parked inside a driver call that
			// never returns; joining would hang the host. Detach
			// instead - shared ownership keeps its state valid,
			// and cleared callbacks make it harmless.
			log_warning("[ipc] helper did not drain in time; detaching reader");
			impl_->reader.detach();
		}
	}

	if (impl_->child_pid > 0) {
		int status = 0;
		// Grace period, then force.
		for (int attempt = 0; attempt < 50; ++attempt) {
			const pid_t done = waitpid(impl_->child_pid, &status, WNOHANG);
			if (done == impl_->child_pid || done < 0)
				break;
			usleep(20 * 1000);
		}
		kill(impl_->child_pid, SIGKILL);
		waitpid(impl_->child_pid, &status, 0);
		impl_->child_pid = -1;
	}

	// Drop our reference to the shm ring; a detached reader keeps its
	// own copy alive until it exits, so nothing it touches can dangle.
	impl_->shm.store(nullptr);

	if (impl_->socket_fd >= 0) {
		close(impl_->socket_fd);
		impl_->socket_fd = -1;
	}

	std::scoped_lock lock(impl_->state_mutex);
	impl_->on_frame = nullptr;
	impl_->on_error = nullptr;
	impl_->error_reported = false;
	impl_->running = false;
}

} // namespace obskwin::ipc
