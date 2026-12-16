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

#include "consumer.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <optional>
#include <sys/mman.h>
#include <vector>

#include "../ipc/frame-memory.hpp"
#include "../log.hpp"

extern "C" {
#include <pipewire/pipewire.h>
#include <spa/buffer/buffer.h>
#include <spa/buffer/meta.h>
#include <spa/param/video/format-utils.h>
#include <spa/support/system.h>
#include <spa/utils/result.h>
}

namespace obskwin {

namespace {

/// Stack budget for SPA POD builders during negotiation; must absorb five
/// format objects each carrying potentially long modifier enumerations.
constexpr size_t kPodBufferSize = 8192;

/// Translate an SPA raw video format into our pixel enum.
std::optional<VideoPixelFormat> translate_format(uint32_t spa_format)
{
	switch (spa_format) {
	case SPA_VIDEO_FORMAT_BGRx:
		return VideoPixelFormat::BGRX;
	case SPA_VIDEO_FORMAT_BGRA:
		return VideoPixelFormat::BGRA;
	case SPA_VIDEO_FORMAT_RGBA:
		return VideoPixelFormat::RGBA;
	case SPA_VIDEO_FORMAT_xRGB_210LE:
		return VideoPixelFormat::XRGB210;
	case SPA_VIDEO_FORMAT_xBGR_210LE:
		return VideoPixelFormat::XBGR210;
	default:
		return std::nullopt;
	}
}

uint32_t translate_to_drm_fourcc(VideoPixelFormat format)
{
	switch (format) {
	case VideoPixelFormat::BGRX:
		return kDrmFormatXrgb8888;
	case VideoPixelFormat::BGRA:
		return kDrmFormatArgb8888;
	case VideoPixelFormat::RGBA:
		return kDrmFormatAbgr8888;
	case VideoPixelFormat::XRGB210:
		return kDrmFormatXrgb2101010;
	case VideoPixelFormat::XBGR210:
		return kDrmFormatXbgr2101010;
	}
	return 0;
}

const char *format_name(VideoPixelFormat format)
{
	switch (format) {
	case VideoPixelFormat::BGRX:
		return "BGRX";
	case VideoPixelFormat::BGRA:
		return "BGRA";
	case VideoPixelFormat::RGBA:
		return "RGBA";
	case VideoPixelFormat::XRGB210:
		return "XRGB210";
	case VideoPixelFormat::XBGR210:
		return "XBGR210";
	}
	return "?";
}

uint64_t now_monotonic_ns()
{
	struct timespec ts = {};
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/**
 * libpipewire requires process-wide initialization before any other call.
 *
 * Deliberately never paired with pw_deinit(): initialization is refcounted
 * and the hosting application (OBS itself uses PipeWire for its portal
 * capture) may hold independent references.
 */
void ensure_pipewire_initialized()
{
	static std::once_flag once;
	std::call_once(once, []() { pw_init(nullptr, nullptr); });
}

} // namespace

/**
 * @brief Internal state of a PipeWireConsumer instance.
 *
 * All PipeWire objects are created and destroyed while the thread loop is
 * stopped or from its own thread; the delivery mutex only guards the
 * callback slots so receivers may synchronously call stop().
 */
struct PipeWireConsumer::Impl {
	// PipeWire object graph.
	struct pw_thread_loop *loop = nullptr;
	struct pw_context *context = nullptr;
	struct pw_core *core = nullptr;
	struct pw_stream *stream = nullptr;
	spa_hook stream_hooks = {};
	pw_stream_events stream_events = {};

	// External event integration (e.g. the Wayland fd on our loop).
	spa_source *external_source = nullptr;
	int external_fd = -1;
	std::function<bool(std::string *)> external_dispatch;

	// Negotiated stream state, only touched on the loop thread.
	uint32_t width = 0;
	uint32_t height = 0;
	VideoPixelFormat format = VideoPixelFormat::BGRX;
	// DMA-BUF negotiation result; dmabuf_negotiated is only true when the
	// compositor accepted a format object carrying modifier candidates.
	bool dmabuf_negotiated = false;
	uint32_t drm_format = 0;
	uint64_t drm_modifier = kDrmModifierInvalid;

