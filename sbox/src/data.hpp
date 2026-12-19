#pragma once

#include <atomic>

#include "clap-data.hpp"
#include "vst3-data.hpp"
#include "device-data.hpp"
#include "common-message-send-rcv.hpp"
#include "common-os.hpp"
#include "common-param-info.hpp"
#include "common-plugin-type.hpp"
#include "common-events.hpp"
#include "common-shm.hpp"
#include "common-slot-buffer.hpp"
#include "jthread.hpp"
#include "options.hpp"
#include "window-size.hpp"
#include <boost/static_string.hpp>
#include <cs_plain_guarded.h>
#include <edwin.hpp>
#include <ez.hpp>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <thread>
#include <optional>
#include <vector>
#include <immer/box.hpp>
#include <immer/flex_vector.hpp>
#include <immer/map.hpp>
#include <immer/table.hpp>

namespace VST3::Hosting { class Module; }

namespace scuff::sbox {

struct create_gui_result {
	bool success    = false;
	bool resizable  = false;
	uint32_t width  = 0;
	uint32_t height = 0;
};

struct device_ui {
	edwin::window* window = nullptr;
	// What gui::show was asked to call when the user closes the editor's window, kept so that the editor can be opened
	// again the same way (see op::reload.)
	edwin::fn::on_window_closed on_closed;
};

struct port_conn {
	id::device other_device;
	size_t this_port_index;
	size_t other_port_index;
	auto operator<=>(const port_conn&) const = default;
};

struct device_service {
	shm::device shm;
	std::optional<window_size_f> scheduled_window_resize;
	// Events which arrived by message, for the audio thread. While the audio thread is running, only it takes from this.
	// It never grows: if nothing is taking them (the sandbox is active but the client isn't running cycles) then once
	// it's full, new ones are dropped, rather than piling up to be delivered long after the fact.
	static constexpr size_t INPUT_EVENTS_FROM_MAIN_SIZE = 1024;
	rwq<scuff::event> input_events_from_main = rwq<scuff::event>(INPUT_EVENTS_FROM_MAIN_SIZE);
	// Events for a device which isn't active, which the audio thread took from the shared memory. The main thread
	// gives them to the plugin (an inactive plugin's parameters are flushed on the main thread.)
	rwq<scuff::event> input_events_for_main = rwq<scuff::event>(EVENT_PORT_SIZE);
	std::chrono::steady_clock::time_point next_save = std::chrono::steady_clock::now();
	// dirty_marker counts changes to the device's state, and autosave_marker is what it was when the state was last
	// saved. Only whether they differ matters. (They're 64 bits so that they can't wrap around, but a comparison of
	// equality would still be right even if they did.)
	std::atomic<uint64_t> dirty_marker    = 0;
	std::atomic<uint64_t> autosave_marker = 0;
	bool autosave_failure_reported = false; // Main thread only.
	// While autosaves are failing, the time between them, which doubles with each failure (see autosave.) Zero when
	// the last one succeeded. Main thread only.
	std::chrono::steady_clock::duration autosave_backoff{};
	// A hash of the state the client has for the device, as far as the sandbox knows: the bytes of the last autosave.
	// Nothing if it doesn't know (the client has loaded a state since, or asked for one, which it may or may not have
	// kept.) An autosave of the same bytes isn't sent (see autosave.) Main thread only.
	std::optional<size_t> client_state_hash;
	std::atomic_bool audio_error_reported = false; // Whether an error while processing this device has been reported.
	device_atomic_flags atomic_flags;
	// What the device (or the host, about the device) logged, for the main thread, which reports it to the client. It can
	// be logged from any thread, the audio thread included, and the queue only has one producer, so producers take
	// turns (see log_q_lock.) The queue is big enough that a producer never has to allocate. If it is full then the
	// message is dropped.
	rwq<log_msg::msg> log_q{256};
	std::atomic_flag log_q_lock;
	device_log_collector log_collector; // Main thread only.
	// The timers and file descriptors which the plugin registered. The main loop calls the plugin back for them.
	// Main thread only.
	std::vector<device_timer> timers;
	uint64_t next_timer_id = 0;
	std::vector<device_fd> fds;
};

struct device {
	id::device id;
	device_flags flags;
	device_ui ui;
	plugin_type type;
	double sample_rate = 0.0;
	std::chrono::steady_clock::duration autosave_interval = std::chrono::milliseconds{DEFAULT_AUTOSAVE_MS};
	std::optional<rgba32> track_color;
	immer::box<std::string> track_name;
	immer::box<std::string> name;
	immer::flex_vector<port_conn> output_conns;
	immer::vector<scuff::sbox_param_info> param_info;
	// The index in param_info of each parameter, by the plugin's ID for it (a clap_id, or a VST3 ParamID.) Looking up a
	// parameter by ID mustn't be a search, because the audio thread does it for every parameter event a plugin outputs.
	immer::map<uint32_t, size_t> param_index;
	std::shared_ptr<device_service> service = std::make_shared<device_service>();
};

struct model {
	immer::table<device> devices;
	immer::table<clap::device> clap_devices;
	immer::table<vst3::device> vst3_devices;
	immer::vector<id::device> device_processing_order;
};

using heartbeat_time = std::chrono::time_point<std::chrono::steady_clock>;

enum class mode {
	invalid,
	gui_test,
	sandbox,
	test
};

struct icon {
	std::vector<edwin::rgba> pixels;
	edwin::size size;
};

// A loaded VST3 module, and how many devices are using it (see vst3-module.hpp.)
struct vst3_module_ref {
	std::shared_ptr<VST3::Hosting::Module> module;
	int refs = 0;
};

// Something which has to wait until the audio thread has finished a cycle which it seemed to be stuck in (see
// defer_until_audio_cycle.)
struct deferred_work {
	uint64_t audio_cycle; // What the counter was when it was deferred.
	std::function<void()> fn;
};

struct app {
	sbox::options                     options;
	sbox::mode                        mode;
	scuff::render_mode                render_mode = scuff::render_mode::realtime;
	shm::group                        shm_group;
	shm::sandbox                      shm_sbox;
	signaling::sandboxside_group      group_signaler;
	signaling::sandboxside_sandbox    sandbox_signaler;
	scuff::jthread                    audio_thread;
	msg::sender<msg::out::msg>        client_msg_sender;
	msg::receiver<msg::in::msg>       client_msg_receiver;
	lg::plain_guarded<msg::out::buf>  msgs_out;
	std::thread::id                   main_thread_id;
	ez::sync<sbox::model>             model;
	ez::immutable<sbox::model>        audio_model;
	std::atomic<uint64_t>             uid = 0;
	std::atomic_bool                  schedule_terminate = false;
	bool                              active = false;
	double                            sample_rate = 44100.0;
	heartbeat_time                    last_heartbeat;
	scuff::os::parent_process         client_process;
	uint64_t                          last_heartbeat_value = 0;
	// Incremented when the audio thread starts a cycle, and again when it finishes it. So it's odd while a cycle is in progress.
	std::atomic<uint64_t>             audio_cycle = 0;
	// The client's epoch (see common-signaling.hpp) of the cycle the audio thread is processing, or last processed. It
	// counts the client's cycles, including the ones this sandbox wasn't given (see transport.hpp.) Written by the audio
	// thread at the start of each cycle.
	std::atomic<uint64_t>             audio_epoch = 0;
	std::atomic<std::thread::id>      audio_thread_id;
	// Set by the audio thread when it's about to return (see stop_audio.)
	std::atomic_bool                  audio_thread_finished = false;
	// The main thread asks the audio thread to call stop_processing on devices which have been deactivated, because
	// that has to happen on the audio thread, and the client might not be running processing cycles at the time.
	std::atomic<uint64_t>             stop_processing_requests = 0;
	std::atomic<uint64_t>             stop_processing_done     = 0;
	// How many devices are using each CLAP entry. clap_plugin_entry.init is called when the first device
	// of a plugin file is created and deinit when the last one is destroyed. Main thread only.
	std::map<const clap_plugin_entry_t*, int> clap_entry_refs;
	// The VST3 modules which are loaded, by path, and how many devices are using each (see vst3-module.hpp.) Main thread only.
	std::map<std::filesystem::path, vst3_module_ref> vst3_modules;
	// Windows which were closed by the user, which edwin doesn't destroy itself on every platform. They are
	// destroyed on the next frame, not in the middle of the platform's handling of the close.
	std::vector<edwin::window*>       windows_to_destroy;
	// See defer_until_audio_cycle. Main thread only.
	std::vector<deferred_work>        deferred;
	msg::out::buf                     reusable_msg_out_buf;
	sbox::icon                        window_icon;
};

[[nodiscard]] static
// The group's shared memory is only opened in sandbox mode. In the test modes there is no group, so the defaults are used.
auto get_audio_config(const sbox::app& app) -> scuff::audio_config {
	if (!app.shm_group.data) {
		return scuff::audio_config{};
	}
	return app.shm_group.data->config;
}

// Tells the client that the main thread is still getting things done (see SANDBOX_HEARTBEAT_TIMEOUT_MS.) Called once a
// frame, and also before each thing in a frame which can block for a long time (each message from the client, each
// autosave), so that the timeout applies to each of those, not to everything a frame happens to do. (Only in sandbox
// mode: in the test modes there is no client.) Main thread only.
static
auto signal_main_thread_alive(ez::main_t, sbox::app* app) -> void {
	if (app->shm_sbox.data) {
		app->shm_sbox.data->sandbox_heartbeat.fetch_add(1, std::memory_order_release);
	}
}

} // scuff::sbox
