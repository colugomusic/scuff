// Tests of VST3 devices: creating them, processing audio through them, their parameters (which the host keeps in sync
// between the processor and the controller), their state, and the restarts which the plugin asks for. They use the
// VST3 test plugin (client/test/plugin/test-vst3-plugin.cpp), whose comments say what it does.

#include "test-utils.hpp"
#include <string>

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
static constexpr auto FIXED_PARAMS       = size_t{12};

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
