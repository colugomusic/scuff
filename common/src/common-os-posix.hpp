#pragma once

// The parts of common-os.hpp which are the same on Linux and macOS. Included by their source files.

#include "common-os.hpp"
#include <cerrno>
#include <fcntl.h>
#include <format>
#include <optional>
#include <random>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace scuff::os {

auto set_env(const char* name, const char* value) -> void {
	if (value) { ::setenv(name, value, 1); }
	else       { ::unsetenv(name); }
}

auto get_parent_process_id() -> std::optional<int> {
	return int(::getppid());
}

auto instance_lock::release() -> void {
	if (handle_ == INVALID) {
		return;
	}
	// Removed before it's let go of, so nobody else can see it unlocked and remove it at the same time.
	if (!path_.empty()) {
		::unlink(path_.c_str());
	}
	::close(int(handle_));
	handle_ = INVALID;
}

auto acquire_instance_lock(const std::filesystem::path& path) -> instance_lock {
	// The file is made and locked under a name of its own, then given the real name. So anybody who opens the real one
	// finds it already locked (as long as we're alive.)
	std::random_device rd;
	const auto temp = std::filesystem::path{path.string() + std::format(".{:08x}{:08x}", rd(), rd())};
	// O_CLOEXEC: the child processes (the sandboxes) mustn't inherit the lock, or it would outlive us.
	const auto fd = ::open(temp.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd == -1) {
		throw std::runtime_error(std::format("Couldn't create the lock file '{}' (errno {})", temp.string(), errno));
	}
	if (::flock(fd, LOCK_EX | LOCK_NB) != 0 || ::rename(temp.c_str(), path.c_str()) != 0) {
		const auto error = errno;
		::unlink(temp.c_str());
		::close(fd);
		throw std::runtime_error(std::format("Couldn't create the lock file '{}' (errno {})", path.string(), error));
	}
	return instance_lock{fd, path};
}

auto get_lock_state(const std::filesystem::path& path) -> lock_state {
	const auto fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd == -1) {
		// If it's there but can't be opened then assume the worst, which is that somebody is using it.
		return errno == ENOENT ? lock_state::no_lock : lock_state::held;
	}
	// If this fails it's EWOULDBLOCK, or something else, which is again assumed to be the worst.
	const auto locked = ::flock(fd, LOCK_SH | LOCK_NB) != 0;
	::close(fd);
	return locked ? lock_state::held : lock_state::free;
}

auto parent_process::release() -> void {}

auto watch_parent_process(int pid) -> parent_process {
	parent_process out;
	out.pid       = pid;
	out.is_parent = ::getppid() == pid;
	return out;
}

auto is_alive(const parent_process& process) -> bool {
	if (process.is_parent) {
		// When a process's parent dies, the process is given another one (init, or a subreaper.) That can't be fooled by
		// the process ID being given to some other process.
		return ::getppid() == process.pid;
	}
	return process_is_running(process.pid);
}

} // scuff::os
