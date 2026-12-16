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
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../types.hpp"

namespace obskwin {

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
