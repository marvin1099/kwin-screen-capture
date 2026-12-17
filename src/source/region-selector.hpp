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

#include <optional>
#include <string>

#include "../engine/types.hpp"

namespace obskwin::ui {

struct LogicalScreenSize {
	int width = 0;
	int height = 0;
};

/** Logical size of a QScreen whose name matches a KWin output name. */
std::optional<LogicalScreenSize> logical_screen_size(const std::string &output_name);

/**
 * Capture the chosen monitor with KWin ScreenShot2 and show a dimmed drag
 * selector. The returned rectangle is logical and output-relative.
 */
std::optional<CaptureRegion> select_region(const std::string &output_name, std::string *error_out = nullptr);

} // namespace obskwin::ui
