#pragma once

#include "common-ipc-event.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <mutex>
#include "jthread.hpp"

namespace scuff::signaling {

struct group_local_data;
struct group_shm_data;
struct sandbox_local_data;
struct sandbox_shm_data;
struct clientside_group         { group_local_data* local; group_shm_data* shm; };
struct clientside_group_init    { std::string_view group_shmid; signaling::clientside_group group; };
struct clientside_sandbox       { sandbox_local_data* local; sandbox_shm_data* shm; };
struct clientside_sandbox_init  { std::string_view sbox_shmid; signaling::clientside_sandbox sandbox; };
struct sandboxside_group        { group_local_data* local; group_shm_data* shm; };
struct sandboxside_group_init   { std::string_view group_shmid; signaling::sandboxside_group group; };
struct sandboxside_sandbox      { sandbox_local_data* local; sandbox_shm_data* shm; };
struct sandboxside_sandbox_init { std::string_view sbox_shmid; signaling::sandboxside_sandbox sandbox; };

enum class client_wait_result {
	done,
	not_responding, // Timed out, or the wait was aborted. Some sandboxes did not finish the cycle.
};

enum class sandbox_wait_result {
	signaled,
	stop_requested,
	// The sandbox woke its own audio thread to do something which isn't a processing cycle.
	interrupted,
};

// Every processing cycle has an epoch number (always > 0.) The client starts a cycle by
// writing the epoch to each sandbox it wants to process and signaling it. Each sandbox
// reports completion by writing the same epoch back. Completion is decided by comparing
// epochs, never by a counter that is reused from cycle to cycle, so signals that arrive
// late, twice or spuriously can not be mistaken for the current cycle's.

struct group_local_data {
	ipc::local_event all_sandboxes_done;
	uint64_t epoch = 0; // Client-side only.
};

struct group_shm_data {
	// A sandbox signals this every time it finishes a cycle.
	// The client must check the sandboxes' done_epoch after waking up.
	ipc::shared_event all_sandboxes_done;
};

struct sandbox_local_data {
	ipc::local_event work_begin;
	uint64_t last_epoch = 0; // Sandbox-side only. The last epoch this process has started processing.
};

struct sandbox_shm_data {
	ipc::shared_event work_begin;
	// Written by the client before signaling work_begin.
	std::atomic<uint64_t> work_epoch;
	// Written by the sandbox when it has finished processing an epoch.
	std::atomic<uint64_t> done_epoch;
};

static
// Initialize client-side group signalling
auto init(signaling::clientside_group_init init) -> void {
	ipc::init(ipc::shared_event_create{&init.group.shm->all_sandboxes_done, init.group_shmid});
	init.group.local->all_sandboxes_done = ipc::local_event{ipc::local_event_create{&init.group.shm->all_sandboxes_done}};
}

static
// Initialize client-side sandbox signalling
auto init(signaling::clientside_sandbox_init init) -> void {
	ipc::init(ipc::shared_event_create{&init.sandbox.shm->work_begin, init.sbox_shmid});
	init.sandbox.local->work_begin = ipc::local_event{ipc::local_event_create{&init.sandbox.shm->work_begin}};
}

static
// Initialize sandbox-side group signalling
auto init(signaling::sandboxside_group_init init) -> void {
	init.group.local->all_sandboxes_done = ipc::local_event{ipc::local_event_open{&init.group.shm->all_sandboxes_done}};
}

static
// Initialize sandbox-side sandbox signalling
auto init(signaling::sandboxside_sandbox_init init) -> void {
	init.sandbox.local->work_begin = ipc::local_event{ipc::local_event_open{&init.sandbox.shm->work_begin}};
}

static
// The client calls this to unblock itself in cases where it is waiting for a signal from
// the sandbox processes but wants to abort the operation (e.g. if one of the sandboxes
// crashed, in which case the signal would never come.) The wait will return not_responding
// if any sandbox has not completed the cycle.
auto unblock_self(signaling::clientside_group group) -> void {
	group.local->all_sandboxes_done.set();
}

static
// The sandbox process calls this to unblock itself in cases where it is waiting for a
// signal from the client but wants to abort the operation (e.g. if the sandbox process
// is shutting down.)
auto unblock_self(signaling::sandboxside_sandbox sandbox) -> void {
	sandbox.local->work_begin.set();
}

[[nodiscard]] static
// Start a new processing cycle and return its epoch.
auto begin_cycle(signaling::clientside_group group) -> uint64_t {
	return ++group.local->epoch;
}

[[nodiscard]] static
// Returns true if the sandbox has finished the epoch it was last given (or hasn't been given any work yet.)
// A done_epoch past the work_epoch makes no sense (the sandbox isn't trusted), but it's taken to mean finished, like
// is_done does, rather than leaving the sandbox looking busy for ever.
auto is_idle(signaling::clientside_sandbox sandbox) -> bool {
	return sandbox.shm->done_epoch.load(std::memory_order_acquire) >= sandbox.shm->work_epoch.load(std::memory_order_relaxed);
}

[[nodiscard]] static
auto is_done(signaling::clientside_sandbox sandbox, uint64_t epoch) -> bool {
	return sandbox.shm->done_epoch.load(std::memory_order_acquire) >= epoch;
}

static
// Signal a sandbox to begin processing the given epoch.
// Don't call this if the sandbox is not idle.
auto work_begin(signaling::clientside_sandbox sandbox, uint64_t epoch) -> void {
	sandbox.shm->work_epoch.store(epoch, std::memory_order_release);
	sandbox.local->work_begin.set();
}

[[nodiscard]] static
// Wait for the sandboxes (any callable `all_done() -> bool`) to finish the cycle.
// Returns not_responding if the deadline passes first. (If the cycle is already done then it doesn't matter if it has.)
auto wait_for_cycle_done(signaling::clientside_group group, std::chrono::steady_clock::time_point deadline, auto all_done) -> client_wait_result {
	for (;;) {
		if (all_done()) {
			return client_wait_result::done;
		}
		const auto now = std::chrono::steady_clock::now();
		if (now >= deadline) {
			return client_wait_result::not_responding;
		}
		const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now) + std::chrono::milliseconds{1};
		group.local->all_sandboxes_done.wait_for(remaining);
	}
}

