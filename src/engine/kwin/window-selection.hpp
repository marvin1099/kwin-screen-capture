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

#include <charconv>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../types.hpp"

namespace obskwin {

constexpr std::size_t kMaxWindowIdentityFieldBytes = 4096;

/**
 * Encode the compositor UUID and persistent app/title identity into one
 * OBS list value. Length-prefixing keeps arbitrary titles unambiguous.
 */
inline std::string encode_window_target(const WindowInfo &window)
{
	std::string result;
	const auto append = [&result](std::string_view value) {
		result += std::to_string(value.size());
		result += ':';
		result.append(value);
	};
	append(window.uuid);
	append(window.app_id);
	append(window.title);
	return result;
}

inline std::optional<WindowInfo> decode_window_target(std::string_view encoded)
{
	WindowInfo result;
	std::size_t at = 0;
	const auto read = [&encoded, &at](std::string &value) {
		const std::size_t separator = encoded.find(':', at);
		if (separator == std::string_view::npos || separator == at)
			return false;

		std::size_t length = 0;
		const char *begin = encoded.data() + at;
		const char *end = encoded.data() + separator;
		const auto parsed = std::from_chars(begin, end, length);
		if (parsed.ec != std::errc{} || parsed.ptr != end)
			return false;

		at = separator + 1;
		if (length > kMaxWindowIdentityFieldBytes || length > encoded.size() - at)
			return false;
		value.assign(encoded.substr(at, length));
		at += length;
		return true;
	};

	if (!read(result.uuid) || !read(result.app_id) || !read(result.title) || at != encoded.size())
		return std::nullopt;
	if (result.uuid.empty() && result.app_id.empty() && result.title.empty())
		return std::nullopt;
	return result;
}

/**
 * Resolve a saved window to the current compositor instance. Prefer the
 * exact live UUID, then an exact app-id/title identity, and finally a unique
 * app-id (or title when there is no app-id). Ambiguous app matches are not
 * silently redirected to another window.
 */
inline std::optional<size_t> select_window_index(const std::vector<WindowInfo> &windows, const WindowInfo &configured)
{
	if (!configured.uuid.empty()) {
		for (size_t i = 0; i < windows.size(); ++i) {
			if (windows[i].uuid == configured.uuid)
				return i;
		}
	}

	const auto unique_match = [&windows](const auto &predicate) -> std::optional<size_t> {
		std::optional<size_t> match;
		for (size_t i = 0; i < windows.size(); ++i) {
			if (!predicate(windows[i]))
				continue;
			if (match)
				return std::nullopt;
			match = i;
		}
		return match;
	};

	if (!configured.app_id.empty() || !configured.title.empty()) {
		const auto exact = unique_match([&configured](const WindowInfo &window) {
			return window.app_id == configured.app_id && window.title == configured.title;
		});
		if (exact)
			return exact;
	}

	if (!configured.app_id.empty())
		return unique_match(
			[&configured](const WindowInfo &window) { return window.app_id == configured.app_id; });
	if (!configured.title.empty())
		return unique_match(
			[&configured](const WindowInfo &window) { return window.title == configured.title; });
	return std::nullopt;
}

} // namespace obskwin
