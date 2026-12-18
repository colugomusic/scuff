#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <vector>

#include "common-event-buffer.hpp"
#include "common-events-clap.hpp"
#include "window-size.hpp"
#include <boost/container/static_vector.hpp>
#include <boost/static_string.hpp>
#include <clap/clap.h>
#include <readerwriterqueue.h>
#pragma warning(push, 0)
#include <immer/box.hpp>
#include <immer/vector.hpp>
#pragma warning(pop)

namespace bc = boost::container;

namespace scuff::sbox { struct app; };

template <typename T> using rwq = moodycamel::ReaderWriterQueue<T>;

namespace scuff::sbox::clap {

struct iface_plugin {
	const clap_plugin_t* plugin                    = nullptr;
	const clap_plugin_audio_ports_t* audio_ports   = nullptr;
	const clap_plugin_context_menu_t* context_menu = nullptr;
	const clap_plugin_gui_t* gui                   = nullptr;
	const clap_plugin_latency_t* latency           = nullptr;
	const clap_plugin_note_ports_t* note_ports     = nullptr;
	const clap_plugin_params_t* params             = nullptr;
	const clap_plugin_render_t* render             = nullptr;
	const clap_plugin_state_t* state               = nullptr;
	const clap_plugin_tail_t* tail                 = nullptr;
	const clap_plugin_track_info_t* track_info     = nullptr;
	const clap_plugin_timer_support_t* timer_support       = nullptr;
	const clap_plugin_posix_fd_support_t* posix_fd_support = nullptr;
};

struct iface_host {
	clap_host_t host;
	clap_host_audio_ports_t audio_ports;
	clap_host_context_menu_t context_menu;
	clap_host_gui_t gui;
	clap_host_latency_t latency;
	clap_host_log_t log;
	clap_host_note_ports_t note_ports;
	clap_host_params_t params;
	clap_host_preset_load_t preset_load;
	clap_host_state_t state;
	clap_host_tail_t tail;
	clap_host_thread_check_t thread_check;
	clap_host_track_info_t track_info;
	clap_host_timer_support_t timer_support;
	clap_host_posix_fd_support_t posix_fd_support;
};

struct plugin {
	const clap_plugin_entry_t* entry     = nullptr;
	const clap_plugin_factory_t* factory = nullptr;
};

struct param {
	struct flags_t {
		enum e {
			input_gesture  = 1 << 0,
			output_gesture = 1 << 1,
		};
		int value = 0;
	};
	double gesture_in_start_value  = 0.0;
	double gesture_out_start_value = 0.0;
	clap_param_info_t info;
	flags_t flags;
};

struct device_service_data;

struct device_host_data {
	sbox::app* app;
	iface_host iface;
	id::device dev_id;
	// The data which this is part of. Callbacks which only touch it go straight to it, rather than looking the device
	// up in the model, because a plugin can call them before the device is in the model (during create_plugin and init.)
	device_service_data* service = nullptr;
};

struct device_flags {
	enum e {
		active = 1 << 0,
	};
	int value = 0;
};

struct device_atomic_flags {
	enum e {
		processing           = 1 << 0,
		schedule_callback    = 1 << 1,
		schedule_restart     = 1 << 2,
		schedule_param_flush = 1 << 3,
		schedule_process     = 1 << 4,
		schedule_panic       = 1 << 5,
		// The plugin has been activated and not deactivated since. Main thread only. (Not the same as device_flags::active,
		// which says whether the audio thread may process it. A deactivation which couldn't get the audio thread out of
		// the plugin clears that, but leaves the plugin activated, so it has to be deactivated later.)
		plugin_activated     = 1 << 6,
	};
	std::atomic<int> value = 0;
};

struct audio_port_info {
	std::vector<clap_audio_port_info_t> inputs;
	std::vector<clap_audio_port_info_t> outputs;
};

// The plugin's note ports, as it described them. (Only the first MAX_NOTE_PORTS in each direction.) The audio thread
// uses the inputs to route each event to a dialect its port supports, see route_note_event.
struct note_port_info {
	std::vector<clap_note_port_info_t> inputs;
	std::vector<clap_note_port_info_t> outputs;
	// The dialects which each input supports (scuff::note_dialects flags, which are CLAP's.)
	std::vector<uint32_t> input_dialects;
};

struct audio_buffers_detail {
	std::vector<std::vector<float*>> arrays;
	std::vector<clap_audio_buffer_t> buffers;
	std::vector<std::vector<float>> scratch;      // Private buffers, for ports that are wider than the shared memory buffers. Empty for all other ports.
	std::vector<std::span<float>> shm_buffers;    // The shared memory buffer of each port.
};

struct audio_buffers {
	audio_buffers_detail inputs;
	audio_buffers_detail outputs;
};

namespace device_msg { ///////////////////////////////////////////

struct gui_closed { bool destroyed; };
struct gui_request_hide {};
struct gui_request_resize { window_size_u32 size; };
struct gui_request_show {};
struct gui_resize_hints_changed {};
struct log_begin{clap_log_severity severity;};
struct log_end{};
struct log_text{ static constexpr size_t MAX = 64; boost::static_string<MAX> text;};
struct params_rescan{ clap_param_rescan_flags flags; };

using msg = std::variant<
	gui_closed,
	gui_request_hide,
	gui_request_resize,
	gui_request_show,
	gui_resize_hints_changed,
	log_begin,
	log_end,
	log_text,
	params_rescan
>;

using q = rwq<msg>;

} // device_msg /////////////////////////////////////////////////

struct device_service_data;

struct event_queue_context {
	device_service_data* service_data;
};

struct device_service_audio {
	clap::audio_buffers buffers;
	clap_input_events_t input_events;
	clap_output_events_t output_events;
	clap_process_t process;
};

struct device_log_collector {
	std::optional<clap_log_severity> severity;
	std::vector<boost::static_string<device_msg::log_text::MAX>> chunks;
};

struct device_service_data {
	device_atomic_flags atomic_flags;
	device_host_data host_data;
	// Plugins call into the host from any thread, and the queue only has one producer, so producers take turns.
	// The queue is big enough that a producer never has to allocate. If it is full then the message is dropped.
	device_msg::q msg_q{256};
	std::atomic_flag msg_q_lock;
	device_log_collector log_collector;
	scuff::events::clap::event_buffer input_event_buffer;
	// The events which the audio thread copied out of the shared memory for this cycle. The converted sysex events in
	// input_event_buffer point into these, so they have to last until the plugin has processed them. Audio thread only.
	scuff::event_buffer shm_input_events;
	scuff::events::clap::event_buffer output_event_buffer;
	// The bytes of the sysex events in output_event_buffer. A plugin only has to keep the bytes of an event it outputs
	// until try_push returns, so they are copied here. (One sysex event per slot of the buffer, at most.)
	std::array<uint8_t, EVENT_PORT_SIZE * scuff::events::MAX_SYSEX_SIZE> output_sysex_bytes;
	size_t output_sysex_bytes_used = 0;
	event_queue_context input_events_context;
	event_queue_context output_events_context;
	// The timers and file descriptors which the plugin registered (timer-support and posix-fd-support.) The main loop
	// calls the plugin back for them. Main thread only.
	struct timer {
		clap_id id;
		std::chrono::steady_clock::duration period;
		std::chrono::steady_clock::time_point next;
	};
	struct fd_registration {
		int fd;
		clap_posix_fd_flags_t flags;
	};
	std::vector<timer> timers;
	clap_id next_timer_id = 0;
	std::vector<fd_registration> fds;
	// Hashes of the extensions which the plugin asked for and we don't support, which have been reported, so that each
	// one is only reported once. (Plugins can ask for the same one many times, from any thread, so this doesn't lock or
	// allocate.) Zero is an empty slot.
	std::array<std::atomic<size_t>, 32> reported_unsupported_extensions{};
};

struct device_service {
	std::shared_ptr<device_service_data> data;
	std::shared_ptr<const clap::device_service_audio> audio;
	immer::box<clap::audio_port_info> audio_port_info;
	immer::box<clap::note_port_info> note_port_info;
};

struct iface {
	clap::iface_plugin plugin;
};

struct device {
	id::device id;
	device_flags flags;
	const clap_plugin_entry_t* entry = nullptr; // Initialized for this device. It is deinitialized when the device is destroyed.
	immer::box<clap::iface> iface;
	immer::box<std::string> name;
	immer::vector<param> params;
	device_service service;
};

} // scuff::sbox::clap