[[nodiscard]] static
auto wait_for_cycle_done(signaling::clientside_group group, std::chrono::milliseconds timeout, auto all_done) -> client_wait_result {
	return wait_for_cycle_done(group, std::chrono::steady_clock::now() + timeout, all_done);
}

[[nodiscard]] static
// The sandbox process calls this to wait for a signal from the client that it should begin its processing.
// On success, `epoch` is the cycle that needs to be processed.
// `interrupted` is checked whenever the thread wakes up without any new work. The sandbox can wake its own audio
// thread (by setting work_begin) to get it to do something else, and it returns `interrupted` if that's the case.
auto wait_for_work_begin(signaling::sandboxside_sandbox sandbox, scuff::stop_token stop_token, uint64_t* epoch, auto interrupted) -> sandbox_wait_result {
	for (;;) {
		sandbox.local->work_begin.wait();
		if (stop_token.stop_requested()) {
			return sandbox_wait_result::stop_requested;
		}
		// The event can be set without there being any new work (e.g. a spurious wakeup, or a stale
		// signal from an earlier cycle) so only report work that we haven't done yet.
		const auto work_epoch = sandbox.shm->work_epoch.load(std::memory_order_acquire);
		if (work_epoch != sandbox.local->last_epoch) {
			sandbox.local->last_epoch = work_epoch;
			*epoch                    = work_epoch;
			return sandbox_wait_result::signaled;
		}
		if (interrupted()) {
			return sandbox_wait_result::interrupted;
		}
	}
}

[[nodiscard]] static
auto wait_for_work_begin(signaling::sandboxside_sandbox sandbox, scuff::stop_token stop_token, uint64_t* epoch) -> sandbox_wait_result {
	return wait_for_work_begin(sandbox, stop_token, epoch, [] { return false; });
}

static
// The sandbox process calls this to notify that it has finished processing the given epoch.
auto notify_sandbox_done(signaling::sandboxside_group group, signaling::sandboxside_sandbox sandbox, uint64_t epoch) -> void {
	sandbox.shm->done_epoch.store(epoch, std::memory_order_release);
	group.local->all_sandboxes_done.set();
}

static
// The sandbox process calls this when its audio thread stops, so that a client which is waiting
// for a cycle which will now never be processed doesn't have to wait for its timeout.
auto notify_sandbox_stopped(signaling::sandboxside_group group, signaling::sandboxside_sandbox sandbox) -> void {
	notify_sandbox_done(group, sandbox, sandbox.shm->work_epoch.load(std::memory_order_acquire));
}

} // scuff::signaling
