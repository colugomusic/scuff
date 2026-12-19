#pragma once

#include "clap.hpp"
#include "device.hpp"
#include "vst3.hpp"
#include <variant>
#include <format>
#include <array>
#include <map>
#include <memory_resource>
#include <set>
#pragma warning(push, 0)
#include <immer/vector_transient.hpp>
#pragma warning(pop)

// op.hpp and gui.hpp are the only places which look at a device's plugin type and call the format's code (clap::, and
// later vst3::.) Everything else calls these.

namespace scuff::sbox {

// In audio.hpp, which includes this.
static auto start_audio(ez::main_t, sbox::app* app, double sr) -> void;
static auto stop_audio(ez::main_t, sbox::app* app) -> void;

} // scuff::sbox

namespace scuff::sbox::op {

[[nodiscard]] static
auto get_device_type(const sbox::app& app, id::device dev_id) -> plugin_type {
	return app.model.read(ez::main).devices.at(dev_id).type;
}

// The order in which the devices have to be processed, so that the output of a device is available
// to the devices which it is connected to in the same vector: a device always comes before the devices its outputs feed.
// (Kahn's algorithm.) If devices are connected in a loop then one of them has to run before the device which feeds it,
// and the signal which goes around the loop is delayed by one vector. Which one that is must not depend on anything
// but the connections, so loops are always broken at the device with the lowest id which is part of a loop.
[[nodiscard]] static
auto make_device_processing_order(immer::table<device> devices) -> immer::vector<id::device> {
	// Ordered containers, so that the result is the same for the same connections, always.
	// They are all thrown away at the end, so their nodes come from one arena which is let go of all at once. The
	// arena starts on the stack, which is enough for a few dozen devices, and goes to the heap past that.
	std::array<std::byte, 8192> arena_buffer;
	std::pmr::monotonic_buffer_resource arena{arena_buffer.data(), arena_buffer.size()};
	std::pmr::map<id::device, std::pmr::set<id::device>> successors{&arena};
	std::pmr::map<id::device, size_t> unprocessed_inputs{&arena};
	for (const auto& dev : devices) {
		successors[dev.id];
		unprocessed_inputs[dev.id];
	}
	for (const auto& dev : devices) {
		for (const auto& conn : dev.output_conns) {
			// Connections to devices which aren't there (any more) are not part of the graph.
			// Two connections between the same pair of devices count once.
			if (conn.other_device != dev.id && successors.contains(conn.other_device) && successors[dev.id].insert(conn.other_device).second) {
				unprocessed_inputs[conn.other_device]++;
			}
		}
	}
	std::pmr::set<id::device> ready{&arena};
	for (const auto& [id, count] : unprocessed_inputs) {
		if (count == 0) { ready.insert(id); }
	}
	std::pmr::set<id::device> done{&arena};
	immer::vector_transient<id::device> order;
	while (done.size() < unprocessed_inputs.size()) {
		if (ready.empty()) {
			// Everything which is left is waiting for something else which is left, so there is a loop. It's broken at
			// the device with the lowest id which is part of a loop. (Not just the lowest id which is left: that could be
			// a device which is only downstream of the loop, and it would be delayed for nothing.)
			const auto is_in_a_loop = [&](id::device start) {
				std::pmr::set<id::device> seen{&arena};
				std::pmr::vector<id::device> stack{&arena};
				stack.push_back(start);
				while (!stack.empty()) {
					const auto id = stack.back();
					stack.pop_back();
					for (const auto succ : successors[id]) {
						if (succ == start) { return true; }
						if (!done.contains(succ) && seen.insert(succ).second) { stack.push_back(succ); }
					}
				}
				return false;
			};
			for (const auto& [id, count] : unprocessed_inputs) {
				if (!done.contains(id) && is_in_a_loop(id)) { ready.insert(id); break; }
			}
		}
		const auto next = *ready.begin();
		ready.erase(ready.begin());
		done.insert(next);
		order.push_back(next);
		for (const auto succ : successors[next]) {
			if (done.contains(succ)) { continue; }
			if (--unprocessed_inputs[succ] == 0) { ready.insert(succ); }
		}
	}
	return order.persistent();
}

// Audio thread ///////////////////////////////////////////////////////////////////////////////////////////////////

static
auto process(ez::audio_t, const sbox::app& app, const sbox::device& dev) -> void {
	switch (dev.type) {
		case plugin_type::clap: { clap::process(ez::audio, app, dev); break; }
		case plugin_type::vst3: { vst3::process(ez::audio, app, dev); break; }
		default:                { break; }
	}
}

static
// Calls stop_processing on every device which isn't active (the main thread asked for it.)
auto stop_processing_inactive(ez::audio_t, const sbox::app& app) -> void {
	clap::stop_processing_inactive(ez::audio, app);
	vst3::stop_processing_inactive(ez::audio, app);
}

static
// Called by the audio thread just before it stops, so that stop_processing is called on the audio thread.
auto stop_processing_all(ez::audio_t, const sbox::app& app) -> void {
	clap::stop_processing_all(ez::audio, app);
	vst3::stop_processing_all(ez::audio, app);
}

// Main thread //////////////////////////////////////////////////////////////////////////////////////////////////////

[[nodiscard]] static
// Whether the audio thread may process the device.
auto is_active(ez::main_t, const sbox::app& app, const sbox::device& dev) -> bool {
	switch (dev.type) {
		case plugin_type::clap: { return clap::is_active(ez::main, app, dev.id); }
		case plugin_type::vst3: { return vst3::is_active(ez::main, app, dev.id); }
		default:                { return false; }
	}
}

// See msg::in::device_transport. Returns false if the device couldn't be given it (it doesn't exist, or it's active.)
static
auto set_transport(ez::main_t, const sbox::app& app, const sbox::device& dev, const sbox::transport::last_event& last) -> bool {
	switch (dev.type) {
		case plugin_type::clap: { return clap::set_transport(ez::main, app, dev.id, last); }
		case plugin_type::vst3: { return vst3::set_transport(ez::main, app, dev.id, last); }
		default:                { return false; }
	}
}

[[nodiscard]] static auto get_latency(ez::main_t, const app& app, const device& dev) -> uint32_t;
[[nodiscard]] static auto activate(ez::main_t, sbox::app* app, const sbox::device& dev, double sr) -> bool;
static auto deactivate(ez::main_t, sbox::app* app, const sbox::device& dev) -> void;

static
// The client is told the device's latency whenever it may have changed: when the device is activated (or restarted),
// and when the plugin says it has changed.
auto report_latency(ez::main_t, sbox::app* app, const sbox::device& dev) -> void {
	fu::debug_log("msg out -> device_latency");
	app->msgs_out.lock()->push_back(msg::out::device_latency{dev.id.value, get_latency(ez::main, *app, dev)});
}

static
// Deactivates the device and activates it again with the same sample rate, if it's active. (A plugin asks for this when
// it has changed something which it can only change while it's inactive: its ports, or its latency.)
auto restart(ez::main_t, sbox::app* app, id::device dev_id) -> void {
	const auto found = app->model.read(ez::main).devices.find(dev_id);
	if (!found || !is_active(ez::main, *app, *found)) {
		return;
	}
	const auto dev = *found;
	deactivate(ez::main, app, dev);
	// The sample rate of the device as it was before it was deactivated.
	if (!activate(ez::main, app, dev, dev.sample_rate)) {
		return; // activate reported it.
	}
	report_latency(ez::main, app, dev);
}

static
// The plugin asked to be unloaded completely and loaded again (VST3's kReloadComponent.) Its editor has to be closed
// first, because the plugin which made it is going. It's opened again afterwards, for the new plugin, with what it was
// opened with.
auto reload(ez::main_t, sbox::app* app, id::device dev_id) -> void {
	const auto dev         = app->model.read(ez::main).devices.at(dev_id);
	const auto editor_open = dev.ui.window != nullptr;
	auto on_closed         = dev.ui.on_closed;
	if (!on_closed.fn) {
		on_closed.fn = []{};
	}
	gui::hide(ez::main, app, dev_id);
	try {
		vst3::reload(ez::main, app, dev_id);
	}
	catch (const std::exception& err) {
		app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::format("Device '{}' couldn't be reloaded: {}", *dev.name, err.what())});
	}
	if (editor_open && (app->model.read(ez::main).devices.at(dev_id).flags.value & device_flags::has_gui)) {
		gui::show(ez::main, app, dev_id, on_closed);
	}
}

