// Tests for features which nothing else exercises, mostly the ways a plugin talks back to the host.

#include "test-utils.hpp"
#include <mutex>
#include <optional>
#include <string>

namespace {

using test::rig;
using test::make_device;
using test::set_gain;
using test::settles_at;

// The test plugin's parameters.
static constexpr auto PARAM_GAIN       = scuff::idx::param{0};
static constexpr auto PARAM_STALL_MS   = scuff::idx::param{1};
static constexpr auto PARAM_VIOLATIONS = scuff::idx::param{2};
static constexpr auto PARAM_TRACK      = scuff::idx::param{3};
static constexpr auto PARAM_PORTS      = scuff::idx::param{4};
static constexpr auto PARAM_CHANNELS   = scuff::idx::param{5};
static constexpr auto PARAM_LATENCY    = scuff::idx::param{11};
// CLAP's limit on the length of a name, including the terminator. (The CLAP headers aren't available here.)
static constexpr auto CLAP_NAME_SIZE   = size_t{256};

[[nodiscard]]
auto bytes_of(std::string_view text) -> scuff::bytes {
	scuff::bytes out(text.size());
	std::transform(text.begin(), text.end(), out.begin(), [](char c) { return std::byte(c); });
	return out;
}

// What the plugin knows about its track, as "<name>|<rrggbbaa>".
[[nodiscard]]
auto track_seen_by_plugin(scuff::id::device dev) -> std::string {
	return scuff::get_value_text(dev, PARAM_TRACK, 0.0);
}

// Everything a group's sandboxes reported.
struct reports {
	std::vector<std::string> info, warnings, errors;
	scuff::group_ui ui = test::make_group_ui();
	explicit reports(scuff::id::sandbox expected_sbox) {
		ui.on_sbox_info    = [this, expected_sbox](scuff::id::sandbox s, std::string_view text) { if (s == expected_sbox) { info.emplace_back(text); } };
		ui.on_sbox_warning = [this, expected_sbox](scuff::id::sandbox s, std::string_view text) { if (s == expected_sbox) { warnings.emplace_back(text); } };
		ui.on_sbox_error   = [this, expected_sbox](scuff::id::sandbox s, std::string_view text) { if (s == expected_sbox) { errors.emplace_back(text); } };
	}
	[[nodiscard]] static auto has(const std::vector<std::string>& list, std::string_view text) -> bool {
		return std::ranges::find(list, text) != list.end();
	}
};

} // namespace

