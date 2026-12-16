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

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "helper-client.hpp"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <poll.h>
#include <spawn.h>
#include <system_error>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "../log.hpp"
#include "frame-memory.hpp"
#include "protocol.hpp"
#include "start-payload.hpp"

extern char **environ;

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

	~ReceivedMessage() { close_fds(); }

	ReceivedMessage() = default;
	ReceivedMessage(const ReceivedMessage &) = delete;
	ReceivedMessage &operator=(const ReceivedMessage &) = delete;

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

struct ScopedFdArray {
	int *fds = nullptr;
	uint32_t count = 0;

	~ScopedFdArray()
	{
		for (uint32_t i = 0; i < count; ++i) {
			if (fds[i] >= 0)
				::close(fds[i]);
		}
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

bool decode_format_payload(const ReceivedMessage &message, FormatPayload *format_out)
{
	if (message.header.size != sizeof(FormatPayload) || message.fd_count != 0)
		return false;
	FormatPayload format;
	memcpy(&format, message.payload.data(), sizeof(format));
	if (format.width == 0 || format.height == 0 || format.width > 32768 || format.height > 32768 ||
	    format.pixel_format > static_cast<uint8_t>(VideoPixelFormat::XBGR210) || format.dmabuf_negotiated > 1 ||
	    format.reserved[0] != 0 || format.reserved[1] != 0)
		return false;
	const auto mapped = map_drm_format(format.drm_format);
	if (!mapped || static_cast<uint8_t>(*mapped) != format.pixel_format)
		return false;
	*format_out = format;
	return true;
}

bool decode_error_payload(const ReceivedMessage &message, std::string &text)
{
	if (message.fd_count != 0)
		return false;
	if (message.header.size == 0) {
		text = "helper reported an error";
		return true;
	}
	if (message.header.size < sizeof(ErrorPayload))
		return false;

	ErrorPayload payload;
	memcpy(&payload, message.payload.data(), sizeof(payload));
	const size_t available = message.header.size - sizeof(payload);
	if (payload.message_length != available)
		return false;
	text.assign(reinterpret_cast<const char *>(message.payload.data()) + sizeof(payload), payload.message_length);
	return true;
}

/// Blocking receive with optional timeout; false on EOF/error/timeout.
bool recv_message(int socket_fd, ReceivedMessage &out, bool use_timeout, uint32_t timeout_ms, std::string *error_out)
{
	out.close_fds();
	out.header = {};
	out.payload.clear();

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
	// Own received descriptors before validating packet bytes; every reject
	// path must close SCM_RIGHTS that the kernel already installed.
	for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&message); cmsg; cmsg = CMSG_NXTHDR(&message, cmsg)) {
		if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS || cmsg->cmsg_len < CMSG_LEN(0))
			continue;
		const uint8_t *data = reinterpret_cast<const uint8_t *>(CMSG_DATA(cmsg));
		const size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (size_t i = 0; i < count; ++i) {
			int fd = -1;
			memcpy(&fd, data + i * sizeof(int), sizeof(int));
			if (out.fd_count < 4)
				out.fds[out.fd_count++] = fd;
			else if (fd >= 0)
				::close(fd);
		}
	}
	if (received < 0) {
		out.close_fds();
		if (error_out)
			*error_out = "socket receive failed: " + errno_text();
		return false;
	}
	if (received == 0) {
		out.close_fds();
		if (error_out)
			*error_out = "helper closed the connection";
		return false;
	}
	if ((message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) != 0 ||
	    static_cast<size_t>(received) < sizeof(MessageHeader)) {
		out.close_fds();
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

	return true;
}

} // namespace

struct HelperClient::Impl {
	int socket_fd = -1;
	pid_t child_pid = -1;
	std::thread reader;
	std::atomic<bool> reader_done{true};

	FrameCallback on_frame;
	ErrorCallback on_error;
	bool error_reported = false;

	~Impl()
	{
		if (socket_fd >= 0)
			::close(socket_fd);
	}

	// Shared memory ring for CPU frames. Owned through a shared pointer
	// behind an atomic: the reader keeps its copy alive across frame
	// dispatch, so stop() can drop the client's reference without ever
	// unmapping memory a detached reader may still touch.
	std::atomic<std::shared_ptr<const ShmMapping>> shm;

