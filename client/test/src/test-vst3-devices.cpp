// Tests of VST3 devices: creating them, processing audio through them, their parameters (which the host keeps in sync
// between the processor and the controller), their state, and the restarts which the plugin asks for. They use the
// VST3 test plugin (client/test/plugin/test-vst3-plugin.cpp), whose comments say what it does.

#include "test-utils.hpp"
#include <mutex>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace {

using test::rig;
using test::make_vst3_device;
using test::settles_at;

// The VST3 test plugin's parameters. (By index, which is the controller's order, the same as their IDs.)
static constexpr auto PARAM_GAIN         = scuff::idx::param{0};
static constexpr auto PARAM_STALL_MS     = scuff::idx::param{1};
static constexpr auto PARAM_VIOLATIONS   = scuff::idx::param{2};
static constexpr auto PARAM_PORTS        = scuff::idx::param{4};
static constexpr auto PARAM_CHANNELS     = scuff::idx::param{5};
static constexpr auto PARAM_EXTRA_PARAMS = scuff::idx::param{6};
static constexpr auto PARAM_INSTANCES    = scuff::idx::param{7};
static constexpr auto PARAM_CONNECTED    = scuff::idx::param{10};
static constexpr auto PARAM_UI_VALUE     = scuff::idx::param{11};
static constexpr auto FIXED_PARAMS       = size_t{24};

// The value a VST3 parameter has in scuff: normalized, or for a stepped parameter, the step.
// gain is 0..2, so its normalized value is half of it.
[[nodiscard]] constexpr auto gain_value(double gain) -> double { return gain / 2.0; }

auto set_param(test::host* host, scuff::id::device dev, scuff::idx::param param, double value) -> void {
	host->events.push_back(test::make_param_event(dev, param.value, value));
}

// Sets a parameter of a device which may not be processing (it goes by message.)
auto set_param(scuff::id::device dev, scuff::idx::param param, double value) -> void {
	scuff::push_event(dev, test::make_param_event(dev, param.value, value).event);
}

[[nodiscard]]
auto value_becomes(scuff::id::device dev, scuff::idx::param param, double expected) -> bool {
	return test::wait_until([&] { return scuff::get_value(dev, param) == doctest::Approx(expected); });
}

[[nodiscard]]
auto violations(scuff::id::device dev) -> double {
	return scuff::get_value(dev, PARAM_VIOLATIONS);
}

} // namespace

TEST_CASE("vst3: a device is made, with the controller's parameters, which are normalized") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_vst3_device(sbox)};
	CHECK(static_cast<int>(scuff::get_type(scuff::get_plugin(dev.id()))) == static_cast<int>(scuff::plugin_type::vst3));
	REQUIRE(scuff::get_param_count(dev.id()) == FIXED_PARAMS);
	CHECK(scuff::has_params(dev.id()));
	const auto gain = scuff::get_info(dev.id(), PARAM_GAIN);
	CHECK(gain.name == "gain");
	CHECK(gain.id.value == 0);
	CHECK(gain.min_value == 0.0);
	CHECK(gain.max_value == 1.0);
	CHECK(gain.default_value == doctest::Approx(gain_value(1.0)));
	CHECK(gain.step_count == 0);
	CHECK((gain.flags & scuff::param_is_automatable) != 0);
	CHECK((gain.flags & scuff::param_is_stepped) == 0);
	// A stepped parameter goes from 0 to its step count.
	const auto ports = scuff::get_info(dev.id(), PARAM_PORTS);
	CHECK(ports.name == "ports");
	CHECK(ports.step_count == 1000);
	CHECK(ports.max_value == 1000.0);
	CHECK(ports.default_value == doctest::Approx(1.0));
	CHECK((ports.flags & scuff::param_is_stepped) != 0);
	CHECK((scuff::get_info(dev.id(), PARAM_VIOLATIONS).flags & scuff::param_is_readonly) != 0);
	// The default bus layout: one stereo bus each way.
	const auto port_info = scuff::get_port_info(dev.id());
	CHECK(port_info.audio_input_port_count == 1);
	CHECK(port_info.audio_output_port_count == 1);
	// The host connected the processor and the controller, and gave them a context which can make messages.
	CHECK(scuff::get_value(dev.id(), PARAM_CONNECTED) == 1.0);
	CHECK(scuff::get_value(dev.id(), PARAM_GAIN) == doctest::Approx(gain_value(1.0)));
	CHECK(violations(dev.id()) == 0.0);
}

