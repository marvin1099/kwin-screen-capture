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
 * @brief Logging seam between the capture engine and its host.
 *
 * Engine code logs through this header so it never includes host headers:
 * the plugin binary routes messages into libobs' blog(), while the helper
 * process writes to stderr. The sink is process-global and defaults to
 * stderr, so engine-only binaries work without any setup.
 */

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

namespace obskwin {

enum class LogLevel {
	Info,
	Warning,
	Error,
};

/// Signature of a log message sink; receives the formatted message.
using LogSink = void (*)(LogLevel level, const char *message);

namespace detail {

/// Active sink; never null after static initialization.
inline std::atomic<LogSink> &active_sink()
{
	static std::atomic<LogSink> sink = nullptr;
	return sink;
}

/// Fallback used until a host installs a sink (and whenever it uninstalls).
inline void stderr_sink(LogLevel level, const char *message)
{
	const char *label = "info";
	switch (level) {
	case LogLevel::Info:
		label = "info";
		break;
	case LogLevel::Warning:
		label = "warning";
		break;
	case LogLevel::Error:
		label = "error";
		break;
	}
	fprintf(stderr, "obskwin %s: %s\n", label, message);
}

inline void emit(LogLevel level, const char *format, va_list args) __attribute__((format(printf, 2, 0)));

inline void emit(LogLevel level, const char *format, va_list args)
{
	char stack_buffer[512];
	va_list copy;
	va_copy(copy, args);
	const int needed = vsnprintf(stack_buffer, sizeof(stack_buffer), format, copy);
	va_end(copy);

	LogSink sink = active_sink().load(std::memory_order_relaxed);
	if (!sink)
		sink = stderr_sink;

	if (needed >= 0 && static_cast<size_t>(needed) < sizeof(stack_buffer)) {
		sink(level, stack_buffer);
		return;
	}

	std::string heap(static_cast<size_t>(needed) + 1, '\0');
	vsnprintf(heap.data(), heap.size(), format, args);
	sink(level, heap.c_str());
}

} // namespace detail

/** Install @p sink for all subsequent engine log output; null restores stderr. */
inline void set_log_sink(LogSink sink)
{
	detail::active_sink().store(sink ? sink : detail::stderr_sink, std::memory_order_relaxed);
}

inline void log_info(const char *format, ...) __attribute__((format(printf, 1, 2)));
inline void log_warning(const char *format, ...) __attribute__((format(printf, 1, 2)));
inline void log_error(const char *format, ...) __attribute__((format(printf, 1, 2)));

inline void log_info(const char *format, ...)
{
	va_list args;
	va_start(args, format);
	detail::emit(LogLevel::Info, format, args);
	va_end(args);
}

inline void log_warning(const char *format, ...)
{
	va_list args;
	va_start(args, format);
	detail::emit(LogLevel::Warning, format, args);
	va_end(args);
}

inline void log_error(const char *format, ...)
{
	va_list args;
	va_start(args, format);
	detail::emit(LogLevel::Error, format, args);
	va_end(args);
}

} // namespace obskwin