TEST_CASE("the plugin is told its track's name and colour, and still knows them after a restart") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	CHECK(track_seen_by_plugin(dev.id()) == "|");
	scuff::set_track_name(dev.id(), "Drums");
	scuff::set_track_color(dev.id(), scuff::rgba32{0xff, 0x80, 0x00, 0x40});
	CHECK(test::wait_until([&] { return track_seen_by_plugin(dev.id()) == "Drums|ff800040"; }));
	scuff::set_track_color(dev.id(), std::nullopt);
	CHECK(test::wait_until([&] { return track_seen_by_plugin(dev.id()) == "Drums|"; }));
	// A name that's too long for CLAP is cut short (and terminated), not overflowed.
	scuff::set_track_name(dev.id(), std::string(CLAP_NAME_SIZE * 2, 'x'));
	CHECK(test::wait_until([&] { return scuff::get_value_text(dev.id(), PARAM_TRACK, 1.0) == std::to_string(CLAP_NAME_SIZE - 1); }));
	CHECK(track_seen_by_plugin(dev.id()).starts_with("xxxxxxxx"));
	scuff::set_track_name(dev.id(), "Bass");
	scuff::set_track_color(dev.id(), scuff::rgba32{1, 2, 3, 4});
	REQUIRE(test::wait_until([&] { return track_seen_by_plugin(dev.id()) == "Bass|01020304"; }));
	// The restarted sandbox is told again.
	test::restart_and_wait(rig, sbox, 1);
	CHECK(test::wait_until([&] { return track_seen_by_plugin(dev.id()) == "Bass|01020304"; }));
	CHECK(scuff::get_value(dev.id(), PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("a plugin's log messages reach the host with their severity") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	// The sandbox passes these on in small chunks, so make one that needs several.
	const auto long_text = std::string(1000, 'w') + " end";
	REQUIRE(scuff::load(dev.id(), bytes_of("LOGIhello")));
	REQUIRE(scuff::load(dev.id(), bytes_of("LOGW" + long_text)));
	REQUIRE(scuff::load(dev.id(), bytes_of("LOGEsomething went wrong")));
	reports r{sbox};
	CHECK(test::wait_until([&] {
		scuff::ui_update(rig.group.id(), r.ui);
		return reports::has(r.info, "hello") && reports::has(r.warnings, long_text) && reports::has(r.errors, "something went wrong");
	}));
	// Each one went to the right place, and only there.
	CHECK(!reports::has(r.warnings, "hello"));
	CHECK(!reports::has(r.errors, "hello"));
	CHECK(!reports::has(r.info, long_text));
}

TEST_CASE("what a plugin asks of the host during init isn't lost, even though the device isn't finished yet") {
	rig rig;
	test::set_env("SCUFF_TEST_PLUGIN_TALK_DURING_INIT", "1");
	const auto sbox = rig.add_sandbox();
	test::set_env("SCUFF_TEST_PLUGIN_TALK_DURING_INIT", nullptr);
	const auto dev = scuff::managed_device{make_device(sbox)};
	reports r{sbox};
	CHECK(test::wait_until([&] {
		scuff::ui_update(rig.group.id(), r.ui);
		return reports::has(r.info, "init") && reports::has(r.info, "callback after init");
	}));
	CHECK(scuff::get_value(dev.id(), PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("what a plugin does on the audio thread reaches the host: a log message and an output event") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, dev.id(), 1.0f));
	// The plugin corrects a nonsense value, says so in the log, and tells the host the value it really has.
	host.events.push_back(test::make_param_event(dev.id(), PARAM_STALL_MS.value, -1.0));
	const auto is_correction = [&dev](const scuff::output_event& e) {
		const auto pv = std::get_if<scuff::events::param_value>(&e.event);
		return e.device_id == dev.id() && pv && pv->param == PARAM_STALL_MS.value && pv->value == 0.0;
	};
	REQUIRE(host.process_until([&] { return std::ranges::any_of(host.output_events, is_correction); }));
	// It's only reported once.
	for (int i = 0; i < 10; i++) { host.process(); }
	CHECK(std::ranges::count_if(host.output_events, is_correction) == 1);
	reports r{sbox};
	CHECK(test::wait_until([&] {
		scuff::ui_update(rig.group.id(), r.ui);
		return reports::has(r.warnings, "stall_ms can't be negative. It was set to zero.");
	}));
	CHECK(scuff::get_value(dev.id(), PARAM_STALL_MS) == 0.0);
	CHECK(scuff::get_value(dev.id(), PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("push_event reaches the plugin whether or not its group is active") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	// Not active: the sandbox has to hand the event to the plugin on its main thread.
	scuff::push_event(dev.id(), test::make_param_event(dev.id(), PARAM_GAIN.value, 0.25).event);
	CHECK(test::wait_until([&] { return scuff::get_value(dev.id(), PARAM_GAIN) == 0.25; }));
	// The plugin's answer to an event on the main thread gets to the host too.
	scuff::push_event(dev.id(), test::make_param_event(dev.id(), PARAM_STALL_MS.value, -5.0).event);
	reports r{sbox};
	CHECK(test::wait_until([&] {
		scuff::ui_update(rig.group.id(), r.ui);
		return reports::has(r.warnings, "stall_ms can't be negative. It was set to zero.");
	}));
	// Active: it goes to the audio thread.
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, dev.id(), 0.25f));
	scuff::push_event(dev.id(), test::make_param_event(dev.id(), PARAM_GAIN.value, 0.5).event);
	CHECK(settles_at(&host, dev.id(), 0.5f));
	CHECK(scuff::get_value(dev.id(), PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("a state the plugin can't load is answered with request_error::failed") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	const auto good = scuff::save(dev.id());
	const auto blocking = scuff::load(dev.id(), bytes_of("FAIL"));
	REQUIRE(!blocking.has_value());
	CHECK(blocking.error() == scuff::request_error::failed);
	std::optional<scuff::load_device_result> async;
	scuff::load_async(dev.id(), bytes_of("FAIL"), [&](scuff::load_device_result r) { async = r; });
	auto ui = test::make_group_ui();
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return async.has_value(); }));
	REQUIRE(!async->has_value());
	CHECK(async->error() == scuff::request_error::failed);
	// The device is still fine.
	CHECK(scuff::is_running(sbox));
	CHECK(scuff::load(dev.id(), good).has_value());
	CHECK(scuff::save(dev.id()) == good);
}