static
// Once a frame. Looks after every device: reports what it logged, calls back its timers and file descriptors, and
// does whatever its format needs done on the main thread.
auto update(ez::main_t, sbox::app* app) -> void {
	const auto m = app->model.read(ez::main);
	for (const auto& dev : m.devices) {
		// Whatever goes wrong with one device doesn't stop the others from being looked after.
		try {
			process_log_msgs(ez::main, app, dev.service.get());
			run_timers(ez::main, dev.service.get());
			run_fds(ez::main, dev.service.get());
			switch (dev.type) {
				case plugin_type::clap: { clap::update(ez::main, app, dev); break; }
				case plugin_type::vst3: {
					vst3::update(ez::main, app, dev);
					if (vst3::take_reload_request(ez::main, *app, dev.id)) {
						reload(ez::main, app, dev.id);
					}
					break;
				}
				default:                { break; }
			}
			auto& flags = dev.service->atomic_flags;
			// The plugin asked to be deactivated and activated again (CLAP's request_restart, VST3's restartComponent.)
			if (is_flag_set(flags, device_atomic_flags::schedule_restart)) {
				unset_flags(&flags, device_atomic_flags::schedule_restart);
				restart(ez::main, app, dev.id);
			}
			if (is_flag_set(flags, device_atomic_flags::schedule_latency_report)) {
				unset_flags(&flags, device_atomic_flags::schedule_latency_report);
				if (is_active(ez::main, *app, dev)) {
					report_latency(ez::main, app, dev);
				}
			}
		}
		catch (const std::exception& err) {
			app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::format("Device {}: {}", dev.id.value, err.what())});
		}
	}
}

