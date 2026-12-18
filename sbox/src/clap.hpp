#pragma once

#include "common-clap.hpp"
#include "common-messages.hpp"
#include "common-os-dso.hpp"
#include "common-shm.hpp"
#include "common-util.hpp"
#include "common-visit.hpp"
#include "data.hpp"
#include "note-routing.hpp"
#include "os.hpp"
#include <fulog.hpp>
#include <algorithm>
#include <functional>
#include <optional>
#include <ranges>

namespace scuff::sbox::op {

auto make_client_param_info(const sbox::device& dev) -> std::vector<client_param_info>;

} // namespace scuff::sbox::op

namespace scuff::sbox::gui {

static auto hide(ez::main_t, sbox::app* app, scuff::id::device dev_id) -> void;
static auto show(ez::main_t, sbox::app* app, scuff::id::device dev_id, edwin::fn::on_window_closed on_closed) -> void;

} // namespace scuff::sbox::gui

namespace scuff::sbox::clap {

// FIXME: move these operations into common lib
[[nodiscard]] static
auto is_flag_set(uint32_t flags, uint32_t flag) -> bool {
	return (flags & flag) == flag;
}

[[nodiscard]] static
auto unset_flag(uint32_t flags, uint32_t flag) -> uint32_t {
	return flags & ~flag;
}

[[nodiscard]] static
auto is_flag_set(const device_atomic_flags& flags, uint32_t flag) -> bool {
	return is_flag_set(flags.value.load(std::memory_order_relaxed), flag);
}

static
auto set_flags(device_atomic_flags* atomic_flags, uint32_t flags_to_set) -> void {
	auto old_flags = atomic_flags->value.load(std::memory_order_relaxed);
	auto new_flags = old_flags | flags_to_set;
	while (!atomic_flags->value.compare_exchange_weak(old_flags, new_flags, std::memory_order_relaxed)) {
		new_flags = old_flags | flags_to_set;
	}
}

static
auto unset_flags(device_atomic_flags* atomic_flags, uint32_t flags_to_unset) -> void {
	auto old_flags = atomic_flags->value.load(std::memory_order_relaxed);
	auto new_flags = old_flags & ~flags_to_unset;
	while (!atomic_flags->value.compare_exchange_weak(old_flags, new_flags, std::memory_order_relaxed)) {
		new_flags = old_flags & ~flags_to_unset;
	}
}

static
// Waits until the audio thread isn't in the middle of a cycle which started before the call.
// After this returns, the audio thread can't be using anything that was in a model which has been replaced.
// Returns false if it took too long, which means the audio thread (or a plugin in it) is stuck.
auto wait_for_audio_cycle(ez::main_t, sbox::app* app) -> bool {
	// The model which the caller has just published has to be visible to the audio thread before we look at the
	// counter (a store followed by a load of a different variable.) A release store doesn't promise that on its own.
	// The audio thread does the opposite: it bumps the counter (a seq_cst read-modify-write) and then reads the model.
	std::atomic_thread_fence(std::memory_order_seq_cst);
	const auto cycle = app->audio_cycle.load(std::memory_order_seq_cst);
	if (cycle % 2 == 0) {
		return true;
	}
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
	while (app->audio_cycle.load(std::memory_order_seq_cst) == cycle) {
		if (std::chrono::steady_clock::now() > deadline) {
			return false;
		}
		std::this_thread::sleep_for(std::chrono::microseconds{100});
	}
	return true;
}

[[nodiscard]] static
auto is_active(ez::safe_t, const device& device) -> bool {
	return is_flag_set(device.flags.value, device_flags::active);
}

[[nodiscard]] static
auto is_processing(ez::safe_t, const device& device) -> bool {
	return is_flag_set(device.service.data->atomic_flags, device_atomic_flags::processing);
}

[[nodiscard]] static
auto is_scheduled_to_process(ez::safe_t, const device& device) -> bool {
	return is_flag_set(device.service.data->atomic_flags, device_atomic_flags::schedule_process);
}

// The message queue has one producer, and plugins call into the host from any thread, so producers take turns.
// Whoever has the lock only holds it for a few enqueues, which don't allocate. But it could be a normal priority thread
// which is preempted while it holds it, and the realtime audio thread mustn't spin behind that (priority inversion.)
// So the audio thread only tries for a short while, and then gives up (the message is dropped.) Any other thread yields
// after a while, to let the holder run.
struct msg_q_lock {
	explicit msg_q_lock(clap::device_service_data* data) : data_{data} {
		static constexpr auto SPINS_BEFORE_YIELD     = 64;
		static constexpr auto MAX_AUDIO_THREAD_SPINS = 1024;
		const auto app             = data->host_data.app;
		const auto is_audio_thread = app && app->audio_thread_id.load(std::memory_order_relaxed) == std::this_thread::get_id();
		for (int spins = 0; data_->msg_q_lock.test_and_set(std::memory_order_acquire); spins++) {
			if (is_audio_thread) {
				if (spins >= MAX_AUDIO_THREAD_SPINS) {
					data_ = nullptr;
					return;
				}
				continue;
			}
			if (spins >= SPINS_BEFORE_YIELD) {
				std::this_thread::yield();
			}
		}
	}
	~msg_q_lock() { if (data_) { data_->msg_q_lock.clear(std::memory_order_release); } }
	msg_q_lock(const msg_q_lock&) = delete;
	msg_q_lock& operator=(const msg_q_lock&) = delete;
	// False if the lock couldn't be taken (on the audio thread only.)
	explicit operator bool() const { return data_ != nullptr; }
private:
	clap::device_service_data* data_;
};

static
// Can be called from any thread.
auto send_msg(ez::safe_t, clap::device_service_data* service, const clap::device_msg::msg& msg) -> void {
	auto& data = *service;
	auto sent  = false;
	{
		const auto lock = msg_q_lock{&data};
		sent = lock && data.msg_q.try_enqueue(msg);
	}
	if (!sent) {
		fu::debug_log("WARNING: A device message was dropped because the message queue is full or busy.");
	}
}

static
auto send_msg(ez::safe_t, sbox::app* app, id::device dev_id, const clap::device_msg::msg& msg) -> void {
	const auto m = app->model.read(ez::rt);
	if (const auto dev = m->clap_devices.find(dev_id)) {
		send_msg(ez::safe, dev->service.data.get(), msg);
	}
}

static
// Can be called from any thread (and is, by plugins), including the audio thread, so it doesn't allocate.
// It goes straight to the device's own data, so it works before the device is in the model (plugins log during init.)
auto log(ez::safe_t, clap::device_service_data* service, clap_log_severity severity, const char* msg) -> void {
	if (!msg) {
		return;
	}
	auto& data = *service;
	// The whole log message goes into the queue in one go, so that the parts of two messages which are logged
	// at the same time (from different threads) can't be mixed up. If the queue fills up part of the way through,
	// the receiver sees a message without an end, and drops it.
	const auto lock = msg_q_lock{&data};
	if (!lock || !data.msg_q.try_enqueue(device_msg::log_begin{severity})) {
		return;
	}
	// Send the message in chunks of 64 characters
	const auto len        = std::strlen(msg);
	const auto chunk_size = device_msg::log_text::MAX;
	for (size_t i = 0; i < len; i += chunk_size) {
		const auto count = std::min(chunk_size, len - i);
		if (!data.msg_q.try_enqueue(device_msg::log_text{{msg + i, count}})) {
			return;
		}
	}
	std::ignore = data.msg_q.try_enqueue(device_msg::log_end{});
}

// Returns true the first time it's called for each extension ID (as far as it can remember: if it has too many to keep
// track of, every one is new.)
[[nodiscard]] static
auto first_request_for_unsupported_extension(clap::device_service_data* service, std::string_view extension_id) -> bool {
	const auto hash = std::hash<std::string_view>{}(extension_id) | 1; // Never zero, which is an empty slot.
	for (auto& slot : service->reported_unsupported_extensions) {
		auto current = slot.load(std::memory_order_relaxed);
		if (current == 0 && slot.compare_exchange_strong(current, hash, std::memory_order_relaxed)) {
			return true;
		}
		// Either it was already there, or another thread has just put something in this slot (maybe this.)
		if (current == hash) {
			return false;
		}
	}
	return true;
}

[[nodiscard]] static
// CLAP allows this to be called from any thread, the audio thread included, so it doesn't lock or allocate.
auto get_extension(ez::safe_t, const device_host_data& hd, std::string_view extension_id) -> const void* {
	const auto& iface_host = hd.iface;
	if (extension_id == std::string_view{CLAP_EXT_AUDIO_PORTS})         { return &iface_host.audio_ports; }
	if (extension_id == std::string_view{CLAP_EXT_CONTEXT_MENU})        { return nullptr; } // Not implemented yet &iface.context_menu;
	if (extension_id == std::string_view{CLAP_EXT_CONTEXT_MENU_COMPAT}) { return nullptr; } // Not implemented yet &iface.context_menu;
	if (extension_id == std::string_view{CLAP_EXT_GUI})                 { return &iface_host.gui; }
	if (extension_id == std::string_view{CLAP_EXT_LATENCY})             { return &iface_host.latency; }
	if (extension_id == std::string_view{CLAP_EXT_LOG})                 { return &iface_host.log; }
	if (extension_id == std::string_view{CLAP_EXT_NOTE_PORTS})          { return &iface_host.note_ports; }
	if (extension_id == std::string_view{CLAP_EXT_PARAMS})              { return &iface_host.params; }
	if (extension_id == std::string_view{CLAP_EXT_PRESET_LOAD})         { return nullptr; } // Not implemented yet &iface.preset_load;
	if (extension_id == std::string_view{CLAP_EXT_PRESET_LOAD_COMPAT})  { return nullptr; } // Not implemented yet &iface.preset_load;
	if (extension_id == std::string_view{CLAP_EXT_STATE})               { return &iface_host.state; }
	if (extension_id == std::string_view{CLAP_EXT_THREAD_CHECK})        { return &iface_host.thread_check; }
	if (extension_id == std::string_view{CLAP_EXT_TRACK_INFO})          { return &iface_host.track_info; }
	if (extension_id == std::string_view{CLAP_EXT_TRACK_INFO_COMPAT})   { return &iface_host.track_info; }
	if (extension_id == std::string_view{CLAP_EXT_TIMER_SUPPORT})       { return &iface_host.timer_support; }
	if (extension_id == std::string_view{CLAP_EXT_POSIX_FD_SUPPORT} && os::has_posix_fd_support()) { return &iface_host.posix_fd_support; }
	if (extension_id == std::string_view{CLAP_EXT_TAIL}) {
		// Not supported at the moment because this extension is too under-specified
		// https://github.com/free-audio/clap/blob/main/include/clap/ext/tail.h
		return nullptr;
	}
	if (!hd.service || !first_request_for_unsupported_extension(hd.service, extension_id)) {
		return nullptr;
	}
	// Reported like a warning which the plugin logged (through the device's message queue, which doesn't allocate.)
	std::array<char, 256> text;
	const auto end = std::format_to_n(text.data(), text.size() - 1, "Device '{}' requested an unsupported extension: {}", hd.dev_id.value, extension_id).out;
	*end = '\0';
	log(ez::safe, hd.service, CLAP_LOG_WARNING, text.data());
	return nullptr;
}

[[nodiscard]] static
auto get_host_data(const clap_host_t* host) -> device_host_data& {
	return *static_cast<device_host_data*>(host->host_data);
}

static
auto cb_params_rescan(ez::main_t, sbox::app* app, id::device dev_id, clap_param_rescan_flags flags) -> void {
	send_msg(ez::main, app, dev_id, device_msg::params_rescan{flags});
}

// These only set flags, or queue messages, in the device's own data, so they work even before the device is in the
// model (a plugin can call them during create_plugin and init.) The flags and messages are acted on once it is.
static
auto cb_request_param_flush(ez::safe_t, const device_host_data& hd) -> void {
	hd.service->atomic_flags.value.fetch_or(device_atomic_flags::schedule_param_flush, std::memory_order_relaxed);
}

static
auto cb_request_process(ez::safe_t, const device_host_data& hd) -> void {
	hd.service->atomic_flags.value.fetch_or(device_atomic_flags::schedule_process);
}

static
auto cb_request_restart(ez::safe_t, const device_host_data& hd) -> void {
	hd.service->atomic_flags.value.fetch_or(device_atomic_flags::schedule_restart);
}

static
auto cb_request_callback(ez::safe_t, const device_host_data& hd) -> void {
	hd.service->atomic_flags.value.fetch_or(device_atomic_flags::schedule_callback);
}

static
auto cb_gui_closed(ez::safe_t, const device_host_data& hd, bool was_destroyed) -> void {
	send_msg(ez::safe, hd.service, device_msg::gui_closed{was_destroyed});
}

static
auto cb_gui_request_hide(ez::safe_t, const device_host_data& hd) -> void {
	send_msg(ez::safe, hd.service, device_msg::gui_request_hide{});
}

static
auto cb_gui_request_show(ez::safe_t, const device_host_data& hd) -> void {
	send_msg(ez::safe, hd.service, device_msg::gui_request_show{});
}

static
auto cb_gui_request_resize(ez::safe_t, const device_host_data& hd, uint32_t width, uint32_t height) -> void {
	send_msg(ez::safe, hd.service, device_msg::gui_request_resize{{width, height}});
}

static
auto cb_gui_resize_hints_changed(ez::safe_t, const device_host_data& hd) -> void {
	send_msg(ez::safe, hd.service, device_msg::gui_resize_hints_changed{});
}

static
auto cb_get_track_info(ez::main_t, sbox::app* app, id::device dev_id, clap_track_info* out) -> void {
	*out = {0};
	if (const auto dev = app->model.read(ez::main).devices.find(dev_id)) {
		if (dev->track_color) {
			out->color.red   = dev->track_color->r;
			out->color.green = dev->track_color->g;
			out->color.blue  = dev->track_color->b;
			out->color.alpha = dev->track_color->a;
			out->flags |= CLAP_TRACK_INFO_HAS_TRACK_COLOR;
		}
		if (!dev->track_name->empty()) {
			const auto length = std::min(dev->track_name->size(), size_t(CLAP_NAME_SIZE - 1));
			std::copy_n(dev->track_name->c_str(), length, out->name);
			out->name[length] = '\0';
			out->flags |= CLAP_TRACK_INFO_HAS_TRACK_NAME;
		}
	}
}

static
auto cb_state_mark_dirty(ez::main_t, sbox::app* app, id::device dev_id) -> void {
	fu::debug_log("Plugin explicitly indicated that the plugin state is dirty");
	if (const auto dev = app->model.read(ez::main).devices.find(dev_id)) {
		dev->service->dirty_marker++;
	}
}

// The events in the device's shared memory, which the client wrote. Nothing there is believed without checking, so
// they are copied out (the ones which make sense) into `out`.
static
auto read_shm_events_in(const sbox::device& dev, scuff::event_buffer* out) -> void {
	out->clear();
	dev.service->shm.data->events_in.read_into(out);
}

static
// The sysex events which come out of this point into `source`, which has to last until the plugin is done with them.
auto convert_input_events(ez::safe_t, const sbox::device& dev, const clap::device& clap_dev, std::span<const scuff::event> source) -> void {
	// Events come from the host, and from the shared memory, so none of it can be trusted. An event which
	// doesn't make sense is dropped. It must not be able to take down the audio thread, and with it the sandbox.
	auto get_cookie = [&dev](idx::param param) -> void* {
		if (param.value >= dev.param_info.size()) { throw std::out_of_range{"Invalid parameter index."}; }
		return dev.param_info[param.value].clap.cookie;
	};
	auto get_id = [&dev](idx::param param) -> clap_id {
		if (param.value >= dev.param_info.size()) { throw std::out_of_range{"Invalid parameter index."}; }
		return dev.param_info[param.value].id.value;
	};
	auto fns = scuff::events::clap::scuff_to_clap_conversion_fns{get_cookie, get_id};
	const auto frames = clap_dev.service.audio ? clap_dev.service.audio->process.frames_count : 1u;
	scuff::events::clap::event_buffer input_clap_events;
	for (size_t i = 0; i < source.size(); i++) {
		auto event = source[i];
		if (input_clap_events.size() >= input_clap_events.max_size()) {
			break;
		}
		// An event which is timed to happen after the end of the vector would never be seen by a plugin.
		std::visit([frames](auto& e) { e.header.time = std::min(e.header.time, frames > 0 ? frames - 1 : 0u); }, event);
		// A note or MIDI event goes to one of the plugin's note ports, in a dialect the port supports.
		if (note_routing::is_note_event(event)) {
			const auto& dialects = clap_dev.service.note_port_info->input_dialects;
			auto routed = note_routing::route({dialects.data(), dialects.size()}, event);
			if (!routed) {
				continue;
			}
			event = *routed;
		}
		try {
			auto converted = scuff::events::clap::from_scuff(event, fns);
			if (const auto sysex = std::get_if<scuff::events::midi_sysex>(&source[i]); sysex && std::holds_alternative<clap_event_midi_sysex_t>(converted)) {
				// The bytes of a sysex event have to be somewhere which lasts until the plugin has processed it.
				// The copy we made isn't, but the original is.
				std::get<clap_event_midi_sysex_t>(converted).buffer = sysex->buffer;
			}
			// If a parameter is changing, mark the device state as dirty
			if (std::holds_alternative<scuff::events::param_value>(event)) {
				dev.service->dirty_marker++;
			}
			input_clap_events.push_back(std::move(converted));
		}
		catch (const std::exception&) {
			continue;
		}
	}
	// Plugins expect events in order.
	std::stable_sort(input_clap_events.begin(), input_clap_events.end(), [](const auto& lhs, const auto& rhs) {
		return scuff::events::clap::to_header(lhs).time < scuff::events::clap::to_header(rhs).time;
	});
	clap_dev.service.data->input_event_buffer = std::move(input_clap_events);
}

static
// Audio thread only. Converts the events which the client left in the shared memory, and empties it.
auto convert_shm_input_events(ez::audio_t, const sbox::device& dev, const clap::device& clap_dev) -> void {
	// The converted sysex events point into this copy, which lasts until the next cycle.
	auto& source = clap_dev.service.data->shm_input_events;
	read_shm_events_in(dev, &source);
	convert_input_events(ez::safe, dev, clap_dev, {source.data(), source.size()});
	dev.service->shm.data->events_in.clear();
}

[[nodiscard]] static
// Converts the events which the plugin output, and empties its buffer.
auto take_output_events(ez::safe_t, const sbox::device& dev, const clap::device& clap_dev) -> scuff::event_buffer {
	// The plugin can tell us about any parameter. We only know the ones it has told us about,
	// and if it has just changed them (a rescan) then we might not have seen the new ones yet.
	// (dev is a reference to a device in the audio thread's model, which outlives this.)
	auto find_param = [&dev](clap_id id) -> idx::param {
		if (const auto index = dev.param_index.find(id)) {
			return {*index};
		}
		return {};
	};
	// The parameter which an event is about, if it is about one.
	const auto event_param_id = [](const scuff::events::clap::event& event) -> std::optional<clap_id> {
		if (const auto e = std::get_if<clap_event_param_value_t>(&event))   { return e->param_id; }
		if (const auto e = std::get_if<clap_event_param_mod_t>(&event))     { return e->param_id; }
		if (const auto e = std::get_if<clap_event_param_gesture_t>(&event)) { return e->param_id; }
		return std::nullopt;
	};
	auto fns = scuff::events::clap::clap_to_scuff_conversion_fns{find_param};
	scuff::event_buffer output_scuff_events;
	for (const auto& event : clap_dev.service.data->output_event_buffer) {
		// If a parameter changed, mark the device state as dirty
		if (std::holds_alternative<clap_event_param_value_t>(event)) {
			dev.service->dirty_marker++;
		}
		// An event about a parameter we don't know couldn't be given an index, so it isn't passed on.
		if (const auto param_id = event_param_id(event); param_id && !find_param(*param_id)) {
			continue;
		}
		if (output_scuff_events.size() >= output_scuff_events.max_size()) {
			break;
		}
		try                         { output_scuff_events.push_back(scuff::events::clap::to_scuff(event, fns)); }
		catch (const std::exception&) { /* An event we can't represent. Drop it. */ }
	}
	clap_dev.service.data->output_event_buffer.clear();
	clap_dev.service.data->output_sysex_bytes_used = 0;
	return output_scuff_events;
}

static
// Audio thread only. The events are added to the ones in the shared memory, which the client takes (and empties)
// between cycles. If the client hasn't taken the last ones yet (e.g. it gave up waiting for this sandbox) they are
// kept. Events are only dropped if the buffer is full.
auto convert_output_events(ez::audio_t, const sbox::device& dev, const clap::device& clap_dev) -> void {
	auto& events_out = dev.service->shm.data->events_out;
	for (const auto& event : take_output_events(ez::safe, dev, clap_dev)) {
		if (!events_out.push_back(event)) {
			break;
		}
	}
}

[[nodiscard]] static
// Could be called from main thread or audio thread, but never both simultaneously, for the same device.
// (The audio thread, if the device is active. The main thread, if it isn't.)
// Returns false if the plugin has nothing to flush.
auto flush_device_events(ez::safe_t, const sbox::device& dev, const clap::device& clap_dev, std::span<const scuff::event> source) -> bool {
	const auto& input_events  = clap_dev.service.audio->input_events;
	const auto& output_events = clap_dev.service.audio->output_events;
	const auto& iface         = clap_dev.iface->plugin;
	unset_flags(&clap_dev.service.data->atomic_flags, device_atomic_flags::schedule_param_flush);
	if (!iface.params) {
		// May not actually be intialized
		return false;
	}
	convert_input_events(ez::safe, dev, clap_dev, source);
	iface.params->flush(iface.plugin, &input_events, &output_events);
	return true;
}

static
auto flush_shm_events(ez::audio_t, const sbox::device& dev, const clap::device& clap_dev) -> void {
	auto& source = clap_dev.service.data->shm_input_events;
	read_shm_events_in(dev, &source);
	if (flush_device_events(ez::safe, dev, clap_dev, {source.data(), source.size()})) {
		convert_output_events(ez::audio, dev, clap_dev);
	}
	dev.service->shm.data->events_in.clear();
}

[[nodiscard]] static
// A device doesn't need both inputs and outputs: an instrument has no audio inputs, and an analyser may have no audio
// outputs. CLAP allows either count to be zero. But every port the device does have needs channels to be given. A
// port with none is one whose info the plugin wouldn't give us (or gave nonsense for, see retrieve_audio_port_info),
// and the plugin would expect channels there which we don't have.
auto can_render_audio(ez::audio_t, const clap::audio_buffers& buffers) -> bool {
	const auto has_channels = [](const clap_audio_buffer_t& buffer) { return buffer.channel_count > 0; };
	return std::ranges::all_of(buffers.inputs.buffers, has_channels) && std::ranges::all_of(buffers.outputs.buffers, has_channels);
}

[[nodiscard]] static
auto try_to_wake_up(ez::audio_t, const clap::device& dev) -> bool {
	unset_flags(&dev.service.data->atomic_flags, device_atomic_flags::schedule_process);
	if (!dev.iface->plugin.plugin->start_processing(dev.iface->plugin.plugin)) {
		return false;
	}
	set_flags(&dev.service.data->atomic_flags, device_atomic_flags::processing);
	return true;
}

[[nodiscard]] static
auto output_is_quiet(ez::audio_t, const shm::device& shm) -> bool {
	static constexpr auto THRESHOLD = 0.0001f;
	for (const auto buffer : shm::audio_out(shm)) {
		for (const auto frame : buffer) {
			if (std::abs(frame) > THRESHOLD) {
				return false;
			}
		}
	}
	return true;
}

[[nodiscard]] static
auto inputs_are_quiet(ez::audio_t, const shm::device& shm) -> bool {
	static constexpr auto THRESHOLD = 0.0001f;
	for (const auto buffer : shm::audio_in(shm)) {
		for (const auto frame : buffer) {
			if (std::abs(frame) > THRESHOLD) {
				return false;
			}
		}
	}
	return true;
}

static
// A device which isn't processing doesn't write to its output buffers. They have to be silenced, otherwise
// whatever was in them the last time it processed would be heard again on every cycle.
auto zero_outputs(ez::audio_t, const shm::device& shm) -> void {
	for (const auto buffer : shm::audio_out(shm)) {
		std::fill(buffer.begin(), buffer.end(), 0.0f);
	}
}

[[nodiscard]] static
// Calls stop_processing if the plugin is processing. The processing flag is cleared atomically, so if the
// audio thread and the main thread both try, only one of them calls stop_processing. Returns true if it was this one.
auto stop_processing(ez::safe_t, const clap::device& dev) -> bool {
	const auto old_flags = dev.service.data->atomic_flags.value.fetch_and(~int(device_atomic_flags::processing));
	if (!is_flag_set(uint32_t(old_flags), device_atomic_flags::processing)) {
		return false;
	}
	dev.iface->plugin.plugin->stop_processing(dev.iface->plugin.plugin);
	return true;
}

static
auto go_to_sleep(ez::audio_t, const clap::device& dev) -> void {
	std::ignore = stop_processing(ez::safe, dev);
}

static
auto handle_audio_process_result(ez::audio_t, const shm::device& shm, const clap::device& dev, clap_process_status status) -> void {
	switch (status) {
		case CLAP_PROCESS_CONTINUE: {
			return;
		}
		// TAIL means "keep going until the tail (from the tail extension) is over". The tail extension isn't
		// supported, so the end of the tail is when the output goes quiet.
		case CLAP_PROCESS_TAIL:
		case CLAP_PROCESS_CONTINUE_IF_NOT_QUIET: {
			if (output_is_quiet(ez::audio, shm)) {
				go_to_sleep(ez::audio, dev);
			}
			return;
		}
		case CLAP_PROCESS_SLEEP: {
			go_to_sleep(ez::audio, dev);
			return;
		}
		default:
		case CLAP_PROCESS_ERROR: {
			// Whatever is in the output buffers isn't audio.
			zero_outputs(ez::audio, shm);
			go_to_sleep(ez::audio, dev);
			return;
		}
	}
}

static
auto handle_event_process_result(ez::audio_t, const clap::device& dev, clap_process_status status) -> void {
	switch (status) {
		case CLAP_PROCESS_ERROR:
		case CLAP_PROCESS_CONTINUE: {
			return;
		}
		case CLAP_PROCESS_CONTINUE_IF_NOT_QUIET:
		case CLAP_PROCESS_TAIL:
		case CLAP_PROCESS_SLEEP: {
			go_to_sleep(ez::audio, dev);
			return;
		}
	}
}

// Ports with more channels than the shared memory buffers have private buffers (see make_audio_buffers.)
// These copy between the private buffer and the shared one. The channels which don't fit are not copied.
static
auto copy_wide_inputs(ez::audio_t, const audio_config& config, const audio_buffers_detail& detail) -> void {
	for (size_t port = 0; port < detail.scratch.size(); port++) {
		const auto& scratch = detail.scratch[port];
		if (scratch.empty()) { continue; }
		std::copy_n(detail.shm_buffers[port].begin(), scuff::floats_per_buffer(config), const_cast<float*>(scratch.data()));
	}
}

static
auto copy_wide_outputs(ez::audio_t, const audio_config& config, const audio_buffers_detail& detail) -> void {
	for (size_t port = 0; port < detail.scratch.size(); port++) {
		const auto& scratch = detail.scratch[port];
		if (scratch.empty()) { continue; }
		std::copy_n(scratch.begin(), scuff::floats_per_buffer(config), detail.shm_buffers[port].begin());
	}
}

static
auto process_audio_device(ez::audio_t, const sbox::device& dev, const clap::device& clap_dev) -> void {
	const auto& iface   = clap_dev.iface->plugin;
	const auto& process = clap_dev.service.audio->process;
	auto& audio_buffers = clap_dev.service.audio->buffers;
	convert_shm_input_events(ez::audio, dev, clap_dev);
	copy_wide_inputs(ez::audio, shm::get_config(dev.service->shm), audio_buffers.inputs);
	const auto status = iface.plugin->process(iface.plugin, &process);
	copy_wide_outputs(ez::audio, shm::get_config(dev.service->shm), audio_buffers.outputs);
	handle_audio_process_result(ez::audio, dev.service->shm, clap_dev, status);
	convert_output_events(ez::audio, dev, clap_dev);
}

static
auto process_event_device(ez::audio_t, const sbox::device& dev, const clap::device& clap_dev) -> void {
	const auto& iface   = clap_dev.iface->plugin;
	const auto& process = clap_dev.service.audio->process;
	convert_shm_input_events(ez::audio, dev, clap_dev);
	const auto status   = iface.plugin->process(iface.plugin, &process);
	handle_event_process_result(ez::audio, clap_dev, status);
	convert_output_events(ez::audio, dev, clap_dev);
}

auto is_scheduled_to_panic(ez::safe_t, const clap::device& device) -> bool {
	return is_flag_set(device.service.data->atomic_flags, device_atomic_flags::schedule_panic);
}

auto panic(ez::audio_t, const clap::device& device) -> void {
	device.iface->plugin.plugin->reset(device.iface->plugin.plugin);
	unset_flags(&device.service.data->atomic_flags, device_atomic_flags::schedule_panic);
}

static
// An inactive plugin's parameters are flushed on the main thread, so its events are handed over to the main thread.
auto pass_events_to_main(ez::audio_t, const sbox::device& dev) -> void {
	const auto& events_in = dev.service->shm.data->events_in;
	for (size_t i = 0; i < events_in.size(); i++) {
		const auto event = events_in.get(i);
		if (!event) {
			continue;
		}
		if (!dev.service->input_events_for_main.try_enqueue(*event)) {
			fu::debug_log("WARNING: Dropping events for an inactive device because its queue is full.");
			break;
		}
	}
	dev.service->shm.data->events_in.clear();
}

auto process(ez::audio_t, const sbox::app& app, const sbox::device& dev) -> void {
	const auto& clap_dev = app.audio_model->clap_devices.at(dev.id);
	const auto& iface    = clap_dev.iface->plugin;
	if (!is_active(ez::audio, clap_dev)) {
		// It may have been deactivated while it was processing. stop_processing belongs on the audio thread.
		go_to_sleep(ez::audio, clap_dev);
		pass_events_to_main(ez::audio, dev);
		zero_outputs(ez::audio, dev.service->shm);
		return;
	}
	if (is_scheduled_to_panic(ez::audio, clap_dev)) {
		panic(ez::audio, clap_dev);
	}
	if (!is_processing(ez::audio, clap_dev)) {
		// It's the host's job to wake up a sleeping plugin when there is something for it to do.
		if (!dev.service->shm.data->events_in.empty() || !inputs_are_quiet(ez::audio, dev.service->shm)) {
			set_flags(&clap_dev.service.data->atomic_flags, device_atomic_flags::schedule_process);
		}
		if (!is_scheduled_to_process(ez::audio, clap_dev) || !try_to_wake_up(ez::audio, clap_dev)) {
			flush_shm_events(ez::audio, dev, clap_dev);
			zero_outputs(ez::audio, dev.service->shm);
			return;
		}
	}
	if (iface.audio_ports) {
		if (can_render_audio(ez::audio, clap_dev.service.audio->buffers)) {
			process_audio_device(ez::audio, dev, clap_dev);
			return;
		}
		else {
			flush_shm_events(ez::audio, dev, clap_dev);
			zero_outputs(ez::audio, dev.service->shm);
			return;
		}
	}
	process_event_device(ez::audio, dev, clap_dev);
}

static
auto stop_processing_inactive(ez::audio_t, const sbox::app& app) -> void {
	const auto m = app.model.read(ez::rt);
	for (const auto& dev : m->clap_devices) {
		if (!is_active(ez::audio, dev)) {
			std::ignore = stop_processing(ez::safe, dev);
		}
	}
}

static
// Called by the audio thread just before it stops, so that stop_processing is called on the audio thread.
auto stop_processing_all(ez::audio_t, const sbox::app& app) -> void {
	const auto m = app.model.read(ez::rt);
	for (const auto& dev : m->clap_devices) {
		std::ignore = stop_processing(ez::safe, dev);
	}
}

static
auto make_audio_buffers(ez::main_t, const shm::audio_buffers_view& shm_buffers, const audio_config& config, const std::vector<clap_audio_port_info_t>& port_info, audio_buffers_detail* out) -> void {
	out->arrays.resize(port_info.size());
	out->buffers.resize(port_info.size());
	out->scratch.resize(port_info.size());
	out->shm_buffers.resize(port_info.size());
	for (size_t port_index = 0; port_index < port_info.size(); port_index++) {
		const auto& info     = port_info[port_index];
		auto& arr            = out->arrays[port_index];
		auto& buf            = out->buffers[port_index];
		const auto shm_span  = shm_buffers[port_index];
		arr.resize(info.channel_count);
		out->shm_buffers[port_index] = shm_span;
		if (info.channel_count <= config.channel_count) {
			// The port fits in the shared memory buffer so the plugin can use it directly.
			for (uint32_t c = 0; c < info.channel_count; c++) {
				arr[c] = shm_span.data() + (size_t(config.vector_size) * c);
			}
			// The plugin doesn't write to the channels it doesn't have, so they have to be silent. Otherwise, if it used
			// to have more channels, they would go on playing the last thing it wrote to them.
			const auto used = std::min(size_t(config.vector_size) * info.channel_count, shm_span.size());
			std::fill(shm_span.begin() + used, shm_span.end(), 0.0f);
		}
		else {
			// The port has more channels than the shared memory buffer, so the plugin gets a private buffer
			// instead. The channels which don't fit are silent, and whatever the plugin writes to them is lost.
			auto& scratch = out->scratch[port_index];
			scratch.assign(size_t(config.vector_size) * info.channel_count, 0.0f);
			for (uint32_t c = 0; c < info.channel_count; c++) {
				arr[c] = scratch.data() + (size_t(config.vector_size) * c);
			}
		}
		buf.channel_count = info.channel_count;
		buf.constant_mask = 0;
		buf.data32        = arr.data();
		buf.data64        = nullptr;
		buf.latency       = 0;
	}
}

static
auto make_audio_buffers(ez::main_t, const shm::device& shm, const audio_port_info& port_info, clap::audio_buffers* out) -> void {
	*out = {};
	make_audio_buffers(ez::main, shm::audio_in(shm), shm::get_config(shm), port_info.inputs, &out->inputs);
	make_audio_buffers(ez::main, shm::audio_out(shm), shm::get_config(shm), port_info.outputs, &out->outputs);
}

[[nodiscard]] static
// The shared memory has room for MAX_AUDIO_PORTS ports in each direction. A plugin with more than that only gets
// the first MAX_AUDIO_PORTS of them. (A plugin which has too many ports when it is created is refused, see
// create_device, but a plugin can change its ports later.) Returns false if ports had to be left out.
auto limit_audio_ports(audio_port_info* info) -> bool {
	const auto too_many = info->inputs.size() > MAX_AUDIO_PORTS || info->outputs.size() > MAX_AUDIO_PORTS;
	if (info->inputs.size() > MAX_AUDIO_PORTS)  { info->inputs.resize(MAX_AUDIO_PORTS); }
	if (info->outputs.size() > MAX_AUDIO_PORTS) { info->outputs.resize(MAX_AUDIO_PORTS); }
	return !too_many;
}

static
// The client, and the audio thread, find out how many audio buffers are in use from the shared memory.
auto publish_audio_port_counts(ez::main_t, const shm::device& shm, const audio_port_info& info) -> void {
	shm.data->audio_in_count.store(static_cast<uint32_t>(std::min<size_t>(info.inputs.size(), MAX_AUDIO_PORTS)));
	shm.data->audio_out_count.store(static_cast<uint32_t>(std::min<size_t>(info.outputs.size(), MAX_AUDIO_PORTS)));
}

// The most channels which a plugin's audio port is believed to have.
static constexpr uint32_t MAX_PLUGIN_PORT_CHANNELS = 256;

[[nodiscard]] static
auto retrieve_audio_port_info(ez::main_t, const iface_plugin& iface) -> audio_port_info {
	auto out = audio_port_info{};
	if (iface.audio_ports) {
		const auto input_count  = iface.audio_ports->count(iface.plugin, true);
		const auto output_count = iface.audio_ports->count(iface.plugin, false);
		// A port whose info the plugin won't give us is kept (so the indices of the others don't change) but it has
		// no channels.
		const auto get = [&iface](uint32_t index, bool is_input) {
			clap_audio_port_info_t info{};
			// A channel count which no real plugin would have is a bug in the plugin, and believing it would mean
			// allocating gigabytes for its buffers. Such a port is treated like one whose info couldn't be had.
			if (!iface.audio_ports->get(iface.plugin, index, is_input, &info) || info.channel_count > MAX_PLUGIN_PORT_CHANNELS) {
				info               = {};
				info.id            = CLAP_INVALID_ID;
				info.in_place_pair = CLAP_INVALID_ID;
			}
			return info;
		};
		for (uint32_t i = 0; i < input_count; i++) {
			out.inputs.push_back(get(i, true));
		}
		for (uint32_t i = 0; i < output_count; i++) {
			out.outputs.push_back(get(i, false));
		}
	}
	return out;
}

[[nodiscard]] static
auto make_input_event_list(ez::main_t, const clap::device& dev) -> clap_input_events_t {
	clap_input_events_t list;
	list.ctx = &dev.service.data->input_events_context;
	list.size = [](const clap_input_events_t* list) -> uint32_t {
		const auto& ctx = *static_cast<const clap::event_queue_context*>(list->ctx);
		return static_cast<uint32_t>(ctx.service_data->input_event_buffer.size());
	};
	list.get = [](const clap_input_events_t* list, uint32_t index) -> const clap_event_header_t* {
		const auto& ctx = *static_cast<const clap::event_queue_context*>(list->ctx);
		// The plugin is supposed to stay below size(), but it's not trusted to.
		if (index >= ctx.service_data->input_event_buffer.size()) {
			return nullptr;
		}
		return &scuff::events::clap::to_header(ctx.service_data->input_event_buffer[index]);
	};
	return list;
}

[[nodiscard]] static
auto make_output_event_list(ez::main_t, const clap::device& dev) -> clap_output_events_t {
	clap_output_events_t list;
	list.ctx = &dev.service.data->output_events_context;
	// This is called by the plugin. An exception must never get out of here, so anything which goes wrong
	// (a full buffer, an event we don't know how to convert) is reported by returning false.
	list.try_push = [](const clap_output_events_t* list, const clap_event_header_t* hdr) -> bool {
		const auto ctx = static_cast<clap::event_queue_context*>(list->ctx);
		auto& buffer   = ctx->service_data->output_event_buffer;
		if (hdr->space_id != CLAP_CORE_EVENT_SPACE_ID || buffer.size() >= buffer.max_size()) {
			return false;
		}
		try {
			auto event = scuff::events::clap::to_event(*hdr);
			if (const auto sysex = std::get_if<clap_event_midi_sysex_t>(&event)) {
				// The plugin only has to keep the bytes until we return, so they are copied now.
				auto& bytes = ctx->service_data->output_sysex_bytes;
				auto& used  = ctx->service_data->output_sysex_bytes_used;
				if (sysex->size > scuff::events::MAX_SYSEX_SIZE || sysex->size > bytes.size() - used || (sysex->size > 0 && !sysex->buffer)) {
					return false;
				}
				std::copy_n(sysex->buffer, sysex->size, bytes.data() + used);
				sysex->buffer = bytes.data() + used;
				used += sysex->size;
			}
			buffer.push_back(event);
			return true;
		}
		catch (...) {
			return false;
		}
	};
	return list;
}

static
// AUDIO DEVICE
auto initialize_process_struct_for_audio_device(ez::main_t, const clap::device& dev, uint32_t vector_size, clap::device_service_audio* audio) -> void {
	audio->input_events                = make_input_event_list(ez::main, dev);
	audio->output_events               = make_output_event_list(ez::main, dev);
	audio->process.frames_count        = vector_size;
	audio->process.audio_inputs_count  = static_cast<uint32_t>(audio->buffers.inputs.buffers.size());
	audio->process.audio_inputs        = audio->buffers.inputs.buffers.data();
	audio->process.audio_outputs_count = static_cast<uint32_t>(audio->buffers.outputs.buffers.size());
	audio->process.audio_outputs       = audio->buffers.outputs.buffers.data();
	audio->process.steady_time         = -1;
	audio->process.transport           = nullptr;
	audio->process.in_events           = &audio->input_events;
	audio->process.out_events          = &audio->output_events;
}

static
// EVENT-ONLY DEVICE
auto initialize_process_struct_for_event_device(ez::main_t, const clap::device& dev, uint32_t vector_size, clap::device_service_audio* audio) -> void {
	audio->input_events                = make_input_event_list(ez::main, dev);
	audio->output_events               = make_output_event_list(ez::main, dev);
	static auto dummy_buffer           = clap_audio_buffer_t{0};
	audio->process.frames_count        = vector_size;
	audio->process.audio_inputs_count  = 0;
	audio->process.audio_inputs        = &dummy_buffer;
	audio->process.audio_outputs_count = 0;
	audio->process.audio_outputs       = &dummy_buffer;
	audio->process.steady_time         = -1;
	audio->process.transport           = nullptr;
	audio->process.in_events           = &audio->input_events;
	audio->process.out_events          = &audio->output_events;
}

[[nodiscard]] static
auto init_audio(ez::main_t, const sbox::device& dev, const clap::device& clap_dev) -> std::shared_ptr<const device_service_audio> {
	auto out = std::make_shared<device_service_audio>();
	if (clap_dev.iface->plugin.audio_ports) {
		// AUDIO PLUGIN
		make_audio_buffers(ez::main, dev.service->shm, clap_dev.service.audio_port_info, &out->buffers);
		initialize_process_struct_for_audio_device(ez::main, clap_dev, shm::get_config(dev.service->shm).vector_size, out.get());
	}
	else {
		// EVENT-ONLY PLUGIN
		initialize_process_struct_for_event_device(ez::main, clap_dev, shm::get_config(dev.service->shm).vector_size, out.get());
	}
	return out;
}

[[nodiscard]] static
auto init_audio(ez::main_t, clap::device&& clap_dev, const sbox::device& dev) -> device {
	clap_dev.service.audio = init_audio(ez::main, dev, clap_dev);
	return clap_dev;
}

static
// Returns false if the plugin has more ports than there is room for, in which case some were left out.
auto init_audio(ez::main_t, sbox::app* app, id::device dev_id) -> bool {
	// The plugin is asked first, not while the model is being updated, because the plugin can call back into the host.
	auto port_info           = retrieve_audio_port_info(ez::main, app->model.read(ez::main).clap_devices.at(dev_id).iface->plugin);
	const auto all_ports_fit = limit_audio_ports(&port_info);
	app->model.update_publish(ez::main, [=](model&& m) {
		auto dev        = m.devices.at(dev_id);
		auto clap_dev   = m.clap_devices.at(dev_id);
		clap_dev.service.audio_port_info = port_info;
		clap_dev        = init_audio(ez::main, std::move(clap_dev), dev);
		m.clap_devices  = m.clap_devices.insert(clap_dev);
		return m;
	});
	// After the new buffers are published. While the device is processing with the old buffers, the counts only
	// matter to the client, which checks every index against them anyway.
	const auto m = app->model.read(ez::main);
	publish_audio_port_counts(ez::main, m.devices.at(dev_id).service->shm, *m.clap_devices.at(dev_id).service.audio_port_info);
	return all_ports_fit;
}

// The dialects a host can give a plugin notes in. (scuff passes all of them on, see note_routing.)
static constexpr uint32_t SUPPORTED_NOTE_DIALECTS =
	CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE | CLAP_NOTE_DIALECT_MIDI2;

[[nodiscard]] static
// Asks the plugin about its note ports. Only the first MAX_NOTE_PORTS in each direction are kept (a count which no
// real plugin would have is a bug in the plugin.) Returns false if some had to be left out.
auto retrieve_note_port_info(ez::main_t, const iface_plugin& iface, note_port_info* out) -> bool {
	*out = {};
	if (!iface.note_ports) {
		return true;
	}
	const auto input_count  = iface.note_ports->count(iface.plugin, true);
	const auto output_count = iface.note_ports->count(iface.plugin, false);
	// A port whose info the plugin won't give us is kept (so the indices of the others don't change) but it doesn't
	// support any dialect, so nothing is sent to it.
	const auto get = [&iface](uint32_t index, bool is_input) {
		clap_note_port_info_t info{};
		if (!iface.note_ports->get(iface.plugin, index, is_input, &info)) {
			info    = {};
			info.id = CLAP_INVALID_ID;
		}
		// The plugin might not have terminated it.
		info.name[CLAP_NAME_SIZE - 1] = '\0';
		return info;
	};
	for (uint32_t i = 0; i < std::min<uint32_t>(input_count, MAX_NOTE_PORTS); i++) {
		out->inputs.push_back(get(i, true));
		out->input_dialects.push_back(out->inputs.back().supported_dialects);
	}
	for (uint32_t i = 0; i < std::min<uint32_t>(output_count, MAX_NOTE_PORTS); i++) {
		out->outputs.push_back(get(i, false));
	}
	return input_count <= MAX_NOTE_PORTS && output_count <= MAX_NOTE_PORTS;
}

[[nodiscard]] static
auto to_scuff(const std::vector<clap_note_port_info_t>& ports) -> std::vector<scuff::note_port_info> {
	std::vector<scuff::note_port_info> out;
	for (const auto& port : ports) {
		scuff::note_port_info info;
		info.id                 = port.id;
		info.supported_dialects = port.supported_dialects;
		info.preferred_dialect  = port.preferred_dialect;
		info.name               = std::string(port.name, strnlen(port.name, CLAP_NAME_SIZE));
		out.push_back(std::move(info));
	}
	return out;
}

[[nodiscard]] static
auto make_device_port_info(ez::main_t, const clap::device& clap_dev) -> device_port_info {
	scuff::device_port_info info;
	info.audio_input_port_count  = clap_dev.service.audio_port_info->inputs.size();
	info.audio_output_port_count = clap_dev.service.audio_port_info->outputs.size();
	info.note_inputs             = to_scuff(clap_dev.service.note_port_info->inputs);
	info.note_outputs            = to_scuff(clap_dev.service.note_port_info->outputs);
	return info;
}

[[nodiscard]] static
auto make_device_port_info(ez::main_t, const sbox::app& app, id::device dev_id) -> device_port_info {
	const auto m         = app.model.read(ez::main);
	const auto& clap_dev = m.clap_devices.at(dev_id);
	return make_device_port_info(ez::main, clap_dev);
}

static
auto rescan_audio_ports(ez::main_t, sbox::app* app, id::device dev_id, uint32_t flags) -> void {
	const auto requires_not_active =
		is_flag_set(flags, CLAP_AUDIO_PORTS_RESCAN_CHANNEL_COUNT) ||
		is_flag_set(flags, CLAP_AUDIO_PORTS_RESCAN_FLAGS) ||
		is_flag_set(flags, CLAP_AUDIO_PORTS_RESCAN_PORT_TYPE) ||
		is_flag_set(flags, CLAP_AUDIO_PORTS_RESCAN_IN_PLACE_PAIR) ||
		is_flag_set(flags, CLAP_AUDIO_PORTS_RESCAN_LIST);
	const auto m     = app->model.read(ez::main);
	const auto found = m.clap_devices.find(dev_id);
	if (!found) {
		// The plugin is still being created (e.g. it asked from inside init().) Its ports are read once it has been.
		return;
	}
	const auto dev = *found;
	if (!requires_not_active) {
		// Only the names have changed (CLAP_AUDIO_PORTS_RESCAN_NAMES), and they aren't used for anything. The buffers
		// mustn't be rebuilt for this: the plugin is allowed to ask while it's active, and the audio thread may be
		// using them.
		return;
	}
	if (is_active(ez::main, dev)) {
		fu::debug_log("msg out -> report_warning");
		app->msgs_out.lock()->push_back(scuff::msg::out::report_warning{std::format("Device '{}' tried to rescan audio ports while it is still active!", *dev.name)});
		return;
	}
	if (!init_audio(ez::main, app, dev_id)) {
		app->msgs_out.lock()->push_back(scuff::msg::out::report_warning{std::format("Device '{}' has more than {} audio ports. Only the first {} are used.", *dev.name, MAX_AUDIO_PORTS, MAX_AUDIO_PORTS)});
	}
	fu::debug_log("msg out -> device_port_info");
	app->msgs_out.lock()->push_back(scuff::msg::out::device_port_info{dev_id.value, make_device_port_info(ez::main, *app, dev_id)});
}

static
auto rescan_note_ports(ez::main_t, sbox::app* app, id::device dev_id, uint32_t flags) -> void {
	const auto found = app->model.read(ez::main).clap_devices.find(dev_id);
	if (!found) {
		// The plugin is still being created (e.g. it asked from inside init().) Its ports are read once it has been.
		return;
	}
	const auto dev = *found;
	// The plugin is asked first, not while the model is being updated, because the plugin can call back into the host.
	auto info                = note_port_info{};
	const auto all_ports_fit = retrieve_note_port_info(ez::main, dev.iface->plugin, &info);
	if (is_flag_set(flags, CLAP_NOTE_PORTS_RESCAN_ALL)) {
		if (is_active(ez::main, dev)) {
			app->msgs_out.lock()->push_back(scuff::msg::out::report_warning{std::format("Device '{}' tried to rescan note ports while it is still active!", *dev.name)});
			return;
		}
		if (!all_ports_fit) {
			app->msgs_out.lock()->push_back(scuff::msg::out::report_warning{std::format("Device '{}' has more than {} note ports. Only the first {} are used.", *dev.name, MAX_NOTE_PORTS, MAX_NOTE_PORTS)});
		}
	}
	else if (is_flag_set(flags, CLAP_NOTE_PORTS_RESCAN_NAMES)) {
		// Only the names can change while the plugin is active. Anything else it says is ignored, because the audio
		// thread may be routing events with the ports it had.
		auto names_only = *dev.service.note_port_info;
		const auto copy_names = [](const std::vector<clap_note_port_info_t>& from, std::vector<clap_note_port_info_t>* to) {
			for (size_t i = 0; i < std::min(from.size(), to->size()); i++) {
				std::copy(std::begin(from[i].name), std::end(from[i].name), std::begin((*to)[i].name));
			}
		};
		copy_names(info.inputs, &names_only.inputs);
		copy_names(info.outputs, &names_only.outputs);
		info = std::move(names_only);
	}
	else {
		return;
	}
	app->model.update_publish(ez::main, [dev_id, info = std::move(info)](model&& m) {
		auto clap_dev = m.clap_devices.at(dev_id);
		clap_dev.service.note_port_info = info;
		m.clap_devices = m.clap_devices.insert(clap_dev);
		return m;
	});
	fu::debug_log("msg out -> device_port_info");
	app->msgs_out.lock()->push_back(scuff::msg::out::device_port_info{dev_id.value, make_device_port_info(ez::main, *app, dev_id)});
}

[[nodiscard]] static
auto init_params(ez::main_t, sbox::device&& dev, const clap::device& clap_dev) -> sbox::device {
	const auto& iface = clap_dev.iface->plugin;
	if (iface.params) {
		dev.flags.value |= scuff::device_flags::has_params;
	}
	return dev;
}

[[nodiscard]] static
auto init_params(ez::main_t, clap::device&& dev) -> clap::device {
	const auto& iface = dev.iface->plugin;
	if (iface.params) {
		const auto count = iface.params->count(iface.plugin);
		dev.params = {};
		for (const auto i : std::ranges::views::iota(0u, count)) {
			clap_param_info_t info;
			if (iface.params->get_info(iface.plugin, i, &info)) {
				clap::param p;
				p.info = info;
				dev.params = dev.params.push_back(p);
			}
		}
	}
	return dev;
}

[[nodiscard]] static
auto make_local_param_flags(uint32_t clap_flags) -> uint32_t {
	uint32_t out = 0;
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_AUTOMATABLE))             { out |= scuff::param_is_automatable; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_AUTOMATABLE_PER_CHANNEL)) { out |= scuff::param_is_automatable_per_channel; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_AUTOMATABLE_PER_KEY))     { out |= scuff::param_is_automatable_per_key; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_AUTOMATABLE_PER_NOTE_ID)) { out |= scuff::param_is_automatable_per_note_id; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_AUTOMATABLE_PER_PORT))    { out |= scuff::param_is_automatable_per_port; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_BYPASS))                  { out |= scuff::param_is_bypass; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_ENUM))                    { out |= scuff::param_is_enum; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_HIDDEN))                  { out |= scuff::param_is_hidden; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_MODULATABLE))             { out |= scuff::param_is_modulatable; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_MODULATABLE_PER_CHANNEL)) { out |= scuff::param_is_modulatable_per_channel; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_MODULATABLE_PER_KEY))     { out |= scuff::param_is_modulatable_per_key; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_MODULATABLE_PER_NOTE_ID)) { out |= scuff::param_is_modulatable_per_note_id; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_MODULATABLE_PER_PORT))    { out |= scuff::param_is_modulatable_per_port; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_PERIODIC))                { out |= scuff::param_is_periodic; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_READONLY))                { out |= scuff::param_is_readonly; }
	if (is_flag_set(clap_flags, CLAP_PARAM_IS_STEPPED))                 { out |= scuff::param_is_stepped; }
	if (is_flag_set(clap_flags, CLAP_PARAM_REQUIRES_PROCESS))           { out |= scuff::param_requires_process; }
	return out;
}

