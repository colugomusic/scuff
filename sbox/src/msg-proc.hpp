#pragma once

#include "audio.hpp"
#include "gui.hpp"
#include "op.hpp"
#include <algorithm>
#include <cmath>

namespace scuff::sbox {

[[nodiscard]] static
// Whether the device is here. The client can send a message about a device straight after asking for it to be made
// (messages are handled in order), so a device whose creation failed can be asked about too. A request about it fails,
// but that isn't worth an error of its own: the creation's failure has already been reported.
auto has_device(ez::main_t, const sbox::app& app, id::device::type dev_id) -> bool {
	if (app.model.read(ez::main).devices.find(id::device{dev_id})) {
		return true;
	}
	fu::debug_log(std::format("INFO: Device {} doesn't exist here.", dev_id));
	return false;
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::close_all_editors& msg) -> void {
	fu::debug_log("INFO: msg::in::close_all_editors");
	gui::close_all_editors(ez::main, app);
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::crash& msg) -> void {
	fu::debug_log("INFO: msg::in::crash");
	// Crash the process. This is used for testing the way the client responds to sandbox crashes.
	// (A write through a null pointer which isn't volatile is undefined behaviour that the optimizer may remove.)
	volatile int* x = nullptr;
	*x = 0;
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::device_create& msg) -> void {
	fu::debug_log("INFO: msg::in::device_create");
	const auto dev_id  = id::device{msg.dev_id};
	const auto in_model = [app, dev_id] { return app->model.read(ez::main).devices.find(dev_id) != nullptr; };
	// A device with this ID which is already there isn't this one, and is left alone. (Making the device would only fail
	// later anyway, when its shared memory turned out to be there already, after the plugin had been loaded for nothing.)
	if (in_model()) {
		fu::debug_log("msg out -> device_create_fail");
		app->msgs_out.lock()->push_back(scuff::msg::out::device_create_fail{msg.dev_id, std::format("There is already a device {} in the sandbox.", msg.dev_id), msg.callback});
		return;
	}
	try {
		const auto dev = op::device_create(ez::main, app, msg.type, dev_id, msg.plugfile_path, msg.plugin_id, msg.has_gui);
		fu::debug_log("msg out -> device_flags");
		fu::debug_log("msg out -> device_port_info");
		fu::debug_log("msg out -> device_param_info");
		fu::debug_log("msg out -> device_create_success");
		// Success goes last. The client may read the stream part of the way through a batch, and as soon as it sees
		// success the device is usable, so everything there is to know about it has to have arrived by then.
		const auto msgs_out = app->msgs_out.lock();
		msgs_out->push_back(scuff::msg::out::device_flags{msg.dev_id, dev.flags.value});
		msgs_out->push_back(scuff::msg::out::device_port_info{msg.dev_id, op::make_device_port_info(ez::main, *app, dev)});
		msgs_out->push_back(scuff::msg::out::device_param_info{msg.dev_id, op::make_client_param_info(dev)});
		msgs_out->push_back(scuff::msg::out::device_create_success{msg.dev_id, dev.service->shm.seg.id.data(), msg.callback});
		fu::debug_log(std::format("INFO: Passing flags to client: {}", dev.flags.value));
	}
	catch (const std::exception& err) {
		// The device may have got as far as the model (op::device_create does more once it's there, which can fail too.)
		// The client is told that it couldn't be created, so it's never going to erase it.
		if (in_model()) {
			// The client won't take over its shared memory either (see make_shm_device), so it goes with it.
			app->model.read(ez::main).devices.at(dev_id).service->shm.seg.remove_when_done = true;
			try                               { op::device_erase(ez::main, app, dev_id); }
			catch (const std::exception& err) { fu::log(std::format("ERROR: Failed to destroy device {}: {}", msg.dev_id, err.what())); }
		}
		fu::debug_log("msg out -> device_create_fail");
		app->msgs_out.lock()->push_back(scuff::msg::out::device_create_fail{msg.dev_id, err.what(), msg.callback});
	}
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::quit& msg) -> void {
	fu::debug_log("INFO: msg::in::quit");
	// The main loop ends at the end of this frame, and then everything is shut down in the right order.
	app->schedule_terminate = true;
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::device_connect& msg) -> void {
	fu::debug_log("INFO: msg::in::device_connect");
	op::device_connect(ez::main, app, {msg.out_dev_id}, msg.out_port, {msg.in_dev_id}, msg.in_port);
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::device_disconnect& msg) -> void {
	fu::debug_log("INFO: msg::in::device_disconnect");
	op::device_disconnect(ez::main, app, {msg.out_dev_id}, msg.out_port, {msg.in_dev_id}, msg.in_port);
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::device_erase& msg) -> void {
	fu::debug_log("INFO: msg::in::device_erase");
	if (!app->model.read(ez::main).devices.find({msg.dev_id})) {
		// The client erases a device as soon as the host asks, which may be before it has heard whether the device
		// was created here. If it wasn't, there is nothing to do.
		return;
	}
	op::device_erase(ez::main, app, {msg.dev_id});
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::device_gui_hide& msg) -> void {
	fu::debug_log("INFO: msg::in::device_gui_hide");
	if (!has_device(ez::main, *app, msg.dev_id)) {
		return;
	}
	gui::hide(ez::main, app, {msg.dev_id});
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::device_gui_show& msg) -> void {
	fu::debug_log("INFO: msg::in::device_gui_show");
	if (!has_device(ez::main, *app, msg.dev_id)) {
		return;
	}
	gui::show(ez::main, app, {msg.dev_id}, {[]{}});
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::device_load& msg) -> void {
	fu::debug_log("INFO: msg::in::device_load");
	const auto dev_id = id::device{msg.dev_id};
	if (has_device(ez::main, *app, msg.dev_id) && op::load(ez::main, app, dev_id, msg.state)) {
		fu::debug_log("msg out -> device_load_success");
		app->msgs_out.lock()->push_back(scuff::msg::out::device_load_success{dev_id.value, msg.callback});
	}
	else {
		fu::debug_log("msg out -> device_load_fail");
		app->msgs_out.lock()->push_back(scuff::msg::out::device_load_fail{dev_id.value, msg.callback});
	}
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::device_request_state& msg) -> void {
	fu::debug_log("INFO: msg::in::device_request_state");
	if (!has_device(ez::main, *app, msg.dev_id)) {
		app->msgs_out.lock()->push_back(scuff::msg::out::return_requested_state_fail{msg.callback});
		return;
	}
	auto state = op::save(ez::main, app, id::device{msg.dev_id});
	if (!state) {
		// Whoever asked is waiting for an answer.
		fu::debug_log("msg out -> report_error");
		const auto msgs_out = app->msgs_out.lock();
		msgs_out->push_back(scuff::msg::out::report_error{"Failed to save device state"});
		msgs_out->push_back(scuff::msg::out::return_requested_state_fail{msg.callback});
		return;
	}
	// The client doesn't always keep what it asked for as the device's saved state (it's asked for to duplicate the
	// device, say, or the request timed out), so the sandbox no longer knows what the client has. The next autosave is
	// sent whatever it is.
	if (const auto dev = app->model.read(ez::main).devices.find(id::device{msg.dev_id})) {
		dev->service->client_state_hash.reset();
	}
	fu::debug_log("msg out -> return_requested_state");
	app->msgs_out.lock()->push_back(scuff::msg::out::return_requested_state{std::move(*state), msg.callback});
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::panic& msg) -> void {
	fu::debug_log("INFO: msg::in::panic");
	const auto& devices = app->model.read(ez::main).devices;
	for (const auto& dev : devices) {
		op::panic(ez::main, app, dev.id, app->sample_rate);
	}
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::set_render_mode& msg) -> void {
	fu::debug_log("INFO: msg::in::set_render_mode");
	// It came from the client as raw bytes, so it can be any value.
	if (msg.mode != render_mode::realtime && msg.mode != render_mode::offline) {
		app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::format("Invalid render mode: {}", int(msg.mode))});
		return;
	}
	app->render_mode = msg.mode;
	const auto& devices = app->model.read(ez::main).devices;
	for (const auto& dev : devices) {
		// One device which fails to change (a VST3 device which can't be activated again) mustn't stop the rest.
		try {
			op::set_render_mode(ez::main, app, dev.id, msg.mode);
		}
		catch (const std::exception& err) {
			const auto error = std::format("Device {} couldn't change its render mode: {}", dev.id.value, err.what());
			fu::log(std::format("ERROR: {}", error), std::source_location::current());
			app->msgs_out.lock()->push_back(scuff::msg::out::report_error{error});
		}
	}
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::event& msg) -> void {
	fu::debug_log("INFO: msg::in::event");
	// Counted whatever happens to it. Until the count reaches the number of events the client has sent this way, the
	// client holds back the events which it would write straight to the shared memory, or they could overtake these.
	// Once the event is in input_events_from_main, the audio thread gives it to the plugin ahead of those.
	struct count_guard {
		sbox::app* app;
		~count_guard() {
			if (app->shm_sbox.data) {
				app->shm_sbox.data->msg_events_received.fetch_add(1, std::memory_order_release);
			}
		}
	} const counted{app};
	const auto dev_id  = id::device{msg.dev_id};
	const auto devices = app->model.read(ez::main).devices;
	// The client can send events to a device which doesn't exist here: one which failed to be created, or has just
	// been erased. That isn't worth an error. Host automation would send thousands of them.
	const auto dev = devices.find(dev_id);
	if (!dev) {
		fu::debug_log("INFO: Dropping an event for a device which doesn't exist.");
		return;
	}
	if (!dev->service->input_events_from_main.try_enqueue(msg.event)) {
		fu::debug_log("WARNING: Dropping an event from the client because the device's queue is full.");
	}
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::device_transport& msg) -> void {
	fu::debug_log("INFO: msg::in::device_transport");
	const auto dev = app->model.read(ez::main).devices.find(id::device{msg.dev_id});
	if (!dev) {
		return; // Its creation failed, or it has been erased since.
	}
	// The client only sends this straight after it has asked for the device to be made, in a sandbox which it hasn't
	// activated yet, so the device is inactive. (An active device's transport belongs to the audio thread. If it were
	// active, the transport would be dropped, and it would have to wait for the client's next one.)
	if (!op::set_transport(ez::main, *app, *dev, sbox::transport::last_event{msg.event, msg.epoch, msg.time})) {
		fu::debug_log("INFO: Dropping a transport for a device which is active.");
	}
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::get_param_value& msg) -> void {
	fu::debug_log("INFO: msg::in::get_param_value");
	const auto dev_id = id::device{msg.dev_id};
	if (!has_device(ez::main, *app, msg.dev_id)) {
		app->msgs_out.lock()->push_back(scuff::msg::out::return_param_value_fail{msg.callback});
		return;
	}
	if (const auto value = op::get_param_value(ez::main, *app, dev_id, {msg.param_idx})) {
		fu::debug_log("msg out -> return_param_value");
		app->msgs_out.lock()->push_back(scuff::msg::out::return_param_value{*value, msg.callback});
		return;
	}
	// Whoever asked must not be left waiting.
	fu::debug_log("msg out -> return_param_value_fail");
	app->msgs_out.lock()->push_back(scuff::msg::out::return_param_value_fail{msg.callback});
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::get_param_value_text& msg) -> void {
	fu::debug_log("INFO: msg::in::get_param_value_text");
	const auto dev_id = id::device{msg.dev_id};
	if (!has_device(ez::main, *app, msg.dev_id)) {
		app->msgs_out.lock()->push_back(scuff::msg::out::return_param_value_text_fail{msg.callback});
		return;
	}
	if (auto text = op::get_param_value_text(ez::main, *app, dev_id, {msg.param_idx}, msg.value)) {
		fu::debug_log("msg out -> return_param_value_text");
		app->msgs_out.lock()->push_back(scuff::msg::out::return_param_value_text{std::move(*text), msg.callback});
		return;
	}
	fu::debug_log("msg out -> return_param_value_text_fail");
	app->msgs_out.lock()->push_back(scuff::msg::out::return_param_value_text_fail{msg.callback});
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::activate& msg) -> void {
	fu::debug_log(std::format("INFO: msg::in::activate: {}", msg.sr));
	op::activate(ez::main, app, msg.sr, msg.activation);
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::deactivate& msg) -> void {
	fu::debug_log("INFO: msg::in::deactivate");
	op::deactivate(ez::main, app);
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::set_autosave_interval& msg) -> void {
	fu::debug_log("INFO: msg::in::set_autosave_interval");
	const auto dev_id = id::device{msg.dev_id};
	// Zero means as often as possible (every frame.) Anything which isn't a sensible number of milliseconds is clamped:
	// converting a NaN, or a number which doesn't fit, to a duration would be undefined behaviour.
	static constexpr auto MAX_INTERVAL_MS = 1000.0 * 60 * 60 * 24 * 365;
	const auto interval_in_ms = std::isnan(msg.interval_in_ms) ? 0.0 : std::clamp(msg.interval_in_ms, 0.0, MAX_INTERVAL_MS);
	app->model.update(ez::main, [dev_id, interval = interval_in_ms](scuff::sbox::model m) {
		m.devices = m.devices.update_if_exists(dev_id, [interval](scuff::sbox::device dev) {
			dev.autosave_interval =
				std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>{interval});
			return dev;
		});
		return m;
	});
	// The next autosave was scheduled with the old interval, which might be much longer than the new one. If its
	// autosaves were failing, and being tried less often because of it (see autosave_failed), the new interval starts
	// over too.
	if (const auto dev = app->model.read(ez::main).devices.find(dev_id)) {
		dev->service->autosave_backoff = {};
		dev->service->next_save        = std::min(dev->service->next_save, std::chrono::steady_clock::now() + dev->autosave_interval);
	}
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::set_track_color& msg) -> void {
	fu::debug_log("INFO: msg::in::set_track_color");
	const auto dev_id = id::device{msg.dev_id};
	app->model.update(ez::main, [dev_id, color = msg.color](scuff::sbox::model m) {
		m.devices = m.devices.update_if_exists(dev_id, [color](scuff::sbox::device dev) {
			dev.track_color = color;
			return dev;
		});
		return m;
	});
	op::track_info_changed(ez::main, app, dev_id);
}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::set_track_name& msg) -> void {
	fu::debug_log("INFO: msg::in::set_track_name");
	const auto dev_id = id::device{msg.dev_id};
	app->model.update(ez::main, [dev_id, name = msg.name](scuff::sbox::model m) {
		m.devices = m.devices.update_if_exists(dev_id, [name](scuff::sbox::device dev) {
			dev.track_name = name;
			return dev;
		});
		return m;
	});
	op::track_info_changed(ez::main, app, dev_id);
}

