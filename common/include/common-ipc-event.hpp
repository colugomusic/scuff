#pragma once

#include <atomic>
#include <chrono>
#include <climits>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string_view>

// Cross-platform IPC signaling.
// Assumes that at most one thread will be waiting on an event at any time.
// Events are reset by the waiting thread after being signaled.
// Waiting can spuriously succeed on some platforms (e.g. if an event was set
// but the thing it was set for was already handled) so callers should always
// re-check whatever condition the event is signaling.

// scuff::ipc::shared_event can be created in shared memory, allowing other
// processes to create a scuff::ipc::local_event from it.

// scuff::ipc::local_event is the process's local view of the event.

// Implementation:
//  - Windows: Event objects
//  - Linux:   Futexes
//  - macOS:   POSIX Semaphores

namespace scuff::ipc {

struct shared_event;

struct local_event_create { shared_event* shared; };
struct local_event_open   { shared_event* shared; };

// Name is only required for macOS.
struct shared_event_create { shared_event* shared; std::string_view name; };

// Some platforms' events are system objects with names, which outlast a process that crashes without removing them
// (macOS: a POSIX named semaphore lasts until the next reboot.) A process which calls set_record_file has the names of
// the ones it creates written to that file, so that once it has gone, another process can remove them with
// unlink_recorded. Elsewhere, both do nothing.
//   inline auto set_record_file(const std::filesystem::path& path) -> void; // An empty path stops the recording.
//   inline auto unlink_recorded(const std::filesystem::path& path) -> void;

} // scuff::ipc

#if defined(_WIN32) ////////////////////////////////////////////////////////////////////

#define NOMINMAX
#include <SDKDDKVer.h>
#include <boost/asio.hpp> // Included to resolve header conflicts
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <random>
#include <string>
#include <Windows.h>
#include <cwctype>

namespace scuff::ipc::detail {

[[nodiscard]] static
auto shorten(std::wstring_view s) -> std::string {
	if (s.empty()) {
		return std::string();
	}
	int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), NULL, 0, NULL, NULL);
	std::string buf;
	buf.resize(n);
	WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), &buf[0], n, NULL, NULL);
	return buf;
}

[[nodiscard]] static
auto win32_error_message(int err) -> std::string {
	auto buf      = std::array<wchar_t, 1000>{};
	auto buf_size = static_cast<DWORD>(std::size(buf));
	buf[0] = 0;
	const auto size = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), buf.data(), buf_size, NULL);
	if (size == 0) {
		// There's no message for it.
		return std::format("[{}]", err);
	}
	// Removing trailing whitespace characters
	for (auto pos = buf.rbegin(); pos != buf.rend() && std::iswspace(*pos); pos++) {
		*pos = '\0';
	}
	return std::format("{} [{}]", shorten(buf.data()), err);
}

} // scuff::ipc::detail

namespace scuff::ipc {

// The event is a named, auto-reset event object. The name is random, so nobody can guess it, and it is all that the
// sandbox needs to open the event. (Duplicating the creator's handle instead would mean giving the sandbox a handle to
// the client process with PROCESS_DUP_HANDLE access, which is as good as full control of the client.)
struct shared_event {
	char name[64];
};

static
auto init(shared_event_create create) -> void {
	auto rd = std::random_device{};
	const auto name = std::format("Local\\scuff-{:08x}{:08x}{:08x}{:08x}", rd(), rd(), rd(), rd());
	static_assert(sizeof(shared_event::name) > 48);
	std::snprintf(create.shared->name, sizeof(create.shared->name), "%s", name.c_str());
}

// See set_record_file at the top. Nothing outlasts a process here.
inline auto set_record_file(const std::filesystem::path&) -> void {}
inline auto unlink_recorded(const std::filesystem::path&) -> void {}

} // scuff::ipc

