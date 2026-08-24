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

/**
 * @file log-host.cpp
 * @brief Bridges engine log output into libobs' blog() inside OBS.
 *
 * Compiled into the plugin target only; the helper process keeps the
 * default stderr sink from engine/log.hpp.
 */

#include <util/base.h>

#include "engine/log.hpp"

namespace {

int obs_level(obskwin::LogLevel level)
{
	switch (level) {
	case obskwin::LogLevel::Info:
		return LOG_INFO;
	case obskwin::LogLevel::Warning:
		return LOG_WARNING;
	case obskwin::LogLevel::Error:
		return LOG_ERROR;
	}
	return LOG_INFO;
}

void blog_sink(obskwin::LogLevel level, const char *message)
{
	blog(obs_level(level), "%s", message);
}

} // namespace

extern "C" void obskwin_install_plugin_log_sink(void)
{
	obskwin::set_log_sink(blog_sink);
}
