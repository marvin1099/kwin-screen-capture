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

#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <optional>
#include <vector>

#include "../log.hpp"

extern "C" {
#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/video/format-utils.h>
#include <spa/support/system.h>
#include <spa/utils/result.h>
}

namespace obskwin {

namespace {

/// Stack budget for SPA POD builders during negotiation.
constexpr size_t kPodBufferSize = 1024;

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
	default:
		return std::nullopt;
	}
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

	// Newest dequeued buffer, held until the next process cycle so frames
	// can be handed upstream without any staging copy. Returned to the
	// stream before teardown.
	struct pw_buffer *held_buffer = nullptr;

	// Diagnostics.
	uint64_t delivered_frames = 0;
	uint64_t empty_polls = 0;
	uint64_t last_delivered_ns = 0;
	uint64_t window_min_gap_ns = UINT64_MAX;
	uint64_t window_max_gap_ns = 0;
	uint64_t window_sum_gap_ns = 0;
	uint32_t window_gaps = 0;

	// Delivery plumbing.
	std::mutex delivery_mutex;
	FrameCallback on_frame;
	ErrorCallback on_error;
	bool error_reported = false;

	void store_callbacks(FrameCallback frame_cb, ErrorCallback error_cb)
	{
		std::scoped_lock lock(delivery_mutex);
		on_frame = std::move(frame_cb);
		on_error = std::move(error_cb);
		error_reported = false;
	}

	void clear_callbacks()
	{
		std::scoped_lock lock(delivery_mutex);
		on_frame = nullptr;
		on_error = nullptr;
	}

	/// Return the held buffer to the stream. Must run with the loop lock
	/// held and while the stream still exists.
	void recycle_held_buffer()
	{
		if (!held_buffer || !stream)
			return;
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
	}

	static void state_changed(void *data, enum pw_stream_state old, enum pw_stream_state state,
				  const char *error_message);
	static void param_changed(void *data, uint32_t id, const struct spa_pod *param);
	static void process(void *data);
	static void external_fd_ready(void *data, int fd, uint32_t mask);
};

void PipeWireConsumer::Impl::state_changed(void *data, enum pw_stream_state, enum pw_stream_state state,
					   const char *error_message)
{
	auto *self = static_cast<Impl *>(data);
	log_info("[pipewire] stream state: %s", pw_stream_state_as_string(state));

	switch (state) {
	case PW_STREAM_STATE_ERROR:
		self->report_error(error_message ? error_message : "unknown PipeWire error");
		break;
	case PW_STREAM_STATE_UNCONNECTED:
		self->report_error("PipeWire stream became unconnected");
		break;
	default:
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

	if (info.size.width == 0 || info.size.height == 0) {
		self->report_error("compositor offered an empty frame size");
		return;
	}

	self->width = info.size.width;
	self->height = info.size.height;
	self->format = *negotiated;
	log_info("[pipewire] format %s, %ux%u, framerate %d/%d", format_name(self->format), self->width, self->height,
		 info.framerate.num, info.framerate.denom);

	// Accept SHM buffers only: DMA-BUF consumption would require EGL import
	// plumbing, and restricting data types forces memfd allocation.
	const uint32_t buffer_types = 1u << SPA_DATA_MemPtr;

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

	const struct spa_data &plane = self->held_buffer->buffer->datas[0];
	if (plane.data == nullptr || plane.chunk->stride <= 0 || plane.chunk->size == 0) {
		pw_stream_queue_buffer(self->stream, self->held_buffer);
		self->held_buffer = nullptr;
		if (self->empty_polls++ == 0)
			log_warning("[pipewire] buffer unusable: data=%p stride=%d size=%u type=%u", plane.data,
				    plane.chunk->stride, plane.chunk->size, plane.type);
		return;
	}

	VideoFrameView view;
	view.data = plane.data;
	view.stride = static_cast<uint32_t>(plane.chunk->stride);
	view.width = self->width;
	view.height = self->height;
	view.format = self->format;
	view.timestamp_ns = now_monotonic_ns();

	if (self->delivered_frames++ == 0)
		log_info("[pipewire] first frame: %ux%u stride=%u bytes=%u type=%u", view.width, view.height,
			 view.stride, plane.chunk->size, plane.type);

	const uint64_t now = now_monotonic_ns();
	if (self->last_delivered_ns) {
		const uint64_t gap = now - self->last_delivered_ns;
		self->window_sum_gap_ns += gap;
		self->window_min_gap_ns = std::min(self->window_min_gap_ns, gap);
		self->window_max_gap_ns = std::max(self->window_max_gap_ns, gap);
		if (++self->window_gaps >= 600) {
			log_info("[pipewire] cadence over %u gaps: avg %.1fms min %.1fms max %.1fms", self->window_gaps,
				 self->window_sum_gap_ns / 1e6 / self->window_gaps, self->window_min_gap_ns / 1e6,
				 self->window_max_gap_ns / 1e6);
			self->window_min_gap_ns = UINT64_MAX;
			self->window_max_gap_ns = 0;
			self->window_sum_gap_ns = 0;
			self->window_gaps = 0;
		}
	}
	self->last_delivered_ns = now;

	self->deliver_frame(view);
}

void PipeWireConsumer::Impl::external_fd_ready(void *data, int fd, uint32_t mask)
{
	UNUSED_PARAMETER(fd);
	auto *self = static_cast<Impl *>(data);

	if (mask & SPA_IO_IN) {
		std::string error;
		if (self->external_dispatch && !self->external_dispatch(&error)) {
			log_warning("[pipewire] Wayland event pump failed: %s",
				    error.empty() ? "unknown" : error.c_str());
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

bool PipeWireConsumer::start(uint32_t node_id, uint64_t object_serial, const ExternalEventSource &external,
			     FrameCallback on_frame, ErrorCallback on_error, std::string *error_out)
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

	impl_->store_callbacks(std::move(on_frame), std::move(on_error));
	impl_->external_fd = external.fd;
	impl_->external_dispatch = external.dispatch;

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

		// Offer BGRx first (KWin's native swapchain layout), then the
		// other packed RGB layouts OBS consumes natively.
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

		const struct spa_pod *params[1];
		params[0] = static_cast<const struct spa_pod *>(spa_pod_builder_add_object(
			&builder, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
			SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
			SPA_FORMAT_VIDEO_format,
			SPA_POD_CHOICE_ENUM_Id(4, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA,
					       SPA_VIDEO_FORMAT_RGBA),
			SPA_FORMAT_VIDEO_framerate, "?rF", 3, &framerate_default, &framerate_min, &framerate_max));

		constexpr enum pw_stream_flags flags =
			static_cast<enum pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS);

		const uint32_t target = object_serial != 0 ? PW_ID_ANY : node_id;
		if (pw_stream_connect(impl_->stream, PW_DIRECTION_INPUT, target, flags, params, 1) != 0) {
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