	// Newest dequeued buffer, held until the next process cycle so frames
	// can be handed upstream without any staging copy. Returned while its
	// pool is live; discarded if either endpoint terminates the stream.
	struct pw_buffer *held_buffer = nullptr;
	// A disconnected PipeWire stream may already have reclaimed its buffers.
	// Never queue held_buffer after the state has left paused/streaming.
	bool buffer_pool_available = false;
	// A compositor-side stream close can precede PipeWire's unconnected state.
	// Keep the pool invalidated once either event loop reports a fatal end.
	bool stream_terminated = false;

	// Diagnostics.
	uint64_t delivered_frames = 0;
	uint64_t empty_polls = 0;

	// Delivery plumbing.
	std::mutex delivery_mutex;
	FrameCallback on_frame;
	FormatCallback on_format;
	ErrorCallback on_error;
	bool error_reported = false;

	void store_callbacks(FrameCallback frame_cb, FormatCallback format_cb, ErrorCallback error_cb)
	{
		std::scoped_lock lock(delivery_mutex);
		on_frame = std::move(frame_cb);
		on_format = std::move(format_cb);
		on_error = std::move(error_cb);
		error_reported = false;
	}

	void clear_callbacks()
	{
		std::scoped_lock lock(delivery_mutex);
		on_frame = nullptr;
		on_format = nullptr;
		on_error = nullptr;
	}

	/// Return the held buffer only while its pool is live. Must run with the
	/// loop lock held.
	void recycle_held_buffer()
	{
		if (!held_buffer)
			return;
		if (stream && buffer_pool_available)
			pw_stream_queue_buffer(stream, held_buffer);
		held_buffer = nullptr;
	}

	void report_error(std::string message)
	{
		ErrorCallback local;
		{
			std::scoped_lock lock(delivery_mutex);
			if (error_reported || !on_error)
				return;
			error_reported = true;
			local = on_error;
		}
		local(message);
	}

	void deliver_frame(const VideoFrameView &view)
	{
		FrameCallback local;
		{
			std::scoped_lock lock(delivery_mutex);
			local = on_frame;
		}
		if (local)
			local(view);
	}

	void deliver_format(uint32_t frame_width, uint32_t frame_height)
	{
		FormatCallback local;
		{
			std::scoped_lock lock(delivery_mutex);
			local = on_format;
		}
		if (local)
			local(frame_width, frame_height);
	}

	/// Release all PipeWire resources. Requires that the loop thread has
	/// been stopped beforehand so no events can fire during destruction.
	void teardown()
	{
		if (loop) {
			pw_thread_loop_stop(loop);

			if (external_source) {
				pw_loop_destroy_source(pw_thread_loop_get_loop(loop), external_source);
				external_source = nullptr;
			}

			if (stream)
				pw_stream_destroy(stream);
			if (core)
				pw_core_disconnect(core);
			if (context)
				pw_context_destroy(context);
			pw_thread_loop_destroy(loop);
		}

		stream = nullptr;
		core = nullptr;
		context = nullptr;
		loop = nullptr;
		held_buffer = nullptr;
		buffer_pool_available = false;
	}