[[nodiscard]] static
auto init_local_params(ez::main_t, sbox::device&& dev, const clap::device& clap_dev) -> sbox::device {
	dev.param_info  = {};
	dev.param_index = {};
	for (size_t i = 0; i < clap_dev.params.size(); i++) {
		const auto& param = clap_dev.params[i];
		scuff::sbox_param_info info;
		info.id            = {param.info.id};
		info.default_value = param.info.default_value;
		info.max_value     = param.info.max_value;
		info.min_value     = param.info.min_value;
		info.clap.cookie   = param.info.cookie;
		info.name          = param.info.name;
		info.flags         = make_local_param_flags(param.info.flags);
		dev.param_info  = dev.param_info.push_back(info);
		// If the plugin gives two parameters the same ID, the first one wins.
		if (!dev.param_index.find(param.info.id)) {
			dev.param_index = dev.param_index.set(param.info.id, i);
		}
	}
	return dev;
}

static
auto process_msg_(ez::main_t, sbox::app* app, const device& clap_dev, const clap::device_msg::gui_closed& msg) -> void {
	fu::debug_log("clap::device_msg::gui_closed");
	if (msg.destroyed) {
		// The host has to acknowledge this by destroying the GUI, which hide does.
		gui::hide(ez::main, app, clap_dev.id);
	}
}

