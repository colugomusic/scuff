// Tests of how the client and the sandboxes cope when things happen in an awkward order, or go wrong: devices erased
// before they exist, restarts, plugins which crash the scanner, states which are too big, and so on.

#include "test-os.hpp"
#include "test-utils.hpp"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace {

static constexpr auto PARAM_STALL_MS  = scuff::idx::param{1};
// The test plugin's read-only parameter whose value is the number of plugin instances alive in its process.
static constexpr auto PARAM_INSTANCES = scuff::idx::param{7};
static constexpr auto CRASH_ON_INIT   = "SCUFF_TEST_PLUGIN_CRASH_ON_INIT";
static constexpr auto LINGERING_CHILD = "SCUFF_TEST_PLUGIN_LINGERING_CHILD";
static constexpr auto FAKE_SCAN_REPORTS   = "SCUFF_TEST_PLUGIN_FAKE_SCAN_REPORTS";
static constexpr auto FAKE_SCAN_REPORT_ID = "scuff.test.fake-scan-report"; // (See the test plugin.)

using test::rig;
using test::make_device;
using test::kill_all_sandboxes;

using test::set_env;

// Scans, and waits for the scan to finish.
auto scan_and_wait() -> void {
	bool complete = false;
	auto ui = test::make_general_ui();
	ui.on_scan_complete = [&complete](bool) { complete = true; };
	REQUIRE_NOTHROW(scuff::scan(test::scan_exe_path(), {}));
	REQUIRE(test::wait_until([&] { scuff::ui_update(ui); return complete; }, std::chrono::seconds(60)));
}

[[nodiscard]] auto contains(std::string_view text, std::string_view part) -> bool { return text.find(part) != text.npos; }

} // namespace

TEST_CASE("a device which is erased before the sandbox has made it isn't left behind in the sandbox") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	for (int i = 0; i < 5; i++) {
		const auto dev = scuff::create_device_async(sbox, scuff::plugin_type::clap, {test::GAIN_PLUGIN}, [](scuff::create_device_result) {});
		scuff::erase(dev);
	}
	// The sandbox handles messages in order, so by the time this one exists, the others have come and gone.
	const auto dev = scuff::managed_device{make_device(sbox)};
	CHECK(scuff::get_devices(sbox).size() == 1);
	CHECK(scuff::get_value(dev.id(), PARAM_INSTANCES) == 1.0);
	// Nothing went wrong in the sandbox (e.g. it being told to erase something it never had.)
	auto errors = 0;
	auto ui = test::make_group_ui();
	ui.on_sbox_error = [&errors](scuff::id::sandbox, std::string_view) { errors++; };
	scuff::ui_update(rig.group.id(), ui);
	CHECK(errors == 0);
}

TEST_CASE("the callback of a device which was erased before it was made says that it wasn't") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	std::optional<scuff::create_device_result> result;
	const auto dev = scuff::create_device_async(sbox, scuff::plugin_type::clap, {test::GAIN_PLUGIN}, [&result](scuff::create_device_result r) { result = r; });
	scuff::erase(dev);
	auto ui = test::make_group_ui();
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return result.has_value(); }));
	CHECK(!result->has_value());
}

