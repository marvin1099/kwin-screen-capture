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

#include <algorithm>
#include <cstddef>
#include <charconv>
#include <cstdint>
#include <optional>
#include <limits>
#include <numeric>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "../types.hpp"

namespace obskwin {

struct WorkspaceRegion {
	int32_t x = 0;
	int32_t y = 0;
	uint32_t width = 0;
	uint32_t height = 0;
};

/** Recompute logical output dimensions from its current mode, scale, and transform. */
inline void update_logical_output_size(OutputInfo &output)
{
	if (output.width <= 0 || output.height <= 0)
		return;

	int32_t width = output.width;
	int32_t height = output.height;
	// wl_output_transform enum values 1, 3, 5, and 7 rotate the mode by 90°.
	if (output.transform == 1 || output.transform == 3 || output.transform == 5 || output.transform == 7)
		std::swap(width, height);

	const int32_t scale = std::max<int32_t>(1, output.scale);
	output.logical_width = static_cast<int32_t>((static_cast<int64_t>(width) + scale - 1) / scale);
	output.logical_height = static_cast<int32_t>((static_cast<int64_t>(height) + scale - 1) / scale);
}

/** Apply compositor-space geometry reported by xdg-output (including fractional scaling). */
inline bool apply_logical_output_geometry(OutputInfo &output, int32_t x, int32_t y, int32_t width, int32_t height)
{
	if (width <= 0 || height <= 0)
		return false;
	output.x = x;
	output.y = y;
	output.logical_width = width;
	output.logical_height = height;
	return true;
}

/** KWin v5+ infers the scale for region streams; older versions require it explicitly. */
inline double region_stream_scale(uint32_t screencast_version, int32_t output_scale)
{
	return screencast_version >= 5 ? 0.0 : static_cast<double>(std::max<int32_t>(1, output_scale));
}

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

/**
 * Resolve the saved selector for one capture attempt. If a Priority N output
 * is not present yet, retain the unresolved selector so the attempt fails
 * closed and a later retry can resolve it against a fresh output list.
 */
inline std::string output_name_for_attempt(const std::vector<OutputInfo> &ordered_outputs, std::string_view selector)
{
	return output_name_for_selector(ordered_outputs, selector).value_or(std::string(selector));
}

inline uint64_t precise_region_value(uint64_t precise, uint64_t integer)
{
	return precise != 0 || integer == 0 ? precise : integer * kRegionCoordinatePrecision;
}

/**
 * Rescale a fixed-point pixel value with enough headroom to avoid losing the
 * fractional portion on repeated mode changes.
 */
inline uint64_t rescale_precise_region_value(uint64_t value, int32_t from, int32_t to)
{
	if (from <= 0 || to <= 0)
		return value;
	const uint64_t maximum =
		static_cast<uint64_t>(std::numeric_limits<int32_t>::max()) * kRegionCoordinatePrecision;
	const uint64_t divisor = static_cast<uint64_t>(from);
	const uint64_t multiplier = static_cast<uint64_t>(to);
	const uint64_t common = std::gcd(divisor, multiplier);
	const uint64_t reduced_divisor = divisor / common;
	const uint64_t reduced_multiplier = multiplier / common;
	const uint64_t quotient = value / reduced_divisor;
	const uint64_t remainder = value % reduced_divisor;
	if (quotient > maximum / reduced_multiplier)
		return maximum;
	const uint64_t whole = quotient * reduced_multiplier;
	const uint64_t fractional = (remainder * reduced_multiplier + reduced_divisor / 2) / reduced_divisor;
	return fractional > maximum - whole ? maximum : whole + fractional;
}

inline uint32_t rounded_region_pixels(uint64_t precise)
{
	const uint64_t rounded = (precise + kRegionCoordinatePrecision / 2) / kRegionCoordinatePrecision;
	return static_cast<uint32_t>(std::min<uint64_t>(rounded, std::numeric_limits<uint32_t>::max()));
}

inline uint32_t rounded_region_extent(uint64_t precise)
{
	return precise == 0 ? 0 : std::max<uint32_t>(rounded_region_pixels(precise), 1);
}

/**
 * Reconcile public integer region settings with the fixed-point metadata used
 * for resolution rescaling. OBS WebSocket SetInputSettings calls the source's
 * update callback directly, bypassing the property callbacks that normally
 * update this metadata.
 *
 * Returns true when metadata or the manual-selection state was repaired.
 */
inline bool normalize_region_selection_settings(RegionSelection &selection, int32_t logical_width,
						int32_t logical_height)
{
	bool changed = false;
	const auto normalize_coordinate = [&changed](uint64_t &precise, uint32_t visible, bool extent) {
		const uint32_t rounded = extent ? rounded_region_extent(precise) : rounded_region_pixels(precise);
		if (rounded != visible) {
			precise = static_cast<uint64_t>(visible) * kRegionCoordinatePrecision;
			changed = true;
		}
	};
	normalize_coordinate(selection.precise_x,
			     static_cast<uint32_t>(std::max<int32_t>(selection.region.x, 0)), false);
	normalize_coordinate(selection.precise_y,
			     static_cast<uint32_t>(std::max<int32_t>(selection.region.y, 0)), false);
	normalize_coordinate(selection.precise_width, selection.region.width, true);
	normalize_coordinate(selection.precise_height, selection.region.height, true);

	const bool differs_from_full =
		selection.region.x != 0 || selection.region.y != 0 ||
		(logical_width > 0 ? selection.region.width != static_cast<uint32_t>(logical_width)
				   : selection.region.width == 0) ||
		(logical_height > 0 ? selection.region.height != static_cast<uint32_t>(logical_height)
				    : selection.region.height == 0);
	if (!selection.user_changed && differs_from_full) {
		selection.user_changed = true;
		changed = true;
	}

	if (changed && logical_width > 0 && logical_height > 0) {
		selection.logical_width = logical_width;
		selection.logical_height = logical_height;
	}
	return changed;
}

/**
 * Return the saved selection materialized at a logical output size. An
 * untouched/reset selection always means the full current output; manual
 * selections optionally retain fractional pixels while they are rescaled.
 */
inline RegionSelection region_selection_at_resolution(const RegionSelection &selection, int32_t logical_width,
						      int32_t logical_height)
{
	if (logical_width <= 0 || logical_height <= 0)
		return selection;
	RegionSelection adjusted = selection;
	if (!selection.user_changed) {
		adjusted.region = CaptureRegion{
			.x = 0,
			.y = 0,
			.width = static_cast<uint32_t>(logical_width),
			.height = static_cast<uint32_t>(logical_height),
		};
		adjusted.precise_x = 0;
		adjusted.precise_y = 0;
		adjusted.precise_width = static_cast<uint64_t>(logical_width) * kRegionCoordinatePrecision;
		adjusted.precise_height = static_cast<uint64_t>(logical_height) * kRegionCoordinatePrecision;
		adjusted.logical_width = logical_width;
		adjusted.logical_height = logical_height;
		return adjusted;
	}
	if (!selection.rescale_on_resolution_change || selection.logical_width <= 0 || selection.logical_height <= 0 ||
	    (selection.logical_width == logical_width && selection.logical_height == logical_height))
		return adjusted;

	const uint64_t precise_width = precise_region_value(selection.precise_width, selection.region.width);
	const uint64_t precise_height = precise_region_value(selection.precise_height, selection.region.height);
	adjusted.precise_x = rescale_precise_region_value(
		precise_region_value(selection.precise_x, static_cast<uint32_t>(std::max(0, selection.region.x))),
		selection.logical_width, logical_width);
	adjusted.precise_y = rescale_precise_region_value(
		precise_region_value(selection.precise_y, static_cast<uint32_t>(std::max(0, selection.region.y))),
		selection.logical_height, logical_height);
	adjusted.precise_width = rescale_precise_region_value(precise_width, selection.logical_width, logical_width);
	adjusted.precise_height =
		rescale_precise_region_value(precise_height, selection.logical_height, logical_height);
	if (precise_width > 0)
		adjusted.precise_width = std::max<uint64_t>(adjusted.precise_width, 1);
	if (precise_height > 0)
		adjusted.precise_height = std::max<uint64_t>(adjusted.precise_height, 1);
	adjusted.region = CaptureRegion{
		.x = static_cast<int32_t>(std::min<uint32_t>(rounded_region_pixels(adjusted.precise_x),
							     std::numeric_limits<int32_t>::max())),
		.y = static_cast<int32_t>(std::min<uint32_t>(rounded_region_pixels(adjusted.precise_y),
							     std::numeric_limits<int32_t>::max())),
		.width = rounded_region_extent(adjusted.precise_width),
		.height = rounded_region_extent(adjusted.precise_height),
	};
	adjusted.logical_width = logical_width;
	adjusted.logical_height = logical_height;
	return adjusted;
}

inline CaptureRegion region_at_resolution(const RegionSelection &selection, int32_t logical_width,
					  int32_t logical_height)
{
	return region_selection_at_resolution(selection, logical_width, logical_height).region;
}

/**
 * Bind the saved crop for a physical output to this attempt and clip it to
 * that output's current logical bounds. Untouched selections track the full
 * output; manual selections can optionally scale from their saved resolution.
 */
inline std::optional<CaptureRegion>
region_for_output_attempt(const std::vector<OutputInfo> &outputs, std::string_view output_name,
			  const std::unordered_map<std::string, RegionSelection> &enabled_regions)
{
	const auto saved = enabled_regions.find(std::string(output_name));
	if (saved == enabled_regions.end())
		return std::nullopt;
	const auto output = std::find_if(outputs.begin(), outputs.end(), [output_name](const OutputInfo &candidate) {
		return candidate.name == output_name;
	});
	if (output == outputs.end() || output->logical_width <= 0 || output->logical_height <= 0)
		return std::nullopt;

	CaptureRegion region = region_at_resolution(saved->second, output->logical_width, output->logical_height);
	const int32_t x = std::clamp(region.x, 0, output->logical_width - 1);
	const int32_t y = std::clamp(region.y, 0, output->logical_height - 1);
	const uint32_t remaining_width = static_cast<uint32_t>(output->logical_width - x);
	const uint32_t remaining_height = static_cast<uint32_t>(output->logical_height - y);
	region.x = x;
	region.y = y;
	region.width = std::min(region.width == 0 ? remaining_width : region.width, remaining_width);
	region.height = std::min(region.height == 0 ? remaining_height : region.height, remaining_height);
	if (region.width == 0 || region.height == 0)
		return std::nullopt;
	return region;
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