	static void state_changed(void *data, enum pw_stream_state old, enum pw_stream_state state,
				  const char *error_message);
	static void param_changed(void *data, uint32_t id, const struct spa_pod *param);
	static void process(void *data);
	static void external_fd_ready(void *data, int fd, uint32_t mask);
};

void PipeWireConsumer::Impl::state_changed(void *data, enum pw_stream_state old, enum pw_stream_state state,
					   const char *error_message)
{
	auto *self = static_cast<Impl *>(data);
	log_info("[pipewire] stream state: %s", pw_stream_state_as_string(state));

	switch (state) {
	case PW_STREAM_STATE_ERROR:
	case PW_STREAM_STATE_UNCONNECTED:
		// PipeWire may reclaim buffers before the owner thread handles the
		// error callback. Drop the pointer rather than returning stale memory.
		self->stream_terminated = true;
		self->buffer_pool_available = false;
		self->held_buffer = nullptr;
		self->report_error(state == PW_STREAM_STATE_ERROR
					   ? (error_message ? error_message : "unknown PipeWire error")
					   : "PipeWire stream became unconnected");
		break;
	default:
		self->buffer_pool_available = !self->stream_terminated &&
					      (state == PW_STREAM_STATE_PAUSED || state == PW_STREAM_STATE_STREAMING);
		if (old == PW_STREAM_STATE_STREAMING && state == PW_STREAM_STATE_PAUSED) {
			// A window resize makes KWin pause the stream, renegotiate the
			// frame dimensions, then resume it. Return our last borrowed
			// buffer and flush any older frames still queued with the
			// previous geometry before the new format is applied.
			self->recycle_held_buffer();
			if (self->stream && pw_stream_flush(self->stream, false) < 0)
				log_warning("[pipewire] failed to flush frames after stream pause");
		}
		break;
	}
}

void PipeWireConsumer::Impl::param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
	auto *self = static_cast<Impl *>(data);

	if (param == nullptr || id != SPA_PARAM_Format)
		return;

	uint32_t media_type = 0, media_subtype = 0;
	if (spa_format_parse(param, &media_type, &media_subtype) < 0 || media_type != SPA_MEDIA_TYPE_video ||
	    media_subtype != SPA_MEDIA_SUBTYPE_raw) {
		log_error("[pipewire] negotiated non-video format");
		self->report_error("non-video format negotiated");
		return;
	}

	struct spa_video_info_raw info = {};
	if (spa_format_video_raw_parse(param, &info) < 0) {
		log_error("[pipewire] failed to parse negotiated video format");
		self->report_error("unparseable video format");
		return;
	}

	const auto negotiated = translate_format(info.format);
	if (!negotiated.has_value()) {
		log_error("[pipewire] unsupported pixel format %u", info.format);
		self->report_error("unsupported pixel format negotiated");
		return;
	}

	if (info.size.width == 0 || info.size.height == 0 || info.size.width > ipc::kMaxFrameDimension ||
	    info.size.height > ipc::kMaxFrameDimension ||
	    static_cast<uint64_t>(info.size.width) * info.size.height * 4 > ipc::kMaxFrameStorageSize) {
		self->report_error("compositor offered an invalid or oversized frame size");
		return;
	}

	const uint32_t drm_format = translate_to_drm_fourcc(*negotiated);
	const bool dmabuf_negotiated = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier) != nullptr;
	const uint64_t drm_modifier = dmabuf_negotiated ? info.modifier : kDrmModifierInvalid;
	const bool size_changed = self->width != info.size.width || self->height != info.size.height;
	if (self->width != info.size.width || self->height != info.size.height || self->format != *negotiated ||
	    self->drm_format != drm_format || self->dmabuf_negotiated != dmabuf_negotiated ||
	    self->drm_modifier != drm_modifier) {
		// Never re-present a buffer negotiated for the previous size/format
		// using this new metadata. PipeWire replaces the pool as we answer
		// the format negotiation below.
		self->held_buffer = nullptr;
	}
	self->width = info.size.width;
	self->height = info.size.height;
	self->format = *negotiated;
	self->drm_format = drm_format;
	self->dmabuf_negotiated = dmabuf_negotiated;
	self->drm_modifier = drm_modifier;

	if (self->dmabuf_negotiated) {
		log_info("[pipewire] format %s, %ux%u, framerate %d/%d, dmabuf modifier 0x%llx",
			 format_name(self->format), self->width, self->height, info.framerate.num, info.framerate.denom,
			 (unsigned long long)self->drm_modifier);
	} else {
		log_info("[pipewire] format %s, %ux%u, framerate %d/%d, shared memory only", format_name(self->format),
			 self->width, self->height, info.framerate.num, info.framerate.denom);
	}

	// Accept both shared-memory representations; PipeWire commonly chooses a
	// memfd even though the same pool can expose a direct pointer. DMA-BUF is
	// enabled only when the compositor fixed a modifier-bearing format.
	uint32_t buffer_types = (1u << SPA_DATA_MemPtr) | (1u << SPA_DATA_MemFd);
	if (self->dmabuf_negotiated)
		buffer_types |= 1u << SPA_DATA_DmaBuf;

