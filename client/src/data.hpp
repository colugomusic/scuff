#pragma once

#include "client.hpp"
#include "common-message-send-rcv.hpp"
#include "common-os.hpp"
#include "common-shm.hpp"
#include "common-slot-buffer.hpp"
#include "jthread.hpp"
#include "ui-types.hpp"
#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <tuple>
#include <boost/asio.hpp>
#include <ez.hpp>
#include <readerwriterqueue.h>
#include <immer/box.hpp>
#include <immer/map.hpp>
#include <immer/set.hpp>
#include <immer/table.hpp>
#include <immer/vector.hpp>

namespace basio = boost::asio;

namespace scuff {

// Requests which are waiting for a reply from a sandbox. Every request gets an answer: if the reply never comes
// (because the sandbox stopped, or wasn't running in the first place, or took too long) then it fails. A function
// which takes a request_result is called with the reason. Otherwise on_fail is called, if there is one.
template <typename Fn>
struct pending {
	Fn fn;
	std::function<void(request_error)> on_fail;
	pending() = default;
	template <typename F> requires (std::constructible_from<Fn, F> && !std::same_as<std::remove_cvref_t<F>, pending>)
	pending(F&& fn, std::function<void(request_error)> on_fail = {}) : fn{std::forward<F>(fn)}, on_fail{std::move(on_fail)} {}
	explicit operator bool() const { return bool(fn); }
	template <typename... Args>
	auto operator()(Args&&... args) const -> void { fn(std::forward<Args>(args)...); }
	auto fail(request_error error) const -> void {
		if (on_fail) {
			on_fail(error);
			return;
		}
		if constexpr (std::is_invocable_v<const Fn&, std::unexpected<request_error>>) {
			if (fn) { fn(std::unexpected{error}); }
		}
	}
};

using return_device_create_result_fns = slot_buffer<pending<return_create_device_result>>;
using return_device_load_result_fns   = slot_buffer<pending<return_load_device_result>>;
using return_double_fns               = slot_buffer<pending<return_double>>;
using return_state_fns                = slot_buffer<pending<return_state>>;
using return_string_fns               = slot_buffer<pending<return_string>>;

struct return_buffers {
	return_device_create_result_fns device_create_results;
	return_device_load_result_fns   device_load_results;
	return_double_fns               doubles;
	return_state_fns                states;
	return_string_fns               strings;
};

// How long the sandbox is given to save or load a state of this size (see sandbox_service::request_deadline.)
[[nodiscard]] static
auto state_request_timeout(size_t state_size) -> std::chrono::milliseconds {
	return std::chrono::milliseconds{STATE_REQUEST_TIMEOUT_MS + static_cast<int64_t>(std::min<size_t>(state_size / 1024, INT32_MAX / 2))};
}

// Whether a request can keep the sandbox busy for a long time (creating a device, saving or loading a state), which
// the requests sent after it have to wait for (see sandbox_service::request_deadline.)
enum class request_speed { quick, slow };

// Fail every request which is still waiting for a reply, because the reply is never going to come.
static
auto fail_pending(scuff::return_buffers* buffers) -> void {
	auto fail_all = [](auto* buffer) {
		for (const auto& pending : buffer->take_all()) {
			if (pending) { pending.fail(request_error::sandbox_not_running); }
		}
	};
	fail_all(&buffers->device_create_results);
	fail_all(&buffers->device_load_results);
	fail_all(&buffers->doubles);
	fail_all(&buffers->states);
	fail_all(&buffers->strings);
}

// Fail every request which is still waiting for a reply, and every request which is made from now on. For a sandbox
// process which is going away (retired), whose replies are never going to come. A request can still be made to it by
// a thread which took its copy of the model before the process was retired.
static
auto close_pending(scuff::return_buffers* buffers) -> void {
	auto close = [](auto* buffer) {
		using pending_t = typename std::remove_pointer_t<decltype(buffer)>::value_type;
		const auto fail = [](pending_t pending) { if (pending) { pending.fail(request_error::sandbox_not_running); } };
		for (auto& pending : buffer->close(fail)) {
			fail(std::move(pending));
		}
	};
	close(&buffers->device_create_results);
	close(&buffers->device_load_results);
	close(&buffers->doubles);
	close(&buffers->states);
	close(&buffers->strings);
}

// Fail the requests which have been waiting for too long. (The sandbox is alive but it isn't answering.)
static
auto fail_expired(scuff::return_buffers* buffers, std::chrono::steady_clock::time_point now) -> void {
	auto fail_some = [now](auto* buffer) {
		for (const auto& pending : buffer->take_expired(now)) {
			if (pending) { pending.fail(request_error::timed_out); }
		}
	};
	fail_some(&buffers->device_create_results);
	fail_some(&buffers->device_load_results);
	fail_some(&buffers->doubles);
	fail_some(&buffers->states);
	fail_some(&buffers->strings);
}

// Everything in a sandbox_service belongs to one launch of a sandbox process. If the sandbox is
// restarted, a brand new service is made for it (new shared memory, new message queues, no pending
// callbacks.) A service that is visible in a published model is never replaced in-place.
struct sandbox_service {
	scuff::return_buffers return_buffers;
	shm::sandbox shm;
	sandbox_service(shm::sandbox&& shm)
		: shm{std::move(shm)}
	{}
	// The process is started after the shared memory exists, so that it can never run ahead of it.
	auto set_process(bp::v1::child&& proc) -> void {
		auto lock = std::lock_guard{proc_mutex_};
		proc_ = std::move(proc);
		alive_.store(proc_.running(), std::memory_order_release);
	}
	// Whether the process was running the last time the poll thread looked. Only the poll thread asks the OS
	// (waitpid etc.) Everybody else looks at this, including the audio thread, which shouldn't make system calls
	// it doesn't need to.
	[[nodiscard]]
	auto is_alive() const -> bool {
		return alive_.load(std::memory_order_acquire);
	}
	// Ask the OS whether the process is still running.
	auto poll_alive() -> bool {
		auto lock = std::lock_guard{proc_mutex_};
		const auto alive = proc_.valid() && proc_.running();
		alive_.store(alive, std::memory_order_release);
		return alive;
	}
	// How the process ended (only meaningful once it has.) On POSIX a process which was killed by a signal gives the
	// signal's number.
	[[nodiscard]]
	auto exit_code() -> int {
		auto lock = std::lock_guard{proc_mutex_};
		return proc_.valid() ? proc_.exit_code() : -1;
	}
	auto terminate() -> void {
		auto lock = std::lock_guard{proc_mutex_};
		if (proc_.valid() && proc_.running()) {
			proc_.terminate();
		}
		alive_.store(false, std::memory_order_release);
	}
	// Poll thread only. Looks at the sandbox's heartbeat (see sandbox_data::sandbox_heartbeat), and returns true if it
	// hasn't moved for SANDBOX_HEARTBEAT_TIMEOUT_MS. The time starts when the service is made, which is before the
	// process is started, so a process which never gets as far as its main loop is caught too.
	[[nodiscard]]
	auto sandbox_heartbeat_has_stopped(std::chrono::steady_clock::time_point now) -> bool {
		const auto value = shm.data->sandbox_heartbeat.load(std::memory_order_acquire);
		if (value != last_sandbox_heartbeat_value_) {
			last_sandbox_heartbeat_value_ = value;
			last_sandbox_heartbeat_       = now;
			return false;
		}
		return now - last_sandbox_heartbeat_ > std::chrono::milliseconds{SANDBOX_HEARTBEAT_TIMEOUT_MS};
	}
	// The process was terminated because it had stopped responding. (When it's seen to have stopped, that's what the
	// host is told, rather than just its exit code.)
	auto terminate_unresponsive() -> void {
		unresponsive_.store(true, std::memory_order_release);
		terminate();
	}
	[[nodiscard]]
	auto was_unresponsive() const -> bool {
		return unresponsive_.load(std::memory_order_acquire);
	}
	// A message for a process which has stopped, or has been retired, is dropped. Nobody would ever take it. (Whoever
	// is waiting for an answer to it gets told that the sandbox isn't running.)
	// Returns whether it was queued.
	auto enqueue(msg::in::msg msg) -> bool {
		if (!is_alive() || retired_.load(std::memory_order_acquire)) {
			return false;
		}
		// Every event message is counted, whoever sends it (the sandbox counts every one it receives.) It's counted before
		// it's queued, so the count is never behind what the sandbox could have received.
		if (std::holds_alternative<msg::in::event>(msg)) {
			msg_events_sent.fetch_add(1, std::memory_order_release);
		}
		msg_sender_.enqueue(std::move(msg));
		return true;
	}
	// The process is no longer wanted. It is asked to quit, and nothing more is sent to it after that. Every request
	// which is waiting for it, or is made to it from now on, fails.
	auto retire() -> void {
		enqueue(msg::in::quit{});
		retired_.store(true, std::memory_order_release);
		close_pending(&return_buffers);
	}
	// When a request which is sent to the sandbox now is given up on, if it hasn't been answered. The sandbox handles
	// requests one at a time, in the order they were sent, and the slow ones (see request_speed) can each take as long
	// as they're given. So a request gets its `timeout` from when the slow requests which were sent before it would
	// have run out of time, if that's later than now, rather than from now. (Otherwise, when many slow requests are
	// sent together, e.g. to make every device of a restarted sandbox again, the later ones would time out while
	// waiting their turn.) Call it just before the request is queued.
	[[nodiscard]]
	auto request_deadline(std::chrono::milliseconds timeout, request_speed speed) -> std::chrono::steady_clock::time_point {
		const auto lock     = std::lock_guard{deadline_mutex_};
		const auto start    = std::max(std::chrono::steady_clock::now(), slow_requests_end_);
		const auto deadline = start + timeout;
		if (speed == request_speed::slow) {
			slow_requests_end_ = deadline;
		}
		last_deadline_ = std::max(last_deadline_, deadline);
		return deadline;
	}
	// The latest deadline of all the requests sent to the sandbox so far. A request which has been sent is answered,
	// or failed, by then (if the poll thread is running.)
	[[nodiscard]]
	auto last_deadline() -> std::chrono::steady_clock::time_point {
		const auto lock = std::lock_guard{deadline_mutex_};
		return last_deadline_;
	}
	[[nodiscard]]
	auto get_shmid() const -> std::string_view {
		return shm.seg.id;
	}
	[[nodiscard]]
	auto receive_msgs_from_sandbox() -> const std::vector<msg::out::msg>& {
		auto fn = [&shm = this->shm](std::byte* bytes, size_t count) -> size_t {
			return shm::receive_bytes_from_sandbox(shm, bytes, count);
		};
		return msg_receiver_.receive(fn);
	}
	auto send_msgs_to_sandbox() -> void {
		auto fn = [&shm = this->shm](const std::byte* bytes, size_t count) -> size_t {
			return shm::send_bytes_to_sandbox(shm, bytes, count);
		};
		msg_sender_.send(fn);
	}
	// Messages from the sandbox which arrived but didn't make sense (they were dropped.)
	[[nodiscard]]
	auto take_receive_errors() -> std::vector<std::string> {
		return msg_receiver_.take_errors();
	}
	// Messages to the sandbox which were too big to send (they were dropped.)
	[[nodiscard]]
	auto take_send_errors() -> std::vector<std::string> {
		return msg_sender_.take_errors();
	}
private:
	std::mutex proc_mutex_;
	bp::v1::child proc_;
	std::atomic_bool alive_ = false;
	std::atomic_bool retired_ = false;
	std::atomic_bool unresponsive_ = false;
public:
	// How many event messages (msg::in::event) have been queued for the process (see enqueue.) Compared with how many it
	// says it has received (sandbox_data::msg_events_received), see get_event_route.
	std::atomic<uint64_t> msg_events_sent = 0;
private:
	std::mutex deadline_mutex_;
	std::chrono::steady_clock::time_point slow_requests_end_; // (See request_deadline.)
	std::chrono::steady_clock::time_point last_deadline_;
	uint64_t last_sandbox_heartbeat_value_ = 0;
	std::chrono::steady_clock::time_point last_sandbox_heartbeat_ = std::chrono::steady_clock::now();
	msg::sender<msg::in::msg> msg_sender_;
	msg::receiver<msg::out::msg> msg_receiver_;
};

struct group_flags {
	enum e {
		is_active         = 1 << 0,
		marked_for_delete = 1 << 1,
	};
	int value = 0;
};

// The last transport event the host sent to a device, and when: in the client's cycle `epoch` (see common-signaling.hpp),
// at `time` samples from its start. Kept so that a device which a restarted sandbox makes again can be given it.
struct sent_transport {
	id::device dev_id;
	scuff::events::transport event;
	uint64_t epoch = 0;
	uint32_t time  = 0;
};

// A cycle which the audio thread has started and has to wait for.
struct pending_cycle {
	uint64_t epoch    = 0;
	bool all_signaled = true;  // False if a sandbox which should have taken part couldn't be signaled.
	bool any_signaled = false;
	std::chrono::steady_clock::time_point deadline;
};

struct group_service {
	scuff::pending_cycle pending_cycle; // Audio thread only.
	ui::group_q ui;
	shm::group shm;
	signaling::clientside_group signaler;
	std::vector<float> zeros; // A silent buffer, as big as an audio buffer of the group.
	// Events for devices whose sandbox isn't running audio. The audio thread can't send messages (that allocates)
	// so it leaves them here for the poll thread to send. Only the audio thread adds to this, and only the poll thread takes from it.
	moodycamel::ReaderWriterQueue<scuff::input_event> deferred_events{1024};
	// How many events have been put in deferred_events (audio thread only), and how many the poll thread has taken out
	// and sent on (or dropped.) While they differ, there are events on their way by message, and new events for the group
	// mustn't be written straight to the shared memory, or they could get there first. (See get_event_route.)
	uint64_t deferred_enqueued = 0;
	std::atomic<uint64_t> deferred_taken = 0;
	// Events for devices whose sandbox is running audio, but which the audio thread couldn't write yet (the sandbox was
	// still busy with an earlier cycle, or the device's event buffer was full.) They're written at the next cycle which
	// can take them, in order, and ahead of any newer events for the same devices. (If they were sent another way, newer
	// events could get there first: a note-off before its note-on.) The capacity is reserved up front, so the audio
	// thread never allocates. If it's full then new events are dropped. Audio thread only.
	static constexpr size_t EVENT_BACKLOG_SIZE = 1024;
	std::vector<scuff::input_event> event_backlog;
	// Events which plugins output on their sandbox's main thread (they came in messages.) The audio thread gives them to
	// the host. Only the poll thread adds to this, and only the audio thread takes from it. If nobody is taking them
	// (the host isn't calling audio_process for the group) then once it's full, new ones are dropped.
	moodycamel::ReaderWriterQueue<scuff::output_event> main_output_events{1024};
	// The transport events which the host gave audio_process. The audio thread can't take a lock, so it leaves them here,
	// and the poll thread keeps the last one for each device in last_transports. Only the audio thread adds to this, and
	// only the poll thread takes from it. If it's full, new ones are dropped (the poll thread takes them every few ms.)
	moodycamel::ReaderWriterQueue<sent_transport> sent_transports{256};
	// The epoch of the cycle the audio thread last started (a copy of the signaler's, for the other threads.)
	std::atomic<uint64_t> last_epoch = 0;
	// The last transport sent to each device of the group (see sent_transport.) A newer one (by epoch) replaces an older
	// one. Entries for erased devices are removed.
	auto record_transport(const sent_transport& t) -> void {
		const auto lock = std::lock_guard{transports_mutex_};
		auto& slot = last_transports_[t.dev_id.value];
		if (!slot || slot->epoch <= t.epoch) {
			slot = t;
		}
	}
	[[nodiscard]]
	auto get_last_transport(id::device dev_id) -> std::optional<sent_transport> {
		const auto lock = std::lock_guard{transports_mutex_};
		const auto pos  = last_transports_.find(dev_id.value);
		return pos == last_transports_.end() ? std::nullopt : pos->second;
	}
	auto forget_transport(id::device dev_id) -> void {
		const auto lock = std::lock_guard{transports_mutex_};
		last_transports_.erase(dev_id.value);
	}
private:
	std::mutex transports_mutex_;
	std::map<id::device::type, std::optional<sent_transport>> last_transports_;
};

struct client_device_flags {
	enum e {
		has_remote = 1 << 0, // If set, this means the device has an active
		                     // 'remote' counterpart in a sandbox process.
		has_gui    = 1 << 1,
		has_params = 1 << 2,
		// A device_create has been sent to the current sandbox process, and it hasn't answered yet. If the device is
		// erased before then, the sandbox still has to be told to erase it (it will have been created by then.)
		create_sent = 1 << 3,
		// A duplicate which is waiting for its source's state (see duplicate_async.) It's created, with that state, when
		// the state arrives, so it mustn't be created any other way before then (by a restart of its sandbox, say.)
		awaiting_source_state = 1 << 4,
	};
	int value = 0;
};

// A device_service is never modified after it has been published. When the shared memory of a
// device is opened a new service is made for the device. (The contents of the shared memory are
// the exception, that is the point of it.)
struct device_service {
	shm::device shm;
};

struct device {
	id::device id;
	id::plugin plugin;
	id::sandbox sbox;
	client_device_flags flags;
	int ref_count = 0;
	plugin_type type;
	uint32_t latency = 0;
	std::chrono::steady_clock::duration autosave_interval = std::chrono::milliseconds{DEFAULT_AUTOSAVE_MS};
	return_bytes autosave_callback;
	// Remembered so that they can be given to the device again if its sandbox is restarted.
	immer::box<std::string> track_name;
	std::optional<rgba32> track_color;
	void* editor_window_native_handle = nullptr;
	ext::id::plugin plugin_ext_id;
	immer::box<std::string> error;
	immer::box<scuff::bytes> last_saved_state;
	immer::vector<client_param_info> param_info;
	device_port_info port_info;
	std::shared_ptr<device_service> service;
};

struct sandbox_flags {
	enum e {
		launched          = 1 << 0,
		confirmed_active  = 1 << 1,
		marked_for_delete = 1 << 2,
	};
	int value = 0;
};

struct connection {
	id::device out_dev_id;
	id::device in_dev_id;
	size_t out_port;
	size_t in_port;
};

} // scuff

