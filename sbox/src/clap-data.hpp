#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <vector>

#include "common-event-buffer.hpp"
#include "device-data.hpp"
#include "common-events-clap.hpp"
#include "transport.hpp"
#include "window-size.hpp"
#include <boost/container/static_vector.hpp>
#include <boost/static_string.hpp>
#include <clap/clap.h>
#include <readerwriterqueue.h>
#pragma warning(push, 0)
#include <immer/box.hpp>
#include <immer/vector.hpp>
#pragma warning(pop)

namespace scuff::sbox { struct device_service; }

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
	sbox::channel_buffers channels;
	std::vector<clap_audio_buffer_t> buffers; // Point into channels.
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
struct params_rescan{ clap_param_rescan_flags flags; };

using msg = std::variant<
	gui_closed,
	gui_request_hide,
	gui_request_resize,
	gui_request_show,
	gui_resize_hints_changed,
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

struct device_service_data {
	// The device's generic service, which has its log queue, timers, fds and atomic flags. It's made before the plugin
	// is, because the plugin can log and register timers while it's being created.
	std::shared_ptr<sbox::device_service> sbox_service;
	// sbox_service->atomic_flags.
	device_atomic_flags* atomic_flags = nullptr;
	device_host_data host_data;
	// Plugins call into the host from any thread, and the queue only has one producer, so producers take turns.
	// The queue is big enough that a producer never has to allocate. If it is full then the message is dropped.
	device_msg::q msg_q{256};
	std::atomic_flag msg_q_lock;
	scuff::events::clap::event_buffer input_event_buffer;
	// The events which the audio thread copied out of the shared memory for this cycle. The converted sysex events in
	// input_event_buffer point into these, so they have to last until the plugin has processed them. Audio thread only.
	scuff::event_buffer shm_input_events;
	scuff::events::clap::event_buffer output_event_buffer;
	// The bytes of the sysex events in output_event_buffer. A plugin only has to keep the bytes of an event it outputs
	// until try_push returns, so they are copied here. (One sysex event per slot of the buffer, at most.)
	std::array<uint8_t, EVENT_PORT_SIZE * scuff::events::MAX_SYSEX_SIZE> output_sysex_bytes;
	size_t output_sysex_bytes_used = 0;
	// The last transport event the client sent (see transport.hpp), and the transport which the plugin is given at the
	// start of the cycle (clap_process::transport), which is that one moved on. The event is kept even while the plugin
	// sleeps, so that it has a transport when it wakes up. Whichever thread processes the plugin (see
	// flush_device_events.)
	std::optional<sbox::transport::last_event> transport;
	clap_event_transport_t process_transport{};
	event_queue_context input_events_context;
	event_queue_context output_events_context;
	// Hashes of the plugin's mistakes which have been reported (the extensions it asked for which we don't support, and
	// the main thread functions it called from other threads), so that each one is only reported once. (Plugins can
	// make the same one many times, from any thread, so this doesn't lock or allocate.) Zero is an empty slot.
	std::array<std::atomic<size_t>, 32> reported_problems{};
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