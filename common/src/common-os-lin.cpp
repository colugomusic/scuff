#include "common-constants.hpp"
#include "common-os.hpp"
#include "common-os-dso.hpp"
#include "common-os-posix.hpp"
#include "common-util.hpp"
#include <dlfcn.h>
#include <fstream>
#include <cstdio>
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

// Linux keeps POSIX shared memory in /dev/shm, one file per segment.
auto get_shared_memory_names() -> std::vector<std::string> {
	std::vector<std::string> names;
	std::error_code ec;
	for (const auto& entry : std::filesystem::directory_iterator{"/dev/shm", std::filesystem::directory_options::skip_permission_denied, ec}) {
		names.push_back(entry.path().filename().string());
	}
	return names;
}

auto get_clap_window_api() -> const char* {
	return CLAP_WINDOW_API_X11;
}

auto get_window_id(void* native_handle) -> window_id {
	return {reinterpret_cast<uintptr_t>(native_handle), 0};
}

auto get_vst3_platform_type() -> const char* {
	return "X11EmbedWindowID";
}

auto get_env_search_paths(char path_delimiter) -> std::vector<std::filesystem::path> {
	std::vector<std::filesystem::path> paths;
	if (const auto p = getenv("CLAP_PATH")) {
		for (const auto entry : util::split_list(std::string_view{p}, path_delimiter)) {
			paths.emplace_back(std::string{entry});
		}
	}
	return paths;
}

auto get_system_search_paths(plugin_type type) -> std::vector<std::filesystem::path> {
	std::vector<std::filesystem::path> paths;
	const auto home = getenv("HOME");
	switch (type) {
		case plugin_type::clap: {
			if (home) { paths.push_back(std::filesystem::path(home) / ".clap"); }
			paths.push_back("/usr/lib/clap");
			auto env_paths = get_env_search_paths(':');
			paths.insert(paths.end(), env_paths.begin(), env_paths.end());
			break;
		}
		case plugin_type::vst3: {
			// The VST3 documentation's "Plugin Locations", in its order.
			if (home) { paths.push_back(std::filesystem::path(home) / ".vst3"); }
			paths.push_back("/usr/lib64/vst3");
			paths.push_back("/usr/lib/vst3");
			paths.push_back("/usr/local/lib64/vst3");
			paths.push_back("/usr/local/lib/vst3");
			break;
		}
		default: {
			break;
		}
	}
	return paths;
}

auto is_clap_file(const std::filesystem::path& path) -> bool {
	// (Whether it's a directory can't always be found out, e.g. without permission. Then it's taken to be a file, and
	// loading it says whether it's a plugin.)
	std::error_code ec;
	return
		util::has_extension_case_insensitive(path, CLAP_EXT) &&
		!std::filesystem::is_directory(path, ec);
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
	// (kill can't fail any other way with a signal of 0 and a positive PID. If it somehow did, the process is taken to
	// have gone, as on Windows.)
	return false;
}

// The parent of a process, from /proc/<pid>/stat, or -1. (The name in there is in parentheses and can contain anything,
// spaces and parentheses included, so the fields are found after the last ')'.)
[[nodiscard]] static
auto get_parent_pid(const std::filesystem::path& proc_dir) -> pid_t {
	std::ifstream stat_file{proc_dir / "stat"};
	std::string stat;
	if (!std::getline(stat_file, stat)) {
		return -1;
	}
	const auto close = stat.rfind(')');
	if (close == std::string::npos) {
		return -1;
	}
	char state = 0;
	int ppid   = -1;
	if (std::sscanf(stat.c_str() + close + 1, " %c %d", &state, &ppid) != 2) {
		return -1;
	}
	return static_cast<pid_t>(ppid);
}

auto kill_child_processes_named(std::string_view name) -> void {
	// The kernel only keeps the first 15 characters of a process's name.
	const auto comm_name = name.substr(0, 15);
	const auto self      = getpid();
	std::error_code ec;
	for (const auto& entry : std::filesystem::directory_iterator{"/proc", ec}) {
		const auto pid_str = entry.path().filename().string();
		if (pid_str.empty() || !std::all_of(pid_str.begin(), pid_str.end(), [](char c) { return c >= '0' && c <= '9'; })) {
			continue;
		}
		std::ifstream comm_file{entry.path() / "comm"};
		std::string comm;
		if (std::getline(comm_file, comm) && comm == comm_name && get_parent_pid(entry.path()) == self) {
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
		// The stream's descriptor goes back to what it was.
		dup2(old, fileno(stream));
		close(old);
	}
}

auto set_realtime_priority(scuff::jthread* thread, std::chrono::nanoseconds) -> bool {
	// (SCHED_FIFO has no use for the period.)
	// A high realtime priority, but not the highest. The very top is better left to the kernel's own
	// threads (on Linux, interrupt handlers run as SCHED_FIFO threads at priority 50, and watchdogs at 99.)
	static constexpr auto PRIORITY = 70;
	const auto handle = thread->native_handle();
	struct sched_param param;
	param.sched_priority = std::clamp(PRIORITY, sched_get_priority_min(SCHED_FIFO), sched_get_priority_max(SCHED_FIFO));
	return pthread_setschedparam(handle, SCHED_FIFO, &param) == 0;
}

} // scuff::os