TEST_CASE("vst3: audio goes through the device, times its gain, and the controller hears about the change") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_vst3_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, dev.id(), 1.0f));
	set_param(&host, dev.id(), PARAM_GAIN, gain_value(0.5));
	CHECK(settles_at(&host, dev.id(), 0.5f));
	// The controller was given the value too (it's what the host asks.)
	CHECK(value_becomes(dev.id(), PARAM_GAIN, gain_value(0.5)));
	set_param(&host, dev.id(), PARAM_GAIN, gain_value(2.0));
	CHECK(settles_at(&host, dev.id(), 2.0f));
	CHECK(value_becomes(dev.id(), PARAM_GAIN, gain_value(2.0)));
	scuff::deactivate(rig.group.id());
	CHECK(violations(dev.id()) == 0.0);
}

TEST_CASE("vst3: a parameter changed while the device is inactive is given to the processor when it's activated") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_vst3_device(sbox)};
	set_param(dev.id(), PARAM_GAIN, gain_value(0.25));
	// The controller has it straight away. The processor can't, until it's activated.
	CHECK(value_becomes(dev.id(), PARAM_GAIN, gain_value(0.25)));
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	CHECK(settles_at(&host, dev.id(), 0.25f));
	// And while it's deactivated again.
	scuff::deactivate(rig.group.id());
	set_param(dev.id(), PARAM_GAIN, gain_value(1.5));
	CHECK(value_becomes(dev.id(), PARAM_GAIN, gain_value(1.5)));
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	CHECK(settles_at(&host, dev.id(), 1.5f));
	scuff::deactivate(rig.group.id());
	CHECK(violations(dev.id()) == 0.0);
}

TEST_CASE("vst3: the processor's output parameter changes reach the controller and the host") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_vst3_device(sbox, test::VST3_STALL_PLUGIN)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, dev.id(), 1.0f));
	// More than 50000 ms makes no sense, so the processor sets it to zero, and says so with an output parameter change.
	set_param(&host, dev.id(), PARAM_STALL_MS, 0.9);
	CHECK(host.process_until([&] {
		return std::ranges::any_of(host.output_events, [&](const scuff::output_event& e) {
			const auto pv = std::get_if<scuff::events::param_value>(&e.event);
			return e.device_id == dev.id() && pv && pv->param == PARAM_STALL_MS.value && pv->value == 0.0;
		});
	}));
	CHECK(value_becomes(dev.id(), PARAM_STALL_MS, 0.0));
	scuff::deactivate(rig.group.id());
	CHECK(violations(dev.id()) == 0.0);
}

TEST_CASE("vst3: the text of a value comes from the controller") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_vst3_device(sbox)};
	const auto text = scuff::get_value_text(dev.id(), PARAM_GAIN, gain_value(1.5));
	CHECK(text.find("1.5") != std::string::npos);
	// A stepped parameter's value is the step. (The plugin writes it with decimals.)
	CHECK(std::stod(scuff::get_value_text(dev.id(), PARAM_PORTS, 7.0)) == 7.0);
	CHECK(std::stod(scuff::get_value_text(dev.id(), PARAM_PORTS, 1000.0)) == 1000.0);
}

TEST_CASE("vst3: a saved state has the processor's and the controller's parts, and loading it restores both") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto a    = scuff::managed_device{make_vst3_device(sbox)};
	set_param(a.id(), PARAM_GAIN, gain_value(0.75));
	// A controller-only setting, which is in the controller's own state.
	set_param(a.id(), PARAM_UI_VALUE, 0.3);
	REQUIRE(value_becomes(a.id(), PARAM_GAIN, gain_value(0.75)));
	REQUIRE(value_becomes(a.id(), PARAM_UI_VALUE, 0.3));
	// The processor is only given the gain when it's activated, and the state is the processor's.
	test::host host{rig.group.id()};
	host.add(a.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, a.id(), 0.75f));
	const auto state = scuff::save(a.id());
	REQUIRE(!state.empty());
	// A .vstpreset.
	CHECK(std::string(reinterpret_cast<const char*>(state.data()), 4) == "VST3");
	const auto b = scuff::managed_device{make_vst3_device(sbox)};
	host.add(b.id(), 1.0f);
	REQUIRE(settles_at(&host, b.id(), 1.0f));
	REQUIRE(scuff::load(b.id(), state).has_value());
	CHECK(settles_at(&host, b.id(), 0.75f));
	CHECK(value_becomes(b.id(), PARAM_GAIN, gain_value(0.75)));
	CHECK(value_becomes(b.id(), PARAM_UI_VALUE, 0.3));
	scuff::deactivate(rig.group.id());
	CHECK(violations(a.id()) == 0.0);
	CHECK(violations(b.id()) == 0.0);
}