TEST_CASE("restarting sandboxes while the poll thread is busy with them leaves every one of them running") {
	// The race this is about needs the poll thread to be between two particular lines when the restart happens, so
	// this can't fail every time without the fix. It does the thing many times, on many sandboxes, to give it a chance.
	rig rig;
	std::vector<scuff::id::sandbox> sboxes;
	std::vector<scuff::managed_device> devices;
	for (int i = 0; i < 4; i++) {
		sboxes.push_back(rig.add_sandbox());
		devices.emplace_back(make_device(sboxes.back()));
	}
	auto crashes = 0;
	auto ui = test::make_group_ui();
	ui.on_sbox_crashed = [&crashes](scuff::id::sandbox, std::string_view) { crashes++; };
	for (int i = 0; i < 24; i++) {
		scuff::restart(sboxes[i % sboxes.size()], test::sbox_exe_path());
		scuff::ui_update(rig.group.id(), ui);
		std::this_thread::sleep_for(std::chrono::milliseconds(i % 3 * 5));
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	scuff::ui_update(rig.group.id(), ui);
	CHECK(crashes == 0);
	for (const auto sbox : sboxes) {
		CHECK(scuff::is_running(sbox));
	}
	// And they still answer.
	for (const auto& dev : devices) {
		CHECK(test::wait_until([&] { return scuff::was_created_successfully(dev.id()); }));
		CHECK(scuff::get_value(dev.id(), PARAM_INSTANCES) == 1.0);
	}
}

TEST_CASE("a sysex event which a plugin outputs from bytes which don't last gets to the host intact") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(host.process_until([&] { return host.first_output(dev.id()) == 1.0f; }));
	scuff::events::midi_sysex sysex{};
	sysex.header.event_type = scuff::events::type::midi_sysex;
	sysex.size = 6;
	for (uint8_t i = 0; i < sysex.size; i++) { sysex.buffer[i] = uint8_t(0xF0 + i); }
	host.events.push_back({dev.id(), sysex});
	// The plugin sends it back, reversed.
	const auto is_echo = [&dev](const scuff::output_event& e) {
		const auto s = std::get_if<scuff::events::midi_sysex>(&e.event);
		if (e.device_id != dev.id() || !s || s->size != 6) {
			return false;
		}
		for (uint8_t i = 0; i < 6; i++) {
			if (s->buffer[i] != uint8_t(0xF5 - i)) { return false; }
		}
		return true;
	};
	CHECK(host.process_until([&] { return std::ranges::any_of(host.output_events, is_echo); }));
}

TEST_CASE("what a plugin outputs on its sandbox's main thread gets to the host, even when its group isn't active") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	// Not active, so the plugin is flushed on the main thread. It corrects the nonsense value and says so.
	scuff::push_event(dev.id(), test::make_param_event(dev.id(), PARAM_STALL_MS.value, -1.0).event);
	const auto is_correction = [&dev](const scuff::output_event& e) {
		const auto pv = std::get_if<scuff::events::param_value>(&e.event);
		return e.device_id == dev.id() && pv && pv->param == PARAM_STALL_MS.value && pv->value == 0.0;
	};
	REQUIRE(host.process_until([&] { return std::ranges::any_of(host.output_events, is_correction); }));
	// It's only reported once, and the host only gets silence from a group which isn't active.
	for (int i = 0; i < 10; i++) { host.process(); }
	CHECK(std::ranges::count_if(host.output_events, is_correction) == 1);
	CHECK(host.first_output(dev.id()) == 0.0f);
}

TEST_CASE("a plugin file which crashes the scanner is reported as broken") {
	test::ensure_scanned();
	const auto plugin   = scuff::find(scuff::ext::id::plugin{test::GAIN_PLUGIN});
	REQUIRE(bool(plugin));
	const auto plugfile = scuff::get_plugfile(plugin);
	set_env(CRASH_ON_INIT, "1");
	scan_and_wait();
	set_env(CRASH_ON_INIT, nullptr);
	const auto broken = scuff::get_broken_plugfiles();
	CHECK(std::ranges::find(broken, plugfile) != broken.end());
	CHECK(contains(scuff::get_error(plugfile), "crashed"));
	// Its plugins can't be used.
	const auto working = scuff::get_working_plugins();
	CHECK(std::ranges::find(working, plugin) == working.end());
	// A scan which goes well puts it right again, and it's the same plugin file, with the same plugin in it.
	scan_and_wait();
	CHECK(scuff::get_error(plugfile).empty());
	CHECK(scuff::find(scuff::ext::id::plugin{test::GAIN_PLUGIN}) == plugin);
	const auto working_again = scuff::get_working_plugins();
	CHECK(std::ranges::find(working_again, plugin) != working_again.end());
}

TEST_CASE("a scan finishes even if a plugin leaves something behind which keeps the scanner's output open"
          * doctest::skip(!test::os::can_start_lingering_child())) {
	test::ensure_scanned();
	set_env(LINGERING_CHILD, "1");
	const auto start = test::clock::now();
	scan_and_wait();
	set_env(LINGERING_CHILD, nullptr);
	// The lingering process keeps the pipes open for 20 seconds.
	CHECK(test::clock::now() - start < std::chrono::seconds(15));
	CHECK(bool(scuff::find(scuff::ext::id::plugin{test::GAIN_PLUGIN})));
}