namespace std {

template <> struct hash<scuff::connection> {
	[[nodiscard]] auto operator()(const scuff::connection& conn) const -> size_t {
		size_t seed = 0;
		boost::hash_combine(seed, conn.out_dev_id.value);
		boost::hash_combine(seed, conn.in_dev_id.value);
		boost::hash_combine(seed, conn.out_port);
		boost::hash_combine(seed, conn.in_port);
		return seed;
	}
};

} // std

namespace scuff {

struct sandbox {
	id::sandbox id;
	id::group group;
	sandbox_flags flags;
	int ref_count = 0;
	int generation = 0; // Incremented every time the sandbox is restarted.
	// The activation which the sandbox was last told about, and which it hasn't yet been told to undo. Only a
	// confirmation of this one counts. Zero means that it isn't supposed to be active.
	uint64_t activation = 0;
	immer::set<id::device> devices;
	// Connections between devices which are both in this sandbox. The sandbox processes these itself, and they
	// are remembered here so that they can be made again if the sandbox is restarted.
	immer::set<connection> conns;
	std::shared_ptr<sandbox_service> service;
};

struct group {
	id::group id;
	group_flags flags;
	int ref_count = 0;
	double sample_rate = 0.0;
	scuff::audio_config config;
	os::window_id parent_window; // The host's window, which the editors' windows belong to.
	scuff::render_mode render_mode = scuff::render_mode::realtime;
	immer::set<id::sandbox> sandboxes;
	// Connections between devices which are in different sandboxes of the group. The client processes these.
	immer::set<connection> cross_sbox_conns;
	std::shared_ptr<group_service> service;
};

struct plugin {
	id::plugin id;
	id::plugfile plugfile;
	plugin_type type;
	ext::id::plugin ext_id;
	// CLAP's feature strings, or VST3's subcategories (e.g. "Fx", "Delay"), as the plugin gave them.
	immer::vector<std::string> features;
	immer::box<std::string> error;
	immer::box<std::string> name;
	immer::box<std::string> vendor;
	immer::box<std::string> version;
	bool has_gui = false;
};

struct plugfile {
	id::plugfile id;
	plugin_type type;
	immer::box<std::string> error;
	immer::box<std::filesystem::path> path;
};

struct model {
	immer::table<device> devices;
	immer::table<group> groups;
	immer::table<plugfile> plugfiles;
	immer::table<plugin> plugins;
	immer::table<sandbox> sandboxes;
};

// A sandbox process which is no longer part of the model (its sandbox was erased or restarted) and which has been
// asked to shut down cleanly. It's killed if it doesn't do so in time.
struct stopping_sandbox {
	std::shared_ptr<sandbox_service> service;
	std::vector<std::string> device_shmids; // Shared memory which the process may have made, removed once it has gone.
	std::chrono::steady_clock::time_point deadline;
};

struct data {
	std::string            instance_id;
	os::instance_lock      instance_lock; // Held for as long as this instance is alive, so other client processes know not to clean up after it.
	scuff::jthread         poll_thread;
	scuff::jthread         scan_thread;
	std::mutex             scan_mutex;    // Starting and stopping the scan thread.
	std::mutex             restart_mutex; // One restart at a time.
	std::atomic_bool       scanning = false;
	ui::general_q          ui;
	ez::sync<scuff::model> model;
	std::recursive_mutex   transact_mutex; // See transact.
	std::mutex                    stopping_mutex;
	std::vector<stopping_sandbox> stopping;
};

static std::atomic_bool      initialized_ = false;
static std::atomic_int64_t   id_gen_      = 0;
// How many threads are in audio_process right now. shutdown() waits for this to be zero before tearing anything down.
static std::atomic_int       audio_users_ = 0;
// The same for the rest of the API. A call into the library which is made from a callback which the library is calling
// (e.g. from ui_update) counts twice, so each thread also knows how deep it is. shutdown() can be called from such a
// callback, and doesn't wait for the calls which are underneath it on its own thread.
static std::atomic_int       api_users_ = 0;
static thread_local int      api_depth_ = 0;
// Every activation of a sandbox gets its own number. (Never zero.)
static std::atomic_uint64_t  activation_gen_ = 0;
static std::unique_ptr<data> DATA_;

// Side effects (sending messages to a sandbox, registering callbacks, calling back into the user's code)
// which should happen only if a model transaction succeeds. They run after the new model is published,
// in the order they were added.
struct effects {
	auto add(std::function<void()> fn) -> void { list_.push_back(std::move(fn)); }
	// Every effect is run, even if an earlier one throws. (The model has already been published by then, so the
	// effects which go with it all have to happen, or the model and the world would disagree.) If any of them threw
	// then the first exception is rethrown once they have all run.
	auto run() -> void {
		auto list = std::move(list_);
		list_.clear();
		std::exception_ptr first_error;
		for (auto& fn : list) {
			try {
				fn();
			}
			catch (...) {
				if (!first_error) {
					first_error = std::current_exception();
				}
			}
		}
		if (first_error) {
			std::rethrow_exception(first_error);
		}
	}
private:
	std::vector<std::function<void()>> list_;
};

// Applies a pure function to the model: `fn(model&&, effects&) -> model`.
//
// fn works on a private copy of the model, so if it throws then the model is left exactly as it was
// (strong exception safety) and none of the effects it queued are run. Once the model has been published every effect
// is run, and if one of them throws, the exception comes out of transact after the rest of them have run.
// fn can be called while the model is locked so it must not do anything which has side effects, it should queue them
// with effects::add.
// The read-modify-write happens under the model's lock so no concurrent change can ever be lost.
// Whole transactions (the change, its publication and its effects) also happen one at a time, under transact_mutex, so
// the messages which effects send to the sandboxes are in the same order as the changes to the model. Otherwise two
// threads could change the model in one order and send their messages in the other (e.g. a connect and a disconnect of
// the same ports), and a sandbox would end up disagreeing with the model. The mutex is recursive because an effect can
// start a transaction of its own (e.g. a request to a sandbox which has gone fails, and its callback is called, right
// away.) Effects must not wait for another thread which might want to start a transaction.
template <typename Fn>
auto transact(Fn fn) -> void {
	const auto lock = std::lock_guard{DATA_->transact_mutex};
	effects fx;
	DATA_->model.update(ez::nort, [&fn, &fx](model&& current) {
		effects local;
		auto working = fn(model{current}, local);
		fx = std::move(local);
		return working;
	});
	DATA_->model.publish(ez::nort);
	fx.run();
}

[[nodiscard]] static
auto operator==(const connection& lhs, const connection& rhs) -> bool {
	return lhs.out_dev_id == rhs.out_dev_id
	    && lhs.in_dev_id == rhs.in_dev_id
	    && lhs.out_port == rhs.out_port
	    && lhs.in_port == rhs.in_port;
}

[[nodiscard]] static
auto add_device_to_sandbox(model&& m, id::sandbox sbox, id::device dev) -> model {
	m.sandboxes = m.sandboxes.update_if_exists(sbox, [dev](scuff::sandbox s) {
		s.devices = s.devices.insert(dev);
		return s;
	});
	return m;
}

[[nodiscard]] static
auto remove_device_from_sandbox(model&& m, id::sandbox sbox, id::device dev) -> model {
	m.sandboxes = m.sandboxes.update_if_exists(sbox, [dev](scuff::sandbox s) {
		s.devices = s.devices.erase(dev);
		return s;
	});
	return m;
}

[[nodiscard]] static
auto set_error(model&& m, id::device id, std::string_view error) -> model {
	m.devices = m.devices.update_if_exists(id, [error](scuff::device dev) {
		dev.error = error;
		return dev;
	});
	return m;
}

// Used both by the client and by the scanner (when devices which were waiting for their plugin are created.)
namespace impl {

[[nodiscard]] static
auto has_remote(const device& dev) -> bool {
	return dev.flags.value & client_device_flags::has_remote;
}

[[nodiscard]] static
auto create_sent(const device& dev) -> bool {
	return dev.flags.value & client_device_flags::create_sent;
}

[[nodiscard]] static
auto create_failure(id::device dev_id, request_error error) -> create_device_result {
	return std::unexpected{create_device_error{dev_id, error}};
}

static
// The device has to be marked as create_sent (in the same transaction which sends this.)
// `has_gui` is what the scanner found out about the plugin (scuff::plugin::has_gui.)
auto send_device_create(sandbox_service& service, id::device dev_id, plugin_type type, const std::filesystem::path& path, ext::id::plugin ext_id, bool has_gui, return_create_device_result return_fn) -> void {
	const auto on_fail  = [dev_id, return_fn](request_error error) { if (return_fn) { return_fn(create_failure(dev_id, error)); } };
	const auto deadline = service.request_deadline(std::chrono::milliseconds{CREATE_REQUEST_TIMEOUT_MS}, request_speed::slow);
	const auto callback = service.return_buffers.device_create_results.put({return_fn, on_fail}, deadline);
	service.enqueue(msg::in::device_create{dev_id.value, type, path, ext_id.value, has_gui, callback});
}

static
// Like the other send_device_create, followed by a device_load of `state` (unless it's empty.) The sandbox handles
// messages in order, so the state is loaded straight after the device is created, before anything which is sent after
// this (e.g. an activation): the device never processes anything with the plugin's default state.
// `return_fn` is called once, when the state has been loaded, or with the reason the device wasn't created. If the
// device was created but the state couldn't be loaded, the result is a failure with the device's ID in it
// (request_error::state_load_failed, or the reason the sandbox didn't answer), although the device exists.
// If the creation's answer comes too late (return_fn has been given request_error::timed_out, and the creation goes to
// on_device_late_create instead), and the state then can't be loaded, `on_late_load_failure` is called with the reason,
// on the poll thread. Whether the device was created in the end is for it to find out (see has_remote.)
auto send_device_create(sandbox_service& service, id::device dev_id, plugin_type type, const std::filesystem::path& path, ext::id::plugin ext_id, bool has_gui, const scuff::bytes& state, return_create_device_result return_fn, std::function<void(request_error)> on_late_load_failure) -> void {
	if (state.empty()) {
		send_device_create(service, dev_id, type, path, ext_id, has_gui, return_fn);
		return;
	}
	// The creation's answer comes first (the sandbox answers in order), unless the sandbox has stopped, when both
	// requests fail in either order. Whichever says it's over first is the one which is reported.
	struct progress {
		std::mutex mutex;
		std::optional<create_device_result> created;
		bool done              = false;
		bool creation_too_late = false;
	};
	const auto p          = std::make_shared<progress>();
	const auto on_created = [p, return_fn](create_device_result result) {
		{
			const auto lock = std::lock_guard{p->mutex};
			if (p->done) { return; }
			if (result)  { p->created = result; return; }
			p->done              = true;
			p->creation_too_late = result.error().error == request_error::timed_out;
		}
		if (return_fn) { return_fn(result); }
	};
	// The plugin said no. (If the sandbox didn't answer, that's what the error says instead.)
	const auto load_error = [](request_error error) {
		return error == request_error::failed ? request_error::state_load_failed : error;
	};
	const auto on_loaded = [p, dev_id, return_fn, load_error, on_late_load_failure](load_device_result loaded) {
		auto result = create_device_result{dev_id};
		{
			auto lock = std::unique_lock{p->mutex};
			if (p->done) {
				const auto report = p->creation_too_late && !loaded && on_late_load_failure;
				lock.unlock();
				if (report) {
					on_late_load_failure(load_error(loaded.error()));
				}
				return;
			}
			p->done = true;
			if (loaded && p->created) {
				result = *p->created;
			}
		}
		if (!loaded) {
			result = create_failure(dev_id, load_error(loaded.error()));
		}
		if (return_fn) { return_fn(result); }
	};
	send_device_create(service, dev_id, type, path, ext_id, has_gui, on_created);
	// The load is only handled once the creation has been, so its time starts when the creation's runs out.
	const auto deadline = service.request_deadline(state_request_timeout(state.size()), request_speed::slow);
	const auto callback = service.return_buffers.device_load_results.put(on_loaded, deadline);
	service.enqueue(msg::in::device_load{dev_id.value, state, callback});
}

[[nodiscard]] static
// Whether the device's sandbox has it, or has been asked to make it (and messages about it can be sent there, since the
// sandbox handles them in order.) Otherwise it only exists here: its plugin isn't known yet, it's a duplicate which is
// waiting for its source's state, or its creation failed. What the host sets on such a device is kept, and given to it
// when it's created (see send_device_settings and connections_to_make.)
auto exists_remotely(const device& dev) -> bool {
	return has_remote(dev) || create_sent(dev);
}

static
// Whatever the host has set on the device, for a device whose device_create has just been sent. (The sandbox handles
// messages in order, so these arrive after the device has been created, or failed to be.) Always the autosave interval,
// because the sandbox starts with the default, and zero (as often as possible) is an interval too.
auto send_device_settings(sandbox_service& service, const device& dev) -> void {
	const auto ms = std::chrono::duration<double, std::milli>{dev.autosave_interval}.count();
	service.enqueue(scuff::msg::in::set_autosave_interval{dev.id.value, ms});
	if (!dev.track_name->empty()) {
		service.enqueue(scuff::msg::in::set_track_name{dev.id.value, *dev.track_name});
	}
	if (dev.track_color) {
		service.enqueue(scuff::msg::in::set_track_color{dev.id.value, dev.track_color});
	}
}

[[nodiscard]] static
// The connections in the device's sandbox which the sandbox can be told about now that the device exists there (or is
// about to): the ones which the device is part of, whose other end exists there too. A connection which was made before
// both of its devices existed in the sandbox is only remembered here until then (see connect.) `m` has to have the
// device marked as create_sent already. When several devices are created at once, calling this after each of them is
// marked sends each connection once, after both of its devices' device_creates.
auto connections_to_make(const model& m, id::device dev_id) -> std::vector<connection> {
	std::vector<connection> out;
	const auto dev = m.devices.find(dev_id);
	if (!dev) {
		return out;
	}
	const auto sbox = m.sandboxes.find(dev->sbox);
	if (!sbox) {
		return out;
	}
	const auto other_exists = [&m](id::device other_id) {
		const auto other = m.devices.find(other_id);
		return other && exists_remotely(*other);
	};
	for (const auto& conn : sbox->conns) {
		if (conn.out_dev_id == dev_id && other_exists(conn.in_dev_id))      { out.push_back(conn); continue; }
		if (conn.in_dev_id == dev_id && other_exists(conn.out_dev_id))      { out.push_back(conn); continue; }
	}
	return out;
}

static
auto send_connections(sandbox_service& service, const std::vector<connection>& conns) -> void {
	for (const auto& conn : conns) {
		service.enqueue(scuff::msg::in::device_connect{conn.out_dev_id.value, conn.out_port, conn.in_dev_id.value, conn.in_port});
	}
}

} // impl

} // scuff
