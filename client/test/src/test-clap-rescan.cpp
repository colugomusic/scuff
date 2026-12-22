// Tests for plugins which change their audio ports or their parameters after they're created.
// The test plugin's 'ports', 'channels' and 'extra_params' parameters make it do that (see client/test/plugin.)

#include "test-utils.hpp"
#include <algorithm>
#include <span>
#include <string>
#include <utility>

namespace {

using test::rig;
using test::make_device;
using test::set_gain;
using test::settles_at;

static constexpr auto PARAM_VIOLATIONS   = scuff::idx::param{2};
static constexpr auto PARAM_PORTS        = scuff::idx::param{4};
static constexpr auto PARAM_CHANNELS     = scuff::idx::param{5};
static constexpr auto PARAM_EXTRA_PARAMS = scuff::idx::param{6};
// How many parameters the test plugin has before any extra ones.
static constexpr auto FIXED_PARAMS = size_t{16};
// The first extra parameter's ID.
static constexpr auto EXTRA_PARAM_ID = uint32_t{100};

// Sets a parameter outside of audio processing (so while the plugin isn't active, the sandbox gives it to the
// plugin on its main thread.)
auto set_param(scuff::id::device dev, scuff::idx::param param, double value) -> void {
	scuff::push_event(dev, test::make_param_event(dev, param.value, value).event);
}

// Sets a parameter in the next audio cycle (so the plugin gets it on the audio thread.)
auto set_param(test::host* host, scuff::id::device dev, scuff::idx::param param, double value) -> void {
	host->events.push_back(test::make_param_event(dev, param.value, value));
}

[[nodiscard]]
auto has_ports(scuff::id::device dev, size_t count) -> bool {
	const auto info = scuff::get_port_info(dev);
	return info.audio_input_port_count == count && info.audio_output_port_count == count;
}

// One channel of what came out of an output port.
[[nodiscard]]
auto channel(const test::host& host, scuff::id::device dev, size_t channel, size_t port = 0) -> std::span<const float> {
	const auto& out = host.output(dev, port);
	const auto size = size_t(host.config.vector_size);
	if (out.size() < (channel + 1) * size) {
		return {};
	}
	return std::span{out}.subspan(channel * size, size);
}

[[nodiscard]]
auto all_equal(std::span<const float> values, float expected) -> bool {
	return !values.empty() && std::ranges::all_of(values, [expected](float f) { return f == doctest::Approx(expected); });
}

// Counts the times the host was told that a device's ports or parameters changed, and keeps the warnings.
struct changes {
	scuff::id::device dev;
	int ports  = 0;
	int params = 0;
	// The parameters the plugin asked the host to clear (on_device_param_cleared), and with which flags.
	std::vector<std::pair<uint32_t, uint32_t>> cleared;
	std::vector<std::string> warnings;
	scuff::group_ui ui = test::make_group_ui();
	explicit changes(scuff::id::device dev) : dev{dev} {
		ui.on_device_ports_changed  = [this](scuff::id::device d) { if (d == this->dev) { ports++; } };
		ui.on_device_params_changed = [this](scuff::id::device d) { if (d == this->dev) { params++; } };
		ui.on_device_param_cleared  = [this](scuff::id::device d, scuff::ext::id::param p, uint32_t flags) { if (d == this->dev) { cleared.emplace_back(p.value, flags); } };
		ui.on_sbox_warning          = [this](scuff::id::sandbox, std::string_view text) { warnings.emplace_back(text); };
	}
	auto update(scuff::id::group group) -> void { scuff::ui_update(group, ui); }
	[[nodiscard]] auto warned(std::string_view part) const -> bool {
		return std::ranges::any_of(warnings, [part](const std::string& w) { return w.find(part) != std::string::npos; });
	}
};

auto check_no_violations(scuff::id::device dev) -> void {
	CHECK(scuff::get_value(dev, PARAM_VIOLATIONS) == 0.0);
}

} // namespace