namespace scuff::ipc::detail {

// The name comes from shared memory, so it isn't assumed to be terminated.
[[nodiscard]] static
auto get_name(const shared_event& shared) -> std::string {
	return std::string(shared.name, strnlen(shared.name, sizeof(shared.name)));
}

struct win32_local_event {
	win32_local_event() = default;
	win32_local_event(local_event_create c) {
		const auto name = get_name(*c.shared);
		// Auto-reset: a wait which is woken consumes the signal, and setting it twice before it's waited on is one signal.
		h = CreateEventA(nullptr, FALSE, FALSE, name.c_str());
		if (!h) {
			throw std::runtime_error{std::format("CreateEvent('{}') failed: '{}'", name, win32_error_message(GetLastError()))};
		}
		if (GetLastError() == ERROR_ALREADY_EXISTS) {
			// Somebody else has an event with this name. It isn't ours.
			CloseHandle(h);
			h = 0;
			throw std::runtime_error{std::format("CreateEvent('{}') failed: the event already exists", name)};
		}
	}
	win32_local_event(local_event_open o) {
		const auto name = get_name(*o.shared);
		h = OpenEventA(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name.c_str());
		if (!h) {
			throw std::runtime_error{std::format("OpenEvent('{}') failed: '{}'", name, win32_error_message(GetLastError()))};
		}
	}
	win32_local_event(win32_local_event&& other) noexcept
		: h{other.h}
	{
		other.h = 0;
	}
	win32_local_event& operator=(win32_local_event&& other) noexcept {
		if (this != &other) {
			if (h) { CloseHandle(h); }
			h = other.h;
			other.h = 0;
		}
		return *this;
	}
	~win32_local_event() {
		if (h) { CloseHandle(h); }
	}
	HANDLE h = 0;
};

struct local_event_impl {
	win32_local_event event;
};

static
auto set(const local_event_impl* impl) -> void {
	if (!SetEvent(impl->event.h)) {
		auto msg = std::format("SetEvent failed: '{}'", win32_error_message(GetLastError()));
		throw std::runtime_error{msg};
	}
} 

static
// Returns false if the wait timed out.
auto wait(const local_event_impl* impl, std::chrono::milliseconds timeout) -> bool {
	const auto ms     = timeout.count() < 0 ? INFINITE : static_cast<DWORD>(std::min<int64_t>(timeout.count(), INFINITE - 1));
	const auto result = WaitForSingleObject(impl->event.h, ms);
	if (result == WAIT_TIMEOUT) {
		return false;
	}
	if (result != WAIT_OBJECT_0) {
		auto msg = std::format("WaitForSingleObject failed: '{}'", win32_error_message(GetLastError()));
		throw std::runtime_error{msg};
	}
	// The event is auto-reset, so the signal has been consumed by this wait.
	return true;
} 

static auto init(local_event_impl* impl, local_event_create create) -> void { impl->event = win32_local_event{create}; } 
static auto init(local_event_impl* impl, local_event_open open) -> void     { impl->event = win32_local_event{open}; } 

} // scuff::ipc::detail

#elif defined(__linux__) ///////////////////////////////////////////////////////////////

#include <ctime>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace scuff::ipc {

struct shared_event {
	std::atomic<uint32_t> word;
};

// Only the side which creates the event calls this, before the other side has the shared memory. (Fresh shared memory is
// zero-filled anyway, but the event shouldn't depend on that.)
static auto init(shared_event_create create) -> void {
	create.shared->word.store(0, std::memory_order_relaxed);
}

// See set_record_file at the top. Nothing outlasts a process here.
inline auto set_record_file(const std::filesystem::path&) -> void {}
inline auto unlink_recorded(const std::filesystem::path&) -> void {}

} // scuff::ipc