[[nodiscard]] static
// Returns false if the state couldn't be loaded.
auto load(ez::main_t, sbox::app* app, id::device dev_id, const std::vector<std::byte>& state) -> bool {
	const auto loaded = [&] {
		switch (get_device_type(*app, dev_id)) {
			case plugin_type::clap: { return clap::load(ez::main, app, dev_id, state); }
			case plugin_type::vst3: { return vst3::load(ez::main, app, dev_id, state); }
			default:                { return false; }
		}
	}();
	// Most plugins don't say that their state has changed when it's the host which changed it. The client has to be sent
	// what the plugin made of the state (which isn't always the same bytes), for when the sandbox is restarted. That goes
	// for a load which failed too: a plugin can fail part of the way through, and then nobody knows what state it's in
	// until it's saved. (If the plugin is as it was after all, that's only an autosave more than was needed.)
	if (const auto dev = app->model.read(ez::main).devices.find(dev_id)) {
		dev->service->dirty_marker++;
		// The next autosave has to be sent even if it's the same as the last one: the client keeps the bytes it loaded
		// as the device's saved state until then.
		dev->service->client_state_hash.reset();
	}
	return loaded;
}

[[nodiscard]] static
auto get_param_value(ez::main_t, const sbox::app& app, id::device dev_id, idx::param param_idx) -> std::optional<double> {
	switch (get_device_type(app, dev_id)) {
		case plugin_type::clap: { return clap::get_param_value(ez::main, app, dev_id, param_idx); }
		case plugin_type::vst3: { return vst3::get_param_value(ez::main, app, dev_id, param_idx); }
		default:                { return std::nullopt; }
	}
}