	bool send_message(MessageType type, const void *payload, size_t size, const int *fds, uint32_t fd_count,
			  std::string *error_out)
	{
		if (size > kMaxMessageSize || fd_count > 4 || (size > 0 && !payload) || (fd_count > 0 && !fds)) {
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

		if (sendmsg(socket_fd, &message, MSG_NOSIGNAL) < 0) {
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
	struct ReaderDoneGuard {
		std::atomic<bool> &done;
		~ReaderDoneGuard() { done.store(true, std::memory_order_release); }
	} reader_done_guard{reader_done};

	for (;;) {
		ReceivedMessage received;
		std::string error;
		if (!recv_message(socket_fd, received, false, 0, &error)) {
			report_error(error.empty() ? "helper connection lost" : error);
			return;
		}

		switch (static_cast<MessageType>(received.header.type)) {
		case MessageType::Frame: {
			const auto reject_frame = [this](const char *reason) {
				send_message(MessageType::Ack, nullptr, 0, nullptr, 0, nullptr);
				report_error(reason);
			};
			if (received.header.size != sizeof(FramePayload)) {
				reject_frame("helper sent a malformed frame message");
				return;
			}
			FramePayload frame;
			memcpy(&frame, received.payload.data(), sizeof(frame));
			if (frame.is_dmabuf > 1 || frame.reserved != 0 || frame.width == 0 || frame.height == 0 ||
			    frame.width > 32768 || frame.height > 32768) {
				reject_frame("helper sent invalid frame geometry");
				return;
			}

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
				if (!mapped || frame.plane_count != 1 || received.fd_count != frame.plane_count) {
					log_warning("[ipc] helper sent an unknown dmabuf layout 0x%08x",
						    view.drm_format);
					reject_frame("helper sent an invalid DMA-BUF frame");
					return;
				}
				view.format = *mapped;

				const uint32_t planes = frame.plane_count;
				size_t frame_size = 0;
				if (!packed_frame_storage_size(view.width, view.height, frame.dmabuf_strides[0],
							       &frame_size) ||
				    frame_size > kMaxFrameStorageSize) {
					reject_frame("helper sent invalid DMA-BUF frame geometry");
					return;
				}
				for (uint32_t p = 0; p < planes; ++p) {
					if (frame.dmabuf_strides[p] == 0) {
						reject_frame("helper sent an invalid DMA-BUF stride");
						return;
					}
				}
				for (uint32_t p = 0; p < planes; ++p) {
					view.dmabuf_fds[p] = received.fds[p];
					received.fds[p] = -1; // Ownership moved into the view.
					view.dmabuf_strides[p] = frame.dmabuf_strides[p];
					view.dmabuf_offsets[p] = frame.dmabuf_offsets[p];
				}
				view.dmabuf_planes = planes;
				received.close_fds(); // Any unclaimed leftovers.
				ScopedFdArray frame_fds{view.dmabuf_fds, planes};

				if (local)
					local(view);
			} else {
				if (frame.plane_count != 0 || received.fd_count != 0) {
					reject_frame("helper attached DMA-BUFs to a shared-memory frame");
					return;
				}
				const auto mapping = shm.load();
				if (!mapping || frame.shm_slot >= mapping->slot_count) {
					reject_frame("helper sent a frame without a valid shared memory pool");
					return;
				}
				const auto mapped = map_drm_format(view.drm_format);
				if (!mapped) {
					log_warning("[ipc] helper sent an unknown shm layout 0x%08x", view.drm_format);
					reject_frame("helper sent an unknown pixel format");
					return;
				}
				view.format = *mapped;
				size_t frame_size = 0;
				if (!packed_frame_storage_size(view.width, view.height, frame.stride, &frame_size) ||
				    frame_size > kMaxFrameStorageSize || frame_size != mapping->slot_size ||
				    frame.stride != mapping->stride) {
					log_warning("[ipc] helper frame exceeds shared memory slot bounds");
					reject_frame("helper frame exceeds shared memory slot bounds");
					return;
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
			if (received.header.size != sizeof(ShmPoolPayload) || received.fd_count != 1) {
				report_error("helper sent a malformed shared memory pool");
				return;
			}
			ShmPoolPayload pool;
			memcpy(&pool, received.payload.data(), sizeof(pool));

			auto mapping = std::make_shared<ShmMapping>();
			mapping->memfd = received.fds[0];
			received.fds[0] = -1;
			received.close_fds();

			if (pool.slot_count == 0 || pool.slot_count > 4 || pool.slot_size == 0 ||
			    pool.slot_size > kMaxFrameStorageSize || pool.stride == 0 || pool.slot_size < pool.stride ||
			    pool.slot_size % pool.stride != 0 ||
			    static_cast<size_t>(pool.slot_count) >
				    std::numeric_limits<size_t>::max() / pool.slot_size) {
				log_warning("[ipc] rejecting malformed shared memory pool geometry");
				report_error("helper sent invalid shared memory pool geometry");
				return;
			}
			mapping->map_size = static_cast<size_t>(pool.slot_count) * pool.slot_size;

			// The peer sizes its memfd to exactly this layout.
			// Verify before mapping: touching pages past EOF would
			// raise SIGBUS, and a zero-sized request is invalid.
			struct stat st = {};
			if (fstat(mapping->memfd, &st) != 0 || st.st_size < 0 ||
			    static_cast<uint64_t>(st.st_size) < static_cast<uint64_t>(mapping->map_size)) {
				log_warning("[ipc] rejecting malformed or undersized shared memory pool");
				report_error("helper sent an undersized shared memory pool");
				return;
			}

			mapping->map = mmap(nullptr, mapping->map_size, PROT_READ, MAP_SHARED, mapping->memfd, 0);
			if (mapping->map == MAP_FAILED) {
				mapping->map = nullptr;
				log_warning("[ipc] failed to map shared memory ring");
				report_error("failed to map helper shared memory ring");
				return;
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
			std::string text;
			if (!decode_error_payload(received, text)) {
				report_error("helper sent a malformed error message");
				return;
			}
			log_warning("[ipc] helper error: %s", text.c_str());
			report_error(text);
			return;
		}
		case MessageType::Format: {
			FormatPayload format;
			if (!decode_format_payload(received, &format)) {
				report_error("helper sent a malformed format description");
				return;
			}
			break;
		}
		case MessageType::Welcome:
			report_error("helper sent an unexpected welcome message");
			return;
		default:
			report_error("helper sent an unknown message type");
			return;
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
	impl_ = std::make_shared<Impl>();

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

	// Use posix_spawn rather than running C++ or libc code in a forked
	// child of multithreaded OBS. The helper receives one dedicated socket;
	// it closes every other inherited descriptor immediately at startup.
	const int child_fd = pair[1];
	const int child_target_fd = child_fd == 3 ? 4 : 3;
	posix_spawn_file_actions_t actions;
	int spawn_error = posix_spawn_file_actions_init(&actions);
	if (spawn_error != 0) {
		close(pair[0]);
		close(pair[1]);
		return fail(std::string("cannot initialize helper spawn actions: ") + strerror(spawn_error));
	}
	spawn_error = posix_spawn_file_actions_addclose(&actions, pair[0]);
	if (spawn_error == 0)
		spawn_error = posix_spawn_file_actions_adddup2(&actions, child_fd, child_target_fd);
	if (spawn_error != 0) {
		posix_spawn_file_actions_destroy(&actions);
		close(pair[0]);
		close(pair[1]);
		return fail(std::string("cannot configure helper spawn actions: ") + strerror(spawn_error));
	}

	char fd_argument[32];
	snprintf(fd_argument, sizeof(fd_argument), "--socket=%d", child_target_fd);
	char *const argv[] = {const_cast<char *>(binary->c_str()), fd_argument, nullptr};
	pid_t pid = -1;
	spawn_error = posix_spawn(&pid, binary->c_str(), &actions, nullptr, argv, environ);
	posix_spawn_file_actions_destroy(&actions);
	if (spawn_error != 0) {
		close(pair[0]);
		close(pair[1]);
		return fail(std::string("posix_spawn failed: ") + strerror(spawn_error));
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
	}
	// The reader thread must not exist yet: it would compete with the
	// blocking handshake below for the handshake packets.

	// ---- Handshake ----
	ReceivedMessage reply;
	std::string receive_error;
	if (!recv_message(impl_->socket_fd, reply, true, kHandshakeTimeoutMs, &receive_error))
		return fail(receive_error);
	if (static_cast<MessageType>(reply.header.type) != MessageType::Welcome || reply.header.size != 0 ||
	    reply.fd_count != 0)
		return fail("unexpected first message from helper");
	log_info("[ipc] helper %d greeted", static_cast<int>(pid));

	// ---- Start request ----
	std::vector<uint8_t> payload;
	std::string send_error;
	if (!encode_start_payload(settings, payload, &send_error))
		return fail(send_error);
	if (!impl_->send_message(MessageType::Start, payload.data(), payload.size(), nullptr, 0, &send_error))
		return fail(send_error);

	// ---- Format reply (SHM pools arrive through the reader thread) ----
	reply.close_fds();
	reply.header = {};
	reply.payload.clear();
	receive_error.clear();
	if (!recv_message(impl_->socket_fd, reply, true, kHandshakeTimeoutMs, &receive_error))
		return fail(receive_error);
	if (static_cast<MessageType>(reply.header.type) == MessageType::Error) {
		if (reply.fd_count != 0)
			return fail("helper attached file descriptors to its error response");
		std::string text;
		if (!decode_error_payload(reply, text))
			return fail("helper sent a malformed error response");
		return fail(text);
	}
	FormatPayload format;
	if (static_cast<MessageType>(reply.header.type) != MessageType::Format ||
	    !decode_format_payload(reply, &format))
		return fail("helper sent no format description");

	// Handshake complete - now frames (and any late errors) flow through
	// the dedicated reader thread.
	impl_->reader_done.store(false, std::memory_order_release);
	try {
		impl_->reader = std::thread([impl = impl_]() { impl->read_loop(); });
	} catch (const std::system_error &exception) {
		impl_->reader_done.store(true, std::memory_order_release);
		return fail(std::string("could not start helper frame reader: ") + exception.what());
	}

	const std::string target_name =
		settings.capture_window
			? (!settings.window.title.empty() ? settings.window.title : settings.window.app_id)
			: settings.output_name;
	log_info("[ipc] helper %d capturing '%s'", static_cast<int>(impl_->child_pid), target_name.c_str());
	return true;
}

void HelperClient::stop()
{
	if (!impl_)
		return;

	auto impl = std::move(impl_);
	const int socket_fd = impl->socket_fd;
	bool child_exited = false;

	if (socket_fd >= 0) {
		// Keep the reader as the socket's sole receiver: it must consume
		// pending frames and ACK them before the helper can return its held
		// PipeWire buffer and exit.
		impl->send_message(MessageType::Stop, nullptr, 0, nullptr, 0, nullptr);
		impl->send_message(MessageType::Shutdown, nullptr, 0, nullptr, 0, nullptr);
	}

	if (impl->child_pid > 0) {
		int status = 0;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (std::chrono::steady_clock::now() < deadline) {
			const pid_t done = waitpid(impl->child_pid, &status, WNOHANG);
			if (done == impl->child_pid) {
				child_exited = true;
				break;
			}
			if (done < 0) {
				if (errno == EINTR)
					continue;
				child_exited = errno == ECHILD;
				break;
			}
			usleep(20 * 1000);
		}
		if (!child_exited) {
			// A non-responsive helper must not hang OBS shutdown forever.
			// Only signal a PID that waitpid has not already reaped.
			if (kill(impl->child_pid, SIGKILL) < 0 && errno != ESRCH)
				log_warning("[ipc] failed to terminate helper %d", static_cast<int>(impl->child_pid));
			const auto kill_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
			while (std::chrono::steady_clock::now() < kill_deadline) {
				const pid_t done = waitpid(impl->child_pid, &status, WNOHANG);
				if (done == impl->child_pid || (done < 0 && errno == ECHILD)) {
					child_exited = true;
					break;
				}
				if (done < 0 && errno != EINTR)
					break;
				usleep(20 * 1000);
			}
			if (!child_exited) {
				// Reap asynchronously if the kernel has not completed
				// SIGKILL yet (for example, while a driver call unwinds).
				const pid_t child = impl->child_pid;
				try {
					std::thread([child]() {
						int child_status = 0;
						while (waitpid(child, &child_status, 0) < 0 && errno == EINTR) {
						}
					}).detach();
				} catch (const std::system_error &) {
					log_warning("[ipc] could not start the helper reaper thread");
				}
			}
		}
		impl->child_pid = -1;
	}

	if (!child_exited && socket_fd >= 0)
		shutdown(socket_fd, SHUT_RDWR);

	bool reader_detached = false;
	if (impl->reader.joinable()) {
		const auto reader_deadline =
			std::chrono::steady_clock::now() +
			(child_exited ? std::chrono::milliseconds(1000) : std::chrono::milliseconds(100));
		while (!impl->reader_done.load(std::memory_order_acquire) &&
		       std::chrono::steady_clock::now() < reader_deadline)
			usleep(10 * 1000);
		if (impl->reader_done.load(std::memory_order_acquire)) {
			impl->reader.join();
		} else {
			// Keep the socket and Impl alive through the reader's shared
			// ownership. Source callbacks are separately lifetime-gated.
			log_warning("[ipc] helper reader did not stop in time; detaching it");
			impl->reader.detach();
			reader_detached = true;
		}
	}

	// Drop our reference to the shm ring; a detached reader keeps its
	// own copy alive until it exits, so nothing it touches can dangle.
	impl->shm.store(nullptr);

	if (!reader_detached && impl->socket_fd >= 0) {
		close(impl->socket_fd);
		impl->socket_fd = -1;
	}

	std::scoped_lock lock(impl->state_mutex);
	impl->on_frame = nullptr;
	impl->on_error = nullptr;
	impl->error_reported = false;
}

} // namespace obskwin::ipc
