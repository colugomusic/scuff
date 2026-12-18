#include "common-constants.hpp"
#include "common-os.hpp"
#include "common-os-dso.hpp"
#include "common-os-posix.hpp"
#include "common-util.hpp"
#include <dlfcn.h>
#include <fstream>
#include <flux.hpp>
#include <algorithm>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>

namespace scuff::os::dso {

auto find_fn(void* lib, const dso::fn_name& fn_name) -> void* {
	return dlsym(lib, fn_name.value.c_str());
}

auto open_lib(const dso::path& path) -> void* {
	return dlopen(path.value.c_str(), RTLD_LOCAL | RTLD_LAZY);
}

auto release_lib(void* lib) -> void {
	dlclose(lib);
}

} // scuff::os::dso

namespace scuff::os {

auto could_be_a_vst2_file(const std::filesystem::path& path) -> bool {
	return path.extension() == ".so";
}

auto disable_crash_dialogs() -> void {
	// There aren't any.
}

auto get_process_id() -> int {
	return getpid();
}

auto get_clap_window_api() -> const char* {
	return CLAP_WINDOW_API_X11;
}

auto get_env_search_paths(char path_delimiter) -> std::vector<std::filesystem::path> {
	if (auto p = getenv("CLAP_PATH")) {
		return flux::from(std::string(p))
			.split_string(path_delimiter)
			.to<std::vector<std::filesystem::path>>();
	}
	return {};
}

auto get_system_search_paths() -> std::vector<std::filesystem::path> {
	std::vector<std::filesystem::path> paths;
	paths.push_back("/usr/lib/clap");
	if (const auto home = getenv("HOME")) {
		paths.push_back(std::filesystem::path(home) / std::filesystem::path(".clap"));
	}
	auto env_paths = get_env_search_paths(':');
	paths.insert(paths.end(), env_paths.begin(), env_paths.end());
	return paths;
}

auto is_clap_file(const std::filesystem::path& path) -> bool {
	return
		!std::filesystem::is_directory(path) &&
		util::has_extension_case_insensitive(path, CLAP_EXT);
}

auto is_vst3_file(const std::filesystem::path& path) -> bool {
	return util::has_extension_case_insensitive(path, VST3_EXT);
}

auto process_is_running(int pid) -> bool {
	if (kill(pid, 0) == 0) {
		return true; // Process is running
	}
	else {
		if (errno == ESRCH) {
			// ESRCH: No such process
			return false;
		}
		else if (errno == EPERM) {
			// EPERM: Process exists but no permission to signal it
			return true;
		}
	}
	return false;
}

auto kill_processes_named(std::string_view name) -> void {
	// The kernel only keeps the first 15 characters of a process's name.
	const auto comm_name = name.substr(0, 15);
	std::error_code ec;
	for (const auto& entry : std::filesystem::directory_iterator{"/proc", ec}) {
		const auto pid_str = entry.path().filename().string();
		if (pid_str.empty() || !std::all_of(pid_str.begin(), pid_str.end(), [](char c) { return c >= '0' && c <= '9'; })) {
			continue;
		}
		std::ifstream comm_file{entry.path() / "comm"};
		std::string comm;
		if (std::getline(comm_file, comm) && comm == comm_name) {
			kill(static_cast<pid_t>(std::stoi(pid_str)), SIGKILL);
		}
	}
}

// The stream's file descriptor is pointed at /dev/null (the FILE itself is left alone, so if anything goes wrong it
// still works.) Returns a copy of the original descriptor, for restore_stream, or -1 if nothing was redirected.
auto redirect_stream(FILE* stream) -> int {
	fflush(stream);
	const auto old = dup(fileno(stream));
	if (old == -1) {
		return -1;
	}
	const auto null_fd = open("/dev/null", O_WRONLY);
	if (null_fd == -1 || dup2(null_fd, fileno(stream)) == -1) {
		if (null_fd != -1) { close(null_fd); }
		close(old);
		return -1;
	}
	close(null_fd);
	return old;
}

auto restore_stream(FILE* stream, int old) -> void {
	if (old != -1) {
		fflush(stream);
		// Restore the original stdout on Unix-like systems
		dup2(old, fileno(stream));
		close(old);
	}
}

auto set_realtime_priority(scuff::jthread* thread) -> bool {
	// A high realtime priority, but not the highest. The very top is better left to the kernel's own
	// threads (on Linux, interrupt handlers run as SCHED_FIFO threads at priority 50, and watchdogs at 99.)
	static constexpr auto PRIORITY = 70;
	const auto handle = thread->native_handle();
	struct sched_param param;
	param.sched_priority = std::clamp(PRIORITY, sched_get_priority_min(SCHED_FIFO), sched_get_priority_max(SCHED_FIFO));
	return pthread_setschedparam(handle, SCHED_FIFO, &param) == 0;
}

} // scuff::os
