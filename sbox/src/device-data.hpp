#pragma once

// The types which every kind of device (CLAP, VST3) has in common. Included by data.hpp and by the per-format data
// headers (clap-data.hpp), so nothing here can depend on the app or the model.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <variant>
#include <vector>
#include <boost/container/static_vector.hpp>
#include <boost/static_string.hpp>
#include <readerwriterqueue.h>

namespace bc = boost::container;

template <typename T> using rwq = moodycamel::ReaderWriterQueue<T>;

namespace scuff::sbox {

struct app;

struct device_atomic_flags {
	enum e {
		processing           = 1 << 0,
		schedule_callback    = 1 << 1,
		schedule_restart     = 1 << 2,
		schedule_param_flush = 1 << 3,
		schedule_process     = 1 << 4,
		schedule_panic       = 1 << 5,
		// The plugin has been activated and not deactivated since. Main thread only. (Not the same as the per-format
		// "active" flag, which says whether the audio thread may process it. A deactivation which couldn't get the audio
		// thread out of the plugin clears that, but leaves the plugin activated, so it has to be deactivated later.)
		plugin_activated     = 1 << 6,
		// The plugin says its latency has changed, so the client has to be told. (CLAP plugins are only supposed to change
		// it while they're being activated, after which it's reported anyway, but they say so with latency.changed.)
		schedule_latency_report = 1 << 7,
		// The device has just been activated, so its outputs are to be silenced before it's next processed (see
		// zero_outputs_if_scheduled.)
		schedule_zero_outputs   = 1 << 8,
	};
	std::atomic<int> value = 0;
};

// How bad something which a device (or the host, about a device) logged is. Each format's severities map onto these.
enum class log_severity { debug, info, warning, error };

// A log message goes through the device's log queue in pieces, so that the queue's elements stay small and nothing
// allocates. (It can be logged from the audio thread.)
namespace log_msg {

struct begin { log_severity severity; };
struct end {};
struct text { static constexpr size_t MAX = 64; boost::static_string<MAX> text; };

using msg = std::variant<begin, end, text>;

} // log_msg

struct device_log_collector {
	std::optional<log_severity> severity;
	std::vector<boost::static_string<log_msg::text::MAX>> chunks;
};

// What a file descriptor is watched for, or is ready for. (The same values as CLAP's CLAP_POSIX_FD_*, but they're ours.)
namespace fd_flags {
enum : uint32_t {
	read  = 1 << 0,
	write = 1 << 1,
	error = 1 << 2,
};
} // fd_flags

struct fd_watch {
	int fd;
	uint32_t flags; // fd_flags
};

// A timer which the plugin registered. The main loop calls it back. Main thread only.
struct device_timer {
	uint64_t id;
	std::chrono::steady_clock::duration period;
	std::chrono::steady_clock::time_point next;
	std::function<void()> callback;
};

// A file descriptor which the plugin registered. The main loop calls it back when it's ready. Main thread only.
struct device_fd {
	int fd;
	uint32_t flags; // fd_flags: what it's watched for.
	std::function<void(uint32_t ready_flags)> callback;
};

// The channel pointers which a plugin is given for its audio ports, in one direction. Each port's channels point into
// its shared memory buffer, or into a private buffer if the port has more channels than the shared memory buffer.
struct channel_buffers {
	std::vector<std::vector<float*>> arrays;   // The channel pointers of each port.
	std::vector<std::vector<float>> scratch;   // Private buffers, for ports that are wider than the shared memory buffers. Empty for all other ports.
	std::vector<std::span<float>> shm_buffers; // The shared memory buffer of each port.
};

} // scuff::sbox