TEST_CASE("vst3: a state which isn't a .vstpreset for the plugin isn't loaded") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_vst3_device(sbox)};
	const auto junk = scuff::bytes(100, std::byte{0x42});
	CHECK_FALSE(scuff::load(dev.id(), junk).has_value());
	// One for another plugin (the synth's) isn't for this one.
	const auto synth = scuff::managed_device{make_vst3_device(sbox, test::VST3_SYNTH_PLUGIN)};
	CHECK_FALSE(scuff::load(dev.id(), scuff::save(synth.id())).has_value());
	CHECK(violations(dev.id()) == 0.0);
}

TEST_CASE("vst3: a parameter change which hasn't reached the processor yet doesn't undo a state loaded after it") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto a    = scuff::managed_device{make_vst3_device(sbox)};
	const auto b    = scuff::managed_device{make_vst3_device(sbox)};
	set_param(a.id(), PARAM_GAIN, gain_value(0.75));
	REQUIRE(value_becomes(a.id(), PARAM_GAIN, gain_value(0.75)));
	test::host host{rig.group.id()};
	host.add(a.id(), 1.0f);
	host.add(b.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, a.id(), 0.75f));
	const auto state = scuff::save(a.id());
	scuff::deactivate(rig.group.id());
	// The processor can't be given this until it's activated.
	set_param(b.id(), PARAM_GAIN, gain_value(0.25));
	REQUIRE(value_becomes(b.id(), PARAM_GAIN, gain_value(0.25)));
	REQUIRE(scuff::load(b.id(), state).has_value());
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	// The processor and the controller agree, on what was loaded.
	CHECK(settles_at(&host, b.id(), 0.75f));
	CHECK(value_becomes(b.id(), PARAM_GAIN, gain_value(0.75)));
	scuff::deactivate(rig.group.id());
	CHECK(violations(b.id()) == 0.0);
}

// PresetFile::loadPreset gives the processor its state first, then the controller. If the controller fails, the processor
// has the new state, and the changes which were on their way to it from before the load mustn't undo part of it. The
// client is sent what the plugin has now (an autosave), because its saved state is no longer what the plugin has.
TEST_CASE("vst3: a state which only the processor takes is still what the plugin has afterwards") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto a    = scuff::managed_device{make_vst3_device(sbox)};
	set_param(a.id(), PARAM_GAIN, gain_value(0.75));
	set_param(a.id(), PARAM_UI_VALUE, 0.3);
	REQUIRE(value_becomes(a.id(), PARAM_GAIN, gain_value(0.75)));
	REQUIRE(value_becomes(a.id(), PARAM_UI_VALUE, 0.3));
	test::host host{rig.group.id()};
	host.add(a.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, a.id(), 0.75f));
	const auto state = scuff::save(a.id());
	scuff::deactivate(rig.group.id());
	// The sandbox has to be started with the variable set.
	test::set_env("SCUFF_TEST_PLUGIN_REJECT_CONTROLLER_STATE", "1");
	const auto other_sbox = rig.add_sandbox();
	const auto b          = scuff::managed_device{make_vst3_device(other_sbox)};
	test::set_env("SCUFF_TEST_PLUGIN_REJECT_CONTROLLER_STATE", nullptr);
	host.add(b.id(), 1.0f);
	std::mutex autosaves_mutex;
	auto autosaves = std::vector<scuff::bytes>{};
	scuff::set_autosave_interval(b.id(), std::chrono::milliseconds{0});
	scuff::set_autosave_callback(b.id(), [&](const scuff::bytes& bytes) { const auto lock = std::lock_guard{autosaves_mutex}; autosaves.push_back(bytes); });
	// The processor can't be given this until it's activated, so it's still on its way when the state is loaded.
	set_param(b.id(), PARAM_GAIN, gain_value(0.25));
	REQUIRE(value_becomes(b.id(), PARAM_GAIN, gain_value(0.25)));
	CHECK_FALSE(scuff::load(b.id(), state).has_value());
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	// The processor and the controller agree, on the state's gain. (The controller had the processor's state.)
	CHECK(settles_at(&host, b.id(), 0.75f));
	CHECK(value_becomes(b.id(), PARAM_GAIN, gain_value(0.75)));
	// The client was sent what the plugin has: a state with that gain in it, which loads into another device.
	const auto ui = test::make_group_ui();
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); const auto lock = std::lock_guard{autosaves_mutex}; return !autosaves.empty(); }));
	const auto saved = [&] { const auto lock = std::lock_guard{autosaves_mutex}; return autosaves.back(); }();
	const auto c = scuff::managed_device{make_vst3_device(sbox)};
	REQUIRE(scuff::load(c.id(), saved).has_value());
	CHECK(value_becomes(c.id(), PARAM_GAIN, gain_value(0.75)));
	scuff::deactivate(rig.group.id());
	CHECK(violations(b.id()) == 0.0);
}