namespace scuff::ipc::detail {

struct local_event_impl {
	shared_event* shared;
};

static
// timeout is relative. If it is null then the wait is infinite.
// May return spuriously (EINTR, or the value changing.) The caller must check.
auto futex_wait(std::atomic<uint32_t>* word, uint32_t expected_value, const timespec* timeout) -> void {
	syscall(SYS_futex, word, FUTEX_WAIT, expected_value, timeout, nullptr, 0);
}

static
auto futex_wake_all(std::atomic<uint32_t>* word) -> void {
	syscall(SYS_futex, word, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
}

static
auto set(const local_event_impl* impl) -> void {
	impl->shared->word.store(1, std::memory_order_release);
	futex_wake_all(&impl->shared->word);
} 

static
// Returns false if the wait timed out.
auto wait(const local_event_impl* impl, std::chrono::milliseconds timeout) -> bool {
	auto& word = impl->shared->word;
	// Consume the signal atomically so that a set() which happens right
	// after we wake up is never lost.
	if (word.exchange(0, std::memory_order_acquire) != 0) {
		return true;
	}
	const auto infinite = timeout.count() < 0;
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	for (;;) {
		timespec ts;
		if (!infinite) {
			const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - std::chrono::steady_clock::now());
			if (remaining.count() <= 0) {
				return false;
			}
			ts.tv_sec  = static_cast<time_t>(remaining.count() / 1'000'000'000);
			ts.tv_nsec = static_cast<long>(remaining.count() % 1'000'000'000);
		}
		futex_wait(&word, 0, infinite ? nullptr : &ts);
		if (word.exchange(0, std::memory_order_acquire) != 0) {
			return true;
		}
	}
} 

static auto init(local_event_impl* impl, local_event_create create) -> void { impl->shared = create.shared; } 
static auto init(local_event_impl* impl, local_event_open open) -> void     { impl->shared = open.shared; } 

} // scuff::ipc::detail

#elif defined(__APPLE__) ///////////////////////////////////////////////////////////////

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <functional>
#include <fcntl.h>
#include <format>
#include <fstream>
#include <mutex>
#include <random>
#include <semaphore.h>
#include <string>
#include <sys/stat.h>
#include <time.h>

namespace scuff::ipc {

struct shared_event {
	char name[100];
};

static
auto init(shared_event_create create) -> void {
	// POSIX semaphore names are limited to PSEMNAMLEN (31) characters on macOS, which a shared memory ID can easily
	// be longer than. So the name is made from a hash of the ID instead, which is always short enough, and a random part,
	// so that two IDs with the same hash can't give two live events the same name. (The creator removes whatever has
	// the name before it makes its own, see posix_local_event, which would take another client's away.) The name is
	// only ever read from the shared memory, never worked out again. "/scuff" + 16 + 8 characters is 30.
	auto rd = std::random_device{};
	const auto name = std::format("/scuff{:016x}{:08x}", std::hash<std::string_view>{}(create.name), uint32_t(rd()));
	static_assert(sizeof(shared_event::name) > 31);
	std::snprintf(create.shared->name, sizeof(create.shared->name), "%s", name.c_str());
}

} // scuff::ipc

namespace scuff::ipc::detail {

struct record_file_t {
	std::mutex mutex;
	std::filesystem::path path;
};

inline record_file_t record_file;

// Never throws: a semaphore which isn't recorded is only a leak if this process crashes.
inline
auto record(const char* name) noexcept -> void {
	try {
		const auto lock = std::lock_guard{record_file.mutex};
		if (record_file.path.empty()) {
			return;
		}
		std::ofstream file{record_file.path, std::ios::app};
		file << name << '\n';
	}
	catch (...) {}
}

} // scuff::ipc::detail

namespace scuff::ipc {

// See the top of the file.
inline
auto set_record_file(const std::filesystem::path& path) -> void {
	const auto lock = std::lock_guard{detail::record_file.mutex};
	detail::record_file.path = path;
}

// See the top of the file. The names which have already been unlinked (by a clean shutdown) are simply not there.
inline
auto unlink_recorded(const std::filesystem::path& path) -> void {
	std::ifstream file{path};
	std::string name;
	while (std::getline(file, name)) {
		if (!name.empty()) {
			sem_unlink(name.c_str());
		}
	}
}

} // scuff::ipc

namespace scuff::ipc::detail {

struct posix_local_event {
	posix_local_event() = default;
	posix_local_event(local_event_create c) {
		// The creator owns the name. Remove any stale semaphore left over from a previous
		// run (it might have a leftover count) and unlink the name when we are done with it.
		// The opener must not unlink it, otherwise a restarted sandbox couldn't open it again.
		sem_unlink(c.shared->name);
		sem        = sem_open(c.shared->name, O_CREAT | O_EXCL, S_IRUSR | S_IWUSR, 0);
		owned_name = c.shared->name;
		if (sem == SEM_FAILED) {
			owned_name.clear();
			throw std::runtime_error{std::format("sem_open('{}', O_CREAT) failed: '{}'", std::string_view{c.shared->name}, std::strerror(errno))};
		}
		record(c.shared->name);
	}
	posix_local_event(local_event_open o)
		: sem{sem_open(o.shared->name, 0)}
	{
		if (sem == SEM_FAILED) {
			throw std::runtime_error{std::format("sem_open('{}') failed: '{}'", std::string_view{o.shared->name}, std::strerror(errno))};
		}
	}
	posix_local_event(posix_local_event&& other) noexcept
		: sem{other.sem}
		, owned_name{std::move(other.owned_name)}
	{
		other.sem = nullptr;
		other.owned_name.clear();
	}
	posix_local_event& operator=(posix_local_event&& other) noexcept {
		release();
		sem        = other.sem;
		owned_name = std::move(other.owned_name);
		other.sem  = nullptr;
		other.owned_name.clear();
		return *this;
	}
	~posix_local_event() {
		release();
	}
	sem_t* sem = nullptr;
	std::string owned_name;
private:
	auto release() -> void {
		if (sem) { sem_close(sem); }
		if (!owned_name.empty()) { sem_unlink(owned_name.c_str()); }
		sem = nullptr;
		owned_name.clear();
	}
};

struct local_event_impl {
	posix_local_event event;
};

static
auto set(const local_event_impl* impl) -> void {
	if (sem_post(impl->event.sem) != 0) {
		auto msg = std::format("sem_post failed: '{}'", std::strerror(errno));
		throw std::runtime_error{msg};
	}
} 

static
// A semaphore counts, but an event doesn't: setting it twice before it's waited on is one signal, as on the other
// platforms. So whatever else was posted before a wait woke up is consumed along with it. (Everybody who waits checks
// their condition again afterwards, so nothing which was signaled before this is missed.) Otherwise the count could
// grow without limit, e.g. when several sandboxes signal the client in a cycle and the client only needs one wake-up,
// and every later wait would return straight away until sem_post finally failed with EOVERFLOW.
auto drain(const local_event_impl* impl) -> void {
	while (sem_trywait(impl->event.sem) == 0) {}
}

static
// Returns false if the wait timed out.
// macOS has no sem_timedwait so a timed wait polls with a short sleep.
auto wait(const local_event_impl* impl, std::chrono::milliseconds timeout) -> bool {
	if (timeout.count() < 0) {
		while (sem_wait(impl->event.sem) != 0) {
			if (errno != EINTR) {
				auto msg = std::format("sem_wait failed: '{}'", std::strerror(errno));
				throw std::runtime_error{msg};
			}
		}
		drain(impl);
		return true;
	}
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	for (;;) {
		if (sem_trywait(impl->event.sem) == 0) {
			drain(impl);
			return true;
		}
		if (errno != EAGAIN && errno != EINTR) {
			auto msg = std::format("sem_trywait failed: '{}'", std::strerror(errno));
			throw std::runtime_error{msg};
		}
		if (std::chrono::steady_clock::now() >= deadline) {
			return false;
		}
		timespec ts{0, 100'000}; // 100us
		nanosleep(&ts, nullptr);
	}
} 

static auto init(local_event_impl* impl, local_event_create create) -> void { impl->event = posix_local_event{create}; } 
static auto init(local_event_impl* impl, local_event_open open) -> void     { impl->event = posix_local_event{open}; } 

} // scuff::ipc::detail

#endif

namespace scuff::ipc {

struct local_event {
	local_event() = default;
	local_event(local_event_create create)  { ipc::detail::init(&impl, create); }
	local_event(local_event_open open)      { ipc::detail::init(&impl, open); }
	auto set() const -> void                { ipc::detail::set(&impl); }
	// Wait forever for the event to be set.
	auto wait() const -> void               { ipc::detail::wait(&impl, std::chrono::milliseconds{-1}); }
	// Wait for the event to be set. Returns false if the timeout expired first.
	auto wait_for(std::chrono::milliseconds timeout) const -> bool { return ipc::detail::wait(&impl, timeout); }
private:
	detail::local_event_impl impl;
};

} // scuff::ipc