	std::array<uint8_t, kPodBufferSize> pod_buffer;
	struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_buffer.data(), pod_buffer.size());
	const struct spa_pod *params[2];
	params[0] = static_cast<const struct spa_pod *>(spa_pod_builder_add_object(
		&builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_dataType,
		SPA_POD_Int(buffer_types), SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(3, 2, 4)));
	params[1] = static_cast<const struct spa_pod *>(spa_pod_builder_add_object(
		&builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
		SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header))));
	pw_stream_update_params(self->stream, params, 2);
	if (size_changed)
		self->deliver_format(self->width, self->height);
}

void PipeWireConsumer::Impl::process(void *data)
{
	auto *self = static_cast<Impl *>(data);

	// Drain the queue, keeping only the newest buffer: compositor updates
	// can arrive faster than consumers process them. The previous newest
	// buffer is only recycled here, so the delivered frame's memory stays
	// valid for exactly one cycle without any copy.
	struct pw_buffer *latest = nullptr;
	while (struct pw_buffer *candidate = pw_stream_dequeue_buffer(self->stream)) {
		if (latest)
			pw_stream_queue_buffer(self->stream, latest);
		latest = candidate;
	}

	if (latest) {
		if (self->held_buffer)
			pw_stream_queue_buffer(self->stream, self->held_buffer);
		self->held_buffer = latest;
	}
	if (!self->held_buffer) {
		if (self->empty_polls++ == 0)
			log_warning("[pipewire] process fired but no buffer was queued");
		return;
	}

	const struct spa_buffer &buffer = *self->held_buffer->buffer;
	if (buffer.n_datas < 1) {
		pw_stream_queue_buffer(self->stream, self->held_buffer);
		self->held_buffer = nullptr;
		if (self->empty_polls++ == 0)
			log_warning("[pipewire] frame without data planes");
		return;
	}
	const struct spa_data &plane = buffer.datas[0];

	VideoFrameView view;
	view.width = self->width;
	view.height = self->height;
	view.format = self->format;
	view.drm_format = self->drm_format;
	view.drm_modifier = self->drm_modifier;
	view.timestamp_ns = now_monotonic_ns();

	struct ScopedMapping {
		void *address = MAP_FAILED;
		size_t length = 0;

		~ScopedMapping()
		{
			if (address != MAP_FAILED)
				munmap(address, length);
		}
	} mapping;

	if (plane.type == SPA_DATA_DmaBuf) {
		// The negotiated formats are packed, single-plane DRM layouts.
		const uint32_t planes = buffer.n_datas;
		bool usable = planes == 1;
		for (uint32_t p = 0; p < planes; ++p) {
			const struct spa_data &part = buffer.datas[p];
			size_t frame_bytes = 0;
			if (p >= 4 || part.fd < 0 || !part.chunk || part.chunk->stride <= 0 ||
			    part.chunk->offset > part.maxsize || part.chunk->size > part.maxsize - part.chunk->offset ||
			    !ipc::packed_frame_storage_size(self->width, self->height,
							    static_cast<uint32_t>(part.chunk->stride), &frame_bytes) ||
			    frame_bytes > ipc::kMaxFrameStorageSize || part.chunk->size < frame_bytes ||
			    part.chunk->size > ipc::kMaxFrameStorageSize ||
			    static_cast<uint64_t>(part.chunk->stride) < static_cast<uint64_t>(self->width) * 4 ||
			    (part.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) != 0) {
				usable = false;
				break;
			}
			view.dmabuf_fds[p] = part.fd;
			view.dmabuf_strides[p] = static_cast<uint32_t>(part.chunk->stride);
			view.dmabuf_offsets[p] = part.chunk->offset;
		}
		if (!usable) {
			pw_stream_queue_buffer(self->stream, self->held_buffer);
			self->held_buffer = nullptr;
			if (self->empty_polls++ == 0)
				log_warning("[pipewire] unusable dmabuf frame");
			return;
		}
		view.dmabuf_planes = planes;
	} else if (plane.type == SPA_DATA_MemPtr || plane.type == SPA_DATA_MemFd) {
		size_t frame_bytes = 0;
		if (!plane.chunk || plane.chunk->stride <= 0 || plane.chunk->size == 0 || plane.maxsize == 0 ||
		    plane.chunk->offset > plane.maxsize || plane.chunk->size > plane.maxsize - plane.chunk->offset ||
		    !ipc::packed_frame_storage_size(self->width, self->height,
						    static_cast<uint32_t>(plane.chunk->stride), &frame_bytes) ||
		    frame_bytes > ipc::kMaxFrameStorageSize || plane.chunk->size < frame_bytes ||
		    static_cast<uint64_t>(plane.chunk->stride) < static_cast<uint64_t>(self->width) * 4 ||
		    (plane.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) != 0 ||
		    plane.chunk->size > ipc::kMaxFrameStorageSize) {
			pw_stream_queue_buffer(self->stream, self->held_buffer);
			self->held_buffer = nullptr;
			if (self->empty_polls++ == 0)
				log_warning("[pipewire] buffer unusable: data=%p stride=%d size=%u type=%u", plane.data,
					    plane.chunk ? plane.chunk->stride : 0, plane.chunk ? plane.chunk->size : 0,
					    plane.type);
			return;
		}

		void *memory = plane.data;
		if (!memory && plane.type == SPA_DATA_MemFd && plane.fd >= 0) {
			mapping.length = plane.maxsize;
			mapping.address =
				mmap(nullptr, mapping.length, PROT_READ, MAP_SHARED, plane.fd, plane.mapoffset);
			if (mapping.address == MAP_FAILED) {
				pw_stream_queue_buffer(self->stream, self->held_buffer);
				self->held_buffer = nullptr;
				if (self->empty_polls++ == 0)
					log_warning("[pipewire] failed to map memfd frame (size %u, offset %u)",
						    plane.maxsize, plane.mapoffset);
				return;
			}
			memory = mapping.address;
		}
		if (!memory) {
			pw_stream_queue_buffer(self->stream, self->held_buffer);
			self->held_buffer = nullptr;
			if (self->empty_polls++ == 0)
				log_warning("[pipewire] shared-memory frame has no mapped data");
			return;
		}

		view.data = static_cast<uint8_t *>(memory) + plane.chunk->offset;
		view.stride = static_cast<uint32_t>(plane.chunk->stride);
	} else {
		pw_stream_queue_buffer(self->stream, self->held_buffer);
		self->held_buffer = nullptr;
		if (self->empty_polls++ == 0)
			log_warning("[pipewire] unsupported PipeWire memory type %u", plane.type);
		return;
	}

	if (self->delivered_frames++ == 0)
		log_info("[pipewire] first frame: %ux%u stride=%u type=%u planes=%u modifier=0x%llx", view.width,
			 view.height, view.stride, plane.type, view.dmabuf_planes,
			 (unsigned long long)view.drm_modifier);

	self->deliver_frame(view);
}

