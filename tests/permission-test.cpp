#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include "engine/kwin/permission.hpp"

namespace {

bool check(bool condition, const char *description)
{
	if (!condition)
		std::cerr << "KWin permission test failed: " << description << '\n';
	return condition;
}

class TemporaryDirectory {
public:
	TemporaryDirectory()
	{
		std::string pattern =
			(std::filesystem::temp_directory_path() / "obskwin-permission-test-XXXXXX").string();
		std::vector<char> writable(pattern.begin(), pattern.end());
		writable.push_back('\0');
		if (char *created = mkdtemp(writable.data()))
			path_ = created;
	}

	~TemporaryDirectory()
	{
		if (!path_.empty()) {
			std::error_code ec;
			std::filesystem::remove_all(path_, ec);
		}
	}

	const std::filesystem::path &path() const { return path_; }

private:
	std::filesystem::path path_;
};

class ScopedEnvironment {
public:
	explicit ScopedEnvironment(const char *name) : name_(name)
	{
		if (const char *previous = std::getenv(name))
			previous_ = previous;
	}

	~ScopedEnvironment()
	{
		if (previous_)
			setenv(name_.c_str(), previous_->c_str(), 1);
		else
			unsetenv(name_.c_str());
	}

	bool set(const std::string &value) { return setenv(name_.c_str(), value.c_str(), 1) == 0; }

private:
	std::string name_;
	std::optional<std::string> previous_;
};

bool write_file(const std::filesystem::path &path, const std::string &contents)
{
	std::ofstream stream(path);
	stream << contents;
	return stream.good();
}

std::optional<std::string> read_file(const std::filesystem::path &path)
{
	std::ifstream stream(path);
	if (!stream.is_open())
		return std::nullopt;
	return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

bool run_screenshot_setup_process(bool ensure_screencast_first, const char *description)
{
	const pid_t child = fork();
	if (!check(child >= 0, "permission setup subprocess is created"))
		return false;
	if (child == 0) {
		if (ensure_screencast_first &&
		    obskwin::KwinPermission::ensure() != obskwin::KwinPermission::Status::CreatedTempEntry)
			_exit(1);
		const auto status = obskwin::KwinPermission::ensure_screenshot();
		_exit(status == obskwin::KwinPermission::Status::CreatedTempEntry ? 0 : 1);
	}

	int child_status = 0;
	if (!check(waitpid(child, &child_status, 0) == child, "permission setup subprocess completes"))
		return false;
	return check(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0, description);
}

bool run_screenshot_shadow_reconciliation_process(const std::filesystem::path &system_entry,
						  const std::filesystem::path &user_entry,
						  const std::string &updated_system, const std::string &changed_exec)
{
	const pid_t child = fork();
	if (!check(child >= 0, "shadow reconciliation subprocess is created"))
		return false;
	if (child == 0) {
		if (obskwin::KwinPermission::ensure_screenshot() != obskwin::KwinPermission::Status::Granted)
			_exit(1);
		if (!write_file(system_entry, updated_system) ||
		    obskwin::KwinPermission::ensure_screenshot() != obskwin::KwinPermission::Status::CreatedTempEntry)
			_exit(2);
		const auto refreshed = read_file(user_entry);
		if (!refreshed || refreshed->find("Name=OBS Updated") == std::string::npos)
			_exit(3);
		if (!write_file(system_entry, changed_exec) ||
		    obskwin::KwinPermission::ensure_screenshot() != obskwin::KwinPermission::Status::CreatedTempEntry)
			_exit(4);
		if (std::filesystem::exists(user_entry))
			_exit(5);
		_exit(0);
	}

	int child_status = 0;
	if (!check(waitpid(child, &child_status, 0) == child, "shadow reconciliation subprocess completes"))
		return false;
	return check(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0,
		     "ScreenShot2 shadows refresh and disappear as system entries change in-process");
}

bool run_disabled_permission_setup_process(const std::filesystem::path &user_applications)
{
	const pid_t child = fork();
	if (!check(child >= 0, "disabled-permission subprocess is created"))
		return false;
	if (child == 0)
		_exit(obskwin::KwinPermission::ensure_screenshot() == obskwin::KwinPermission::Status::Granted ? 0 : 1);

	int child_status = 0;
	if (!check(waitpid(child, &child_status, 0) == child, "disabled-permission subprocess completes"))
		return false;
	return check(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0,
		     "ScreenShot2 setup honors KWin's disabled-permission override") &&
	       check(!std::filesystem::exists(user_applications),
		     "disabled permission checks do not create user desktop entries");
}

bool test_screenshot_permission_updates_matching_desktop_service()
{
	std::error_code ec;
	const auto executable = std::filesystem::canonical("/proc/self/exe", ec);
	if (!check(!ec, "test executable resolves to a canonical path"))
		return false;

	TemporaryDirectory temporary;
	if (!check(!temporary.path().empty(), "temporary test directory is created"))
		return false;

	const auto user_data = temporary.path() / "user-data";
	const auto system_data = temporary.path() / "system-data";
	const auto path_bin = temporary.path() / "bin";
	const auto desktop_dir = system_data / "applications";
	std::filesystem::create_directories(desktop_dir, ec);
	if (!check(!ec, "isolated system application directory is created"))
		return false;
	std::filesystem::create_directories(path_bin, ec);
	if (!check(!ec, "isolated PATH directory is created"))
		return false;
	std::filesystem::create_symlink(executable, path_bin / "obs", ec);
	if (!check(!ec, "bare obs command resolves to the test executable"))
		return false;

	ScopedEnvironment xdg_data_home("XDG_DATA_HOME");
	ScopedEnvironment xdg_data_dirs("XDG_DATA_DIRS");
	ScopedEnvironment path("PATH");
	ScopedEnvironment permission_checks("KWIN_WAYLAND_NO_PERMISSION_CHECKS");
	if (!check(xdg_data_home.set(user_data.string()) && xdg_data_dirs.set(system_data.string()) &&
			   path.set(path_bin.string()),
		   "isolated XDG and PATH environment is configured"))
		return false;

	const auto user_applications = user_data / "applications";
	if (!check(permission_checks.set("1"), "permission override is enabled for its regression test") ||
	    !run_disabled_permission_setup_process(user_applications) ||
	    !check(permission_checks.set(""), "permission override is disabled for subsequent setup tests"))
		return false;

	const auto system_entry = desktop_dir / "org.example.obs.desktop";
	const std::string original = "[Desktop Entry]\n"
				     "Type=Application\n"
				     "Name=OBS\n"
				     "Exec=obs %U\n"
				     "X-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1;\n";
	if (!check(write_file(system_entry, original), "system desktop entry with Exec=obs %U is written"))
		return false;

	if (!run_screenshot_setup_process(true,
					  "ScreenShot2 setup runs after screencast setup and recognizes Exec=obs %U"))
		return false;

	const auto user_entry = user_applications / system_entry.filename();
	const auto updated = read_file(user_entry);
	if (!check(updated.has_value(), "user-level shadow entry is created") ||
	    !check(updated->find("# Managed ScreenShot2 permission shadow generated by ") != std::string::npos,
		   "the generated shadow is marked for later reconciliation") ||
	    !check(updated->find("Exec=obs %U") != std::string::npos,
		   "the original Exec command and arguments are preserved") ||
	    !check(updated->find("X-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1;") != std::string::npos,
		   "the screencast interface remains declared") ||
	    !check(updated->find("X-KDE-DBUS-Restricted-Interfaces=org.kde.KWin.ScreenShot2;") != std::string::npos,
		   "the ScreenShot2 interface is added to the effective user entry") ||
	    !check(read_file(system_entry) == original, "the system-wide desktop entry is not modified"))
		return false;

	const std::string updated_system = "[Desktop Entry]\n"
					   "Type=Application\n"
					   "Name=OBS Updated\n"
					   "Exec=obs %U\n"
					   "X-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1;\n";
	const std::string changed_exec = "[Desktop Entry]\n"
					 "Type=Application\n"
					 "Name=OBS Updated\n"
					 "Exec=other-application %U\n"
					 "X-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1;\n";
	return run_screenshot_shadow_reconciliation_process(system_entry, user_entry, updated_system, changed_exec) &&
	       check(!std::filesystem::exists(user_entry), "stale managed shadow no longer shadows the system entry");
}

} // namespace

int main()
{
	return test_screenshot_permission_updates_matching_desktop_service() ? 0 : 1;
}
