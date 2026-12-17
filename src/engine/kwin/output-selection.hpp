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

#include <cstddef>
#include <charconv>
#include <optional>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "../types.hpp"

namespace obskwin {

struct WorkspaceRegion {
	int32_t x = 0;
	int32_t y = 0;
	uint32_t width = 0;
	uint32_t height = 0;
};

/** Translate an output-relative logical rectangle into workspace coordinates. */
inline std::optional<WorkspaceRegion> translate_region_to_workspace(const OutputInfo &output,
								    const CaptureRegion &region)
{
	if (region.x < 0 || region.y < 0 || region.width == 0 || region.height == 0 ||
	    region.width > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()) ||
	    region.height > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
		return std::nullopt;
	const int64_t x = static_cast<int64_t>(output.x) + region.x;
	const int64_t y = static_cast<int64_t>(output.y) + region.y;
	if (x < std::numeric_limits<int32_t>::min() || x > std::numeric_limits<int32_t>::max() ||
	    y < std::numeric_limits<int32_t>::min() || y > std::numeric_limits<int32_t>::max())
		return std::nullopt;
	return WorkspaceRegion{
		.x = static_cast<int32_t>(x),
		.y = static_cast<int32_t>(y),
		.width = region.width,
		.height = region.height,
	};
}

constexpr std::string_view kPriorityOutputPrefix = "priority:";

/**
 * Resolve the UI's Priority N choice against an already KDE-ordered output
 * list. An empty selector is the legacy Priority 1 / default choice.
 */
inline std::optional<std::string> output_name_for_selector(const std::vector<OutputInfo> &ordered_outputs,
							   std::string_view selector)
{
	if (selector.empty())
		return ordered_outputs.empty() ? std::nullopt
					       : std::optional<std::string>(ordered_outputs.front().name);

	if (selector.starts_with(kPriorityOutputPrefix)) {
		const std::string_view digits = selector.substr(kPriorityOutputPrefix.size());
		size_t priority = 0;
		const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), priority);
		if (error != std::errc{} || end != digits.data() + digits.size() || priority == 0 ||
		    priority > ordered_outputs.size())
			return std::nullopt;
		return ordered_outputs[priority - 1].name;
	}

	for (const OutputInfo &output : ordered_outputs) {
		if (output.name == selector)
			return output.name;
	}
	return std::string(selector); // Keep an unplugged named monitor selected.
}

inline bool is_priority_output_selector(std::string_view selector)
{
	return selector.starts_with(kPriorityOutputPrefix);
}

/**
 * Select an output by its configured name, or use compositor arrangement
 * order when no name is configured. If no arrangement is available, choose
 * a deterministic left-most output.
 *
 * A missing configured name deliberately returns nullopt; it never falls
 * through to another display.
 */
inline std::optional<std::size_t> select_output_index(const std::vector<OutputInfo> &outputs,
						      const std::vector<std::string> &arrangement,
						      std::string_view configured_name)
{
	if (!configured_name.empty()) {
		for (std::size_t i = 0; i < outputs.size(); ++i) {
			if (outputs[i].name == configured_name)
				return i;
		}
		return std::nullopt;
	}

	for (const std::string &name : arrangement) {
		for (std::size_t i = 0; i < outputs.size(); ++i) {
			if (outputs[i].name == name)
				return i;
		}
	}

	if (outputs.empty())
		return std::nullopt;
	std::size_t fallback = 0;
	for (std::size_t i = 1; i < outputs.size(); ++i) {
		const OutputInfo &candidate = outputs[i];
		const OutputInfo &current = outputs[fallback];
		if (candidate.x < current.x ||
		    (candidate.x == current.x &&
		     (candidate.y < current.y || (candidate.y == current.y && candidate.name < current.name))))
			fallback = i;
	}
	return fallback;
}

} // namespace obskwin