void PipeWireConsumer::Impl::external_fd_ready(void *data, int fd, uint32_t mask)
{
	(void)fd;
	auto *self = static_cast<Impl *>(data);

	if (mask & SPA_IO_IN) {
		std::string error;
		if (self->external_dispatch && !self->external_dispatch(&error)) {
			log_warning("[pipewire] Wayland event pump failed: %s",
				    error.empty() ? "unknown" : error.c_str());
			self->stream_terminated = true;
			self->buffer_pool_available = false;
			self->held_buffer = nullptr;
			self->report_error(error.empty() ? "Wayland event pump failed" : error);
		}
	}
	if (mask & (SPA_IO_ERR | SPA_IO_HUP)) {
		self->report_error("Wayland socket closed unexpectedly");
	}
}

PipeWireConsumer::PipeWireConsumer() : impl_(std::make_unique<Impl>()) {}

PipeWireConsumer::~PipeWireConsumer()
{
	stop();
}

bool PipeWireConsumer::start(uint32_t node_id, uint64_t object_serial, const StreamFormatCapabilities &caps,
			     const ExternalEventSource &external, FrameCallback on_frame, FormatCallback on_format,
			     ErrorCallback on_error, std::string *error_out)
{
	ensure_pipewire_initialized();

	const auto fail = [this, &error_out](std::string reason) {
		if (error_out)
			*error_out = reason;
		log_error("[pipewire] start failed: %s", reason.c_str());
		impl_->clear_callbacks();
		impl_->teardown();
		return false;
	};

	impl_->store_callbacks(std::move(on_frame), std::move(on_format), std::move(on_error));
	impl_->external_fd = external.fd;
	impl_->external_dispatch = external.dispatch;
	impl_->stream_terminated = false;
	impl_->buffer_pool_available = false;
	impl_->held_buffer = nullptr;

	impl_->loop = pw_thread_loop_new("obskwin-pipewire", nullptr);
	if (!impl_->loop)
		return fail("pw_thread_loop_new failed");
	if (pw_thread_loop_start(impl_->loop) != 0)
		return fail("failed to start PipeWire loop thread");

	bool ok = true;
	std::string reason;

	pw_thread_loop_lock(impl_->loop);

	impl_->context = pw_context_new(pw_thread_loop_get_loop(impl_->loop), nullptr, 0);
	if (!impl_->context) {
		reason = "pw_context_new failed";
		ok = false;
	}

	if (ok) {
		impl_->core = pw_context_connect(impl_->context, nullptr, 0);
		if (!impl_->core) {
			reason = "cannot connect to the PipeWire server";
			ok = false;
		}
	}

	if (ok) {
		struct pw_properties *props = pw_properties_new(nullptr, nullptr);
		pw_properties_set(props, PW_KEY_MEDIA_TYPE, "Video");
		pw_properties_set(props, PW_KEY_MEDIA_CATEGORY, "Capture");
		pw_properties_set(props, PW_KEY_MEDIA_ROLE, "Screen");
		if (object_serial != 0) {
			// Prefer the stable object serial (protocol v6+) over
			// the volatile node id as the connection target.
			char serial_text[32];
			snprintf(serial_text, sizeof(serial_text), "%llu", (unsigned long long)object_serial);
			pw_properties_set(props, PW_KEY_TARGET_OBJECT, serial_text);
		}
		impl_->stream = pw_stream_new(impl_->core, "obs-kwin-capture", props);
		if (!impl_->stream) {
			reason = "pw_stream_new failed";
			ok = false;
		}
	}

	if (ok) {
		auto &events = impl_->stream_events;
		events.version = PW_VERSION_STREAM_EVENTS;
		events.state_changed = Impl::state_changed;
		events.param_changed = Impl::param_changed;
		events.process = Impl::process;
		pw_stream_add_listener(impl_->stream, &impl_->stream_hooks, &events, impl_.get());

		// Offer one EnumFormat object per pixel layout, in preference
		// order: KWin's native BGRx first. Formats with a non-empty
		// modifier list carry a modifier enumeration so the compositor
		// may allocate GPU buffers we can import; the others fall back
		// to shared memory.
		// 10-bit layouts lead the offer: on an HDR-enabled output
		// KWin accepts the first matching format and would otherwise
		// downconvert to 8-bit. On SDR outputs nothing matches the
		// 10-bit objects and negotiation falls through.
		const std::vector<uint64_t> *modifier_lists[5] = {
			caps.allow_dmabuf ? &caps.xrgb210_modifiers : nullptr,
			caps.allow_dmabuf ? &caps.xbgr210_modifiers : nullptr,
			caps.allow_dmabuf ? &caps.bgrx_modifiers : nullptr,
			caps.allow_dmabuf ? &caps.bgra_modifiers : nullptr,
			caps.allow_dmabuf ? &caps.rgba_modifiers : nullptr,
		};
		const uint32_t spa_formats[5] = {SPA_VIDEO_FORMAT_xRGB_210LE, SPA_VIDEO_FORMAT_xBGR_210LE,
						 SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBA};
		std::array<uint8_t, kPodBufferSize> pod_buffer;
		struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_buffer.data(), pod_buffer.size());

		// The SPA vararg collector expects POINTERS for fraction
		// values ("F" case reads struct spa_fraction *), while the
		// SPA_POD_CHOICE_RANGE_Fraction convenience macro passes them
		// by value - dereferencing the packed bits crashes. Pass the
		// raw format string with addresses instead (verified against
		// the installed libspa).
		const struct spa_fraction framerate_default = SPA_FRACTION(0, 1);
		const struct spa_fraction framerate_min = SPA_FRACTION(0, 1);
		const struct spa_fraction framerate_max = SPA_FRACTION(INT32_MAX, 1);

		const struct spa_pod *params[5];
		uint32_t n_params = 0;
		for (uint32_t i = 0; i < 5; ++i) {
			struct spa_pod_frame format_frame;
			spa_pod_builder_push_object(&builder, &format_frame, SPA_TYPE_OBJECT_Format,
						    SPA_PARAM_EnumFormat);
			spa_pod_builder_add(&builder, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
					    SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), 0);
			spa_pod_builder_add(&builder, SPA_FORMAT_VIDEO_format, SPA_POD_Id(spa_formats[i]), 0);

			const std::vector<uint64_t> *modifiers = modifier_lists[i];
			if (modifiers && !modifiers->empty()) {
				// Modifier enumeration built manually: choice
				// header first, preferred value, then every
				// accepted layout (DRM_FORMAT_MOD_INVALID
				// stands for "implicit layout acceptable").
				spa_pod_builder_prop(&builder, SPA_FORMAT_VIDEO_modifier,
						     SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
				struct spa_pod_frame modifier_frame;
				spa_pod_builder_push_choice(&builder, &modifier_frame, SPA_CHOICE_Enum, 0);
				// Choice convention: first child is the
				// preferred/default value.
				spa_pod_builder_long(&builder, static_cast<int64_t>((*modifiers)[0]));
				for (uint64_t modifier : *modifiers)
					spa_pod_builder_long(&builder, static_cast<int64_t>(modifier));
				spa_pod_builder_pop(&builder, &modifier_frame);
			}

			spa_pod_builder_add(&builder, SPA_FORMAT_VIDEO_framerate, "?rF", 3, &framerate_default,
					    &framerate_min, &framerate_max, 0);
			params[n_params++] =
				static_cast<const struct spa_pod *>(spa_pod_builder_pop(&builder, &format_frame));
		}

		constexpr enum pw_stream_flags flags =
			static_cast<enum pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS);

		const uint32_t target = object_serial != 0 ? PW_ID_ANY : node_id;
		if (pw_stream_connect(impl_->stream, PW_DIRECTION_INPUT, target, flags, params, n_params) != 0) {
			reason = "pw_stream_connect failed";
			ok = false;
		}
	}

	// Integrate the Wayland fd so KWin events are dispatched on this thread
	// while frames flow through the same loop - no second capture thread.
	// pw_loop_add_io allocates the source internally; a stack-allocated
	// spa_source passed to pw_loop_add_source is rejected by the epoll
	// backend (add_source expects loop-owned bookkeeping).
	if (ok && impl_->external_fd >= 0 && impl_->external_dispatch) {
		impl_->external_source = pw_loop_add_io(pw_thread_loop_get_loop(impl_->loop), impl_->external_fd,
							SPA_IO_IN, false, Impl::external_fd_ready, impl_.get());
		if (impl_->external_source) {
			log_info("[pipewire] wayland fd %d integrated into pipewire loop", impl_->external_fd);
		} else {
			reason = "failed to register Wayland event source";
			ok = false;
		}
	}

	pw_thread_loop_unlock(impl_->loop);

	if (!ok)
		return fail(reason);

	log_info("[pipewire] consumer started for node %u (serial %llu)", node_id, (unsigned long long)object_serial);
	return true;
}

void PipeWireConsumer::stop()
{
	impl_->clear_callbacks();
	if (impl_->loop) {
		pw_thread_loop_lock(impl_->loop);
		impl_->recycle_held_buffer();
		pw_thread_loop_unlock(impl_->loop);
	}
	impl_->teardown();
}

} // namespace obskwin