TEST_CASE("a plugin which isn't active can change its audio ports") {
	rig rig;
	const auto sbox  = rig.add_sandbox();
	const auto dev   = scuff::managed_device{make_device(sbox)};
	const auto other = scuff::managed_device{make_device(sbox)};
	changes changes{dev.id()};
	set_param(dev.id(), PARAM_PORTS, 3);
	REQUIRE(test::wait_until([&] { changes.update(rig.group.id()); return has_ports(dev.id(), 3) && changes.ports > 0; }));
	// The new ports can be connected to, and they carry audio.
	CHECK_NOTHROW(scuff::connect(other.id(), 0, dev.id(), 2));
	CHECK_NOTHROW(scuff::disconnect(other.id(), 0, dev.id(), 2));
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f, 0);
	host.add(dev.id(), 2.0f, 1);
	host.add(dev.id(), 3.0f, 2);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, dev.id(), 0.5);
	CHECK(settles_at(&host, dev.id(), 0.5f, 0));
	CHECK(settles_at(&host, dev.id(), 1.0f, 1));
	CHECK(settles_at(&host, dev.id(), 1.5f, 2));
	// Fewer ports.
	scuff::deactivate(rig.group.id());
	set_param(dev.id(), PARAM_PORTS, 1);
	REQUIRE(test::wait_until([&] { return has_ports(dev.id(), 1); }));
	CHECK_THROWS(scuff::connect(other.id(), 0, dev.id(), 2));
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	CHECK(settles_at(&host, dev.id(), 0.5f, 0));
	// The host still writes to and reads from the ports which have gone. It just gets silence.
	CHECK(settles_at(&host, dev.id(), 0.0f, 1));
	CHECK(settles_at(&host, dev.id(), 0.0f, 2));
	check_no_violations(dev.id());
}

TEST_CASE("an active plugin changes its audio ports by asking to be restarted") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f, 0);
	host.add(dev.id(), 2.0f, 1);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, dev.id(), 1.0f, 0));
	// The plugin gets this on the audio thread, asks to be restarted, and changes its ports while it's deactivated.
	set_param(&host, dev.id(), PARAM_PORTS, 2);
	REQUIRE(host.process_until([&] { return has_ports(dev.id(), 2); }));
	CHECK(settles_at(&host, dev.id(), 1.0f, 0));
	CHECK(settles_at(&host, dev.id(), 2.0f, 1));
	set_gain(&host, dev.id(), 0.5);
	CHECK(settles_at(&host, dev.id(), 1.0f, 1));
	check_no_violations(dev.id());
}

TEST_CASE("a plugin which has more audio ports than there is room for gets as many as fit") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	changes changes{dev.id()};
	set_param(dev.id(), PARAM_PORTS, scuff::MAX_AUDIO_PORTS + 4);
	REQUIRE(test::wait_until([&] { changes.update(rig.group.id()); return has_ports(dev.id(), scuff::MAX_AUDIO_PORTS) && changes.warned("audio ports"); }));
	// The last one that fits works.
	const auto last = size_t(scuff::MAX_AUDIO_PORTS - 1);
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f, last);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, dev.id(), 0.25);
	CHECK(settles_at(&host, dev.id(), 0.25f, last));
	CHECK(scuff::is_running(sbox));
	check_no_violations(dev.id());
}

TEST_CASE("a plugin which rescans its audio ports while it's active is refused") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	changes changes{dev.id()};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, dev.id(), 1.0f));
	// Negative means "break the rules".
	set_param(&host, dev.id(), PARAM_PORTS, -2);
	REQUIRE(host.process_until([&] { changes.update(rig.group.id()); return changes.warned("while it is still active"); }));
	// Nothing changed, and nothing broke.
	CHECK(has_ports(dev.id(), 1));
	set_gain(&host, dev.id(), 0.5);
	CHECK(settles_at(&host, dev.id(), 0.5f));
	CHECK(scuff::is_running(sbox));
}

TEST_CASE("a plugin can change how many channels its ports have") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	REQUIRE(host.config.channel_count == 2);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, dev.id(), 0.5);
	REQUIRE(host.process_until([&] { return all_equal(channel(host, dev.id(), 0), 0.5f) && all_equal(channel(host, dev.id(), 1), 0.5f); }));
	SUBCASE("fewer than the host's buffers have") {
		scuff::deactivate(rig.group.id());
		set_param(dev.id(), PARAM_CHANNELS, 1);
		// The plugin asks the host to rescan in the same breath as it changes, so when it says so, the host knows.
		// (Waiting for on_device_ports_changed isn't enough: the host is told about the ports on deactivation too.)
		REQUIRE(test::wait_until([&] { return scuff::get_value(dev.id(), PARAM_CHANNELS) == 1.0; }));
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		// The plugin is mono now. Its input is a mix of the host's channels, and its output goes to both of them.
		CHECK(host.process_until([&] { return all_equal(channel(host, dev.id(), 0), 0.5f) && all_equal(channel(host, dev.id(), 1), 0.5f); }));
		host.set_right_input(dev.id(), 3.0f);
		CHECK(host.process_until([&] { return all_equal(channel(host, dev.id(), 0), 1.0f) && all_equal(channel(host, dev.id(), 1), 1.0f); }));
	}
	SUBCASE("more than the host's buffers have") {
		scuff::deactivate(rig.group.id());
		set_param(dev.id(), PARAM_CHANNELS, 4);
		// The plugin asks the host to rescan in the same breath as it changes, so when it says so, the host knows.
		// (Waiting for on_device_ports_changed isn't enough: the host is told about the ports on deactivation too.)
		REQUIRE(test::wait_until([&] { return scuff::get_value(dev.id(), PARAM_CHANNELS) == 4.0; }));
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		// The plugin works on a private buffer. The channels which fit are copied in and out of it.
		CHECK(host.process_until([&] { return all_equal(channel(host, dev.id(), 0), 0.5f) && all_equal(channel(host, dev.id(), 1), 0.5f); }));
		host.set_input(dev.id(), 2.0f);
		CHECK(host.process_until([&] { return all_equal(channel(host, dev.id(), 0), 1.0f) && all_equal(channel(host, dev.id(), 1), 1.0f); }));
	}
	CHECK(has_ports(dev.id(), 1));
	check_no_violations(dev.id());
}