TEST_CASE("save_async_direct calls back without waiting for ui_update") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	const auto expected = scuff::save(dev.id());
	std::mutex mutex;
	std::optional<scuff::request_result<scuff::bytes>> result;
	const auto get = [&] { const auto lock = std::lock_guard{mutex}; return result; };
	scuff::save_async_direct(dev.id(), [&](const scuff::request_result<scuff::bytes>& r) { const auto lock = std::lock_guard{mutex}; result = r; });
	// No ui_update here at all.
	REQUIRE(test::wait_until([&] { return get().has_value(); }));
	REQUIRE(get()->has_value());
	CHECK(**get() == expected);
	// When the sandbox has gone it still calls back, with the reason.
	result.reset();
	test::kill_all_sandboxes();
	REQUIRE(test::wait_until([&] { return !scuff::is_running(sbox); }));
	scuff::save_async_direct(dev.id(), [&](const scuff::request_result<scuff::bytes>& r) { const auto lock = std::lock_guard{mutex}; result = r; });
	REQUIRE(test::wait_until([&] { return get().has_value(); }));
	REQUIRE(!get()->has_value());
	CHECK(get()->error() == scuff::request_error::sandbox_not_running);
}

TEST_CASE("in offline render mode the host waits for a slow plugin instead of dropping the cycle") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox, test::STALL_PLUGIN)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, dev.id(), 0.5);
	REQUIRE(settles_at(&host, dev.id(), 0.5f));
	// Much longer than a realtime cycle is allowed to take.
	host.events.push_back(test::make_param_event(dev.id(), PARAM_STALL_MS.value, 300.0));
	host.process();
	scuff::set_render_mode(rig.group.id(), scuff::render_mode::offline);
	// The sandbox may still be busy with a cycle that was given up on. After that, every cycle completes.
	REQUIRE(host.process_until([&] { return host.first_output(dev.id()) == 0.5f; }, std::chrono::seconds(20)));
	for (int i = 0; i < 3; i++) {
		const auto took = host.process();
		CHECK(took >= std::chrono::milliseconds(250));
		CHECK(host.first_output(dev.id()) == 0.5f);
	}
	// Back to realtime, the slow cycles are dropped again.
	scuff::set_render_mode(rig.group.id(), scuff::render_mode::realtime);
	bool silenced = false;
	for (int i = 0; i < 10 && !silenced; i++) {
		CHECK(host.process() < std::chrono::milliseconds(250));
		silenced = host.first_output(dev.id()) == 0.0f;
	}
	CHECK(silenced);
	host.events.push_back(test::make_param_event(dev.id(), PARAM_STALL_MS.value, 0.0));
	CHECK(settles_at(&host, dev.id(), 0.5f));
}

// The sandbox refuses it too, without calling anything in it, even though it's in a plugin file which is fine.
TEST_CASE("a plugin made for an incompatible version of CLAP can't be created") {
	test::ensure_scanned();
	const auto old = scuff::find(scuff::ext::id::plugin{"scuff.test.old"});
	REQUIRE(old);
	rig rig;
	const auto sbox   = rig.add_sandbox();
	const auto result = scuff::create_device(sbox, old);
	REQUIRE_FALSE(result.has_value());
	CHECK(result.error().error == scuff::request_error::failed);
	const auto dev = scuff::managed_device{result.error().id};
	CHECK(scuff::get_error(dev.id()).find("CLAP 0.9.0") != std::string::npos);
	// The others in the same file still can be.
	const auto ok = scuff::managed_device{make_device(sbox)};
	CHECK(scuff::get_error(ok.id()).empty());
}