// If a request which has a callback fails then the client is still waiting for its reply.
// These are what the client gets instead, so that it isn't left waiting.
static auto reply_failure(ez::main_t, sbox::app* app, const scuff::msg::in::device_create& msg, std::string_view error) -> void { app->msgs_out.lock()->push_back(scuff::msg::out::device_create_fail{msg.dev_id, std::string{error}, msg.callback}); }
static auto reply_failure(ez::main_t, sbox::app* app, const scuff::msg::in::device_load& msg, std::string_view) -> void           { app->msgs_out.lock()->push_back(scuff::msg::out::device_load_fail{msg.dev_id, msg.callback}); }
static auto reply_failure(ez::main_t, sbox::app* app, const scuff::msg::in::device_request_state& msg, std::string_view) -> void { app->msgs_out.lock()->push_back(scuff::msg::out::return_requested_state_fail{msg.callback}); }
static auto reply_failure(ez::main_t, sbox::app* app, const scuff::msg::in::get_param_value& msg, std::string_view) -> void       { app->msgs_out.lock()->push_back(scuff::msg::out::return_param_value_fail{msg.callback}); }
static auto reply_failure(ez::main_t, sbox::app* app, const scuff::msg::in::get_param_value_text& msg, std::string_view) -> void  { app->msgs_out.lock()->push_back(scuff::msg::out::return_param_value_text_fail{msg.callback}); }
template <typename Msg>
static auto reply_failure(ez::main_t, sbox::app*, const Msg&, std::string_view) -> void {}