[[nodiscard]] static
// Nothing if the plugin can't say. (The host can format the value itself.)
auto get_param_value_text(ez::main_t, const sbox::app& app, id::device dev_id, idx::param param_idx, double value) -> std::optional<std::string> {
	switch (get_device_type(app, dev_id)) {
		case plugin_type::clap: { return clap::get_param_value_text(ez::main, app, dev_id, param_idx, value); }
		case plugin_type::vst3: { return vst3::get_param_value_text(ez::main, app, dev_id, param_idx, value); }
		default:                { return std::nullopt; }
	}
}

[[nodiscard]] static
auto get_latency(ez::main_t, const app& app, const device& dev) -> uint32_t {
	if (dev.type == plugin_type::clap) {
		return clap::get_latency(ez::main, app, dev.id);
	}
	if (dev.type == plugin_type::vst3) {
		return vst3::get_latency(ez::main, app, dev.id);
	}
	throw std::runtime_error("Unsupported device type");
}

[[nodiscard]] static
auto activate(ez::main_t, sbox::app* app, const sbox::device& dev, double sr) -> bool {
	const auto ok =
		dev.type == plugin_type::clap ? clap::activate(ez::main, app, dev.id, sr, app->render_mode) :
		dev.type == plugin_type::vst3 ? vst3::activate(ez::main, app, dev.id, sr, app->render_mode) :
		false;
	if (!ok) {
		fu::debug_log("msg out -> report_error");
		app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::format("Failed to activate device {}", dev.id.value)});
	}
	return ok;
}

static
auto activate(ez::main_t, sbox::app* app, double sr, uint64_t activation) -> void {
	start_audio(ez::main, app, sr);
	const auto m = app->model.read(ez::main);
	for (const auto& dev : m.devices) {
		// A device which can't be activated doesn't stop the others. (Activating a device which is already running at
		// another sample rate deactivates it first, which throws if the audio thread doesn't let go of it in time.)
		try {
			if (activate(ez::main, app, dev, sr)) {
				report_latency(ez::main, app, dev);
			}
		}
		catch (const std::exception& err) {
			fu::log(std::format("ERROR: Failed to activate device {}: {}", dev.id.value, err.what()));
			app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::format("Failed to activate device {}: {}", dev.id.value, err.what())});
		}
	}
	fu::debug_log("msg out -> confirm_activated");
	app->msgs_out.lock()->push_back(msg::out::confirm_activated{activation});
	app->sample_rate = sr;
	app->active      = true;
}

static
auto deactivate(ez::main_t, sbox::app* app, const sbox::device& dev) -> void {
	if (dev.type == plugin_type::clap) {
		clap::deactivate(ez::main, app, dev.id);
	}
	if (dev.type == plugin_type::vst3) {
		vst3::deactivate(ez::main, app, dev.id);
	}
}

static
auto deactivate(ez::main_t, sbox::app* app) -> void {
	// The audio thread has to stop (and finish the cycle it's in) before any plugin is deactivated.
	// A plugin must never be deactivated while it is processing.
	stop_audio(ez::main, app);
	const auto m = app->model.read(ez::main);
	for (const auto& dev : m.devices) {
		deactivate(ez::main, app, dev);
	}
	app->active = false;
}

[[nodiscard]] static
// True if something is already connected to the input port.
auto input_port_is_connected(const model& m, id::device in_dev_id, size_t in_port) -> bool {
	for (const auto& dev : m.devices) {
		for (const auto& conn : dev.output_conns) {
			if (conn.other_device == in_dev_id && conn.other_port_index == in_port) {
				return true;
			}
		}
	}
	return false;
}