static
auto process_msg_(ez::main_t, sbox::app* app, const device& clap_dev, const clap::device_msg::gui_request_hide& msg) -> void {
	gui::hide(ez::main, app, clap_dev.id);
}

static
auto process_msg_(ez::main_t, sbox::app* app, const device& clap_dev, const clap::device_msg::gui_request_resize& msg) -> void {
	// A copy, not a reference: read() returns the model by value, so a reference into it wouldn't outlive this line.
	const auto dev = app->model.read(ez::main).devices.at(clap_dev.id);
	dev.service->scheduled_window_resize = msg.size;
}

static
auto process_msg_(ez::main_t, sbox::app* app, const device& dev, const clap::device_msg::gui_request_show& msg) -> void {
	gui::show(ez::main, app, dev.id, {[]{}});
}

static
auto process_msg_(ez::main_t, sbox::app* app, const device& dev, const clap::device_msg::gui_resize_hints_changed& msg) -> void {
	// FIXME: Stop ignoring this
	fu::debug_log("WARNING: clap_host_gui.resize_hints_changed is currently ignored");
}

static
auto process_msg_(ez::main_t, sbox::app* app, const device& dev, const clap::device_msg::log_begin& msg) -> void {
	// If there was a message in progress then it never got to the end, because the queue was full. It's dropped.
	dev.service.data->log_collector.severity = msg.severity;
	dev.service.data->log_collector.chunks.clear();
}