TEST_CASE("vst3: however many parameter changes there are, the controller ends up with the latest value of each") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_vst3_device(sbox)};
	constexpr auto EXTRA = size_t{64};
	set_param(dev.id(), PARAM_EXTRA_PARAMS, double(EXTRA));
	REQUIRE(test::wait_until([&] { return scuff::get_param_count(dev.id()) == FIXED_PARAMS + EXTRA; }));
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, dev.id(), 1.0f));
	// Many more changes than the sandbox's main loop can see one at a time.
	constexpr auto CYCLES = 200;
	const auto value = [](int cycle, size_t i) { return double((cycle * 7 + int(i) * 13) % 1000) / 1000.0; };
	for (int c = 0; c < CYCLES; c++) {
		for (size_t i = 0; i < EXTRA; i++) {
			set_param(&host, dev.id(), scuff::idx::param{FIXED_PARAMS + i}, 1.0 - value(c, i));
			set_param(&host, dev.id(), scuff::idx::param{FIXED_PARAMS + i}, value(c, i));
		}
		host.process();
	}
	const auto all_latest = [&] {
		for (size_t i = 0; i < EXTRA; i++) {
			if (scuff::get_value(dev.id(), scuff::idx::param{FIXED_PARAMS + i}) != doctest::Approx(value(CYCLES - 1, i))) {
				return false;
			}
		}
		return true;
	};
	CHECK(test::wait_until(all_latest));
	scuff::deactivate(rig.group.id());
	CHECK(violations(dev.id()) == 0.0);
}

TEST_CASE("vst3: when the plugin changes its buses, it's restarted and the host is told about its new ports") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_vst3_device(sbox)};
	int ports_changed = 0;
	auto ui = test::make_group_ui();
	ui.on_device_ports_changed = [&](scuff::id::device d) { if (d == dev.id()) { ports_changed++; } };
	const auto has_ports = [&](size_t count) {
		scuff::ui_update(rig.group.id(), ui);
		const auto info = scuff::get_port_info(dev.id());
		return info.audio_input_port_count == count && info.audio_output_port_count == count;
	};
	SUBCASE("while it's inactive") {
		set_param(dev.id(), PARAM_PORTS, 3.0);
		CHECK(test::wait_until([&] { return has_ports(3); }));
		CHECK(ports_changed > 0);
	}
	SUBCASE("while it's active, and every port carries audio afterwards") {
		test::host host{rig.group.id()};
		host.add(dev.id(), 1.0f);
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		REQUIRE(settles_at(&host, dev.id(), 1.0f));
		set_param(&host, dev.id(), PARAM_PORTS, 2.0);
		CHECK(host.process_until([&] { return has_ports(2); }));
		host.add(dev.id(), 1.0f, 1);
		set_param(&host, dev.id(), PARAM_GAIN, gain_value(0.5));
		CHECK(settles_at(&host, dev.id(), 0.5f, 0));
		CHECK(settles_at(&host, dev.id(), 0.5f, 1));
		scuff::deactivate(rig.group.id());
	}
	CHECK(violations(dev.id()) == 0.0);
}