static
auto device_connect(ez::main_t, sbox::app* app, id::device out_dev_id, size_t out_port, id::device in_dev_id, size_t in_port) -> void {
	app->model.update_publish(ez::main, [out_dev_id, out_port, in_dev_id, in_port](model&& m){
		auto in_dev_ptr  = m.devices.find(in_dev_id);
		auto out_dev_ptr = m.devices.find(out_dev_id);
		if (!in_dev_ptr)  { throw std::runtime_error(std::format("Input device {} doesn't exist in this sandbox!", in_dev_id.value)); }
		if (!out_dev_ptr) { throw std::runtime_error(std::format("Output device {} doesn't exist in this sandbox!", out_dev_id.value)); }
		if (out_port >= MAX_AUDIO_PORTS || in_port >= MAX_AUDIO_PORTS) {
			throw std::runtime_error("Invalid audio port.");
		}
		// An input port can only have one thing connected to it. (A second connection would overwrite the first.)
		if (input_port_is_connected(m, in_dev_id, in_port)) {
			throw std::runtime_error(std::format("Input device {} port {} is already connected!", in_dev_id.value, in_port));
		}
		auto out_dev = *out_dev_ptr;
		port_conn conn;
		conn.other_device     = in_dev_id;
		conn.other_port_index = in_port;
		conn.this_port_index  = out_port;
		out_dev.output_conns = out_dev.output_conns.push_back(conn);
		m.devices                 = m.devices.insert(out_dev);
		m.device_processing_order = make_device_processing_order(m.devices);
		return m;
	});
}

static
auto device_disconnect(ez::main_t, sbox::app* app, id::device out_dev_id, size_t out_port, id::device in_dev_id, size_t in_port) -> void {
	app->model.update_publish(ez::main, [out_dev_id, out_port, in_dev_id, in_port](model&& m) {
		const auto in_dev_ptr  = m.devices.find(in_dev_id);
		const auto out_dev_ptr = m.devices.find(out_dev_id);
		if (!in_dev_ptr)  { throw std::runtime_error(std::format("Input device {} doesn't exist in this sandbox!", in_dev_id.value)); }
		if (!out_dev_ptr) { throw std::runtime_error(std::format("Output device {} doesn't exist in this sandbox!", out_dev_id.value)); }
		auto out_dev = *out_dev_ptr;
		port_conn conn;
		conn.other_device     = in_dev_id;
		conn.other_port_index = in_port;
		conn.this_port_index  = out_port;
		auto pos = std::find(out_dev.output_conns.begin(), out_dev.output_conns.end(), conn);
		if (pos == out_dev.output_conns.end()) {
			throw std::runtime_error(std::format("Output device {} port {} is not connected to input device {} port {}!", out_dev_id.value, out_port, in_dev_id.value, in_port));
		}
		out_dev.output_conns      = out_dev.output_conns.erase(pos.index());
		m.devices                 = m.devices.insert(out_dev);
		m.device_processing_order = make_device_processing_order(m.devices);
		return m;
	});
}

static
// `has_gui` is what the scanner found out about the plugin, if there was a scan (there isn't in the test modes.) A VST3
// device takes a yes as it is (see vst3::create_device.) A CLAP device finds out itself, which is quick.
auto device_create(ez::main_t, sbox::app* app, plugin_type type, id::device dev_id, const std::filesystem::path& plugfile_path, std::string_view plugin_id, std::optional<bool> has_gui = std::nullopt) -> sbox::device {
	if (type == plugin_type::clap || type == plugin_type::vst3) {
		if (type == plugin_type::clap) { clap::create_device(ez::main, app, dev_id, plugfile_path, plugin_id); }
		else                           { vst3::create_device(ez::main, app, dev_id, plugfile_path, plugin_id, has_gui); }
		app->model.update_publish(ez::main, [dev_id](model&& m){
			m.device_processing_order = make_device_processing_order(m.devices);
			return m;
		});
		const auto dev = app->model.read(ez::main).devices.at(dev_id);
		if (app->active) {
			if (activate(ez::main, app, dev, app->sample_rate)) {
				report_latency(ez::main, app, dev);
			}
		}
		return dev;
	}
	throw std::runtime_error("Unsupported device type");
}

// The format's part of a device which is being erased, taken out of the model with it. It's destroyed once the audio
// thread has let go of it.
using erased_format_device = std::variant<std::monostate, clap::device, vst3::device>;