static
auto process_msg_(ez::main_t, sbox::app* app, const device& dev, const clap::device_msg::log_end& msg) -> void {
	if (!dev.service.data->log_collector.severity) {
		// The beginning of this message was dropped because the queue was full.
		dev.service.data->log_collector.chunks.clear();
		return;
	}
	std::string text;
	for (const auto& chunk : dev.service.data->log_collector.chunks) {
		text.append(chunk.c_str());
	}
	switch (*dev.service.data->log_collector.severity) {
		default:
		case CLAP_LOG_DEBUG:
		case CLAP_LOG_INFO: {
			fu::debug_log("msg out -> report_info");
			app->msgs_out.lock()->push_back(scuff::msg::out::report_info{text});
			break;
		}
		case CLAP_LOG_HOST_MISBEHAVING:
		case CLAP_LOG_PLUGIN_MISBEHAVING:
		case CLAP_LOG_ERROR:
		case CLAP_LOG_FATAL: {
			fu::debug_log("msg out -> report_error");
			app->msgs_out.lock()->push_back(scuff::msg::out::report_error{text});
			break;
		}
		case CLAP_LOG_WARNING: {
			fu::debug_log("msg out -> report_warning");
			app->msgs_out.lock()->push_back(scuff::msg::out::report_warning{text});
			break;
		}
	}
	dev.service.data->log_collector.severity = std::nullopt;
	dev.service.data->log_collector.chunks.clear();
}

