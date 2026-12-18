#pragma once

#include "jthread.hpp"
#include <clap/entry.h>
#include <clap/ext/gui.h>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace scuff::os {

// A lock which this process holds for as long as it is alive. The OS lets go of it when the process ends, however it
// ends (a crash included), so another process can tell whether the holder is still around without going by its process
// ID (which can be reused, or belong to a different PID namespace.) It is a file, which is gone or unlocked once the
// holder has gone.
struct instance_lock {
	instance_lock() = default;
	instance_lock(intptr_t handle, std::filesystem::path path) : handle_{handle}, path_{std::move(path)} {}
	instance_lock(const instance_lock&) = delete;
	instance_lock& operator=(const instance_lock&) = delete;
	instance_lock(instance_lock&& rhs) noexcept : handle_{std::exchange(rhs.handle_, INVALID)}, path_{std::move(rhs.path_)} {}
	instance_lock& operator=(instance_lock&& rhs) noexcept {
		if (this != &rhs) {
			release();
			handle_ = std::exchange(rhs.handle_, INVALID);
			path_   = std::move(rhs.path_);
		}
		return *this;
	}
	~instance_lock() { release(); }
	[[nodiscard]] auto is_valid() const -> bool { return handle_ != INVALID; }
private:
	static constexpr intptr_t INVALID = -1;
	// Lets go of the lock and removes the file.
	auto release() -> void;
	intptr_t handle_ = INVALID;
	std::filesystem::path path_;
};

enum class lock_state {
	no_lock, // There is no lock file. (Whoever made the thing it would protect didn't make one, or has gone.)
	held,    // Somebody is alive and holding it.
	free,    // There is a lock file but nobody holds it. Whoever made it has gone.
};

// Creates the lock file (replacing any which is there) and holds it. Throws if that's not possible.
[[nodiscard]] auto acquire_instance_lock(const std::filesystem::path& path) -> instance_lock;
[[nodiscard]] auto get_lock_state(const std::filesystem::path& path) -> lock_state;

// For a child process to find out whether the process which started it is still alive. This is decided by something
// which can't be fooled by the process ID being reused (a handle to the process on Windows, the parent process ID
// elsewhere), where that's possible.
struct parent_process {
	parent_process() = default;
	parent_process(const parent_process&) = delete;
	parent_process& operator=(const parent_process&) = delete;
	parent_process(parent_process&& rhs) noexcept : pid{rhs.pid}, is_parent{rhs.is_parent}, handle{std::exchange(rhs.handle, -1)} {}
	parent_process& operator=(parent_process&& rhs) noexcept {
		if (this != &rhs) {
			release();
			pid       = rhs.pid;
			is_parent = rhs.is_parent;
			handle    = std::exchange(rhs.handle, -1);
		}
		return *this;
	}
	~parent_process() { release(); }
	int pid        = 0;
	bool is_parent = false; // The process is this one's parent (not just a process which this one was told about.)
	intptr_t handle = -1;
private:
	auto release() -> void;
};

// Starts watching the process with this ID, which is expected to be the process which started this one.
[[nodiscard]] auto watch_parent_process(int pid) -> parent_process;
[[nodiscard]] auto is_alive(const parent_process& process) -> bool;

[[nodiscard]] auto could_be_a_vst2_file(const std::filesystem::path& path) -> bool;
// For the helper processes (the sandbox and the scanner), which load plugins that might crash. A crash there is
// expected, and is reported to the client, so it mustn't also put up a message box which waits for someone to click
// it (which the Windows debug CRT does when abort() is called, or an assertion fails.)
auto disable_crash_dialogs() -> void;
[[nodiscard]] auto get_clap_window_api() -> const char*;
[[nodiscard]] auto get_env_search_paths(char path_delimiter) -> std::vector<std::filesystem::path>;
[[nodiscard]] auto get_process_id() -> int;
[[nodiscard]] auto get_system_search_paths() -> std::vector<std::filesystem::path>;
[[nodiscard]] auto is_clap_file(const std::filesystem::path& path) -> bool;
[[nodiscard]] auto is_vst3_file(const std::filesystem::path& path) -> bool;
// Forcibly kills every process with this executable name (without any extension), the way a crash would.
auto kill_processes_named(std::string_view name) -> void;
[[nodiscard]] auto process_is_running(int pid) -> bool;
[[nodiscard]] auto redirect_stream(FILE* stream) -> int;
auto restore_stream(FILE* stream, int old) -> void;
// Returns false if the priority couldn't be raised (e.g. the process isn't allowed realtime scheduling.)
[[nodiscard]] auto set_realtime_priority(scuff::jthread* thread) -> bool;
#if defined(_WIN32)
// The process's command line arguments, as UTF-8. (The narrow ones which Windows gives a program are in the ANSI code
// page, which can't represent every path.)
[[nodiscard]] auto get_utf8_command_line() -> std::vector<std::string>;
#endif

} // scuff::os