[[nodiscard]] static
// Takes the format's part of the device out of the model.
auto erase_format_device(sbox::model* m, const sbox::device& dev) -> erased_format_device {
	switch (dev.type) {
		case plugin_type::clap: {
			const auto found = m->clap_devices.find(dev.id);
			if (!found) {
				return {};
			}
			auto copy       = *found;
			m->clap_devices = m->clap_devices.erase(dev.id);
			return copy;
		}
		case plugin_type::vst3: {
			const auto found = m->vst3_devices.find(dev.id);
			if (!found) {
				return {};
			}
			auto copy       = *found;
			m->vst3_devices = m->vst3_devices.erase(dev.id);
			return copy;
		}
		default: {
			return {};
		}
	}
}

static
auto destroy(ez::main_t, sbox::app* app, const erased_format_device& format_dev) -> void {
	if (const auto clap_dev = std::get_if<clap::device>(&format_dev)) {
		clap::destroy(ez::main, app, *clap_dev);
	}
	if (const auto vst3_dev = std::get_if<vst3::device>(&format_dev)) {
		vst3::destroy(ez::main, app, *vst3_dev);
	}
}

static
auto device_erase(ez::main_t, sbox::app* app, id::device dev_id) -> void {
	// The plugin's GUI has to be destroyed before the plugin is.
	gui::hide(ez::main, app, dev_id);
	// Deactivate it while it's still in the model. stop_processing has to be called on the audio thread, and the audio
	// thread only does that for devices which it can see. (Once the device is out of the model it never would, and
	// destroy() would have to call stop_processing on this thread, which breaks the plugin threading rules.)
	if (const auto found = app->model.read(ez::main).devices.find(dev_id)) {
		try {
			deactivate(ez::main, app, *found);
		}
		catch (const std::exception& err) {
			// The device is erased anyway. destroy() makes sure that the plugin has stopped.
			fu::log(std::format("WARNING: {}", err.what()));
		}
	}
	// Take the device out of the model, so it's out of the processing order, and nothing refers to it.
	erased_format_device format_dev;
	std::optional<sbox::device> dev;
	app->model.update_publish(ez::main, [&](model&& m){
		const auto found = m.devices.find(dev_id);
		if (!found) {
			throw std::runtime_error(std::format("Device {} doesn't exist in this sandbox!", dev_id.value));
		}
		dev        = *found;
		format_dev = erase_format_device(&m, *dev);
		// Remove any internal connections to this device
		const auto devices = m.devices;
		for (auto other : devices) {
			immer::vector<port_conn> kept;
			for (const auto& conn : other.output_conns) {
				if (conn.other_device != dev_id) {
					kept = kept.push_back(conn);
				}
			}
			if (kept.size() != other.output_conns.size()) {
				other.output_conns = kept;
				m.devices          = m.devices.insert(other);
			}
		}
		m.devices                 = m.devices.erase({dev_id});
		m.device_processing_order = make_device_processing_order(m.devices);
		return m;
	});
	// The audio thread may still be using the device. When it's done with the cycle it's in, it never will again. If it
	// seems to be stuck (in a plugin, say), the plugin is destroyed when it gets going again, or when the sandbox shuts
	// down. The device is gone as far as everything else is concerned.
	if (wait_for_audio_cycle(ez::main, app)) {
		destroy(ez::main, app, format_dev);
		return;
	}
	// (The device goes with it, so that its shared memory is kept until then too.)
	defer_until_audio_cycle(ez::main, app, [app, format_dev, dev] { destroy(ez::main, app, format_dev); });
	app->msgs_out.lock()->push_back(scuff::msg::out::report_warning{std::format("The audio thread seems to be stuck. Device '{}', which was erased, will be destroyed when it gets going again.", *dev->name)});
}

static
// When the sandbox is shutting down. The audio thread must have been stopped already.
auto destroy_all_devices(ez::main_t, sbox::app* app) -> void {
	const auto m = app->model.read(ez::main);
	for (const auto& dev : m.devices) {
		try {
			device_erase(ez::main, app, dev.id);
		}
		catch (const std::exception& err) {
			fu::log(std::format("ERROR: Failed to destroy device {}: {}", dev.id.value, err.what()));
		}
	}
}