static
auto process_msg_(ez::main_t, sbox::app* app, const device& dev, const clap::device_msg::log_text& msg) -> void {
	if (!dev.service.data->log_collector.severity) {
		// Part of a message whose beginning was dropped.
		return;
	}
	dev.service.data->log_collector.chunks.push_back(msg.text);
}

static
auto process_msg_(ez::main_t, sbox::app* app, clap::device clap_dev, const clap::device_msg::params_rescan& msg) -> void {
	fu::debug_log("clap::device_msg::params_rescan");
	// `clap_dev` is the copy which was taken when the message was queued, and the device may have changed since then (or
	// gone.) The plugin is asked about its parameters first, outside the update (because the plugin can call back into
	// the host, which may want the model), and only the parameters are written to the current version of the device.
	const auto rescanned  = init_params(ez::main, std::move(clap_dev));
	auto still_exists     = false;
	sbox::device dev;
	app->model.update_publish(ez::main, [&rescanned, &still_exists, &dev](model&& m){
		const auto current_clap_dev = m.clap_devices.find(rescanned.id);
		const auto current_dev      = m.devices.find(rescanned.id);
		still_exists = current_clap_dev && current_dev;
		if (!still_exists) {
			return m;
		}
		auto c   = *current_clap_dev;
		c.params = rescanned.params;
		dev      = init_local_params(ez::main, sbox::device{*current_dev}, c);
		m.clap_devices = m.clap_devices.insert(c);
		m.devices      = m.devices.insert(dev);
		return m;
	});
	if (!still_exists) {
		return;
	}
	fu::debug_log("msg out -> device_param_info");
	app->msgs_out.lock()->push_back(scuff::msg::out::device_param_info{dev.id.value, op::make_client_param_info(dev)});
}

static
auto process_msg(ez::main_t, sbox::app* app, const device& dev, const clap::device_msg::msg& msg) -> void {
	fast_visit([app, dev](const auto& msg) { process_msg_(ez::main, app, dev, msg); }, msg);
}

[[nodiscard]] static auto activate(ez::main_t, sbox::app* app, id::device dev_id, double sr) -> bool;
static auto deactivate(ez::main_t, sbox::app* app, id::device dev_id) -> void;

static
// An inactive plugin's parameters are flushed on the main thread. Its events come from:
// - the audio thread (input_events_for_main), which takes them from the shared memory while it's running.
// - messages from the client (input_events_from_main) and the shared memory itself, but only while the audio thread
//   isn't running. While it is, it's the only thing which takes from those, and it passes them on (see pass_events_to_main.)
auto flush_inactive_device_events(ez::main_t, sbox::app* app, const sbox::device& dev, const clap::device& clap_dev) -> void {
	scuff::event_buffer events;
	scuff::event event;
	const auto audio_running = app->audio_thread.joinable();
	if (!audio_running) {
		// The client doesn't write to the shared memory of a sandbox which isn't processing audio.
		auto& events_in = dev.service->shm.data->events_in;
		events_in.read_into(&events);
		events_in.clear();
	}
	while (events.size() < events.capacity() && dev.service->input_events_for_main.try_dequeue(event)) {
		events.push_back(event);
	}
	while (!audio_running && events.size() < events.capacity() && dev.service->input_events_from_main.try_dequeue(event)) {
		events.push_back(event);
	}
	if (events.empty() && !is_flag_set(clap_dev.service.data->atomic_flags, device_atomic_flags::schedule_param_flush)) {
		return;
	}
	if (!flush_device_events(ez::safe, dev, clap_dev, {events.data(), events.size()})) {
		return;
	}
	// The client reads the output events in the shared memory between audio cycles, which may be happening right
	// now, so the main thread never writes there. These go to the client as a message instead.
	auto output = take_output_events(ez::safe, dev, clap_dev);
	if (!output.empty()) {
		app->msgs_out.lock()->push_back(scuff::msg::out::device_events{dev.id.value, std::vector<scuff::event>(output.begin(), output.end())});
	}
}

// Calls the plugin back for the timers it registered whose time has come. (Their resolution is the main loop's frame.)
static
auto run_timers(ez::main_t, const clap::device& dev) -> void {
	auto& data        = *dev.service.data;
	const auto& iface = dev.iface->plugin;
	if (!iface.timer_support || data.timers.empty()) {
		return;
	}
	const auto now = std::chrono::steady_clock::now();
	std::vector<clap_id> due;
	for (auto& timer : data.timers) {
		if (now >= timer.next) {
			due.push_back(timer.id);
			// A timer which is late (e.g. the main loop was held up) is called once, not once for every period it missed.
			timer.next = std::max(timer.next + timer.period, now);
		}
	}
	for (const auto id : due) {
		// The plugin can register and unregister timers from on_timer. One which has gone isn't called.
		if (std::ranges::any_of(data.timers, [id](const auto& t) { return t.id == id; })) {
			iface.timer_support->on_timer(iface.plugin, id);
		}
	}
}

