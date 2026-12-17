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

#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "../capture-session.hpp"
#include "protocol.hpp"

namespace obskwin::ipc {

constexpr size_t kMaxTargetStringBytes = 4096;
constexpr uint32_t kMaxModifierCount = 256;

inline bool encode_start_payload(const CaptureSettings &settings, std::vector<uint8_t> &payload,
				 std::string *error_out = nullptr)
{
	const auto fail = [error_out](const char *message) {
		if (error_out)
			*error_out = message;
		return false;
	};
	const std::array<std::string_view, 4> names = {
		settings.output_name,
		settings.window.uuid,
		settings.window.app_id,
		settings.window.title,
	};
	for (const std::string_view name : names) {
		if (name.size() > kMaxTargetStringBytes || name.find('\0') != std::string_view::npos)
			return fail("configured target string exceeds protocol limits");
	}
	if (settings.capture_region &&
	    (settings.region.x < 0 || settings.region.y < 0 || settings.region.width == 0 ||
	     settings.region.height == 0))
		return fail("configured capture region is invalid");
	if (settings.capture_window && settings.capture_region)
		return fail("region capture is only supported for screen targets");

	const std::array<const std::vector<uint64_t> *, 5> lists = {
		&settings.bgrx_modifiers,    &settings.bgra_modifiers,    &settings.rgba_modifiers,
		&settings.xrgb210_modifiers, &settings.xbgr210_modifiers,
	};
	size_t total_size = sizeof(StartPayload);
	for (const std::string_view name : names)
		total_size += name.size();
	for (const auto *list : lists) {
		if (list->size() > kMaxModifierCount)
			return fail("DMA-BUF modifier list exceeds protocol limits");
		const size_t list_size = sizeof(uint32_t) + list->size() * sizeof(uint64_t);
		if (list_size > kMaxMessageSize - total_size)
			return fail("capture start request exceeds protocol limits");
		total_size += list_size;
	}
	if (total_size > kMaxMessageSize)
		return fail("capture start request exceeds protocol limits");

	StartPayload request;
	request.cursor_embedded = settings.cursor == CursorMode::Embedded ? 1 : 0;
	request.allow_dmabuf = settings.allow_dmabuf ? 1 : 0;
	request.capture_window = settings.capture_window ? 1 : 0;
	request.capture_region = settings.capture_region ? 1 : 0;
	request.output_name_length = static_cast<uint32_t>(settings.output_name.size());
	request.window_uuid_length = static_cast<uint32_t>(settings.window.uuid.size());
	request.window_app_id_length = static_cast<uint32_t>(settings.window.app_id.size());
	request.window_title_length = static_cast<uint32_t>(settings.window.title.size());
	request.region_x = settings.region.x;
	request.region_y = settings.region.y;
	request.region_width = settings.region.width;
	request.region_height = settings.region.height;
	payload.resize(total_size);
	size_t at = 0;
	std::memcpy(payload.data(), &request, sizeof(request));
	at += sizeof(request);
	for (const std::string_view name : names) {
		if (!name.empty()) {
			std::memcpy(payload.data() + at, name.data(), name.size());
			at += name.size();
		}
	}
	for (const auto *list : lists) {
		const uint32_t count = static_cast<uint32_t>(list->size());
		std::memcpy(payload.data() + at, &count, sizeof(count));
		at += sizeof(count);
		if (!list->empty()) {
			const size_t bytes = list->size() * sizeof(uint64_t);
			std::memcpy(payload.data() + at, list->data(), bytes);
			at += bytes;
		}
	}
	return true;
}

inline std::optional<CaptureSettings> decode_start_payload(std::span<const uint8_t> payload,
							   std::string *error_out = nullptr)
{
	const auto fail = [error_out](const char *message) -> std::optional<CaptureSettings> {
		if (error_out)
			*error_out = message;
		return std::nullopt;
	};
	if (payload.size() < sizeof(StartPayload) || payload.size() > kMaxMessageSize)
		return fail("start request has an invalid payload size");

	StartPayload request;
	std::memcpy(&request, payload.data(), sizeof(request));
	const std::array<uint32_t, 4> lengths = {
		request.output_name_length,
		request.window_uuid_length,
		request.window_app_id_length,
		request.window_title_length,
	};
	if (request.cursor_embedded > 1 || request.allow_dmabuf > 1 || request.capture_window > 1 ||
	    request.capture_region > 1)
		return fail("start request contains invalid flags");
	if (request.capture_region &&
	    (request.region_x < 0 || request.region_y < 0 || request.region_width == 0 || request.region_height == 0))
		return fail("start request contains an invalid capture region");
	if (request.capture_window && request.capture_region)
		return fail("start request combines a window target with a screen region");
	for (const uint32_t length : lengths) {
		if (length > kMaxTargetStringBytes)
			return fail("start request contains an oversized target string");
	}

	size_t at = sizeof(request);
	CaptureSettings settings;
	settings.cursor = request.cursor_embedded ? CursorMode::Embedded : CursorMode::Hidden;
	settings.allow_dmabuf = request.allow_dmabuf != 0;
	settings.capture_window = request.capture_window != 0;
	settings.capture_region = request.capture_region != 0;
	settings.region = {
		.x = request.region_x,
		.y = request.region_y,
		.width = request.region_width,
		.height = request.region_height,
	};
	std::array<std::string *, 4> target_strings = {
		&settings.output_name,
		&settings.window.uuid,
		&settings.window.app_id,
		&settings.window.title,
	};
	for (size_t i = 0; i < lengths.size(); ++i) {
		const size_t length = lengths[i];
		if (length > payload.size() - at)
			return fail("start request is truncated in its target strings");
		target_strings[i]->assign(reinterpret_cast<const char *>(payload.data() + at), length);
		if (target_strings[i]->find('\0') != std::string::npos)
			return fail("start request contains an invalid target string");
		at += length;
	}

	std::array<std::vector<uint64_t> *, 5> lists = {
		&settings.bgrx_modifiers,    &settings.bgra_modifiers,    &settings.rgba_modifiers,
		&settings.xrgb210_modifiers, &settings.xbgr210_modifiers,
	};
	for (auto *list : lists) {
		if (payload.size() - at < sizeof(uint32_t))
			return fail("start request is truncated in its modifier lists");
		uint32_t count = 0;
		std::memcpy(&count, payload.data() + at, sizeof(count));
		at += sizeof(count);
		if (count > kMaxModifierCount || static_cast<size_t>(count) > (payload.size() - at) / sizeof(uint64_t))
			return fail("start request contains an invalid modifier count");
		list->resize(count);
		if (count > 0) {
			const size_t bytes = static_cast<size_t>(count) * sizeof(uint64_t);
			std::memcpy(list->data(), payload.data() + at, bytes);
			at += bytes;
		}
	}
	if (at != payload.size())
		return fail("start request contains trailing data");
	return settings;
}

} // namespace obskwin::ipc
