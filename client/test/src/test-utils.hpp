#pragma once

#include "common-os.hpp"
#include "doctest.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <optional>
#include <scuff/client.hpp>
#include <scuff/device-state.hpp>
#include <scuff/managed.hpp>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace test {

auto sbox_exe_path() -> std::filesystem::path;
auto scan_exe_path() -> std::filesystem::path;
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
	ui.on_device_latency_changed        = [](scuff::id::device) {};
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
	ui.on_scan_complete   = [](bool) {};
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
	ui.on_scan_complete = [&complete](bool) { complete = true; };
	REQUIRE_NOTHROW(scuff::scan(scan_exe_path(), {}));
	const auto deadline = clock::now() + std::chrono::seconds(60);
	while (!complete && clock::now() < deadline) {
		scuff::ui_update(ui);
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	REQUIRE(complete);
	REQUIRE(bool(scuff::find(scuff::ext::id::plugin{GAIN_PLUGIN})));
}

// The VST3 test plugins (client/test/plugin/test-vst3-plugin.cpp.) Their IDs are their processors' class IDs.
static constexpr auto VST3_GAIN_PLUGIN  = "5C0FF0017E5700000000000000000001";
static constexpr auto VST3_STALL_PLUGIN = "5C0FF0017E5700000000000000000003";
static constexpr auto VST3_SYNTH_PLUGIN = "5C0FF0017E5700000000000000000005";