// Calls the plugin back for the file descriptors it registered which are ready. (Checked once a frame, without waiting.)
static
auto run_fds(ez::main_t, const clap::device& dev) -> void {
	auto& data        = *dev.service.data;
	const auto& iface = dev.iface->plugin;
	if (!iface.posix_fd_support || data.fds.empty()) {
		return;
	}
	for (const auto& ready : os::poll_fds(data.fds)) {
		// It may have been unregistered (or changed) by an earlier callback. Only what it's still watching for is reported.
		const auto pos = std::ranges::find_if(data.fds, [&ready](const auto& r) { return r.fd == ready.fd; });
		if (pos == data.fds.end()) {
			continue;
		}
		if (const auto flags = ready.flags & pos->flags) {
			iface.posix_fd_support->on_fd(iface.plugin, ready.fd, flags);
		}
	}
}

static
auto update(ez::main_t, sbox::app* app) -> void {
	const auto m = app->model.read(ez::main);
	for (const auto& dev : m.clap_devices) {
		// Whatever goes wrong with one device doesn't stop the others from being looked after.
		try {
			clap::device_msg::msg msg;
			while (dev.service.data->msg_q.try_dequeue(msg)) {
				process_msg(ez::main, app, dev, msg);
			}
			auto& flags = dev.service.data->atomic_flags;
			// The plugin asked for a call on the main thread (clap_host.request_callback.)
			if (is_flag_set(flags, device_atomic_flags::schedule_callback)) {
				unset_flags(&flags, device_atomic_flags::schedule_callback);
				dev.iface->plugin.plugin->on_main_thread(dev.iface->plugin.plugin);
			}
			run_timers(ez::main, dev);
			run_fds(ez::main, dev);
			// The plugin asked to be deactivated and activated again (clap_host.request_restart.)
			if (is_flag_set(flags, device_atomic_flags::schedule_restart)) {
				unset_flags(&flags, device_atomic_flags::schedule_restart);
				if (is_active(ez::main, dev)) {
					const auto sr = m.devices.at(dev.id).sample_rate;
					deactivate(ez::main, app, dev.id);
					if (!activate(ez::main, app, dev.id, sr)) {
						app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::format("Failed to restart device {}", dev.id.value)});
					}
				}
			}
			if (!is_active(ez::main, dev)) {
				flush_inactive_device_events(ez::main, app, m.devices.at(dev.id), dev);
			}
		}
		catch (const std::exception& err) {
			app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::format("Device {}: {}", dev.id.value, err.what())});
		}
	}
}

// The plugin calls into the host through C function pointers. A C++ exception must never unwind through the
// plugin's frames, so every callback which does any real work goes through this. Anything which goes wrong is
// logged, and the plugin gets the fallback answer.
template <typename Fallback, typename Fn>
auto guard_callback(const char* name, Fallback fallback, Fn&& fn) noexcept {
	using result_t = std::invoke_result_t<Fn>;
	const auto report = [name](const char* what) {
		try { fu::log(std::format("ERROR: Host callback {} failed: {}", name, what)); } catch (...) {}
	};
	try                               { return fn(); }
	catch (const std::exception& err) { report(err.what()); }
	catch (...)                       { report("Unknown error"); }
	if constexpr (std::is_void_v<result_t>) { return; }
	else                                    { return result_t(fallback); }
}

static
auto make_host_for_instance(ez::main_t, device_host_data* host_data) -> void {
	host_data->iface.host.clap_version = CLAP_VERSION;
	host_data->iface.host.name         = "scuff-sbox";
	host_data->iface.host.url          = "https://github.com/colugomusic/scuff";
	host_data->iface.host.vendor       = "Moron Enterprises";
	host_data->iface.host.host_data    = host_data;
	host_data->iface.host.get_extension = [](const clap_host_t* host, const char* extension_id) -> const void* {
		return guard_callback("host.get_extension", nullptr, [&]{
			const auto& hd = get_host_data(host);
			return get_extension(ez::safe, hd, extension_id);
		});
	};
	host_data->iface.host.request_callback = [](const clap_host* host) {
		return guard_callback("host.request_callback", []{}, [&]{
			const auto& hd = get_host_data(host);
			cb_request_callback(ez::safe, hd);
		});
	};
	host_data->iface.host.request_process = [](const clap_host* host) {
		return guard_callback("host.request_process", []{}, [&]{
			const auto& hd = get_host_data(host);
			cb_request_process(ez::safe, hd);
		});
	};
	host_data->iface.host.request_restart = [](const clap_host* host) {
		return guard_callback("host.request_restart", []{}, [&]{
			const auto& hd = get_host_data(host);
			cb_request_restart(ez::safe, hd);
		});
	};
	// AUDIO PORTS ______________________________________________________________
	host_data->iface.audio_ports.is_rescan_flag_supported = [](const clap_host* host, uint32_t flag) -> bool {
		return true;
	};
	host_data->iface.audio_ports.rescan = [](const clap_host* host, uint32_t flags) -> void {
		return guard_callback("audio_ports.rescan", []{}, [&]{
			const auto& hd = get_host_data(host);
			rescan_audio_ports(ez::main, hd.app, hd.dev_id, flags);
		});
	};
	// CONTEXT MENU _____________________________________________________________
	host_data->iface.context_menu.can_popup = [](const clap_host* host) -> bool {
		// Not implemented yet
		return false;
	};
	host_data->iface.context_menu.perform = [](const clap_host* host, const clap_context_menu_target_t* target, clap_id action_id) -> bool {
		// Not implemented yet
		return false;
	};
	host_data->iface.context_menu.populate = [](const clap_host* host, const clap_context_menu_target_t* target, const clap_context_menu_builder_t* builder) -> bool {
		// Not implemented yet
		return false;
	};
	host_data->iface.context_menu.popup = [](const clap_host* host, const clap_context_menu_target_t* target, int32_t screen_index, int32_t x, int32_t y) -> bool {
		// Not implemented yet
		return false;
	};
	// GUI ______________________________________________________________________
	host_data->iface.gui.closed = [](const clap_host* host, bool was_destroyed) -> void {
		return guard_callback("gui.closed", []{}, [&]{
			const auto& hd = get_host_data(host);
			cb_gui_closed(ez::safe, hd, was_destroyed);
		});
	};
	host_data->iface.gui.request_hide = [](const clap_host* host) -> bool {
		return guard_callback("gui.request_hide", false, [&]{
			const auto& hd = get_host_data(host);
			cb_gui_request_hide(ez::safe, hd);
			return true;
		});
	};
	host_data->iface.gui.request_show = [](const clap_host* host) -> bool {
		return guard_callback("gui.request_show", false, [&]{
			const auto& hd = get_host_data(host);
			cb_gui_request_show(ez::safe, hd);
			return true;
		});
	};
	host_data->iface.gui.request_resize = [](const clap_host* host, uint32_t width, uint32_t height) -> bool {
		return guard_callback("gui.request_resize", false, [&]{
			const auto& hd = get_host_data(host);
			cb_gui_request_resize(ez::safe, hd, width, height);
			return true;
		});
	};
	host_data->iface.gui.resize_hints_changed = [](const clap_host* host) -> void {
		return guard_callback("gui.resize_hints_changed", []{}, [&]{
			const auto& hd = get_host_data(host);
			cb_gui_resize_hints_changed(ez::safe, hd);
		});
	};
	// LATENCY __________________________________________________________________
	host_data->iface.latency.changed = [](const clap_host* host) -> void {
		// I don't do anything with this yet
	};
	// LOG ----------------------------------------------------------------------
	host_data->iface.log.log = [](const clap_host* host, clap_log_severity severity, const char* msg) -> void {
		return guard_callback("log.log", []{}, [&]{
			const auto& hd = get_host_data(host);
			clap::log(ez::safe, hd.service, severity, msg);
		});
	};
	// NOTE PORTS _______________________________________________________________
	host_data->iface.note_ports.supported_dialects = [](const clap_host* host) -> uint32_t {
		return SUPPORTED_NOTE_DIALECTS;
	};
	host_data->iface.note_ports.rescan = [](const clap_host* host, uint32_t flags) -> void {
		return guard_callback("note_ports.rescan", []{}, [&]{
			const auto& hd = get_host_data(host);
			// It's a main thread function, and it changes the model, which only the main thread may do.
			if (hd.app->main_thread_id != std::this_thread::get_id()) {
				return;
			}
			rescan_note_ports(ez::main, hd.app, hd.dev_id, flags);
		});
	};
	// PARAMS ___________________________________________________________________
	host_data->iface.params.clear = [](const clap_host* host, clap_id param_id, clap_param_clear_flags flags) -> void {
		// I don't do anything with this yet
	};
	host_data->iface.params.request_flush = [](const clap_host* host) -> void {
		return guard_callback("params.request_flush", []{}, [&]{
			const auto& hd = get_host_data(host);
			cb_request_param_flush(ez::safe, hd);
		});
	};
	host_data->iface.params.rescan = [](const clap_host* host, clap_param_rescan_flags flags) -> void {
		return guard_callback("params.rescan", []{}, [&]{
			const auto& hd = get_host_data(host);
			cb_params_rescan(ez::main, hd.app, hd.dev_id, flags);
		});
	};
	// PRESET LOAD ______________________________________________________________
	host_data->iface.preset_load.loaded = [](const clap_host* host, uint32_t location_kind, const char* location, const char* load_key) -> void {
		// Not implemented yet
	};
	host_data->iface.preset_load.on_error = [](const clap_host* host, uint32_t location_kind, const char* location, const char* load_key, int32_t os_error, const char* msg) -> void {
		// Not implemented yet
	};
	// STATE ____________________________________________________________________
	host_data->iface.state.mark_dirty = [](const clap_host* host) -> void {
		return guard_callback("state.mark_dirty", []{}, [&]{
			const auto& hd = get_host_data(host);
			cb_state_mark_dirty(ez::main, hd.app, hd.dev_id);
		});
	};
	// THREAD CHECK _____________________________________________________________
	host_data->iface.thread_check.is_audio_thread = [](const clap_host* host) -> bool {
		const auto& hd = get_host_data(host);
		return hd.app->audio_thread_id.load() == std::this_thread::get_id();
	};
	host_data->iface.thread_check.is_main_thread = [](const clap_host* host) -> bool {
		const auto& hd = get_host_data(host);
		return hd.app->main_thread_id == std::this_thread::get_id();
	};
	// TIMER SUPPORT ____________________________________________________________
	// These are main-thread functions, and the timers are only touched by the main thread.
	host_data->iface.timer_support.register_timer = [](const clap_host* host, uint32_t period_ms, clap_id* timer_id) -> bool {
		return guard_callback("timer_support.register_timer", false, [&]{
			const auto& hd = get_host_data(host);
			if (!timer_id || !hd.service || hd.app->main_thread_id != std::this_thread::get_id()) {
				return false;
			}
			auto& data   = *hd.service;
			// The main loop can't call it more often than once a frame anyway. (And a period of zero would mean every frame.)
			const auto period = std::chrono::milliseconds{std::max<uint32_t>(period_ms, 1)};
			const auto id     = data.next_timer_id++;
			data.timers.push_back({id, period, std::chrono::steady_clock::now() + period});
			*timer_id = id;
			return true;
		});
	};
	host_data->iface.timer_support.unregister_timer = [](const clap_host* host, clap_id timer_id) -> bool {
		return guard_callback("timer_support.unregister_timer", false, [&]{
			const auto& hd = get_host_data(host);
			if (!hd.service || hd.app->main_thread_id != std::this_thread::get_id()) {
				return false;
			}
			return std::erase_if(hd.service->timers, [timer_id](const auto& t) { return t.id == timer_id; }) > 0;
		});
	};
	// POSIX FD SUPPORT _________________________________________________________
	host_data->iface.posix_fd_support.register_fd = [](const clap_host* host, int fd, clap_posix_fd_flags_t flags) -> bool {
		return guard_callback("posix_fd_support.register_fd", false, [&]{
			const auto& hd = get_host_data(host);
			if (!hd.service || hd.app->main_thread_id != std::this_thread::get_id() || fd < 0) {
				return false;
			}
			auto& fds = hd.service->fds;
			if (std::ranges::any_of(fds, [fd](const auto& r) { return r.fd == fd; })) {
				return false; // Already registered. (modify_fd is for changing it.)
			}
			fds.push_back({fd, flags});
			return true;
		});
	};
	host_data->iface.posix_fd_support.modify_fd = [](const clap_host* host, int fd, clap_posix_fd_flags_t flags) -> bool {
		return guard_callback("posix_fd_support.modify_fd", false, [&]{
			const auto& hd = get_host_data(host);
			if (!hd.service || hd.app->main_thread_id != std::this_thread::get_id()) {
				return false;
			}
			for (auto& r : hd.service->fds) {
				if (r.fd == fd) { r.flags = flags; return true; }
			}
			return false;
		});
	};
	host_data->iface.posix_fd_support.unregister_fd = [](const clap_host* host, int fd) -> bool {
		return guard_callback("posix_fd_support.unregister_fd", false, [&]{
			const auto& hd = get_host_data(host);
			if (!hd.service || hd.app->main_thread_id != std::this_thread::get_id()) {
				return false;
			}
			return std::erase_if(hd.service->fds, [fd](const auto& r) { return r.fd == fd; }) > 0;
		});
	};
	// TRACK INFO _______________________________________________________________
	host_data->iface.track_info.get = [](const clap_host* host, clap_track_info_t* info) -> bool {
		return guard_callback("track_info.get", false, [&]{
			const auto& hd = get_host_data(host);
			cb_get_track_info(ez::main, hd.app, hd.dev_id, info);
			return true;
		});
	};
}