TEST_CASE("a plugin which prints its own scanner reports can't add plugin files or plugins to the scan") {
	test::ensure_scanned();
	const auto plugfile = scuff::get_plugfile(scuff::find(scuff::ext::id::plugin{test::GAIN_PLUGIN}));
	const auto other    = std::filesystem::path{scuff::get_path(plugfile).string() + ".other"};
	// The plugin says its own file is a plugin file every time it's scanned, which would have it scanned for ever. The
	// scan has to finish.
	set_env(FAKE_SCAN_REPORTS, "1");
	scan_and_wait();
	set_env(FAKE_SCAN_REPORTS, nullptr);
	// Nor was the other file it named scanned, or the plugin it made up taken in.
	const auto broken = scuff::get_broken_plugfiles();
	CHECK(std::ranges::none_of(broken, [&other](scuff::id::plugfile pf) { return scuff::get_path(pf) == other; }));
	CHECK(!scuff::find(scuff::ext::id::plugin{FAKE_SCAN_REPORT_ID}));
	// The real plugin is still there, and works.
	CHECK(scuff::get_error(plugfile).empty());
	const auto working = scuff::get_working_plugins();
	CHECK(std::ranges::find(working, scuff::find(scuff::ext::id::plugin{test::GAIN_PLUGIN})) != working.end());
}

TEST_CASE("a state which is too big to send is refused straight away") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	const auto huge = scuff::bytes(size_t(scuff::MAX_STATE_SIZE) + 1);
	CHECK_THROWS(std::ignore = scuff::load(dev.id(), huge));
	CHECK_THROWS(scuff::load_async(dev.id(), huge, [](scuff::load_device_result) {}));
	// The sandbox is still fine.
	CHECK(scuff::get_value(dev.id(), PARAM_INSTANCES) == 1.0);
}

// An event whose header doesn't match its type can't be used by the sandbox. If one were sent by message, the sandbox
// would drop it without counting it, and the client would hold back every later event to that sandbox for ever, waiting
// for it to be counted.
TEST_CASE("an invalid event doesn't hold up the events after it") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	// A value-initialized header says note_on, which isn't a param_value's type.
	auto invalid = test::make_param_event(dev.id(), 0, 3.0);
	std::get<scuff::events::param_value>(invalid.event).header.event_type = scuff::events::type::note_on;
	CHECK_THROWS(scuff::push_event(dev.id(), invalid.event));
	// A sysex event which is bigger than it can be is invalid too.
	scuff::events::midi_sysex sysex{};
	sysex.header.event_type = scuff::events::type::midi_sysex;
	sysex.size              = scuff::events::MAX_SYSEX_SIZE + 1;
	CHECK_THROWS(scuff::push_event(dev.id(), sysex));
	// Given to audio_process while the sandbox isn't processing, these would go by message.
	host.events.push_back(invalid);
	host.events.push_back({dev.id(), sysex});
	host.process();
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(test::settles_at(&host, dev.id(), 1.0f));
	// Written straight to the shared memory, unless they're being held back.
	test::set_gain(&host, dev.id(), 2.0);
	CHECK(test::settles_at(&host, dev.id(), 2.0f));
}

// Saving a state which is too big throws in the sandbox. Each autosave which fails makes it wait twice as long before
// the next one, and only the first failure is reported, so it isn't reported (or tried) at every interval.
TEST_CASE("an autosave which fails because the state is too big is reported once") {
	rig rig;
	set_env("SCUFF_TEST_PLUGIN_HUGE_STATE", "1");
	const auto sbox = rig.add_sandbox();
	set_env("SCUFF_TEST_PLUGIN_HUGE_STATE", nullptr);
	const auto dev = scuff::managed_device{make_device(sbox)};
	auto errors = 0;
	auto ui = test::make_group_ui();
	ui.on_sbox_error = [&errors](scuff::id::sandbox, std::string_view error) { if (contains(error, "too big")) { errors++; } };
	REQUIRE_NOTHROW(scuff::set_autosave_interval(dev.id(), std::chrono::milliseconds(0)));
	// Something which has to be saved.
	scuff::push_event(dev.id(), test::make_param_event(dev.id(), 0, 0.5).event);
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return errors > 0; }));
	// With an interval of zero it would be tried every frame (every SBOX_FRAME_INTERVAL_MS.)
	const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (std::chrono::steady_clock::now() < until) {
		scuff::ui_update(rig.group.id(), ui);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	CHECK(errors == 1);
	// The sandbox is still fine.
	CHECK(scuff::get_value(dev.id(), PARAM_INSTANCES) == 1.0);
}

