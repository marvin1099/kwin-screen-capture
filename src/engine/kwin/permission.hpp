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

#include <filesystem>
#include <mutex>
#include <optional>
#include <string>

namespace obskwin {

/**
 * @brief Manages KWin's restricted-interface permission declarations.
 *
 * KWin only offers the private @c zkde_screencast_unstable_v1 protocol to
 * applications that present a @c .desktop file declaring
 * @c X-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1 whose @c Exec=
 * entry matches the connecting executable. For screencast-only access, a
 * dedicated per-user entry is sufficient. KWin's ScreenShot2 DBus interface
 * uses the same matching rule through the
 * @c X-KDE-DBUS-Restricted-Interfaces field, but selects the first matching
 * desktop service. To make that deterministic, screenshot access adds the
 * required fields to user-level copies of matching desktop entries, preserving
 * their other contents.
 */
class KwinPermission {
public:
	/**
	 * @brief Outcome of a permission check/setup round.
	 */
	enum class Status {
		Granted,          ///< A valid entry exists (or checks are disabled).
		CreatedTempEntry, ///< A user-level permission entry was written; the
				  ///< compositor may take a moment to notice it.
		Failed,           ///< Permission setup failed; capture will likely be denied.
	};

	/**
	 * @brief Whether KWin reports its permission system as deactivated.
	 *
	 * True when the environment variable @c KWIN_WAYLAND_NO_PERMISSION_CHECKS
	 * is set to "1".
	 */
	static bool permission_checks_disabled();

	/**
	 * @brief Ensure this executable is permitted to use the KWin protocol.
	 *
	 * Successful setup is cached. Transient failures are retried on later
	 * calls. The first creation may briefly wait for KWin to notice the entry;
	 * callers must not invoke this from synchronous UI/property callbacks.
	 *
	 * @return The resulting status; logs diagnostics on failure paths.
	 */
	static Status ensure();

	/** Ensure both screencast and ScreenShot2 are declared for this process. */
	static Status ensure_screenshot();

private:
	static Status ensure_interfaces(bool require_screenshot);

	static std::mutex ensure_mutex_; ///< Serializes process-wide initialization.
	static bool initialized_;        ///< A successful/disabled check was cached.
	static Status cached_status_;    ///< Cached successful result of ensure().
	static bool screenshot_initialized_;
	static Status screenshot_cached_status_;

	static std::filesystem::path home_directory();
	static std::filesystem::path user_applications_dir();
	static std::optional<std::string> desktop_file_exec(const std::filesystem::path &file);
	static bool find_matching_exec(const std::filesystem::path &file, const std::string &exec_path);
	static void prune_stale_entries(const std::filesystem::path &dir, const std::string &prefix,
					const std::string &exec_path);
	static bool create_temporary_entry(const std::filesystem::path &dir, const std::string &prefix,
					   const std::string &exec_path);
};

} // namespace obskwin
