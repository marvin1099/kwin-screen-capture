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

constexpr size_t kMaxOutputNameBytes = 4096;
constexpr uint32_t kMaxModifierCount = 256;

inline bool encode_start_payload(const CaptureSettings &settings, std::vector<uint8_t> &payload,
				 std::string *error_out = nullptr)
{
	const auto fail = [error_out](const char *message) {
		if (error_out)
			*error_out = message;
		return false;
	};
	if (settings.output_name.size() > kMaxOutputNameBytes || settings.output_name.find('\0') != std::string::npos)
		return fail("configured output name exceeds protocol limits");

	const std::array<const std::vector<uint64_t> *, 5> lists = {
		&settings.bgrx_modifiers,    &settings.bgra_modifiers,    &settings.rgba_modifiers,
		&settings.xrgb210_modifiers, &settings.xbgr210_modifiers,
	};
	size_t total_size = sizeof(StartPayload) + settings.output_name.size();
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
	request.output_name_length = static_cast<uint32_t>(settings.output_name.size());
	payload.resize(total_size);
	size_t at = 0;
	std::memcpy(payload.data(), &request, sizeof(request));
	at += sizeof(request);
	if (!settings.output_name.empty()) {
		std::memcpy(payload.data() + at, settings.output_name.data(), settings.output_name.size());
		at += settings.output_name.size();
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
	if (request.cursor_embedded > 1 || request.allow_dmabuf > 1 || request.reserved[0] != 0 ||
	    request.reserved[1] != 0 || request.output_name_length > kMaxOutputNameBytes)
		return fail("start request contains invalid flags or output name length");

	size_t at = sizeof(request);
	if (request.output_name_length > payload.size() - at)
		return fail("start request is truncated in its output name");

	CaptureSettings settings;
	settings.cursor = request.cursor_embedded ? CursorMode::Embedded : CursorMode::Hidden;
	settings.allow_dmabuf = request.allow_dmabuf != 0;
	settings.output_name.assign(reinterpret_cast<const char *>(payload.data() + at), request.output_name_length);
	if (settings.output_name.find('\0') != std::string::npos)
		return fail("start request contains an invalid output name");
	at += request.output_name_length;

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