TEST_CASE("vst3: a plugin whose buses start out mono is asked for the group's channel count") {
	rig rig;
	test::set_env("SCUFF_TEST_PLUGIN_MONO", "1");
	const auto sbox = rig.add_sandbox();
	test::set_env("SCUFF_TEST_PLUGIN_MONO", nullptr);
	const auto dev = scuff::managed_device{make_vst3_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_param(&host, dev.id(), PARAM_GAIN, gain_value(0.5));
	REQUIRE(settles_at(&host, dev.id(), 0.5f));
	// Both channels (the group's are stereo), not just the left.
	const auto& out = host.output(dev.id());
	REQUIRE(out.size() == size_t(host.config.vector_size) * 2);
	CHECK(out[host.config.vector_size] == doctest::Approx(0.5f));
	// If it insists on mono (this is channels = 1) then it gets a mix, and both channels get its output.
	set_param(&host, dev.id(), PARAM_CHANNELS, 0.0);
	host.set_right_input(dev.id(), 3.0f);
	CHECK(settles_at(&host, dev.id(), 1.0f));
	scuff::deactivate(rig.group.id());
	CHECK(violations(dev.id()) == 0.0);
}

TEST_CASE("vst3: when the plugin changes its parameter list, the host is told about the new one") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_vst3_device(sbox)};
	int params_changed = 0;
	auto ui = test::make_group_ui();
	ui.on_device_params_changed = [&](scuff::id::device d) { if (d == dev.id()) { params_changed++; } };
	set_param(dev.id(), PARAM_EXTRA_PARAMS, 3.0);
	CHECK(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return scuff::get_param_count(dev.id()) == FIXED_PARAMS + 3; }));
	CHECK(params_changed > 0);
	const auto extra = scuff::get_info(dev.id(), scuff::idx::param{FIXED_PARAMS + 2});
	CHECK(extra.name == "extra 2");
	CHECK(extra.id.value == 102);
	// Each one's default is its number, out of 1000.
	CHECK(scuff::get_value(dev.id(), scuff::idx::param{FIXED_PARAMS + 2}) == doctest::Approx(2.0 / 1000.0));
	CHECK(violations(dev.id()) == 0.0);
}

TEST_CASE("vst3: devices made from the same module share it, and every processor is let go of") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	auto a = scuff::managed_device{make_vst3_device(sbox)};
	// 'instances' is the number of processors alive in the sandbox, / 1e9.
	CHECK(scuff::get_value(a.id(), PARAM_INSTANCES) == doctest::Approx(1e-9));
	{
		const auto b = scuff::managed_device{make_vst3_device(sbox, test::VST3_STALL_PLUGIN)};
		const auto c = scuff::managed_device{make_vst3_device(sbox, test::VST3_SYNTH_PLUGIN)};
		CHECK(scuff::get_value(a.id(), PARAM_INSTANCES) == doctest::Approx(3e-9));
	}
	CHECK(value_becomes(a.id(), PARAM_INSTANCES, 1e-9));
	// The module was kept loaded while 'a' was still using it, so a new device from it still works.
	const auto d = scuff::managed_device{make_vst3_device(sbox)};
	CHECK(scuff::get_value(d.id(), PARAM_INSTANCES) == doctest::Approx(2e-9));
	CHECK(violations(a.id()) == 0.0);
	CHECK(violations(d.id()) == 0.0);
}

namespace {

static constexpr auto PARAM_EDITOR  = scuff::idx::param{12};
static constexpr auto PARAM_RELOAD  = scuff::idx::param{19};
static constexpr auto PARAM_CREATED = scuff::idx::param{20};

// How many processors have been made in the sandbox, ever.
[[nodiscard]]
auto created(scuff::id::device dev) -> int {
	return int(std::lround(scuff::get_value(dev, PARAM_CREATED) * 1e9));
}

} // namespace

