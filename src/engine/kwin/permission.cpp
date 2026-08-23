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
		if (line.compare(0, sizeof(kExecKey) - 1, kExecKey) == 0)
			return line.substr(sizeof(kExecKey) - 1);
	}
	return std::nullopt;
}

bool KwinPermission::find_matching_exec(const std::filesystem::path &file, const std::string &exec_path)
{
	auto exec = desktop_file_exec(file);
	return exec.has_value() && *exec == exec_path;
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
		if ((exec.has_value() && *exec == exec_path) ||
		    (exec.has_value() && std::filesystem::exists(*exec)))
			continue; // Ours, or another binary that is still alive.

		std::error_code remove_ec;
		if (std::filesystem::remove(entry.path(), remove_ec))
			log_info("[kwin-permission] removed stale temporary entry %s",
				entry.path().c_str());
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

	std::ofstream stream(file);
	if (!stream.is_open()) {
		log_warning("[kwin-permission] could not open %s for writing", file.c_str());
		return false;
	}

	stream << "[Desktop Entry]\n"
	       << "Exec=" << exec_path << '\n'
	       << "X-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1\n"
	       << "Type=Application\n"
	       << "Name=" << PLUGIN_FQDN << "-kwin-wayland-permission\n"
	       << "Comment=Temporary KWin screencast permission entry created by obs-kwin-capture\n"
	       << "NoDisplay=true\n";

	log_info("[kwin-permission] created temporary KWin permission entry %s", file.c_str());
	return true;
}

KwinPermission::Status KwinPermission::ensure()
{
	if (initialized_)
		return cached_status_;
	initialized_ = true;
	cached_status_ = Status::Failed;

	if (permission_checks_disabled()) {
		log_info("[kwin-permission] KWin permission checks are deactivated");
		cached_status_ = Status::Granted;
		return cached_status_;
	}

	const std::string exec_path = current_executable().string();
	const std::string system_entry_name = std::string(kEntryPrefix) + ".desktop";

	// System-wide entries are usually shipped alongside a packaged plugin.
	for (const auto &base : system_data_dirs()) {
		std::filesystem::path candidate = base / "applications" / system_entry_name;
		if (find_matching_exec(candidate, exec_path)) {
			log_info("[kwin-permission] using system entry %s", candidate.c_str());
			cached_status_ = Status::Granted;
			return cached_status_;
		}
	}

	// No system entry: maintain a temporary per-user one.
	const std::filesystem::path user_dir = user_applications_dir();
	if (user_dir.empty()) {
		log_error("[kwin-permission] cannot determine XDG application directory");
		return cached_status_;
	}
	std::error_code ec;
	std::filesystem::create_directories(user_dir, ec);
	if (ec && !std::filesystem::is_directory(user_dir)) {
		log_error("[kwin-permission] cannot create %s: %s", user_dir.c_str(),
			ec.message().c_str());
		return cached_status_;
	}

	prune_stale_entries(user_dir, kEntryPrefix, exec_path);

	// Keep a previously created entry for this exact executable.
	bool have_own_entry = false;
	for (const auto &entry : std::filesystem::directory_iterator(user_dir)) {
		if (entry.path().filename().string().starts_with(kEntryPrefix) &&
		    find_matching_exec(entry.path(), exec_path)) {
			have_own_entry = true;
			break;
		}
	}
	if (have_own_entry) {
		cached_status_ = Status::Granted;
		return cached_status_;
	}

	if (!create_temporary_entry(user_dir, kEntryPrefix, exec_path))
		return cached_status_;

	log_info("[kwin-permission] waiting %d s for KWin to pick up the new entry",
		(int)kCompositorPickupDelay.count());
	std::this_thread::sleep_for(kCompositorPickupDelay);

	cached_status_ = Status::CreatedTempEntry;
	return cached_status_;
}

} // namespace obskwin
