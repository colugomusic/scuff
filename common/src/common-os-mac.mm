#include "common-constants.hpp"
#include "common-os.hpp"
#include "common-os-dso.hpp"
#include "common-os-posix.hpp"
#include "common-util.hpp"
#include <AppKit/AppKit.h>
#include <CoreFoundation/CoreFoundation.h>
#include <flux.hpp>
#include <Foundation/Foundation.h>
#include <algorithm>
#include <libproc.h>
#include <pthread.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <sched.h>
#include <signal.h>
#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>

namespace scuff::os::dso {

auto find_fn(void* lib, const dso::fn_name& fn_name) -> void* {
	auto cs = CFStringCreateWithBytes(kCFAllocatorDefault, (uint8_t*)fn_name.value.c_str(), fn_name.value.size(), kCFStringEncodingUTF8, false);
	auto db = CFBundleGetDataPointerForName((CFBundleRef)(lib), cs);
	CFRelease(cs);
	return db;
}

auto open_lib(const dso::path& path) -> void* {
	auto ps = path.value.u8string();
	auto cs = CFStringCreateWithBytes(kCFAllocatorDefault, (uint8_t*)ps.c_str(), ps.size(), kCFStringEncodingUTF8, false);
	auto bundleURL = CFURLCreateWithFileSystemPath(kCFAllocatorDefault, cs, kCFURLPOSIXPathStyle, true);
	auto bundle = CFBundleCreate(kCFAllocatorDefault, bundleURL);
	CFRelease(bundleURL);
	CFRelease(cs); 
	return bundle;

}

auto release_lib(void* lib) -> void {
	auto bundle = reinterpret_cast<CFTypeRef>(lib);
	CFRelease(bundle);
}

} // scuff::os::dso

namespace scuff::os {

auto could_be_a_vst2_file(const std::filesystem::path& path) -> bool {
	return path.extension() == ".dylib";
}

auto disable_crash_dialogs() -> void {
	// There aren't any.
}

auto get_process_id() -> int {
	return getpid();
}

// macOS has no way to list POSIX shared memory segments.
auto get_shared_memory_names() -> std::vector<std::string> {
	return {};
}

auto get_clap_window_api() -> const char* {
	return CLAP_WINDOW_API_COCOA;
}

// (No AppKit class is named here, only messages sent, so that programs which don't use AppKit don't have to link to it.)
auto get_window_id(void* native_handle) -> window_id {
	if (!native_handle) {
		return {};
	}
	const id object       = (__bridge id)(native_handle);
	const id window       = [object respondsToSelector: @selector(windowNumber)] ? object : [(NSView*)(object) window];
	const auto number     = [(NSWindow*)(window) windowNumber];
	// (A window which hasn't been given a number yet has one which isn't positive. The process is enough then.)
	return {number > 0 ? uint64_t(number) : 0, uint64_t(getpid())};
}

auto get_vst3_platform_type() -> const char* {
	return "NSView";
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
	if (type != plugin_type::clap && type != plugin_type::vst3) {
		return paths;
	}
	const auto folder = type == plugin_type::clap ? "CLAP" : "VST3";
	// The user's Library first, then the computer's (and, for VST3, the network's.)
	auto *fileManager = [NSFileManager defaultManager];
	auto *userLibURLs = [fileManager URLsForDirectory:NSLibraryDirectory inDomains:NSUserDomainMask];
	auto *sysLibURLs = [fileManager URLsForDirectory:NSLibraryDirectory inDomains:NSLocalDomainMask];
	if (userLibURLs && [userLibURLs count] > 0) {
		auto *u = [userLibURLs objectAtIndex:0];
		paths.push_back(std::filesystem::path{[u fileSystemRepresentation]} / "Audio" / "Plug-Ins" / folder);
	}
	if (sysLibURLs && [sysLibURLs count] > 0) {
		auto *u = [sysLibURLs objectAtIndex:0];
		paths.push_back(std::filesystem::path{[u fileSystemRepresentation]} / "Audio" / "Plug-Ins" / folder);
	}
	if (type == plugin_type::vst3) {
		paths.push_back("/Network/Library/Audio/Plug-Ins/VST3");
	}
	if (type == plugin_type::clap) {
		auto env_paths = get_env_search_paths(':');
		paths.insert(paths.end(), env_paths.begin(), env_paths.end());
	}
	return paths;
}

auto is_clap_file(const std::filesystem::path& path) -> bool {
	// (Whether it's a directory can't always be found out, e.g. without permission. Then it isn't a bundle, as far as
	// this goes.)
	std::error_code ec;
	return
		util::has_extension_case_insensitive(path, CLAP_EXT) &&
		std::filesystem::is_directory(path, ec);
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

auto kill_child_processes_named(std::string_view name) -> void {
	const auto self = getpid();
	const auto count = proc_listallpids(nullptr, 0);
	if (count <= 0) {
		return;
	}
	auto pids = std::vector<pid_t>(static_cast<size_t>(count) * 2);
	const auto found = proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
	for (int i = 0; i < found; i++) {
		char proc_name_buf[2 * MAXCOMLEN + 1] = {};
		if (proc_name(pids[i], proc_name_buf, sizeof(proc_name_buf)) <= 0 || name != proc_name_buf) {
			continue;
		}
		struct proc_bsdinfo info = {};
		if (proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &info, sizeof(info)) == sizeof(info) && static_cast<pid_t>(info.pbi_ppid) == self) {
			kill(pids[i], SIGKILL);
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

auto set_realtime_priority(scuff::jthread* thread, std::chrono::nanoseconds period) -> bool {
	// On macOS, audio threads are meant to use the time-constraint policy, not SCHED_FIFO: the scheduler then knows how
	// often the thread has to work, how much time it needs each time, and by when it has to be done. Each period (one
	// audio buffer) it may compute for up to half of the period, which has to be done by the end of the period. The
	// scheduler doesn't take a computation of less than 50us, or (to be safe) more than 50ms.
	// If the period isn't known, the thread is aperiodic, with generous numbers.
	using namespace std::chrono_literals;
	const auto periodic    = period > 0ns;
	const auto constraint  = periodic ? period : std::chrono::nanoseconds{10ms};
	const auto computation = std::clamp<std::chrono::nanoseconds>(constraint / 2, 50us, 50ms);
	mach_timebase_info_data_t timebase{};
	if (mach_timebase_info(&timebase) != KERN_SUCCESS || timebase.numer == 0) {
		return false;
	}
	const auto to_abs = [&timebase](std::chrono::nanoseconds ns) {
		return static_cast<uint32_t>(static_cast<double>(ns.count()) * timebase.denom / timebase.numer);
	};
	thread_time_constraint_policy_data_t policy{};
	policy.period      = periodic ? to_abs(period) : 0;
	policy.computation = to_abs(computation);
	policy.constraint  = to_abs(std::max(constraint, computation));
	policy.preemptible = TRUE;
	const auto mach_thread = pthread_mach_thread_np(thread->native_handle());
	return thread_policy_set(mach_thread, THREAD_TIME_CONSTRAINT_POLICY, reinterpret_cast<thread_policy_t>(&policy), THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS;
}

} // scuff::os
