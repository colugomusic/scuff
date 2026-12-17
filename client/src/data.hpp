#pragma once

#include "client.hpp"
#include "common-message-send-rcv.hpp"
#include "common-shm.hpp"
#include "common-slot-buffer.hpp"
#include "jthread.hpp"
#include "ui-types.hpp"
#include <atomic>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <tuple>
#include <boost/asio.hpp>
#include <ez.hpp>
#include <readerwriterqueue.h>
#pragma warning(push, 0)
#include <immer/box.hpp>
#include <immer/map.hpp>
#include <immer/set.hpp>
#include <immer/table.hpp>
#include <immer/vector.hpp>
#pragma warning(pop)

namespace basio = boost::asio;

namespace scuff {

// Requests which are waiting for a reply from a sandbox. Every request gets an answer: if the reply never comes
// (because the sandbox stopped, or wasn't running in the first place) then it fails. A function which takes a
// request_result is called with request_error::sandbox_not_running. Otherwise on_fail is called, if there is one.
template <typename Fn>
struct pending {
	Fn fn;
	std::function<void()> on_fail;
	pending() = default;
	template <typename F> requires (std::constructible_from<Fn, F> && !std::same_as<std::remove_cvref_t<F>, pending>)
	pending(F&& fn, std::function<void()> on_fail = {}) : fn{std::forward<F>(fn)}, on_fail{std::move(on_fail)} {}
	explicit operator bool() const { return bool(fn); }
	template <typename... Args>
	auto operator()(Args&&... args) const -> void { fn(std::forward<Args>(args)...); }
	auto fail() const -> void {
		if (on_fail) {
			on_fail();
			return;
		}
		if constexpr (std::is_invocable_v<const Fn&, std::unexpected<request_error>>) {
			if (fn) { fn(std::unexpected{request_error::sandbox_not_running}); }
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

// Fail every request which is still waiting for a reply, because the reply is never going to come.
static
auto fail_pending(scuff::return_buffers* buffers) -> void {
	auto fail_all = [](auto* buffer) {
		for (const auto& pending : buffer->take_all()) {
			if (pending) { pending.fail(); }
		}
	};
	fail_all(&buffers->device_create_results);
	fail_all(&buffers->device_load_results);
	fail_all(&buffers->doubles);
	fail_all(&buffers->states);
	fail_all(&buffers->strings);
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
	auto terminate() -> void {
		auto lock = std::lock_guard{proc_mutex_};
		if (proc_.valid() && proc_.running()) {
			proc_.terminate();
		}
		alive_.store(false, std::memory_order_release);
	}
	auto enqueue(msg::in::msg msg) -> void {
		msg_sender_.enqueue(std::move(msg));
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
private:
	std::mutex proc_mutex_;
	bp::v1::child proc_;
	std::atomic_bool alive_ = false;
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

struct group_service {
	ui::group_q ui;
	shm::group shm;
	signaling::clientside_group signaler;
	std::vector<float> zeros; // A silent buffer, as big as an audio buffer of the group.
	// Events for devices whose sandbox isn't running audio. The audio thread can't send messages (that allocates)
	// so it leaves them here for the poll thread to send. Only the audio thread adds to this, and only the poll thread takes from it.
	moodycamel::ReaderWriterQueue<scuff::input_event> deferred_events{1024};
};

struct client_device_flags {
	enum e {
		has_remote = 1 << 0, // If set, this means the device has an active
		                     // 'remote' counterpart in a sandbox process.
		has_gui    = 1 << 1,
		has_params = 1 << 2,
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
	return_create_device_result creation_callback;
	uint32_t latency = 0;
	std::chrono::system_clock::duration autosave_interval = std::chrono::milliseconds{DEFAULT_AUTOSAVE_MS};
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
	double sample_rate = 0.0f;
	scuff::audio_config config;
	void* parent_window_handle = nullptr;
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
	immer::vector<std::string> clap_features;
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
	immer::box<std::string> path;
};

struct model {
	immer::table<device> devices;
	immer::table<group> groups;
	immer::table<plugfile> plugfiles;
	immer::table<plugin> plugins;
	immer::table<sandbox> sandboxes;
};

struct data {
	std::string            instance_id;
	scuff::jthread           poll_thread;
	scuff::jthread           scan_thread;
	std::thread::id        ui_thread_id;
	std::atomic_bool       scanning = false;
	ui::general_q          ui;
	ez::sync<scuff::model> model;
};

static std::atomic_bool      initialized_ = false;
static std::atomic_int       id_gen_      = 0;
// How many threads are in audio_process right now. shutdown() waits for this to be zero before tearing anything down.
static std::atomic_int       audio_users_ = 0;
// Every activation of a sandbox gets its own number. (Never zero.)
static std::atomic_uint64_t  activation_gen_ = 0;
static std::unique_ptr<data> DATA_;

// Side effects (sending messages to a sandbox, registering callbacks, calling back into the user's code)
// which should happen only if a model transaction succeeds. They run after the new model is published,
// in the order they were added.
struct effects {
	auto add(std::function<void()> fn) -> void { list_.push_back(std::move(fn)); }
	auto run() -> void {
		auto list = std::move(list_);
		list_.clear();
		for (auto& fn : list) { fn(); }
	}
private:
	std::vector<std::function<void()>> list_;
};

// Applies a pure function to the model: `fn(model&&, effects&) -> model`.
//
// fn works on a private copy of the model, so if it throws then the model is left exactly as it was
// (strong exception safety) and none of the effects it queued are run. fn can be called while the model
// is locked so it must not do anything which has side effects, it should queue them with effects::add.
// The read-modify-write happens under the model's lock so no concurrent change can ever be lost.
template <typename Fn>
auto transact(Fn fn) -> void {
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