TEST_CASE("vst3: when the plugin asks to be reloaded, it's made again, with the state it had") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_vst3_device(sbox)};
	set_param(dev.id(), PARAM_GAIN, gain_value(1.5));
	set_param(dev.id(), PARAM_UI_VALUE, 0.25);
	REQUIRE(value_becomes(dev.id(), PARAM_GAIN, gain_value(1.5)));
	REQUIRE(value_becomes(dev.id(), PARAM_UI_VALUE, 0.25));
	const auto before = created(dev.id());
	set_param(dev.id(), PARAM_RELOAD, 1.0);
	// A new processor was made, and the old one was let go of.
	CHECK(test::wait_until([&] { return created(dev.id()) == before + 1; }));
	CHECK(value_becomes(dev.id(), PARAM_INSTANCES, 1e-9));
	// Both parts of its state came with it.
	CHECK(scuff::get_value(dev.id(), PARAM_GAIN) == doctest::Approx(gain_value(1.5)));
	CHECK(scuff::get_value(dev.id(), PARAM_UI_VALUE) == doctest::Approx(0.25));
	// (The new plugin doesn't have the old one's request.)
	CHECK(scuff::get_value(dev.id(), PARAM_RELOAD) == 0.0);
	CHECK(scuff::get_param_count(dev.id()) == FIXED_PARAMS);
	CHECK(violations(dev.id()) == 0.0);
}

TEST_CASE("vst3: a device which is reloaded while it's running carries on running") {
	// The old processor can't be asked anything once it's gone, so it writes how many rules were broken to a file when
	// it's terminated. (Which also shows that it was terminated, not just let go of.)
	const auto log = std::filesystem::temp_directory_path() / std::format("scuff-test-vst3-reload-{}.txt", scuff::os::get_process_id());
	std::filesystem::remove(log);
	struct cleanup {
		std::filesystem::path log;
		~cleanup() {
			std::error_code ec;
			std::filesystem::remove(log, ec);
		}
	} cleanup{log};
	const auto lines = [&log] {
		std::vector<std::string> out;
		std::ifstream file{log};
		for (std::string line; std::getline(file, line);) { out.push_back(line); }
		return out;
	};
	{
		// (After the rig is made: the plugins may be scanned then, and the scanner terminates processors too.)
		rig rig;
		test::set_env("SCUFF_TEST_PLUGIN_VIOLATION_LOG", log.string().c_str());
		const auto sbox = rig.add_sandbox();
		test::set_env("SCUFF_TEST_PLUGIN_VIOLATION_LOG", nullptr);
		const auto dev  = scuff::managed_device{make_vst3_device(sbox)};
		test::host host{rig.group.id()};
		host.add(dev.id(), 1.0f);
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		set_param(&host, dev.id(), PARAM_GAIN, gain_value(1.5));
		REQUIRE(settles_at(&host, dev.id(), 1.5f));
		const auto before = created(dev.id());
		set_param(&host, dev.id(), PARAM_RELOAD, 1.0);
		CHECK(host.process_until([&] { return created(dev.id()) == before + 1; }));
		CHECK(host.process_until([&] { return lines() == std::vector<std::string>{"0"}; }));
		// The new processor has the gain, and is processing.
		CHECK(settles_at(&host, dev.id(), 1.5f));
		set_param(&host, dev.id(), PARAM_GAIN, gain_value(0.5));
		CHECK(settles_at(&host, dev.id(), 0.5f));
		CHECK(value_becomes(dev.id(), PARAM_INSTANCES, 1e-9));
		scuff::deactivate(rig.group.id());
		CHECK(violations(dev.id()) == 0.0);
	}
	// The new processor was terminated too, when the device went. (Then the file can be removed: nothing else writes to it.)
	CHECK(test::wait_until([&] { return lines() == std::vector<std::string>{"0", "0"}; }));
}

TEST_CASE("vst3: a device whose plugin can't save its state isn't reloaded, and carries on as it was") {
	rig rig;
	test::set_env("SCUFF_TEST_PLUGIN_REJECT_SAVE", "1");
	const auto sbox = rig.add_sandbox();
	test::set_env("SCUFF_TEST_PLUGIN_REJECT_SAVE", nullptr);
	const auto dev = scuff::managed_device{make_vst3_device(sbox)};
	auto errors = std::vector<std::string>{};
	auto ui     = test::make_group_ui();
	ui.on_sbox_error = [&](scuff::id::sandbox, std::string_view error) { errors.emplace_back(error); };
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_param(&host, dev.id(), PARAM_GAIN, gain_value(1.5));
	REQUIRE(settles_at(&host, dev.id(), 1.5f));
	const auto before = created(dev.id());
	set_param(&host, dev.id(), PARAM_RELOAD, 1.0);
	CHECK(host.process_until([&] {
		scuff::ui_update(rig.group.id(), ui);
		return std::ranges::any_of(errors, [](const std::string& e) { return e.find("couldn't save its state") != std::string::npos; });
	}));
	// It's the same plugin, still running, with its gain.
	CHECK(created(dev.id()) == before);
	CHECK(settles_at(&host, dev.id(), 1.5f));
	set_param(&host, dev.id(), PARAM_GAIN, gain_value(0.5));
	CHECK(settles_at(&host, dev.id(), 0.5f));
	scuff::deactivate(rig.group.id());
	CHECK(violations(dev.id()) == 0.0);
}