static
auto msg_from_client(ez::main_t, sbox::app* app, const scuff::msg::in::msg& msg) -> void {
	// One message going wrong must not stop the rest of the messages in the batch from being handled.
	// The receiver has already taken all of them off the queue so they'd be lost.
	fast_visit([app](const auto& msg) {
		try {
			msg_from_client(ez::main, app, msg);
		}
		catch (const std::exception& err) {
			fu::log(std::format("ERROR: {}", err.what()), std::source_location::current());
			fu::debug_log("msg out -> report_error");
			app->msgs_out.lock()->push_back(scuff::msg::out::report_error{err.what()});
			reply_failure(ez::main, app, msg, err.what());
		}
	}, msg);
}

static
auto send_queued_msgs_to_client(ez::main_t, sbox::app* app) -> void {
	const auto send = [app](const std::byte* bytes, size_t count) -> size_t {
		return shm::send_bytes_to_client(app->shm_sbox, bytes, count);
	};
	try {
		app->client_msg_sender.send(send);
	}
	catch (const shm::corrupt_msg_buffer& err) {
		// Nothing more can be sent.
		fu::log(std::format("ERROR: {}", err.what()), std::source_location::current());
		app->schedule_terminate = true;
	}
	catch (const std::exception& err) {
		fu::log(std::format("ERROR: {}", err.what()), std::source_location::current());
	}
	// Messages which couldn't be sent (too big, or they couldn't be serialized) were dropped. The client is told about
	// it with a (small) message of its own, which goes out next time.
	for (const auto& error : app->client_msg_sender.take_errors()) {
		fu::log(std::format("ERROR: {}", error), std::source_location::current());
		app->msgs_out.lock()->push_back(scuff::msg::out::report_error{error});
	}
}