TEST_CASE("the scanner reports what the plugin says about itself") {
	test::ensure_scanned();
	const auto plugin = scuff::find(scuff::ext::id::plugin{test::GAIN_PLUGIN});
	REQUIRE(plugin);
	CHECK(scuff::get_name(plugin) == "Scuff Test Gain");
	CHECK(scuff::get_vendor(plugin) == "scuff");
	CHECK(scuff::get_version(plugin) == "1.0.0");
	CHECK(scuff::get_type(plugin) == scuff::plugin_type::clap);
	const auto features = scuff::get_features(plugin);
	CHECK(features.size() == 2);
	CHECK(std::ranges::count(features, "audio-effect") == 1);
	CHECK(std::ranges::count(features, "stereo") == 1);
	CHECK(!scuff::has_gui(plugin));
	CHECK(!scuff::has_instrument_features(plugin));
	// Every plugin in the test file is found, and none of them is broken.
	const auto broken = scuff::get_broken_plugins();
	for (const auto id : {test::GAIN_PLUGIN, test::STALL_PLUGIN, "scuff.test.sleepy"}) {
		INFO(id);
		const auto found = scuff::find(scuff::ext::id::plugin{id});
		CHECK(found);
		CHECK(std::ranges::count(broken, found) == 0);
	}
	// Except the one which was made for a version of CLAP which isn't compatible.
	const auto old = scuff::find(scuff::ext::id::plugin{"scuff.test.old"});
	REQUIRE(old);
	CHECK(std::ranges::count(broken, old) == 1);
	CHECK(scuff::get_error(old).find("CLAP 0.9.0") != std::string::npos);
	// A device knows which plugin it came from.
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	CHECK(scuff::get_plugin(dev.id()) == plugin);
	CHECK(scuff::get_plugin_ext_id(dev.id()).value == test::GAIN_PLUGIN);
	CHECK(scuff::has_params(dev.id()));
	CHECK(!scuff::has_gui(dev.id()));
	CHECK(scuff::get_latency(dev.id()) == 0);
}

TEST_CASE("a connection between sandboxes survives a restart of either one") {
	rig rig;
	const auto sbox1 = rig.add_sandbox();
	const auto sbox2 = rig.add_sandbox();
	const auto a = scuff::managed_device{make_device(sbox1)};
	const auto b = scuff::managed_device{make_device(sbox2)};
	REQUIRE_NOTHROW(scuff::connect(a.id(), 0, b.id(), 0));
	test::host host{rig.group.id()};
	host.add(a.id(), 1.0f);
	host.add_output_only(b.id());
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, a.id(), 0.5);
	set_gain(&host, b.id(), 0.5);
	REQUIRE(settles_at(&host, b.id(), 0.25f));
	// So that the restarted devices get their gain back.
	std::ignore = scuff::save(a.id());
	std::ignore = scuff::save(b.id());
	test::restart_and_wait(rig, sbox1, 1);
	CHECK(settles_at(&host, b.id(), 0.25f));
	test::restart_and_wait(rig, sbox2, 1);
	CHECK(settles_at(&host, b.id(), 0.25f));
	// And the input is still taken.
	const auto c = scuff::managed_device{make_device(sbox1)};
	CHECK_THROWS(scuff::connect(c.id(), 0, b.id(), 0));
}

TEST_CASE("erasing a device frees the input it was connected to") {
	rig rig;
	const auto sbox1 = rig.add_sandbox();
	const auto sbox2 = rig.add_sandbox();
	const auto b = scuff::managed_device{make_device(sbox2)};
	test::host host{rig.group.id()};
	host.add_output_only(b.id());
	SUBCASE("from another sandbox") {
		const auto a = make_device(sbox1);
		host.add(a, 1.0f);
		REQUIRE_NOTHROW(scuff::connect(a, 0, b.id(), 0));
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		REQUIRE(settles_at(&host, b.id(), 1.0f));
		scuff::erase(a);
		host.ports.erase(host.ports.begin() + 1);
	}
	SUBCASE("from the same sandbox") {
		const auto a = make_device(sbox2);
		host.add(a, 1.0f);
		REQUIRE_NOTHROW(scuff::connect(a, 0, b.id(), 0));
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		REQUIRE(settles_at(&host, b.id(), 1.0f));
		scuff::erase(a);
		host.ports.erase(host.ports.begin() + 1);
	}
	// Nothing feeds it now.
	CHECK(settles_at(&host, b.id(), 0.0f));
	// Something else can be connected to it, and is heard.
	const auto c = scuff::managed_device{make_device(sbox1)};
	host.add(c.id(), 0.5f);
	REQUIRE_NOTHROW(scuff::connect(c.id(), 0, b.id(), 0));
	CHECK(settles_at(&host, b.id(), 0.5f));
}