TEST_CASE("a mono plugin can be connected to a stereo one, either way around") {
	rig rig;
	const auto sbox1 = rig.add_sandbox();
	auto sbox2 = sbox1;
	SUBCASE("in the same sandbox")      {}
	SUBCASE("in different sandboxes") { sbox2 = rig.add_sandbox(); }
	const auto mono   = scuff::managed_device{make_device(sbox1)};
	const auto stereo = scuff::managed_device{make_device(sbox2)};
	const auto after  = scuff::managed_device{make_device(sbox1)};
	for (const auto dev : {mono.id(), after.id()}) {
		set_param(dev, PARAM_CHANNELS, 1);
		REQUIRE(test::wait_until([&] { return scuff::get_value(dev, PARAM_CHANNELS) == 1.0; }));
	}
	REQUIRE_NOTHROW(scuff::connect(mono.id(), 0, stereo.id(), 0));
	REQUIRE_NOTHROW(scuff::connect(stereo.id(), 0, after.id(), 0));
	test::host host{rig.group.id()};
	host.add(mono.id(), 1.0f);
	host.set_right_input(mono.id(), 0.0f);
	host.add_output_only(stereo.id());
	host.add_output_only(after.id());
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	for (const auto dev : {mono.id(), stereo.id(), after.id()}) {
		CHECK(host.process_until([&] { return all_equal(channel(host, dev, 0), 0.5f) && all_equal(channel(host, dev, 1), 0.5f); }));
	}
	check_no_violations(mono.id());
	check_no_violations(stereo.id());
}

TEST_CASE("an audio connection from a port which goes away goes silent") {
	rig rig;
	const auto sbox1 = rig.add_sandbox();
	const auto sbox2 = rig.add_sandbox();
	const auto b     = scuff::managed_device{make_device(sbox2)};
	auto a = scuff::managed_device{};
	SUBCASE("in the same sandbox")  { a = scuff::managed_device{make_device(sbox2)}; }
	SUBCASE("from another sandbox") { a = scuff::managed_device{make_device(sbox1)}; }
	set_param(a.id(), PARAM_PORTS, 2);
	REQUIRE(test::wait_until([&] { return has_ports(a.id(), 2); }));
	REQUIRE_NOTHROW(scuff::connect(a.id(), 1, b.id(), 0));
	test::host host{rig.group.id()};
	host.add(a.id(), 1.0f, 1);
	host.add_output_only(b.id());
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, b.id(), 1.0f));
	scuff::deactivate(rig.group.id());
	set_param(a.id(), PARAM_PORTS, 1);
	REQUIRE(test::wait_until([&] { return has_ports(a.id(), 1); }));
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	CHECK(settles_at(&host, b.id(), 0.0f));
	CHECK(scuff::is_running(sbox1));
	CHECK(scuff::is_running(sbox2));
	check_no_violations(a.id());
	check_no_violations(b.id());
}

TEST_CASE("a plugin which isn't active can change its parameters") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	changes changes{dev.id()};
	REQUIRE(scuff::get_param_count(dev.id()) == FIXED_PARAMS);
	set_param(dev.id(), PARAM_EXTRA_PARAMS, 3);
	REQUIRE(test::wait_until([&] { changes.update(rig.group.id()); return scuff::get_param_count(dev.id()) == FIXED_PARAMS + 3 && changes.params > 0; }));
	for (uint32_t i = 0; i < 3; i++) {
		const auto index = scuff::idx::param{FIXED_PARAMS + i};
		const auto info  = scuff::get_info(dev.id(), index);
		CHECK(info.id.value == EXTRA_PARAM_ID + i);
		CHECK(info.name == "extra " + std::to_string(i));
		CHECK(scuff::get_value(dev.id(), index) == double(i));
	}
	// A new parameter can be found by its ID, and set by its index.
	const auto second = scuff::idx::param{FIXED_PARAMS + 1};
	CHECK(scuff::find(dev.id(), scuff::ext::id::param{EXTRA_PARAM_ID + 1}) == second);
	set_param(dev.id(), second, 42.0);
	CHECK(test::wait_until([&] { return scuff::get_value(dev.id(), second) == 42.0; }));
	CHECK(scuff::get_value_text(dev.id(), second, 42.0) == std::to_string(42.0));
	// Fewer.
	set_param(dev.id(), PARAM_EXTRA_PARAMS, 1);
	REQUIRE(test::wait_until([&] { return scuff::get_param_count(dev.id()) == FIXED_PARAMS + 1; }));
	CHECK_THROWS(std::ignore = scuff::get_info(dev.id(), second));
	CHECK(!scuff::find(dev.id(), scuff::ext::id::param{EXTRA_PARAM_ID + 1}));
	CHECK(scuff::is_running(sbox));
	check_no_violations(dev.id());
}