TEST_CASE("vst3: a device erased while the audio thread is stuck is destroyed when it gets going again") {
	// A processor writes a line to this file when it's terminated (see the reload test above.)
	const auto log = std::filesystem::temp_directory_path() / std::format("scuff-test-vst3-stuck-erase-{}.txt", scuff::os::get_process_id());
	std::filesystem::remove(log);
	struct cleanup {
		std::filesystem::path log;
		~cleanup() {
			std::error_code ec;
			std::filesystem::remove(log, ec);
		}
	} cleanup{log};
	const auto terminated = [&log] {
		std::vector<std::string> out;
		std::ifstream file{log};
		for (std::string line; std::getline(file, line);) { out.push_back(line); }
		return out;
	};
	// (After the rig is made: the plugins may be scanned then, and the scanner terminates processors too.)
	rig rig;
	test::set_env("SCUFF_TEST_PLUGIN_VIOLATION_LOG", log.string().c_str());
	const auto sbox  = rig.add_sandbox();
	test::set_env("SCUFF_TEST_PLUGIN_VIOLATION_LOG", nullptr);
	const auto stall = scuff::managed_device{make_vst3_device(sbox, test::VST3_STALL_PLUGIN)};
	auto gain        = std::optional<scuff::managed_device>{make_vst3_device(sbox)};
	auto warnings    = std::vector<std::string>{};
	auto ui          = test::make_group_ui();
	ui.on_sbox_warning = [&](scuff::id::sandbox, std::string_view text) { warnings.emplace_back(text); };
	test::host host{rig.group.id()};
	host.add(stall.id(), 1.0f);
	host.add(gain->id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, gain->id(), 1.0f));
	// The stall plugin's process() takes 12 seconds, from this cycle on. (No more cycles are run.)
	set_param(&host, stall.id(), PARAM_STALL_MS, 12000.0 / 100000.0);
	host.process();
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	gain.reset();
	// The sandbox gives up waiting for the audio thread, and says so. The plugin can't be destroyed yet.
	CHECK(test::wait_until([&] {
		scuff::ui_update(rig.group.id(), ui);
		return std::ranges::any_of(warnings, [](const std::string& w) { return w.find("will be destroyed when it gets going again") != std::string::npos; });
	}, std::chrono::seconds(20)));
	CHECK(terminated().empty());
	// Once the cycle is over, it's taken down properly (terminated), without breaking any rules.
	CHECK(test::wait_until([&] { return terminated() == std::vector<std::string>{"0"}; }, std::chrono::seconds(20)));
	CHECK(violations(stall.id()) == 0.0);
}

TEST_CASE("vst3: a device whose editor is open when it's reloaded has it opened again") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_vst3_device(sbox, test::VST3_SYNTH_PLUGIN)};
	auto ui = test::make_group_ui();
	int shown = 0, hidden = 0;
	ui.on_device_editor_visible_changed = [&](scuff::id::device id, bool visible, int64_t) {
		if (id == dev.id()) { (visible ? shown : hidden)++; }
	};
	scuff::gui_show(dev.id());
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return shown == 1 && scuff::get_value(dev.id(), PARAM_EDITOR) == 1.0; }));
	const auto before = created(dev.id());
	set_param(dev.id(), PARAM_RELOAD, 1.0);
	// It was closed (the old plugin's editor), and opened again (the new one's.)
	CHECK(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return created(dev.id()) == before + 1 && hidden == 1 && shown == 2; }));
	CHECK(test::wait_until([&] { return scuff::get_value(dev.id(), PARAM_EDITOR) == 1.0; }));
	CHECK(violations(dev.id()) == 0.0);
}