static
auto panic(ez::main_t, sbox::app* app, id::device dev_id, double sr) -> void {
	const auto m = app->model.read(ez::main);
	const auto dev = m.devices.at(dev_id);
	const auto& service = dev.service;
	// Send "all sound off" (control change 120) on every MIDI channel.
	for (uint8_t channel = 0; channel < 16; channel++) {
		scuff::events::midi event{};
		event.header.time       = 0;
		event.header.event_type = scuff::events::type::midi;
		event.header.flags      = 0;
		event.port_index        = 0;
		event.data[0]           = uint8_t(0xB0 | channel);
		event.data[1]           = 0x78;
		event.data[2]           = 0;
		std::ignore = service->input_events_from_main.try_enqueue(event);
	}
	switch (dev.type) {
		case plugin_type::clap: { clap::panic(ez::main, app, dev_id, sr); break; }
		case plugin_type::vst3: { vst3::panic(ez::main, app, dev_id); break; }
		default:                { throw std::runtime_error("Unsupported device type"); }
	}
}

static
auto track_info_changed(ez::main_t, sbox::app* app, id::device dev_id) -> void {
	const auto m   = app->model.read(ez::main);
	const auto dev = m.devices.find(dev_id);
	if (!dev) {
		return;
	}
	switch (dev->type) {
		case plugin_type::clap: { clap::track_info_changed(ez::main, app, dev_id); break; }
		case plugin_type::vst3: { vst3::track_info_changed(ez::main, app, dev_id); break; }
		default:                { break; }
	}
}

// Changes the render mode of a device, active or not. (A device which is activated gets the sandbox's render mode as part
// of its activation anyway.) For some formats, changing it while the device is active will mean restarting it.
static
auto set_render_mode(ez::main_t, sbox::app* app, id::device dev_id, scuff::render_mode mode) -> void {
	const auto m = app->model.read(ez::main);
	const auto dev = m.devices.at(dev_id);
	switch (dev.type) {
		case plugin_type::clap: { clap::set_render_mode(ez::main, app, dev_id, mode); break; }
		case plugin_type::vst3: { vst3::set_render_mode(ez::main, app, dev_id, mode); break; }
		default:                { throw std::runtime_error("Unsupported device type"); }
	}
}

[[nodiscard]] static
auto make_client_param_info(const sbox::device& dev) -> std::vector<client_param_info> {
	std::vector<client_param_info> client_infos;
	for (const auto& info : dev.param_info) {
		client_param_info client_info;
		client_info.default_value = info.default_value;
		client_info.id            = info.id;
		client_info.flags         = info.flags;
		client_info.name          = info.name;
		client_info.max_value     = info.max_value;
		client_info.min_value     = info.min_value;
		client_info.step_count    = info.step_count;
		client_infos.push_back(client_info);
	}
	return client_infos;
}

[[nodiscard]] static
auto make_device_port_info(ez::main_t, const sbox::app& app, const sbox::device& dev) -> device_port_info {
	if (dev.type == plugin_type::clap) {
		return clap::make_device_port_info(ez::main, app, dev.id);
	}
	if (dev.type == plugin_type::vst3) {
		return vst3::make_device_port_info(ez::main, app, dev.id);
	}
	throw std::runtime_error("Unsupported device type");
}

[[nodiscard]] static
auto save(ez::main_t, sbox::app* app, id::device dev_id) -> std::optional<std::vector<std::byte>> {
	const auto type = get_device_type(*app, dev_id);
	if (type == plugin_type::clap) {
		return clap::save(ez::main, app, dev_id);
	}
	if (type == plugin_type::vst3) {
		return vst3::save(ez::main, app, dev_id);
	}
	throw std::runtime_error("Unsupported device type");
}

} // scuff::sbox::op
