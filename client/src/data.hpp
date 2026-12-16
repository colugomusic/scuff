#pragma once

#include "client.hpp"
#include "common-message-send-rcv.hpp"
#include "common-shm.hpp"
#include "common-slot-buffer.hpp"
#include "jthread.hpp"
#include "ui-types.hpp"
#include <atomic>
#include <functional>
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

using return_device_create_result_fns = slot_buffer<return_create_device_result>;
using return_device_load_result_fns   = slot_buffer<return_load_device_result>;
using return_double_fns               = slot_buffer<return_double>;
using return_state_fns                = slot_buffer<return_bytes>;
using return_string_fns               = slot_buffer<return_string>;

struct return_buffers {
	return_device_create_result_fns device_create_results;
	return_device_load_result_fns   device_load_results;
	return_double_fns               doubles;
	return_state_fns                states;
	return_string_fns               strings;
};

// Drop every pending callback.
static
auto discard_pending(scuff::return_buffers* buffers) -> void {
	std::ignore = buffers->device_create_results.take_all();
	std::ignore = buffers->device_load_results.take_all();
	std::ignore = buffers->doubles.take_all();
	std::ignore = buffers->states.take_all();
	std::ignore = buffers->strings.take_all();
}

// Everything in a sandbox_service belongs to one launch of a sandbox process. If the sandbox is
// restarted, a brand new service is made for it (new shared memory, new message queues, no pending
// callbacks.) A service that is visible in a published model is never replaced in-place.
struct sandbox_service {
	bp::v1::child proc;
	scuff::return_buffers return_buffers;
	shm::sandbox shm;
	sandbox_service(shm::sandbox&& shm)
		: shm{std::move(shm)}
	{}
	sandbox_service(bp::v1::child&& proc, shm::sandbox&& shm)
		: proc{std::move(proc)}
		, shm{std::move(shm)}
	{}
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
private:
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

struct sandbox {
	id::sandbox id;
	id::group group;
	sandbox_flags flags;
	int ref_count = 0;
	int generation = 0; // Incremented every time the sandbox is restarted.
	immer::set<id::device> devices;
	std::shared_ptr<sandbox_service> service;
};

struct cross_sbox_connection {
	id::device out_dev_id;
	id::device in_dev_id;
	size_t out_port;
	size_t in_port;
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
	immer::set<cross_sbox_connection> cross_sbox_conns;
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
auto operator==(const cross_sbox_connection& lhs, const cross_sbox_connection& rhs) -> bool {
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

template <> struct hash<scuff::cross_sbox_connection> {
	[[nodiscard]] auto operator()(const scuff::cross_sbox_connection& conn) const -> size_t {
		size_t seed = 0;
		boost::hash_combine(seed, conn.out_dev_id.value);
		boost::hash_combine(seed, conn.in_dev_id.value);
		boost::hash_combine(seed, conn.out_port);
		boost::hash_combine(seed, conn.in_port);
		return seed;
	}
};

} // std