TEST_CASE("a restarted sandbox is reported as started") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	auto started = 0;
	auto ui = test::make_group_ui();
	ui.on_sbox_started = [&started, sbox](scuff::id::sandbox id) { if (id == sbox) { started++; } };
	scuff::ui_update(rig.group.id(), ui);
	started = 0;
	scuff::restart(sbox, test::sbox_exe_path());
	CHECK(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return started == 1; }));
}

TEST_CASE("a blocking request to a sandbox which has stopped says that it isn't running, not that it timed out") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	kill_all_sandboxes();
	REQUIRE(test::wait_until([&] { return !scuff::is_running(sbox); }));
	const auto message = [](auto fn) -> std::string {
		try                               { fn(); }
		catch (const std::exception& err) { return err.what(); }
		return {};
	};
	CHECK(contains(message([&] { std::ignore = scuff::get_value(dev.id(), {0}); }), "not running"));
	CHECK(contains(message([&] { std::ignore = scuff::get_value_text(dev.id(), {0}, 1.0); }), "not running"));
	CHECK(contains(message([&] { std::ignore = scuff::save(dev.id()); }), "not running"));
}

TEST_CASE("the state of a duplicate survives a restart of its sandbox before it has been saved") {
	rig rig;
	const auto sbox_a = rig.add_sandbox();
	const auto sbox_b = rig.add_sandbox();
	const auto src    = scuff::managed_device{make_device(sbox_a)};
	scuff::push_event(src.id(), test::make_param_event(src.id(), 0, 0.375).event);
	REQUIRE(test::wait_until([&] { return scuff::get_value(src.id(), {0}) == 0.375; }));
	const auto dup = scuff::duplicate(src.id(), sbox_b);
	REQUIRE(dup.has_value());
	const auto dup_dev = scuff::managed_device{*dup};
	REQUIRE(test::wait_until([&] { return scuff::get_value(dup_dev.id(), {0}) == 0.375; }));
	// No autosave has happened (the duplicate's state hasn't changed since it was loaded.) The sandbox crashes.
	scuff::set_autosave_interval(dup_dev.id(), std::chrono::hours(1));
	test::restart_and_wait(rig, sbox_b, 1);
	CHECK(test::wait_until([&] { return scuff::get_value(dup_dev.id(), {0}) == 0.375; }));
}

// A duplicate is made once its source's state has arrived. If its sandbox is restarted before then, the restart
// mustn't make it as well (it used to, and the second creation failed, and the duplicate lost the source's state.)
TEST_CASE("a duplicate whose sandbox is restarted while it waits for its source's state is made once, with that state") {
	rig rig;
	const auto sbox_a = rig.add_sandbox();
	const auto sbox_b = rig.add_sandbox();
	const auto src    = scuff::managed_device{make_device(sbox_a)};
	scuff::push_event(src.id(), test::make_param_event(src.id(), 0, 0.375).event);
	REQUIRE(test::wait_until([&] { return scuff::get_value(src.id(), {0}) == 0.375; }));
	std::optional<scuff::create_device_result> result;
	const auto dup = scuff::duplicate_async(src.id(), sbox_b, [&](scuff::create_device_result r) { result = r; });
	const auto dup_dev = scuff::managed_device{dup};
	// (Usually before the source's state has come back.)
	REQUIRE_NOTHROW(scuff::restart(sbox_b, test::sbox_exe_path()));
	auto ui = test::make_group_ui();
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return result.has_value(); }, std::chrono::seconds(20)));
	INFO("request error ", int(result->has_value() ? -1 : int(result->error().error)));
	REQUIRE(result->has_value());
	CHECK(scuff::get_error(dup) == "");
	CHECK(test::wait_until([&] { return scuff::get_value(dup, {0}) == 0.375; }));
	// Nothing else comes in about it later.
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	scuff::ui_update(rig.group.id(), ui);
	CHECK(scuff::get_error(dup) == "");
}

