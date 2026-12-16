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

#include "permission.hpp"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <limits.h>
#include <pwd.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "log.hpp"

namespace obskwin {

std::mutex KwinPermission::ensure_mutex_;
bool KwinPermission::initialized_ = false;
KwinPermission::Status KwinPermission::cached_status_ = KwinPermission::Status::Failed;

namespace {

/// Prefix for permission entries managed by this plugin. System-wide entries
/// are named exactly "<prefix>.desktop"; temporary per-user entries carry an
/// additional timestamp suffix to avoid clashes between concurrent writers.
constexpr const char *kEntryPrefix = PLUGIN_FQDN ".kwin";

/// How long to wait after creating a fresh entry so KWin can notice it.
constexpr auto kCompositorPickupDelay = std::chrono::seconds(3);

std::string env_or_empty(const char *name)
{
	const char *value = getenv(name);
	return value ? value : "";
}

/**
 * @brief Absolute path of the currently running executable.
 *
 * This is the OBS binary when running inside OBS Studio.
 */
std::filesystem::path current_executable()
{
	std::error_code ec;
	auto path = std::filesystem::canonical("/proc/self/exe", ec);
	if (!ec)
		return path;
	return "/proc/self/exe";
}

std::vector<std::filesystem::path> system_data_dirs()
{
	const std::string dirs = env_or_empty("XDG_DATA_DIRS");
	std::vector<std::filesystem::path> result;
	if (!dirs.empty()) {
		size_t start = 0;
		while (start <= dirs.size()) {
			size_t sep = dirs.find(':', start);
			if (sep == std::string::npos)
				sep = dirs.size();
			if (sep > start)
				result.emplace_back(dirs.substr(start, sep - start));
			start = sep + 1;
		}
	} else {
		// XDG base directory specification defaults.
		result.emplace_back("/usr/local/share");
		result.emplace_back("/usr/share");
	}
	return result;
}

} // namespace

bool KwinPermission::permission_checks_disabled()
{
	return env_or_empty("KWIN_WAYLAND_NO_PERMISSION_CHECKS") == "1";
}

std::filesystem::path KwinPermission::home_directory()
{
	if (std::string home = env_or_empty("HOME"); !home.empty())
		return home;
	if (const struct passwd *pw = getpwuid(geteuid()); pw && pw->pw_dir)
		return pw->pw_dir;
	return {};
}

std::filesystem::path KwinPermission::user_applications_dir()
{
	std::filesystem::path data_home;
	if (std::string dir = env_or_empty("XDG_DATA_HOME"); !dir.empty()) {
		data_home = dir;
	} else {
		std::filesystem::path home = home_directory();
		if (home.empty())
			return {};
		data_home = home / ".local" / "share";
	}
	return data_home / "applications";
}

std::optional<std::string> KwinPermission::desktop_file_exec(const std::filesystem::path &file)
{
	std::ifstream stream(file);
	if (!stream.is_open())
		return std::nullopt;

	std::string line;
	while (std::getline(stream, line)) {
		constexpr const char kExecKey[] = "Exec=";
		if (line.compare(0, sizeof(kExecKey) - 1, kExecKey) == 0) {
			// Undo the desktop entry spec's string escapes so the
			// value can be compared against raw filesystem paths.
			std::string value = line.substr(sizeof(kExecKey) - 1);
			std::string unescaped;
			unescaped.reserve(value.size());
			for (size_t i = 0; i < value.size(); ++i) {
				if (value[i] == '\\' && i + 1 < value.size()) {
					switch (value[++i]) {
					case 's':
						unescaped += ' ';
						break;
					case 't':
						unescaped += '\t';
						break;
					case 'n':
						unescaped += '\n';
						break;
					default:
						unescaped += value[i];
						break;
					}
				} else {
					unescaped += value[i];
				}
			}
			return unescaped;
		}
	}
	return std::nullopt;
}

bool KwinPermission::find_matching_exec(const std::filesystem::path &file, const std::string &exec_path)
{
	auto exec = desktop_file_exec(file);
	if (!exec.has_value())
		return false;
	if (*exec == exec_path)
		return true;

	// Desktop files commonly use bare command names ("Exec=obs"); KWin
	// resolves those through PATH before comparing, so the plugin must
	// too - otherwise the very file that would shadow us goes unnoticed.
	if (exec->find('/') == std::string::npos) {
		const char *path_env = getenv("PATH");
		if (!path_env)
			return false;
		std::string_view dirs(path_env);
		size_t start = 0;
		while (start <= dirs.size()) {
			size_t sep = dirs.find(':', start);
			if (sep == std::string::npos)
				sep = dirs.size();
			if (sep > start) {
				std::filesystem::path candidate =
					std::filesystem::path(std::string(dirs.substr(start, sep - start))) / *exec;
				std::error_code ec;
				auto canonical = std::filesystem::canonical(candidate, ec);
				if (!ec && canonical.string() == exec_path)
					return true;
			}
			start = sep + 1;
		}
	}
	return false;
}

namespace {

/// True if the file already requests the screencast interface.
bool grants_screencast(const std::filesystem::path &file)
{
	std::ifstream stream(file);
	if (!stream.is_open())
		return false;
	std::string line;
	while (std::getline(stream, line)) {
		constexpr const char kKey[] = "X-KDE-Wayland-Interfaces=";
		if (line.compare(0, sizeof(kKey) - 1, kKey) != 0)
			continue;
		return line.find("zkde_screencast_unstable_v1") != std::string::npos;
	}
	return false;
}

/**
 * Write @p content to @p target atomically: staged through a temporary
 * file in the same directory, then renamed over the destination. rename()
 * neither follows a symlink planted at @p target nor exposes partially
 * written content to KWin's cache scanners.
 */
bool atomic_write(const std::filesystem::path &target, const std::string &content)
{
	const std::filesystem::path temporary = target.parent_path() / ("." + target.filename().string() + ".tmp-" +
									std::to_string(static_cast<long>(getpid())));

	{
		std::ofstream out(temporary, std::ios_base::binary | std::ios_base::trunc);
		if (!out.is_open())
			return false;
		out.write(content.data(), static_cast<std::streamsize>(content.size()));
		out.flush();
		if (!out.good()) {
			out.close();
			std::error_code remove_ec;
			std::filesystem::remove(temporary, remove_ec);
			return false;
		}
	}

	std::error_code rename_ec;
	std::filesystem::rename(temporary, target, rename_ec);
	if (rename_ec) {
		std::error_code remove_ec;
		std::filesystem::remove(temporary, remove_ec);
		return false;
	}
	return true;
}

} // namespace

KwinPermission::Status KwinPermission::ensure()
{
	std::scoped_lock lock(ensure_mutex_);
	if (initialized_)
		return cached_status_;
	cached_status_ = Status::Failed;

	if (permission_checks_disabled()) {
		log_info("[kwin-permission] KWin permission checks are deactivated");
		cached_status_ = Status::Granted;
		initialized_ = true;
		return cached_status_;
	}

	const std::string exec_path = current_executable().string();
	const std::string system_entry_name = std::string(kEntryPrefix) + ".desktop";

	// System-wide entries are usually shipped alongside a packaged plugin.
	for (const auto &base : system_data_dirs()) {
		std::filesystem::path candidate = base / "applications" / system_entry_name;
		if (find_matching_exec(candidate, exec_path) && grants_screencast(candidate)) {
			log_info("[kwin-permission] using system entry %s", candidate.c_str());
			cached_status_ = Status::Granted;
			initialized_ = true;
			return cached_status_;
		}
	}

	const std::filesystem::path user_dir = user_applications_dir();
	if (user_dir.empty()) {
		log_error("[kwin-permission] cannot determine XDG application directory");
		return cached_status_;
	}
	std::error_code ec;
	std::filesystem::create_directories(user_dir, ec);
	if (ec && !std::filesystem::is_directory(user_dir)) {
		log_error("[kwin-permission] cannot create %s: %s", user_dir.c_str(), ec.message().c_str());
		return cached_status_;
	}

	prune_stale_entries(user_dir, kEntryPrefix, exec_path);

	/**
	 * Maintain our own dedicated entry file for this executable. KWin
	 * matches desktop entries by literal absolute Exec path and grants
	 * the screencast interface when ANY matching entry declares it, so
	 * a separate file works without ever touching existing .desktop
	 * files: overriding com.obsproject.Studio.desktop (or any other
	 * application's entry) could clobber user or administrator
	 * customizations and would freeze upstream changes behind a stale
	 * user-dir copy.
	 */
	bool have_own_entry = false;
	std::error_code iter_ec;
	for (const auto &entry : std::filesystem::directory_iterator(user_dir, iter_ec)) {
		if (iter_ec)
			break;
		if (entry.path().filename().string().starts_with(kEntryPrefix) &&
		    find_matching_exec(entry.path(), exec_path) && grants_screencast(entry.path())) {
			have_own_entry = true;
			break;
		}
	}

	if (have_own_entry) {
		log_info("[kwin-permission] reusing existing entry for this executable");
		cached_status_ = Status::Granted;
		initialized_ = true;
		return cached_status_;
	}

	if (!create_temporary_entry(user_dir, kEntryPrefix, exec_path))
		return cached_status_;

	log_info("[kwin-permission] waiting %d s for KWin to pick up the new entry",
		 (int)kCompositorPickupDelay.count());
	std::this_thread::sleep_for(kCompositorPickupDelay);

	cached_status_ = Status::CreatedTempEntry;
	initialized_ = true;
	return cached_status_;
}

void KwinPermission::prune_stale_entries(const std::filesystem::path &dir, const std::string &prefix,
					 const std::string &exec_path)
{
	std::error_code ec;
	for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
		if (ec)
			break;

		const std::string name = entry.path().filename().string();
		if (!name.starts_with(prefix))
			continue;

		const auto exec = desktop_file_exec(entry.path());
		if ((exec.has_value() && *exec == exec_path) || (exec.has_value() && std::filesystem::exists(*exec)))
			continue; // Ours, or another binary that is still alive.

		std::error_code remove_ec;
		if (std::filesystem::remove(entry.path(), remove_ec))
			log_info("[kwin-permission] removed stale temporary entry %s", entry.path().c_str());
		else
			log_warning("[kwin-permission] failed to remove stale temporary entry %s",
				    entry.path().c_str());
	}
}

