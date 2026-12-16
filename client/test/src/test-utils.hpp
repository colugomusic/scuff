#pragma once

#include "doctest.h"
#include <chrono>
#include <functional>
#include <scuff/client.hpp>
#include <scuff/device-state.hpp>
#include <scuff/managed.hpp>
#include <string>
#include <thread>
#include <vector>

namespace test {

auto sbox_exe_path() -> std::string;
auto scan_exe_path() -> std::string;
auto external_plugins_enabled() -> bool;

static constexpr auto GAIN_PLUGIN  = "scuff.test.gain";
static constexpr auto STALL_PLUGIN = "scuff.test.stall";
static constexpr auto SAMPLE_RATE  = 44100.0;

using clock = std::chrono::steady_clock;

[[nodiscard]] inline
auto make_group_ui() -> scuff::group_ui {
	scuff::group_ui ui;
	ui.on_device_editor_visible_changed = [](scuff::id::device, bool, int64_t) {};
	ui.on_device_flags_changed          = [](scuff::id::device) {};
	ui.on_device_late_create            = [](scuff::create_device_result) {};
	ui.on_device_params_changed         = [](scuff::id::device) {};
	ui.on_device_ports_changed          = [](scuff::id::device) {};
	ui.on_error                         = [](std::string_view) {};
	ui.on_sbox_crashed                  = [](scuff::id::sandbox, std::string_view) {};
	ui.on_sbox_error                    = [](scuff::id::sandbox, std::string_view) {};
	ui.on_sbox_info                     = [](scuff::id::sandbox, std::string_view) {};
	ui.on_sbox_started                  = [](scuff::id::sandbox) {};
	ui.on_sbox_warning                  = [](scuff::id::sandbox, std::string_view) {};
	return ui;
}

[[nodiscard]] inline
auto make_general_ui() -> scuff::general_ui {
	scuff::general_ui ui;
	ui.on_error           = [](std::string_view) {};
	ui.on_plugfile_broken = [](scuff::id::plugfile) {};
	ui.on_plugfile_scanned = [](scuff::id::plugfile) {};
	ui.on_plugin_broken   = [](scuff::id::plugin) {};
	ui.on_plugin_scanned  = [](scuff::id::plugin) {};
	ui.on_scan_complete   = [] {};
	ui.on_scan_error      = [](std::string_view) {};
	ui.on_scan_started    = [] {};
	ui.on_scan_warning    = [](std::string_view) {};
	return ui;
}

// Make sure the scanner has found the test plugin. This only happens once.
inline
auto ensure_scanned() -> void {
	// The library may have been shut down and started again since the last scan, so ask it.
	if (scuff::find(scuff::ext::id::plugin{GAIN_PLUGIN})) {
		return;
	}
	bool complete = false;
	auto ui = make_general_ui();
	ui.on_scan_complete = [&complete] { complete = true; };
	REQUIRE_NOTHROW(scuff::scan(scan_exe_path(), {}));
	const auto deadline = clock::now() + std::chrono::seconds(60);
	while (!complete && clock::now() < deadline) {
		scuff::ui_update(ui);
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	REQUIRE(complete);
	REQUIRE(bool(scuff::find(scuff::ext::id::plugin{GAIN_PLUGIN})));
}

// Keep calling `fn` until it returns true or the time runs out.
template <typename Fn> [[nodiscard]]
auto wait_until(Fn fn, std::chrono::milliseconds timeout = std::chrono::seconds(10)) -> bool {
	const auto deadline = clock::now() + timeout;
	while (clock::now() < deadline) {
		if (fn()) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	return fn();
}

// A host which drives audio_process() for one group.
struct host {
	scuff::id::group group;
	scuff::audio_config config;
	// What to write to the input of each device, and what comes out of the output of each device (after the last process() call.)
	struct port { scuff::id::device dev; float input = 0.0f; std::vector<float> output; bool has_input = true; };
	std::vector<port> ports;
	std::vector<scuff::input_event> events;
	size_t popped_events = 0;
	explicit host(scuff::id::group group, scuff::audio_config config = {}) : group{group}, config{config} {}
	auto add(scuff::id::device dev, float input) -> void { ports.push_back({dev, input, {}, true}); }
	// A device whose input is not written by the host (because something else, like another device, feeds it.)
	auto add_output_only(scuff::id::device dev) -> void { ports.push_back({dev, 0.0f, {}, false}); }
	auto set_input(scuff::id::device dev, float value) -> void { for (auto& p : ports) { if (p.dev == dev) { p.input = value; } } }
	[[nodiscard]] auto output(scuff::id::device dev) const -> const std::vector<float>& { for (const auto& p : ports) { if (p.dev == dev) { return p.output; } } throw std::runtime_error("no such port"); }
	[[nodiscard]] auto first_output(scuff::id::device dev) const -> float { const auto& o = output(dev); return o.empty() ? 0.0f : o[0]; }
	// Runs one audio cycle. Returns how long it took.
	auto process() -> std::chrono::microseconds {
		scuff::group_process gp;
		gp.group = group;
		for (auto& p : ports) {
			if (p.has_input) {
				scuff::audio_input in;
				in.dev_id     = p.dev;
				in.port_index = 0;
				in.write_to   = [&p, floats = scuff::floats_per_buffer(config)](float* data) { std::fill(data, data + floats, p.input); };
				gp.audio_inputs.push_back(in);
			}
			scuff::audio_output out;
			out.dev_id     = p.dev;
			out.port_index = 0;
			out.read_from  = [&p, floats = scuff::floats_per_buffer(config)](const float* data) { p.output.assign(data, data + floats); };
			gp.audio_outputs.push_back(out);
		}
		gp.input_events.count = [this] { return events.size() - popped_events; };
		gp.input_events.pop   = [this](size_t count, scuff::input_event* buffer) {
			count = std::min(count, events.size() - popped_events);
			std::copy_n(events.begin() + popped_events, count, buffer);
			popped_events += count;
			return count;
		};
		gp.output_events.push = [](const scuff::output_event&) {};
		const auto start = clock::now();
		scuff::audio_process(gp);
		return std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - start);
	}
	// Keep processing audio until `done` returns true. A sandbox needs a little while to confirm that it's active.
	template <typename Done> [[nodiscard]]
	auto process_until(Done done, std::chrono::milliseconds timeout = std::chrono::seconds(10)) -> bool {
		const auto deadline = clock::now() + timeout;
		while (clock::now() < deadline) {
			process();
			if (done()) {
				return true;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return false;
	}
};

[[nodiscard]] inline
auto make_param_event(scuff::id::device dev, size_t param, double value) -> scuff::input_event {
	scuff::events::param_value ev{};
	ev.header.event_type = scuff::events::type::param_value;
	ev.param = param;
	ev.value = value;
	ev.note_id = -1;
	ev.port_index = -1;
	ev.channel = -1;
	ev.key = -1;
	return scuff::input_event{dev, ev};
}

} // test