TEST_CASE("a duplicate of a device whose sandbox is down gets the state the device last saved") {
	rig rig;
	const auto sbox_a = rig.add_sandbox();
	const auto sbox_b = rig.add_sandbox();
	const auto src    = scuff::managed_device{make_device(sbox_a)};
	scuff::push_event(src.id(), test::make_param_event(src.id(), 0, 0.375).event);
	REQUIRE(test::wait_until([&] { return scuff::get_value(src.id(), {0}) == 0.375; }));
	// The client remembers the state.
	std::ignore = scuff::save(src.id());
	// Both sandboxes crash. Only the destination is restarted, so the source can't be asked for its state.
	kill_all_sandboxes();
	REQUIRE(test::wait_until([&] { return !scuff::is_running(sbox_a) && !scuff::is_running(sbox_b); }));
	test::restart_and_wait(rig, sbox_b, 0);
	REQUIRE(test::wait_until([&] { return scuff::is_running(sbox_b); }));
	const auto dup = scuff::duplicate(src.id(), sbox_b);
	INFO("request error ", int(dup ? -1 : int(dup.error().error)));
	REQUIRE(dup.has_value());
	const auto dup_dev = scuff::managed_device{*dup};
	// It used to get the plugin's default (1.0.)
	CHECK(test::wait_until([&] { return scuff::get_value(dup_dev.id(), {0}) == 0.375; }));
}

TEST_CASE("events for a device which the sandbox doesn't have aren't reported as errors") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	// A device whose plugin isn't known is never created in the sandbox.
	const auto result = scuff::create_device(sbox, scuff::plugin_type::clap, scuff::ext::id::plugin{"scuff.test.no-such-plugin"});
	const auto dev    = scuff::managed_device{scuff::device_id(result)};
	REQUIRE(!result.has_value());
	auto errors = std::vector<std::string>{};
	auto ui     = test::make_group_ui();
	ui.on_error     = [&errors](std::string_view e) { errors.emplace_back(e); };
	ui.on_sbox_error = [&errors](scuff::id::sandbox, std::string_view e) { errors.emplace_back(e); };
	for (int i = 0; i < 100; i++) {
		CHECK_NOTHROW(scuff::push_event(dev.id(), test::make_param_event(dev.id(), 0, 0.5).event));
	}
	const auto start = test::clock::now();
	while (test::clock::now() - start < std::chrono::milliseconds(300)) {
		scuff::ui_update(rig.group.id(), ui);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	CHECK(errors.empty());
}

TEST_CASE("a sandbox whose plugin is stuck in process() when it's deactivated exits, and is reported as crashed") {
	// Without the time limit on stopping the audio thread, the sandbox's main thread waited for ever, and the host was
	// never told anything was wrong. (This takes AUDIO_STOP_TIMEOUT_MS.)
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox, test::STALL_PLUGIN)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, dev.id(), 1.0f));
	// As good as stuck: 100 seconds in each process() call.
	host.events.push_back(test::make_param_event(dev.id(), PARAM_STALL_MS.value, 100000.0));
	host.process();
	host.process();
	std::string crash;
	auto ui = test::make_group_ui();
	ui.on_sbox_crashed = [&crash](scuff::id::sandbox, std::string_view error) { crash = error; };
	const auto started = test::clock::now();
	scuff::deactivate(rig.group.id());
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return !crash.empty(); }, std::chrono::milliseconds(scuff::AUDIO_STOP_TIMEOUT_MS + 15000)));
	CHECK(test::clock::now() - started >= std::chrono::milliseconds(scuff::AUDIO_STOP_TIMEOUT_MS));
	CHECK(!scuff::is_running(sbox));
	// And it can be brought back.
	REQUIRE_NOTHROW(scuff::restart(sbox, test::sbox_exe_path()));
	CHECK(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return scuff::was_created_successfully(dev.id()); }));
}