TEST_CASE("the host is told when a plugin clears what it has to do with a parameter") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	changes changes{dev.id()};
	set_param(dev.id(), PARAM_EXTRA_PARAMS, 3);
	REQUIRE(test::wait_until([&] { return scuff::get_param_count(dev.id()) == FIXED_PARAMS + 3; }));
	changes.update(rig.group.id());
	CHECK(changes.cleared.empty());
	// The plugin clears each parameter which goes away, before it rescans.
	set_param(dev.id(), PARAM_EXTRA_PARAMS, 1);
	REQUIRE(test::wait_until([&] { changes.update(rig.group.id()); return changes.cleared.size() == 2 && scuff::get_param_count(dev.id()) == FIXED_PARAMS + 1; }));
	std::ranges::sort(changes.cleared);
	CHECK(changes.cleared[0] == std::pair{EXTRA_PARAM_ID + 1, uint32_t{scuff::param_clear_all}});
	CHECK(changes.cleared[1] == std::pair{EXTRA_PARAM_ID + 2, uint32_t{scuff::param_clear_all}});
	check_no_violations(dev.id());
}

TEST_CASE("an active plugin changes its parameters by asking to be restarted") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, dev.id(), 1.0f));
	set_param(&host, dev.id(), PARAM_EXTRA_PARAMS, 2);
	REQUIRE(host.process_until([&] { return scuff::get_param_count(dev.id()) == FIXED_PARAMS + 2; }));
	// The new parameters can be automated straight away.
	const auto first = scuff::idx::param{FIXED_PARAMS};
	set_param(&host, dev.id(), first, 7.0);
	CHECK(host.process_until([&] { return scuff::get_value(dev.id(), first) == 7.0; }));
	set_gain(&host, dev.id(), 0.5);
	CHECK(settles_at(&host, dev.id(), 0.5f));
	check_no_violations(dev.id());
}

TEST_CASE("ports and parameters which a plugin has changed are restored with its state") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	const auto extra = scuff::idx::param{FIXED_PARAMS + 1};
	set_param(dev.id(), PARAM_PORTS, 2);
	set_param(dev.id(), PARAM_EXTRA_PARAMS, 2);
	REQUIRE(test::wait_until([&] { return has_ports(dev.id(), 2) && scuff::get_param_count(dev.id()) == FIXED_PARAMS + 2; }));
	set_param(dev.id(), extra, 7.5);
	REQUIRE(test::wait_until([&] { return scuff::get_value(dev.id(), extra) == 7.5; }));
	const auto state = scuff::save(dev.id());
	const auto restored = [&](scuff::id::device d) {
		return has_ports(d, 2) && scuff::get_param_count(d) == FIXED_PARAMS + 2 && scuff::get_value(d, extra) == 7.5;
	};
	SUBCASE("when the sandbox is restarted") {
		test::restart_and_wait(rig, sbox, 1);
		CHECK(test::wait_until([&] { return restored(dev.id()); }));
		check_no_violations(dev.id());
	}
	SUBCASE("when it's loaded into a device which isn't active") {
		const auto other = scuff::managed_device{make_device(sbox)};
		REQUIRE(scuff::load(other.id(), state).has_value());
		CHECK(test::wait_until([&] { return restored(other.id()); }));
		check_no_violations(other.id());
	}
	SUBCASE("when it's loaded into a device which is active") {
		const auto other = scuff::managed_device{make_device(sbox)};
		test::host host{rig.group.id()};
		host.add(other.id(), 1.0f, 0);
		host.add(other.id(), 1.0f, 1);
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		REQUIRE(settles_at(&host, other.id(), 1.0f));
		REQUIRE(scuff::load(other.id(), state).has_value());
		CHECK(host.process_until([&] { return restored(other.id()); }));
		CHECK(settles_at(&host, other.id(), 1.0f, 1));
		check_no_violations(other.id());
	}
}