static
auto get_extensions(ez::main_t, clap::iface_plugin* iface) -> void {
	iface->audio_ports  = scuff::get_plugin_ext<clap_plugin_audio_ports_t>(*iface->plugin, CLAP_EXT_AUDIO_PORTS);
	iface->context_menu = scuff::get_plugin_ext<clap_plugin_context_menu_t>(*iface->plugin, CLAP_EXT_CONTEXT_MENU, CLAP_EXT_CONTEXT_MENU_COMPAT);
	iface->gui          = scuff::get_plugin_ext<clap_plugin_gui_t>(*iface->plugin, CLAP_EXT_GUI);
	iface->latency      = scuff::get_plugin_ext<clap_plugin_latency_t>(*iface->plugin, CLAP_EXT_LATENCY);
	iface->note_ports   = scuff::get_plugin_ext<clap_plugin_note_ports_t>(*iface->plugin, CLAP_EXT_NOTE_PORTS);
	iface->params       = scuff::get_plugin_ext<clap_plugin_params_t>(*iface->plugin, CLAP_EXT_PARAMS);
	iface->render       = scuff::get_plugin_ext<clap_plugin_render_t>(*iface->plugin, CLAP_EXT_RENDER);
	iface->track_info   = scuff::get_plugin_ext<clap_plugin_track_info_t>(*iface->plugin, CLAP_EXT_TRACK_INFO, CLAP_EXT_TRACK_INFO_COMPAT);
	iface->state        = scuff::get_plugin_ext<clap_plugin_state_t>(*iface->plugin, CLAP_EXT_STATE);
	iface->tail         = scuff::get_plugin_ext<clap_plugin_tail_t>(*iface->plugin, CLAP_EXT_TAIL);
	iface->timer_support = scuff::get_plugin_ext<clap_plugin_timer_support_t>(*iface->plugin, CLAP_EXT_TIMER_SUPPORT);
	if (os::has_posix_fd_support()) {
		iface->posix_fd_support = scuff::get_plugin_ext<clap_plugin_posix_fd_support_t>(*iface->plugin, CLAP_EXT_POSIX_FD_SUPPORT);
	}
}

[[nodiscard]] static
auto init_gui(ez::main_t, sbox::device&& dev, const clap::device& clap_dev) -> sbox::device {
	const auto& iface = clap_dev.iface->plugin;
	if (iface.gui) {
		if (iface.gui->is_api_supported(iface.plugin, scuff::os::get_clap_window_api(), false)) {
			dev.flags.value |= scuff::device_flags::has_gui;
			return dev;
		}
	}
	return dev;
}

[[nodiscard]] static
auto make_ext_data(ez::main_t, sbox::app* app, id::device id) -> std::shared_ptr<clap::device_service_data> {
	auto data = std::make_shared<clap::device_service_data>();
	data->host_data.app     = app;
	data->host_data.dev_id  = id;
	data->host_data.service = data.get();
	data->input_events_context.service_data  = data.get();
	data->output_events_context.service_data = data.get();
	return data;
}

[[nodiscard]] static
// The shared memory is removed when it is no longer used, unless the device is created successfully in sandbox mode.
// Then it belongs to the client, which removes it when it's done with it. (Until the client hears that the device
// was created it doesn't know that the shared memory exists, so if creation fails then nobody else would remove it.)
auto make_shm_device(ez::main_t, std::string_view sbox_shmid, id::device dev_id, const audio_config& config) -> shm::device {
	return shm::create_device(shm::make_device_id(sbox_shmid, dev_id), true, config);
}

[[nodiscard]] static
auto acquire_entry(ez::main_t, sbox::app* app, const clap_plugin_entry_t* entry, const std::string& plugfile_path) -> bool {
	auto& refs = app->clap_entry_refs[entry];
	if (refs == 0 && !entry->init(plugfile_path.c_str())) {
		app->clap_entry_refs.erase(entry);
		return false;
	}
	refs++;
	return true;
}

static
auto release_entry(ez::main_t, sbox::app* app, const clap_plugin_entry_t* entry) -> void {
	const auto pos = app->clap_entry_refs.find(entry);
	if (pos == app->clap_entry_refs.end()) {
		return;
	}
	if (--pos->second == 0) {
		app->clap_entry_refs.erase(pos);
		entry->deinit();
	}
}