static
auto report_bad_client_message(ez::main_t, sbox::app* app, std::string_view error) -> void {
	fu::log(std::format("ERROR: {}", error), std::source_location::current());
	fu::debug_log("msg out -> report_error");
	app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::string{error}});
}

// The variant index of msg::in::event in msg::in::msg.
[[nodiscard]] static
auto event_msg_index() -> size_t {
	static const auto index = scuff::msg::in::msg{scuff::msg::in::event{}}.index();
	return index;
}

static
auto process_client_messages(ez::main_t, sbox::app* app) -> void {
	const auto receive = [app](std::byte* bytes, size_t count) -> size_t {
		return shm::receive_bytes_from_client(app->shm_sbox, bytes, count);
	};
	try {
		const auto& input_msgs = app->client_msg_receiver.receive(receive);
		for (const auto& msg : input_msgs) {
			// A message can block for a long time (creating a device, loading a state), and a batch can have many of
			// them (e.g. every device of a sandbox which has been restarted.) The timeout is for each, not the batch.
			signal_main_thread_alive(ez::main, app);
			msg_from_client(ez::main, app, msg);
		}
	}
	catch (const std::exception& err) {
		// The stream of messages from the client is broken (a message size which makes no sense, or a corrupt ring.)
		// We have no idea what the client wants, and there's no way to find the start of the next message again.
		report_bad_client_message(ez::main, app, err.what());
		app->schedule_terminate = true;
	}
	// Messages which arrived but didn't make sense were dropped. The ones around them were handled.
	for (const auto& error : app->client_msg_receiver.take_errors()) {
		report_bad_client_message(ez::main, app, error);
	}
	// An event message which was dropped still has to be counted, like the ones which were handled (see the
	// msg::in::event handler), or the client would hold back its events to this sandbox for ever.
	for (const auto type : app->client_msg_receiver.take_dropped_types()) {
		if (type == event_msg_index() && app->shm_sbox.data) {
			app->shm_sbox.data->msg_events_received.fetch_add(1, std::memory_order_release);
		}
	}
	// Whatever happened, the replies still go out.
	send_queued_msgs_to_client(ez::main, app);
}

} // scuff::sbox