// Make sure the scanner has found the VST3 test plugins, in the place they're built. VST3 has no environment variable
// like CLAP_PATH, so they're found through the scan's additional search paths. (Another test may have scanned without
// them, or found a copy of them somewhere else, so this checks where the one it would use is.)
// Scans the test VST3 plugins (again, if they've been scanned already), and waits for it to finish.
inline
auto scan_vst3() -> void {
	bool complete = false;
	auto ui = make_general_ui();
	ui.on_scan_complete = [&complete](bool) { complete = true; };
	REQUIRE_NOTHROW(scuff::scan(scan_exe_path(), {}, {TEST_VST3_PLUGIN_DIR}));
	const auto deadline = clock::now() + std::chrono::seconds(60);
	while (!complete && clock::now() < deadline) {
		scuff::ui_update(ui);
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	REQUIRE(complete);
}

inline
auto ensure_vst3_scanned() -> void {
	ensure_scanned();
	const auto bundle = std::filesystem::path{TEST_VST3_PLUGIN_DIR} / "scuff-test.vst3";
	const auto is_ready = [&bundle] {
		const auto plugin = scuff::find(scuff::ext::id::plugin{VST3_GAIN_PLUGIN});
		return plugin && scuff::get_error(plugin).empty() && scuff::get_path(scuff::get_plugfile(plugin)) == bundle;
	};
	if (is_ready()) {
		return;
	}
	scan_vst3();
	REQUIRE(is_ready());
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
	struct port { scuff::id::device dev; float input = 0.0f; std::vector<float> output; bool has_input = true; size_t index = 0; std::optional<float> right = {}; };
	std::vector<port> ports;
	std::vector<scuff::input_event> events;
	size_t popped_events = 0;
	// The events which came out of the devices.
	std::vector<scuff::output_event> output_events;
	explicit host(scuff::id::group group, scuff::audio_config config = {}) : group{group}, config{config} {}
	auto add(scuff::id::device dev, float input, size_t index = 0) -> void { ports.push_back({dev, input, {}, true, index}); }
	// A device whose input is not written by the host (because something else, like another device, feeds it.)
	auto add_output_only(scuff::id::device dev, size_t index = 0) -> void { ports.push_back({dev, 0.0f, {}, false, index}); }
	// A different input for every channel after the first.
	auto set_right_input(scuff::id::device dev, float value) -> void { for (auto& p : ports) { if (p.dev == dev) { p.right = value; } } }
	auto set_input(scuff::id::device dev, float value) -> void { for (auto& p : ports) { if (p.dev == dev) { p.input = value; } } }
	[[nodiscard]] auto output(scuff::id::device dev, size_t index = 0) const -> const std::vector<float>& { for (const auto& p : ports) { if (p.dev == dev && p.index == index) { return p.output; } } throw std::runtime_error("no such port"); }
	[[nodiscard]] auto first_output(scuff::id::device dev, size_t index = 0) const -> float { const auto& o = output(dev, index); return o.empty() ? 0.0f : o[0]; }
	[[nodiscard]]
	auto make_process() -> scuff::group_process {
		scuff::group_process gp;
		gp.group = group;
		for (auto& p : ports) {
			if (p.has_input) {
				scuff::audio_input in;
				in.dev_id     = p.dev;
				in.port_index = p.index;
				in.write_to   = [&p, frames = config.vector_size, floats = scuff::floats_per_buffer(config)](float* data) {
					std::fill(data, data + frames, p.input);
					std::fill(data + frames, data + floats, p.right.value_or(p.input));
				};
				gp.audio_inputs.push_back(in);
			}
			scuff::audio_output out;
			out.dev_id     = p.dev;
			out.port_index = p.index;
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
		gp.output_events.push = [this](const scuff::output_event& event) { output_events.push_back(event); };
		return gp;
	}
	// Runs one audio cycle. Returns how long it took.
	auto process() -> std::chrono::microseconds {
		const auto gp    = make_process();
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

// Runs one audio cycle of every host's group, all at the same time. Returns how long it took.
inline
auto process_together(std::span<test::host> hosts) -> std::chrono::microseconds {
	std::vector<scuff::group_process> processes;
	for (auto& host : hosts) { processes.push_back(host.make_process()); }
	const auto start = clock::now();
	scuff::audio_process(processes);
	return std::chrono::duration_cast<std::chrono::microseconds>(clock::now() - start);
}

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

// A group, some sandboxes in it, and a handle to each so they're cleaned up at the end of the test.
struct rig {
	scuff::managed_group group;
	std::vector<scuff::managed_sandbox> sboxes;
	explicit rig(scuff::audio_config config = {}, void* parent_window = nullptr) {
		ensure_scanned();
		group = scuff::managed_group{scuff::create_group(parent_window, config)};
	}
	auto add_sandbox() -> scuff::id::sandbox {
		sboxes.emplace_back(scuff::create_sandbox(group.id(), sbox_exe_path()));
		return sboxes.back().id();
	}
};

[[nodiscard]] inline
auto make_device(scuff::id::sandbox sbox, const char* ext_id = GAIN_PLUGIN) -> scuff::id::device {
	const auto result = scuff::create_device(sbox, scuff::plugin_type::clap, scuff::ext::id::plugin{ext_id});
	INFO("Device error: ", std::string{scuff::get_error(scuff::device_id(result))}, " (request error ", int(result ? -1 : int(result.error().error)), ")");
	REQUIRE(result.has_value());
	return scuff::device_id(result);
}

[[nodiscard]] inline
auto make_vst3_device(scuff::id::sandbox sbox, const char* ext_id = VST3_GAIN_PLUGIN) -> scuff::id::device {
	ensure_vst3_scanned();
	const auto result = scuff::create_device(sbox, scuff::plugin_type::vst3, scuff::ext::id::plugin{ext_id});
	INFO("Device error: ", std::string{scuff::get_error(scuff::device_id(result))}, " (request error ", int(result ? -1 : int(result.error().error)), ")");
	REQUIRE(result.has_value());
	return scuff::device_id(result);
}

inline
auto set_gain(host* host, scuff::id::device dev, double gain) -> void {
	host->events.push_back(make_param_event(dev, 0, gain));
}

// Wait for a group's sandboxes to be running audio and for the output of the device to be what we expect.
[[nodiscard]] inline
auto settles_at(host* host, scuff::id::device dev, float expected, size_t port = 0) -> bool {
	return host->process_until([&] {
		const auto& out = host->output(dev, port);
		return !out.empty() && std::all_of(out.begin(), out.end(), [expected](float f) { return f == doctest::Approx(expected); });
	});
}

// Sets (or, given nullptr, removes) an environment variable. Sandboxes which are started after this inherit it.
inline
auto set_env(const char* name, const char* value) -> void {
	scuff::os::set_env(name, value);
}

// Kills every sandbox process which this test process started, the way a crash would. Only processes which are named
// scuff-sbox are matched, not everything which mentions it on its command line (which would include a shell that's
// running these tests), and only our own children, not any other program's sandboxes.
inline
auto kill_all_sandboxes() -> void {
	scuff::os::kill_child_processes_named("scuff-sbox");
}

// Restarts the sandbox, and waits for its devices to be created again.
inline
auto restart_and_wait(const rig& rig, scuff::id::sandbox sbox, int device_count) -> void {
	int late_created = 0;
	auto ui = make_group_ui();
	ui.on_device_late_create = [&](scuff::create_device_result r) { if (r.has_value()) { late_created++; } };
	REQUIRE_NOTHROW(scuff::restart(sbox, sbox_exe_path()));
	REQUIRE(wait_until([&] { scuff::ui_update(rig.group.id(), ui); return late_created == device_count; }, std::chrono::seconds(20)));
}

} // test
