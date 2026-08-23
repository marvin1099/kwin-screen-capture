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
#include <optional>
#include <string>

namespace obskwin {

/**
 * @brief Manages KWin's Wayland interface permission system.
 *
 * KWin only offers the private @c zkde_screencast_unstable_v1 protocol to
 * applications that present a @c .desktop file declaring
 * @c X-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1 whose @c Exec=
 * entry matches the connecting executable. Matching entries are looked up
 * in the system application directories ($XDG_DATA_DIRS); when absent, a
 * temporary per-user entry is created under $XDG_DATA_HOME/applications.
 */
class KwinPermission {
public:
	/**
	 * @brief Outcome of a permission check/setup round.
	 */
	enum class Status {
		Granted,          ///< A valid entry exists (or checks are disabled).
		CreatedTempEntry, ///< A fresh user-level entry was written; the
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
	 * Idempotent: repeated calls reuse the outcome of the first call for the
	 * lifetime of the process. May block briefly (~3s) the very first time a
	 * temporary entry has to be created, giving the compositor time to pick
	 * it up.
	 *
	 * @return The resulting status; logs diagnostics on failure paths.
	 */
	static Status ensure();

private:
	static bool initialized_;              ///< ensure() ran at least once.
	static Status cached_status_;          ///< Cached result of ensure().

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