TEST_CASE("a plugin can use timers (timer-support), which are called on the main thread") {
	rig rig;
	test::set_env("SCUFF_TEST_PLUGIN_TIMER", "1");
	const auto sbox = rig.add_sandbox();
	test::set_env("SCUFF_TEST_PLUGIN_TIMER", nullptr);
	const auto dev = scuff::managed_device{make_device(sbox)};
	reports r{sbox};
	CHECK(test::wait_until([&] {
		scuff::ui_update(rig.group.id(), r.ui);
		return reports::has(r.info, "timer");
	}));
	CHECK(!reports::has(r.errors, "couldn't register a timer"));
	CHECK(scuff::get_value(dev.id(), PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("there is no text for a parameter which doesn't exist") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	// It used to be the value, formatted as a number, as if the plugin had said so.
	CHECK_THROWS(std::ignore = scuff::get_value_text(dev.id(), {9999}, 1.0));
	CHECK(scuff::get_value_text(dev.id(), PARAM_STALL_MS, 5.0) == "5.000000");
}

TEST_CASE("a stepped parameter says how many steps it has, and a continuous one says zero") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	const auto gain = scuff::get_info(dev.id(), PARAM_GAIN);
	CHECK((gain.flags & scuff::param_is_stepped) == 0);
	CHECK(gain.step_count == 0);
	// 'ports' goes from 0 to 1000, and 'channels' from 1 to 64, in whole steps.
	const auto ports = scuff::get_info(dev.id(), PARAM_PORTS);
	CHECK((ports.flags & scuff::param_is_stepped) != 0);
	CHECK(ports.step_count == 1000);
	const auto channels = scuff::get_info(dev.id(), PARAM_CHANNELS);
	CHECK((channels.flags & scuff::param_is_stepped) != 0);
	CHECK(channels.step_count == 63);
}

TEST_CASE("a plugin's latency change reaches the host, after the restart which the plugin asks for") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	auto changes    = 0;
	auto ui         = test::make_group_ui();
	ui.on_device_latency_changed = [&](scuff::id::device d) { if (d == dev.id()) { changes++; } };
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(host.process_until([&] { return host.first_output(dev.id()) == 1.0f; }));
	scuff::ui_update(rig.group.id(), ui);
	CHECK(scuff::get_latency(dev.id()) == 0);
	CHECK(changes == 0); // Activated with the latency it already had.
	// While the plugin is active it can only change its latency by being restarted, which it asks the host for.
	host.events.push_back(test::make_param_event(dev.id(), PARAM_LATENCY.value, 256.0));
	REQUIRE(host.process_until([&] { scuff::ui_update(rig.group.id(), ui); return changes == 1; }));
	CHECK(scuff::get_latency(dev.id()) == 256);
	// While it's inactive, the change is made when it's activated again.
	scuff::deactivate(rig.group.id());
	scuff::push_event(dev.id(), test::make_param_event(dev.id(), PARAM_LATENCY.value, 512.0).event);
	REQUIRE(test::wait_until([&] { return scuff::get_value(dev.id(), PARAM_LATENCY) == 256.0; }));
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(host.process_until([&] { scuff::ui_update(rig.group.id(), ui); return changes == 2; }));
	CHECK(scuff::get_latency(dev.id()) == 512);
	CHECK(scuff::get_value(dev.id(), PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("the callback of an async function can be null") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	CHECK_NOTHROW(scuff::get_value_async(dev.id(), PARAM_GAIN, nullptr));
	CHECK_NOTHROW(scuff::get_value_text_async(dev.id(), PARAM_GAIN, 1.0, nullptr));
	CHECK_NOTHROW(scuff::save_async(dev.id(), nullptr));
	CHECK_NOTHROW(scuff::save_async_direct(dev.id(), nullptr));
	auto errors = std::vector<std::string>{};
	auto ui     = test::make_group_ui();
	ui.on_error = [&errors](std::string_view e) { errors.emplace_back(e); };
	// The results come back (and are thrown away) without anything going wrong.
	const auto start = test::clock::now();
	while (test::clock::now() - start < std::chrono::milliseconds(500)) {
		CHECK_NOTHROW(scuff::ui_update(rig.group.id(), ui));
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	CHECK(errors.empty());
	CHECK(scuff::is_running(sbox));
}

namespace {

static constexpr auto PARAM_TEMPO   = scuff::idx::param{12};
static constexpr auto PARAM_BEATS   = scuff::idx::param{13};
static constexpr auto PARAM_PLAYING = scuff::idx::param{14};

[[nodiscard]]
auto make_playing_transport(double tempo, double beats) -> scuff::events::transport {
	using namespace scuff::events;
	scuff::events::transport t{};
	t.header.event_type = type::transport;
	t.flags             = transport_flags_has_tempo | transport_flags_has_beats_timeline | transport_flags_is_playing;
	t.tempo             = tempo;
	t.song_pos_beats    = beattime(beats * double(BEATTIME_FACTOR));
	return t;
}

} // namespace

// CLAP says that a null clap_process::transport means that the host has no transport, and plenty of plugins only look
// there. The client only has to send a transport once: the plugin is given it in every cycle, moved on.
TEST_CASE("a CLAP plugin is given the transport in clap_process::transport, every cycle") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(host.process_until([&] { return scuff::is_running(sbox) && !host.output(dev.id()).empty(); }));
	// Before the client has sent one, there is none.
	CHECK(scuff::get_value(dev.id(), PARAM_PLAYING) == -1.0);
	host.events.push_back({dev.id(), make_playing_transport(120.0, 4.0)});
	REQUIRE(host.process_until([&] { return scuff::get_value(dev.id(), PARAM_PLAYING) == 1.0; }));
	CHECK(scuff::get_value(dev.id(), PARAM_TEMPO) == doctest::Approx(120.0));
	// It moves on without being sent again.
	const auto first = scuff::get_value(dev.id(), PARAM_BEATS);
	CHECK(first >= 4.0);
	CHECK(host.process_until([&] { return scuff::get_value(dev.id(), PARAM_BEATS) > first + 0.1; }));
	// A plugin which has been asleep still has it when it wakes up, moved on. (The sleepy plugin asks to sleep after every
	// cycle. With quiet input, only an event wakes it.)
	const auto sleepy = scuff::managed_device{make_device(sbox, "scuff.test.sleepy")};
	host.add(sleepy.id(), 0.0f);
	host.events.push_back({sleepy.id(), make_playing_transport(90.0, 0.0)});
	REQUIRE(host.process_until([&] { return scuff::get_value(sleepy.id(), PARAM_TEMPO) == doctest::Approx(90.0); }));
	const auto asleep_at = scuff::get_value(sleepy.id(), PARAM_BEATS);
	for (int i = 0; i < 100; i++) {
		host.process();
	}
	// Still asleep: it hasn't seen the transport move.
	CHECK(scuff::get_value(sleepy.id(), PARAM_BEATS) == asleep_at);
	// 100 cycles at 90 BPM is about 0.9 beats.
	host.set_input(sleepy.id(), 1.0f);
	CHECK(host.process_until([&] { return scuff::get_value(sleepy.id(), PARAM_BEATS) > asleep_at + 0.8; }));
	CHECK(scuff::get_value(dev.id(), PARAM_VIOLATIONS) == 0.0);
	CHECK(scuff::get_value(sleepy.id(), PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("a device which a restarted sandbox makes again is given the transport, where it is now") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(host.process_until([&] { return scuff::is_running(sbox) && !host.output(dev.id()).empty(); }));
	host.events.push_back({dev.id(), make_playing_transport(120.0, 4.0)});
	REQUIRE(host.process_until([&] { return scuff::get_value(dev.id(), PARAM_PLAYING) == 1.0; }));
	for (int i = 0; i < 50; i++) { host.process(); }
	const auto before = scuff::get_value(dev.id(), PARAM_BEATS);
	REQUIRE(before > 4.0);
	test::restart_and_wait(rig, sbox, 1);
	// The host doesn't send the transport again. The new device has it, and isn't behind where the old one was. (It used
	// to be stopped until the host's next transport event.)
	REQUIRE(host.process_until([&] { return scuff::get_value(dev.id(), PARAM_PLAYING) == 1.0; }));
	CHECK(scuff::get_value(dev.id(), PARAM_TEMPO) == doctest::Approx(120.0));
	CHECK(scuff::get_value(dev.id(), PARAM_BEATS) >= before);
	const auto after = scuff::get_value(dev.id(), PARAM_BEATS);
	CHECK(host.process_until([&] { return scuff::get_value(dev.id(), PARAM_BEATS) > after + 0.1; }));
	CHECK(scuff::get_value(dev.id(), PARAM_VIOLATIONS) == 0.0);
}

// The transport moves on by the client's cycles, not by the ones the sandbox processed: a sandbox which is late isn't
// given the next cycle, but the time still passes, and the plugin's transport mustn't fall behind the client's.
TEST_CASE("the transport doesn't fall behind when a sandbox misses cycles") {
	static constexpr auto VST3_PARAM_BEATS = scuff::idx::param{17};
	static constexpr auto VST3_MAX_BEATS   = 1e6;
	rig rig;
	const auto sbox  = rig.add_sandbox();
	const auto clap  = scuff::managed_device{make_device(sbox)};
	const auto vst3  = scuff::managed_device{test::make_vst3_device(sbox, test::VST3_GAIN_PLUGIN)};
	const auto stall = scuff::managed_device{make_device(sbox, test::STALL_PLUGIN)};
	test::host host{rig.group.id()};
	host.add(clap.id(), 1.0f);
	host.add(vst3.id(), 1.0f);
	host.add(stall.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(host.process_until([&] { return scuff::is_running(sbox) && !host.output(clap.id()).empty() && !host.output(vst3.id()).empty(); }));
	const auto clap_beats = [&] { return scuff::get_value(clap.id(), PARAM_BEATS); };
	const auto vst3_beats = [&] { return scuff::get_value(vst3.id(), VST3_PARAM_BEATS) * VST3_MAX_BEATS; };
	const auto transport  = make_playing_transport(120.0, 4.0);
	host.events.push_back({clap.id(), transport});
	host.events.push_back({vst3.id(), transport});
	REQUIRE(host.process_until([&] { return clap_beats() >= 4.0 && vst3_beats() >= 4.0; }));
	// From here, every cycle of the client's is a vector of samples: at 120 BPM, that many beats.
	const auto beats_per_cycle = double(scuff::audio_config{}.vector_size) / test::SAMPLE_RATE * 2.0;
	const auto clap_start      = clap_beats();
	const auto vst3_start      = vst3_beats();
	size_t cycles = 0;
	// The sandbox takes far longer than the client waits for it (see get_cycle_timeout), so it misses most cycles.
	host.events.push_back(test::make_param_event(stall.id(), PARAM_STALL_MS.value, 150.0));
	const auto until = test::clock::now() + std::chrono::seconds(1);
	while (test::clock::now() < until) {
		host.process();
		cycles++;
	}
	host.events.push_back(test::make_param_event(stall.id(), PARAM_STALL_MS.value, 0.0));
	// Caught up: a cycle is finished in time again. (The output of a cycle which wasn't finished is silent. Otherwise it's
	// the input, 1, times the gain, 1.)
	const auto finished = [&] { return host.first_output(clap.id()) == 1.0f && host.first_output(vst3.id()) == 1.0f; };
	REQUIRE(host.process_until([&] { cycles++; return finished(); }));
	const auto expected = double(cycles) * beats_per_cycle;
	// The values are read a cycle or two after they were made.
	INFO("cycles: ", cycles, ", expected: ", expected, ", clap: ", clap_beats() - clap_start, ", vst3: ", vst3_beats() - vst3_start);
	CHECK(std::abs((clap_beats() - clap_start) - expected) < 5 * beats_per_cycle);
	CHECK(std::abs((vst3_beats() - vst3_start) - expected) < 5 * beats_per_cycle);
	CHECK(scuff::get_value(clap.id(), PARAM_VIOLATIONS) == 0.0);
}
