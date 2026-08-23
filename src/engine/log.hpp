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

#pragma once

/**
 * @file log.hpp
 * @brief Logging seam between the capture engine and libobs.
 *
 * Engine code logs through this header so it never needs to include
 * <obs.h> directly; swapping to a different sink would only require
 * touching this file.
 */

#include <util/base.h>

#include <plugin-support.h>

namespace obskwin {
inline void log_info(const char *format, ...) __attribute__((format(printf, 1, 2)));
inline void log_warning(const char *format, ...) __attribute__((format(printf, 1, 2)));
inline void log_error(const char *format, ...) __attribute__((format(printf, 1, 2)));

inline void log_info(const char *format, ...)
{
	va_list args;
	va_start(args, format);
	blogva(LOG_INFO, format, args);
	va_end(args);
}

inline void log_warning(const char *format, ...)
{
	va_list args;
	va_start(args, format);
	blogva(LOG_WARNING, format, args);
	va_end(args);
}

inline void log_error(const char *format, ...)
{
	va_list args;
	va_start(args, format);
	blogva(LOG_ERROR, format, args);
	va_end(args);
}

} // namespace obskwin