bool KwinPermission::create_temporary_entry(const std::filesystem::path &dir, const std::string &prefix,
					    const std::string &exec_path)
{
	const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
	const std::filesystem::path file = dir / (prefix + std::to_string(stamp) + ".desktop");

	// The desktop entry spec processes backslash escapes in Exec values;
	// without them a binary path containing a space would split into
	// separate arguments and never match the connecting client.
	std::string escaped_exec;
	escaped_exec.reserve(exec_path.size());
	for (char c : exec_path) {
		switch (c) {
		case '\\':
			escaped_exec += "\\\\";
			break;
		case ' ':
			escaped_exec += "\\s";
			break;
		case '\t':
			escaped_exec += "\\t";
			break;
		case '\n':
			escaped_exec += "\\n";
			break;
		default:
			escaped_exec += c;
			break;
		}
	}

	const std::string content = std::string("[Desktop Entry]\n") + "Exec=" + escaped_exec +
				    "\nX-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1\n"
				    "Type=Application\n"
				    "Name=" +
				    PLUGIN_FQDN +
				    "-kwin-wayland-permission\n"
				    "Comment=Temporary KWin screencast permission entry created by "
				    "obs-kwin-capture\n"
				    "NoDisplay=true\n";
	if (!atomic_write(file, content)) {
		log_warning("[kwin-permission] could not write %s", file.c_str());
		return false;
	}

	log_info("[kwin-permission] created temporary KWin permission entry %s", file.c_str());
	return true;
}

} // namespace obskwin