static
auto create_device(ez::main_t, sbox::app* app, id::device dev_id, const std::filesystem::path& plugfile_path, std::string_view plugin_id_view) -> void {
	// string_view isn't null-terminated, and the CLAP API wants C strings.
	auto plugin_id   = std::string{plugin_id_view};
	const auto entry = scuff::os::dso::find_fn<clap_plugin_entry_t>({plugfile_path}, {CLAP_SYMBOL_ENTRY});
	if (!entry) {
		throw std::runtime_error("Couldn't resolve clap_entry");
	}
	// The entry is initialized once, however many devices use it. (Before CLAP 1.2 calling init more than once wasn't allowed.)
	// The plugin's entry is given the path as UTF-8, on every platform.
	if (!acquire_entry(ez::main, app, entry, scuff::util::path_to_utf8(plugfile_path))) {
		throw std::runtime_error("clap_plugin_entry.init failed");
	}
	// Anything that goes wrong from here has to let go of the entry.
	struct entry_guard { sbox::app* app; const clap_plugin_entry_t* entry; bool armed = true; ~entry_guard() { if (armed) { release_entry(ez::main, app, entry); } } } entry_guard{app, entry};
	const auto factory = reinterpret_cast<const clap_plugin_factory_t*>(entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
	if (!factory) {
		throw std::runtime_error("clap_plugin_entry.get_factory failed");
	}
	if (plugin_id == "ANY") {
		if (factory->get_plugin_count(factory) < 1) {
			throw std::runtime_error("plugfile has no plugins");
		}
		const auto desc = factory->get_plugin_descriptor(factory, 0);
		if (!desc || !desc->id) {
			throw std::runtime_error("clap_plugin_factory.get_plugin_descriptor failed");
		}
		plugin_id = desc->id;
	}
	auto ext_data = make_ext_data(ez::main, app, dev_id);
	make_host_for_instance(ez::main, &ext_data->host_data);
	clap::iface iface;
	iface.plugin.plugin = factory->create_plugin(factory, &ext_data->host_data.iface.host, plugin_id.c_str());
	if (!iface.plugin.plugin) {
		throw std::runtime_error("clap_plugin_factory.create_plugin failed");
	}
	if (!iface.plugin.plugin->init(iface.plugin.plugin)) {
		iface.plugin.plugin->destroy(iface.plugin.plugin);
		throw std::runtime_error("clap_plugin.init failed");
	}
	// The plugin has been created. If the rest of this function throws then it has to be destroyed.
	struct plugin_guard { const clap_plugin_t* plugin; bool armed = true; ~plugin_guard() { if (armed) { plugin->destroy(plugin); } } } plugin_guard{iface.plugin.plugin};
	get_extensions(ez::main, &iface.plugin);
	auto dev                         = sbox::device{};
	auto clap_dev                    = clap::device{};
	dev.id                           = dev_id;
	dev.type                         = plugin_type::clap;
	dev.service->shm = make_shm_device(ez::main, app->shm_sbox.seg.id, dev_id, get_audio_config(*app));
	clap_dev.service.audio_port_info = retrieve_audio_port_info(ez::main, iface.plugin);
	const auto audio_in_count    = clap_dev.service.audio_port_info->inputs.size();
	const auto audio_out_count   = clap_dev.service.audio_port_info->outputs.size();
	if (audio_in_count > MAX_AUDIO_PORTS || audio_out_count > MAX_AUDIO_PORTS) {
		throw std::runtime_error("The plugin has too many audio ports.");
	}
	publish_audio_port_counts(ez::main, dev.service->shm, *clap_dev.service.audio_port_info);
	{
		auto note_ports = note_port_info{};
		if (!retrieve_note_port_info(ez::main, iface.plugin, &note_ports)) {
			throw std::runtime_error("The plugin has too many note ports.");
		}
		clap_dev.service.note_port_info = std::move(note_ports);
	}
	clap_dev.id           = dev_id;
	clap_dev.entry        = entry;
	clap_dev.iface        = std::move(iface);
	// The plugin's name is allowed to be null.
	const auto desc       = clap_dev.iface->plugin.plugin->desc;
	clap_dev.name         = desc && desc->name ? std::string{desc->name} : std::string{};
	dev.name              = clap_dev.name;
	clap_dev.service.data = std::move(ext_data);
	dev                   = init_gui(ez::main, std::move(dev), clap_dev);
	dev                   = init_params(ez::main, std::move(dev), clap_dev);
	clap_dev              = init_audio(ez::main, std::move(clap_dev), dev);
	clap_dev              = init_params(ez::main, std::move(clap_dev));
	dev                   = init_local_params(ez::main, std::move(dev), clap_dev);
	app->model.update_publish(ez::main, [=](model&& m) {
		m.devices      = m.devices.insert(dev);
		m.clap_devices = m.clap_devices.insert(clap_dev);
		return m;
	});
	// The device owns the plugin and the entry now. (They're let go of in clap::destroy.)
	plugin_guard.armed = false;
	entry_guard.armed  = false;
	// The client takes over the shared memory when it hears that the device was created (see make_shm_device.)
	if (app->mode == sbox::mode::sandbox) {
		dev.service->shm.seg.remove_when_done = false;
	}
}

[[nodiscard]] static
auto get_param_value(ez::main_t, const sbox::app& app, id::device dev_id, idx::param param_idx) -> std::optional<double> {
	const auto dev = app.model.read(ez::main).clap_devices.at(dev_id);
	if (dev.iface->plugin.params && param_idx.value < dev.params.size()) {
		const auto param = dev.params[param_idx.value];
		double value;
		if (dev.iface->plugin.params->get_value(dev.iface->plugin.plugin, param.info.id, &value)) {
			return value;
		}
	}
	return std::nullopt;
}

[[nodiscard]] static
auto get_param_value_text(ez::main_t, const sbox::app& app, id::device dev_id, idx::param param_idx, double value) -> std::optional<std::string> {
	// Nothing is made up when the plugin can't say. The host is told that there's no text, so it can format the
	// value itself.
	static constexpr auto BUFFER_SIZE = 50;
	const auto dev = app.model.read(ez::main).clap_devices.at(dev_id);
	if (!dev.iface->plugin.params || param_idx.value >= dev.params.size()) {
		return std::nullopt;
	}
	const auto param = dev.params[param_idx.value];
	char buffer[BUFFER_SIZE] = {};
	if (!dev.iface->plugin.params->value_to_text(dev.iface->plugin.plugin, param.info.id, value, buffer, BUFFER_SIZE)) {
		return std::nullopt;
	}
	// The plugin might not have terminated it.
	return std::string(buffer, strnlen(buffer, BUFFER_SIZE));
}

[[nodiscard]] static
auto load(ez::main_t, sbox::app* app, id::device dev_id, const std::vector<std::byte>& state) -> bool {
	const auto dev = app->model.read(ez::main).clap_devices.at(dev_id);
	if (dev.iface->plugin.state) {
		auto bytes = std::span{state};
		clap_istream_t is;
		is.ctx = (void*)(&bytes);
		is.read = [](const clap_istream_t *stream, void *buffer, uint64_t size) -> int64_t {
			const auto bytes = reinterpret_cast<std::span<std::byte>*>(stream->ctx);
			auto clap_bytes  = static_cast<std::byte*>(buffer);
			const auto read_size = std::min(size, static_cast<uint64_t>(bytes->size()));
			std::copy(bytes->data(), bytes->data() + read_size, clap_bytes);
			*bytes = bytes->subspan(read_size);
			return read_size;
		};
		return dev.iface->plugin.state->load(dev.iface->plugin.plugin, &is);
	}
	return false;
}

[[nodiscard]] static
// Returns nothing if the plugin couldn't save its state. (An empty state is a perfectly good state.)
auto save(ez::main_t, sbox::app* app, id::device dev_id) -> std::optional<std::vector<std::byte>> {
	const auto dev = app->model.read(ez::main).clap_devices.at(dev_id);
	if (!dev.iface->plugin.state) {
		return std::nullopt;
	}
	struct context {
		std::vector<std::byte> bytes;
		bool too_big = false;
	} ctx;
	clap_ostream_t os;
	os.ctx = &ctx;
	os.write = [](const clap_ostream_t *stream, const void *buffer, uint64_t size) -> int64_t {
		auto& ctx = *static_cast<context*>(stream->ctx);
		if (size > 0 && !buffer) {
			return -1;
		}
		// It has to fit in a message to the client.
		if (size > MAX_STATE_SIZE - ctx.bytes.size()) {
			ctx.too_big = true;
			return -1;
		}
		try {
			const auto clap_bytes = static_cast<const std::byte*>(buffer);
			ctx.bytes.insert(ctx.bytes.end(), clap_bytes, clap_bytes + size);
		}
		catch (...) {
			return -1;
		}
		return static_cast<int64_t>(size);
	};
	const auto ok = dev.iface->plugin.state->save(dev.iface->plugin.plugin, &os);
	if (ctx.too_big) {
		throw std::runtime_error(std::format("The state of device {} is too big. The limit is {} bytes.", dev_id.value, size_t(MAX_STATE_SIZE)));
	}
	if (!ok) {
		return std::nullopt;
	}
	return std::move(ctx.bytes);
}

static
// Gets the audio thread to call stop_processing on every device which isn't active, and waits for it to be done.
auto request_stop_processing_on_audio_thread(ez::main_t, sbox::app* app) -> void {
	if (!app->audio_thread.joinable()) {
		// The audio thread calls stop_processing on everything when it stops.
		return;
	}
	const auto request = app->stop_processing_requests.fetch_add(1, std::memory_order_acq_rel) + 1;
	app->sandbox_signaler.local->work_begin.set();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
	while (app->stop_processing_done.load(std::memory_order_acquire) < request) {
		if (std::chrono::steady_clock::now() > deadline) {
			return;
		}
		std::this_thread::sleep_for(std::chrono::microseconds{100});
	}
}

[[nodiscard]] static
auto activate(ez::main_t, sbox::app* app, id::device dev_id, double sr) -> bool {
	const auto m              = app->model.read(ez::main);
	const auto dev            = m.devices.at(dev_id);
	const auto clap_dev       = m.clap_devices.at(dev_id);
	const auto already_active = clap_dev.flags.value & device_flags::active;
	const auto current_sr     = dev.sample_rate;
	if (already_active && current_sr == sr) {
		return true;
	}
	if (already_active || is_flag_set(clap_dev.service.data->atomic_flags, device_atomic_flags::plugin_activated)) {
		// Changing the sample rate of a plugin which is running, or one whose last deactivation didn't finish. It has to
		// be deactivated properly first, which means getting the audio thread out of it, which is what deactivate does.
		deactivate(ez::main, app, dev_id);
	}
	auto result = clap_dev.iface->plugin.plugin->activate(clap_dev.iface->plugin.plugin, sr, shm::get_config(dev.service->shm).vector_size, shm::get_config(dev.service->shm).vector_size);
	if (!result) {
		return false;
	}
	set_flags(&clap_dev.service.data->atomic_flags, device_atomic_flags::plugin_activated);
	app->model.update_publish(ez::main, [dev_id, sr](model&& m) {
		m.devices = m.devices.update(dev_id, [sr](sbox::device dev) {
			dev.sample_rate = sr;
			return dev;
		});
		m.clap_devices = m.clap_devices.update(dev_id, [](clap::device clap_dev) {
			clap_dev.flags.value |= device_flags::active;
			return clap_dev;
		});
		return m;
	});
	clap_dev.service.data->atomic_flags.value |= device_atomic_flags::schedule_process;
	return true;
}

static
auto deactivate(ez::main_t, sbox::app* app, id::device dev_id) -> void {
	const auto m         = app->model.read(ez::main);
	const auto clap_dev  = m.clap_devices.at(dev_id);
	const auto is_active = clap_dev.flags.value & device_flags::active;
	if (is_active) {
		app->model.update_publish(ez::main, [dev_id](model&& m) {
			m.clap_devices = m.clap_devices.update(dev_id, [](clap::device clap_dev) {
				clap_dev.flags.value &= ~device_flags::active;
				return clap_dev;
			});
			return m;
		});
	}
	// If an earlier deactivation timed out then the plugin is still activated, and this finishes the job.
	if (!is_flag_set(clap_dev.service.data->atomic_flags, device_atomic_flags::plugin_activated)) {
		return;
	}
	// The audio thread doesn't process inactive devices, but it might be in the middle of processing this one.
	// When the audio thread sees that the device is inactive it calls stop_processing (on the audio thread, as it should
	// be.) If it isn't running cycles then that won't happen, so it's done here instead. Only one of them does it.
	if (!wait_for_audio_cycle(ez::main, app)) {
		throw std::runtime_error("Timed out waiting for the audio thread to let go of a device which is being deactivated.");
	}
	// It doesn't wait for the client to run another cycle, which it might not be doing.
	request_stop_processing_on_audio_thread(ez::main, app);
	if (stop_processing(ez::safe, clap_dev)) {
		// The audio thread didn't do it (it isn't running, or it didn't answer in time.) The plugin has to stop
		// processing before it can be deactivated, so it's done here, even though this isn't the audio thread.
		fu::log("WARNING: stop_processing had to be called on the main thread.");
	}
	clap_dev.iface->plugin.plugin->deactivate(clap_dev.iface->plugin.plugin);
	unset_flags(&clap_dev.service.data->atomic_flags, device_atomic_flags::plugin_activated);
}

[[nodiscard]] static
auto create_gui(ez::main_t, sbox::app* app, const sbox::device& dev) -> sbox::create_gui_result {
	fu::debug_log("INFO: clap::main::create_gui");
	const auto m         = app->model.read(ez::main);
	const auto clap_dev  = m.clap_devices.at(dev.id);
	const auto iface     = clap_dev.iface->plugin;
	if (!iface.gui) {
		fu::log("ERROR: iface.gui is null?");
		return {};
	}
	if (!iface.gui->create(iface.plugin, scuff::os::get_clap_window_api(), false)) {
		fu::log("ERROR: iface.gui->create failed");
		return {};
	}
	fu::debug_log("INFO: iface.gui->create succeeded");
	uint32_t width = 800, height = 600;
	if (!iface.gui->get_size(iface.plugin, &width, &height)) {
		fu::log("ERROR: iface.gui->get_size failed");
		// It may have written something before it failed.
		width  = 800;
		height = 600;
	}
	const auto resizable = iface.gui->can_resize(iface.plugin);
	sbox::create_gui_result result;
	result.success   = true;
	result.resizable = resizable;
	result.width     = width;
	result.height    = height;
	return result;
}

[[nodiscard]] static
auto get_latency(ez::main_t, const sbox::app& app, id::device dev_id) -> uint32_t {
	const auto m         = app.model.read(ez::main);
	const auto& clap_dev = m.clap_devices.at(dev_id);
	const auto iface     = clap_dev.iface->plugin;
	if (!iface.latency) {
		return 0;
	}
	return iface.latency->get(iface.plugin);
}

[[nodiscard]] static
auto setup_editor_window(ez::main_t, sbox::app* app, const sbox::device& dev) -> bool {
	fu::debug_log("INFO: clap::main::setup_editor_window");
	const auto m          = app->model.read(ez::main);
	const auto& clap_dev  = m.clap_devices.at(dev.id);
	const auto iface      = clap_dev.iface->plugin;
	const auto window_ref = os::make_clap_window_ref(dev.ui.window);
	if (!iface.gui->set_parent(iface.plugin, &window_ref)) {
		fu::log("ERROR: iface.gui->set_parent failed");
		return false;
	}
	fu::debug_log("INFO: iface.gui->set_parent succeeded");
	// This return value is ignored because some Plugins return false
	// even if the window is shown.
	iface.gui->show(iface.plugin);
	return true;
}

static
auto destroy(ez::main_t, sbox::app* app, const clap::device& clap_dev) -> void {
	// The order is: stop_processing, deactivate, destroy. The plugin must not be processing, and
	// the audio thread must not be anywhere near it, by the time we get here.
	const auto iface = clap_dev.iface->plugin;
	std::ignore = stop_processing(ez::safe, clap_dev);
	// Whether the plugin is activated is in its atomic flags, not in this copy of the device. (A deactivation which
	// timed out leaves it activated, but not active.)
	if (is_flag_set(clap_dev.service.data->atomic_flags, device_atomic_flags::plugin_activated)) {
		iface.plugin->deactivate(iface.plugin);
		unset_flags(&clap_dev.service.data->atomic_flags, device_atomic_flags::plugin_activated);
	}
	iface.plugin->destroy(iface.plugin);
	if (clap_dev.entry) {
		release_entry(ez::main, app, clap_dev.entry);
	}
}

static
auto shutdown_editor_window(ez::main_t, sbox::app* app, const sbox::device& dev) -> void {
	const auto m        = app->model.read(ez::main);
	const auto clap_dev = m.clap_devices.at(dev.id);
	const auto iface     = clap_dev.iface->plugin;
	if (!iface.gui) {
		return;
	}
	iface.gui->hide(iface.plugin);
	iface.gui->destroy(iface.plugin);
}

[[nodiscard]] static
auto get_gui_size(ez::main_t, const clap::iface_plugin& iface) -> std::optional<window_size_u32> {
	uint32_t old_width, old_height;
	if (iface.gui->get_size(iface.plugin, &old_width, &old_height)) {
		return window_size_u32{old_width, old_height};
	}
	return std::nullopt;
}

static
auto on_native_window_resize(ez::main_t, const sbox::app* app, const sbox::device& dev, edwin::size native_window_size) -> void {
	const auto m                = app->model.read(ez::main);
	const auto& clap_dev        = m.clap_devices.at(dev.id);
	const auto iface            = clap_dev.iface->plugin;
	const auto old_size         = get_gui_size(ez::main, iface);
	auto native_window_size_u32 = window_size_u32{native_window_size};
	auto adjusted_size          = native_window_size_u32;
	iface.gui->adjust_size(iface.plugin, &adjusted_size.width, &adjusted_size.height);
	if (adjusted_size == native_window_size_u32) {
		if (!iface.gui->set_size(iface.plugin, adjusted_size.width, adjusted_size.height)) {
			if (old_size) {
				dev.service->scheduled_window_resize = *old_size;
				iface.gui->set_size(iface.plugin, old_size->width, old_size->height);
			}
		}
		return;
	}
	dev.service->scheduled_window_resize = adjusted_size;
	iface.gui->set_size(iface.plugin, adjusted_size.width, adjusted_size.height);
}

auto panic(ez::main_t, sbox::app* app, id::device dev_id, double sr) -> void {
	// A copy, not a reference: read() returns the model by value, so a reference into it wouldn't outlive this line.
	const auto device = app->model.read(ez::main).clap_devices.at(dev_id);
	set_flags(&device.service.data->atomic_flags, device_atomic_flags::schedule_panic);
}

auto set_render_mode(ez::main_t, sbox::app* app, id::device dev_id, scuff::render_mode mode) -> void {
	const auto m = app->model.read(ez::main);
	const auto clap_dev = m.clap_devices.at(dev_id);
	const auto iface = clap_dev.iface->plugin;
	if (!iface.render) {
		return;
	}
	if (mode == render_mode::offline && iface.render->has_hard_realtime_requirement(iface.plugin)) {
		return;
	}
	const auto clap_mode = mode == render_mode::offline ? CLAP_RENDER_OFFLINE : CLAP_RENDER_REALTIME;
	iface.render->set(iface.plugin, clap_mode);
}

// The host must tell the plugin when the track info changes, so that it asks again.
auto track_info_changed(ez::main_t, sbox::app* app, id::device dev_id) -> void {
	const auto m        = app->model.read(ez::main);
	const auto clap_dev = m.clap_devices.find(dev_id);
	if (!clap_dev) {
		return;
	}
	const auto iface = clap_dev->iface->plugin;
	if (iface.track_info) {
		iface.track_info->changed(iface.plugin);
	}
}

} // scuff::sbox::clap