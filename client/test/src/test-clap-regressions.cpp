// Tests for problems which have been fixed, so that they stay fixed.

#include "test-utils.hpp"
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>

namespace {

static constexpr auto SLEEPY_PLUGIN = "scuff.test.sleepy";
// The test plugin's read-only parameter which counts the times the host broke CLAP's threading rules.
static constexpr auto PARAM_VIOLATIONS = scuff::idx::param{2};

using test::rig;
using test::make_device;
using test::set_gain;
using test::settles_at;
using test::restart_and_wait;
using test::kill_all_sandboxes;


} // namespace

TEST_CASE("a plugin which has gone to sleep is woken up when there is input for it") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox, SLEEPY_PLUGIN)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, dev.id(), 0.5);
	REQUIRE(settles_at(&host, dev.id(), 0.5f));
	// The plugin asked to sleep after every block. New input has to wake it up, otherwise the output never changes.
	host.set_input(dev.id(), 2.0f);
	REQUIRE(settles_at(&host, dev.id(), 1.0f));
	// So does an event, even when the audio input is silent.
	host.set_input(dev.id(), 0.0f);
	REQUIRE(settles_at(&host, dev.id(), 0.0f));
	host.set_input(dev.id(), 1.0f);
	set_gain(&host, dev.id(), 0.25);
	REQUIRE(settles_at(&host, dev.id(), 0.25f));
	CHECK(scuff::get_value(dev.id(), PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("a plugin which isn't processing outputs silence, not whatever it output last") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox, SLEEPY_PLUGIN)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, dev.id(), 1.0f));
	// The input goes quiet, so the plugin is left asleep. Its output buffer must not keep the last block it wrote.
	host.set_input(dev.id(), 0.0f);
	REQUIRE(settles_at(&host, dev.id(), 0.0f));
	for (int i = 0; i < 10; i++) {
		host.process();
		CHECK(host.first_output(dev.id()) == 0.0f);
	}
}

TEST_CASE("a group can be activated again at a different sample rate without breaking the plugin's rules") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), 44100.0);
	set_gain(&host, dev.id(), 0.5);
	REQUIRE(settles_at(&host, dev.id(), 0.5f));
	SUBCASE("while audio is being processed") {
		scuff::activate(rig.group.id(), 48000.0);
		set_gain(&host, dev.id(), 0.25);
		REQUIRE(settles_at(&host, dev.id(), 0.25f));
	}
	SUBCASE("while audio isn't being processed") {
		// The host stops calling audio_process (e.g. it's reconfiguring its audio device.) The plugin has to stop
		// processing, on the audio thread, before it's deactivated.
		scuff::activate(rig.group.id(), 48000.0);
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		set_gain(&host, dev.id(), 0.25);
		REQUIRE(settles_at(&host, dev.id(), 0.25f));
	}
	SUBCASE("deactivated and activated again") {
		scuff::deactivate(rig.group.id());
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		scuff::activate(rig.group.id(), 96000.0);
		set_gain(&host, dev.id(), 0.25);
		REQUIRE(settles_at(&host, dev.id(), 0.25f));
	}
	CHECK(scuff::get_value(dev.id(), PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("connections between devices in the same sandbox survive a restart") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto a    = scuff::managed_device{make_device(sbox)};
	const auto b    = scuff::managed_device{make_device(sbox)};
	REQUIRE_NOTHROW(scuff::connect(a.id(), 0, b.id(), 0));
	test::host host{rig.group.id()};
	host.add(a.id(), 1.0f);
	host.add_output_only(b.id());
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, b.id(), 1.0f));
	kill_all_sandboxes();
	REQUIRE(test::wait_until([&] { return !scuff::is_running(sbox); }));
	restart_and_wait(rig, sbox, 2);
	// Only device a gets input from the host. If the connection wasn't made again, b would be silent.
	REQUIRE(settles_at(&host, b.id(), 1.0f));
	// The connection is still known about, so it can be undone.
	CHECK_NOTHROW(scuff::disconnect(a.id(), 0, b.id(), 0));
	REQUIRE(settles_at(&host, b.id(), 0.0f));
}

TEST_CASE("an input port with a connection takes its audio from the connection, not the host") {
	rig rig;
	const auto sbox1 = rig.add_sandbox();
	const auto sbox2 = rig.add_sandbox();
	const auto a     = scuff::managed_device{make_device(sbox1)};
	const auto same  = scuff::managed_device{make_device(sbox1)}; // Fed by a connection in the same sandbox.
	const auto other = scuff::managed_device{make_device(sbox2)}; // Fed by a connection from another sandbox.
	REQUIRE_NOTHROW(scuff::connect(a.id(), 0, same.id(), 0));
	REQUIRE_NOTHROW(scuff::connect(a.id(), 0, other.id(), 0));
	test::host host{rig.group.id()};
	host.add(a.id(), 1.0f);
	// The host writes something else to their inputs as well. It's ignored, for both kinds of connection alike.
	// (It used to win for one kind, and lose for the other.)
	host.add(same.id(), 5.0f);
	host.add(other.id(), 5.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	CHECK(settles_at(&host, same.id(), 1.0f));
	CHECK(settles_at(&host, other.id(), 1.0f));
	// Without the connection, the host's input is used again.
	REQUIRE_NOTHROW(scuff::disconnect(a.id(), 0, same.id(), 0));
	REQUIRE_NOTHROW(scuff::disconnect(a.id(), 0, other.id(), 0));
	CHECK(settles_at(&host, same.id(), 5.0f));
	CHECK(settles_at(&host, other.id(), 5.0f));
}

TEST_CASE("an input port can only have one connection") {
	rig rig;
	const auto sbox1 = rig.add_sandbox();
	const auto sbox2 = rig.add_sandbox();
	const auto a = scuff::managed_device{make_device(sbox1)};
	const auto b = scuff::managed_device{make_device(sbox1)};
	const auto c = scuff::managed_device{make_device(sbox1)};
	const auto d = scuff::managed_device{make_device(sbox2)};
	REQUIRE_NOTHROW(scuff::connect(a.id(), 0, c.id(), 0));
	// From the same sandbox, and from a different sandbox.
	CHECK_THROWS(scuff::connect(b.id(), 0, c.id(), 0));
	CHECK_THROWS(scuff::connect(d.id(), 0, c.id(), 0));
	CHECK_THROWS(scuff::connect(a.id(), 0, c.id(), 0));
	// One output can feed several inputs.
	CHECK_NOTHROW(scuff::connect(a.id(), 0, d.id(), 0));
	CHECK_THROWS(scuff::connect(b.id(), 0, d.id(), 0));
	// Once the input is free again it can be connected to something else.
	REQUIRE_NOTHROW(scuff::disconnect(a.id(), 0, c.id(), 0));
	CHECK_NOTHROW(scuff::connect(b.id(), 0, c.id(), 0));
	// Erasing a device frees the inputs it was connected to.
	scuff::erase(a.id());
	CHECK_NOTHROW(scuff::connect(b.id(), 0, d.id(), 0));
}

TEST_CASE("a duplicate which is erased before it is made isn't brought back") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto src  = scuff::managed_device{make_device(sbox)};
	std::optional<scuff::create_device_result> result;
	const auto dup = scuff::duplicate_async(src.id(), sbox, [&](scuff::create_device_result r) { result = r; });
	scuff::erase(dup);
	auto ui = test::make_group_ui();
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return result.has_value(); }));
	REQUIRE(!result->has_value());
	CHECK(result->error().id == dup);
	CHECK(result->error().error == scuff::request_error::failed);
	// Give the sandbox time to have created it, if it was going to.
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	scuff::ui_update(rig.group.id(), ui);
	CHECK(scuff::get_devices(sbox) == std::vector{src.id()});
}

TEST_CASE("a request to a sandbox which has stopped gets an answer") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	kill_all_sandboxes();
	REQUIRE(test::wait_until([&] { return !scuff::is_running(sbox); }));
	std::optional<scuff::request_result<double>> value;
	std::optional<scuff::request_result<scuff::bytes>> state;
	std::optional<scuff::request_result<std::string>> text;
	std::optional<scuff::load_device_result> loaded;
	std::optional<scuff::create_device_result> created;
	std::optional<scuff::create_device_result> duplicated;
	scuff::load_async(dev.id(), {}, [&](scuff::load_device_result r) { loaded = r; });
	const auto new_dev = scuff::create_device_async(sbox, scuff::plugin_type::clap, {test::GAIN_PLUGIN}, [&](scuff::create_device_result r) { created = r; });
	const auto dup_dev = scuff::duplicate_async(dev.id(), sbox, [&](scuff::create_device_result r) { duplicated = r; });
	scuff::get_value_async(dev.id(), {0}, [&](scuff::request_result<double> v) { value = v; });
	scuff::save_async(dev.id(), [&](const scuff::request_result<scuff::bytes>& b) { state = b; });
	scuff::get_value_text_async(dev.id(), {0}, 1.0, [&](scuff::request_result<std::string_view> t) {
		text = t.transform([](std::string_view s) { return std::string{s}; });
	});
	auto ui = test::make_group_ui();
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return value && state && text && loaded && created && duplicated; }));
	CHECK(value->error() == scuff::request_error::sandbox_not_running);
	CHECK(loaded->error() == scuff::request_error::sandbox_not_running);
	REQUIRE(!created->has_value());
	CHECK(created->error().id == new_dev);
	CHECK(created->error().error == scuff::request_error::sandbox_not_running);
	REQUIRE(!duplicated->has_value());
	CHECK(duplicated->error().id == dup_dev);
	CHECK(duplicated->error().error == scuff::request_error::sandbox_not_running);
	CHECK(state->error() == scuff::request_error::sandbox_not_running);
	CHECK(text->error() == scuff::request_error::sandbox_not_running);
	// The blocking versions say so with an exception.
	CHECK_THROWS(std::ignore = scuff::get_value(dev.id(), {0}));
	CHECK_THROWS(std::ignore = scuff::save(dev.id()));
	// Except for these, which say so with the result, because a device which couldn't be created still exists.
	CHECK(scuff::load(dev.id(), {}).error() == scuff::request_error::sandbox_not_running);
	const auto blocking = scuff::create_device(sbox, scuff::plugin_type::clap, {test::GAIN_PLUGIN});
	REQUIRE(!blocking.has_value());
	CHECK(blocking.error().error == scuff::request_error::sandbox_not_running);
	CHECK(scuff::get_devices(sbox).size() == 4);
	for (const auto id : {new_dev, dup_dev, blocking.error().id}) { scuff::erase(id); }
}

TEST_CASE("several devices from one plugin file can be created and erased in any order") {
	// The test plugin refuses to have its entry initialized a second time without being deinitialized in between.
	rig rig;
	const auto sbox = rig.add_sandbox();
	auto a = make_device(sbox);
	auto b = make_device(sbox, test::STALL_PLUGIN);
	scuff::erase(a);
	auto c = make_device(sbox);
	scuff::erase(b);
	scuff::erase(c);
	// The entry was deinitialized when the last device went, so it can be initialized again.
	const auto d = scuff::managed_device{make_device(sbox)};
	CHECK(scuff::was_created_successfully(d.id()));
}

TEST_CASE("a scan with a scanner which doesn't exist still finishes") {
	test::ensure_scanned();
	bool complete = false;
	bool error    = false;
	auto ui = test::make_general_ui();
	ui.on_scan_complete = [&](bool) { complete = true; };
	ui.on_scan_error    = [&](std::string_view) { error = true; };
	REQUIRE_NOTHROW(scuff::scan("/this/scanner/does/not/exist", {}));
	REQUIRE(test::wait_until([&] { scuff::ui_update(ui); return complete; }));
	CHECK(error);
	// Nothing that was already known is forgotten.
	CHECK(bool(scuff::find(scuff::ext::id::plugin{test::GAIN_PLUGIN})));
}

TEST_CASE("shutdown waits for a call to audio_process which is already under way") {
	std::atomic_bool stop = false;
	std::atomic_int calls = 0;
	{
		rig rig;
		const auto sbox = rig.add_sandbox();
		const auto dev  = make_device(sbox);
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		const auto group = rig.group.id();
		std::thread audio{[&] {
			test::host host{group};
			host.add(dev, 1.0f);
			while (!stop) {
				host.process();
				calls++;
			}
		}};
		REQUIRE(test::wait_until([&] { return calls > 100; }));
		// The library goes away while the audio thread is still calling into it.
		scuff::shutdown();
		const auto calls_at_shutdown = calls.load();
		REQUIRE(test::wait_until([&] { return calls > calls_at_shutdown + 100; }));
		stop = true;
		audio.join();
		// The handles let go after the library is gone, which isn't an error.
	}
	scuff::init();
}

TEST_CASE("a request the sandbox can't do is answered with request_error::failed") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	// The test plugin has three parameters.
	const auto no_such_param = scuff::idx::param{99};
	std::optional<scuff::request_result<double>> value;
	scuff::get_value_async(dev.id(), no_such_param, [&](scuff::request_result<double> v) { value = v; });
	auto ui = test::make_group_ui();
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return value.has_value(); }));
	CHECK(value->error() == scuff::request_error::failed);
	CHECK_THROWS(std::ignore = scuff::get_value(dev.id(), no_such_param));
	// A good request still works.
	const auto gain = scuff::get_value(dev.id(), {0});
	CHECK(gain == doctest::Approx(1.0));
}

TEST_CASE("a late confirmation of an earlier activation doesn't count") {
	// If the client took a confirmation of an earlier activation as a confirmation of the latest one, it would start
	// signaling the sandbox while the sandbox was still deactivated, and every cycle would time out until the latest
	// activation was confirmed. Whether that window is hit depends on timing, so the gap is varied.
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = make_device(sbox);
	const auto group = rig.group.id();
	std::atomic_bool stop = false;
	std::atomic_int slow_cycles = 0;
	std::thread audio{[&] {
		test::host host{group};
		host.add(dev, 1.0f);
		while (!stop) {
			// A cycle which waited for a sandbox until the timeout.
			if (host.process() >= std::chrono::milliseconds(15)) {
				slow_cycles++;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}};
	for (int gap_ms = 0; gap_ms < 60; gap_ms += 3) {
		scuff::activate(group, 44100.0);
		scuff::deactivate(group);
		std::this_thread::sleep_for(std::chrono::milliseconds(gap_ms));
		scuff::activate(group, 48000.0);
		std::this_thread::sleep_for(std::chrono::milliseconds(60));
		scuff::deactivate(group);
	}
	stop = true;
	audio.join();
	CHECK(slow_cycles == 0);
	scuff::erase(dev);
}

TEST_CASE("duplicating a device whose plugin isn't known says so straight away") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto src  = scuff::create_device(sbox, scuff::plugin_type::clap, {"no.such.plugin"});
	REQUIRE(!src.has_value());
	const auto start = test::clock::now();
	const auto dup   = scuff::duplicate(scuff::device_id(src), sbox);
	CHECK(test::clock::now() - start < std::chrono::seconds(1));
	REQUIRE(!dup.has_value());
	CHECK(dup.error().error == scuff::request_error::plugin_not_found);
	// The new device exists, waiting for its plugin, like the one it was copied from.
	const auto dup_id = scuff::device_id(dup);
	CHECK(dup_id != scuff::device_id(src));
	CHECK(scuff::get_devices(sbox).size() == 2);
	CHECK(!scuff::was_created_successfully(dup_id));
	scuff::erase(dup_id);
	scuff::erase(scuff::device_id(src));
}

TEST_CASE("erasing a device while its group is active doesn't break CLAP's threading rules on the way out") {
	// The plugin can't be asked about this after it's gone, so it writes how many rules were broken to a file when
	// it's destroyed. (stop_processing used to be called on the main thread, from destroy.)
	const auto log = std::filesystem::temp_directory_path() / std::format("scuff-test-violations-{}.txt", scuff::os::get_process_id());
	std::filesystem::remove(log);
	test::set_env("SCUFF_TEST_PLUGIN_VIOLATION_LOG", log.string().c_str());
	{
		rig rig;
		const auto sbox = rig.add_sandbox();
		test::host host{rig.group.id()};
		auto dev = scuff::managed_device{make_device(sbox)};
		host.add(dev.id(), 1.0f);
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		REQUIRE(settles_at(&host, dev.id(), 1.0f));
		// Erased while audio is running.
		dev = {};
		const auto written = [&log] {
			std::ifstream file{log};
			std::string line;
			return bool(std::getline(file, line));
		};
		CHECK(host.process_until(written));
	}
	test::set_env("SCUFF_TEST_PLUGIN_VIOLATION_LOG", nullptr);
	std::ifstream file{log};
	std::string line;
	REQUIRE(std::getline(file, line));
	CHECK(line == "0");
	file.close();
	std::filesystem::remove(log);
}

TEST_CASE("audio_process ignores devices which aren't in the group it's processing") {
	// Each group's sandboxes are signaled and counted by their own audio thread, so a device from another group can't be
	// read or written in step with them.
	rig rig_a;
	rig rig_b;
	const auto dev_a = scuff::managed_device{make_device(rig_a.add_sandbox())};
	const auto dev_b = scuff::managed_device{make_device(rig_b.add_sandbox())};
	test::host host_a{rig_a.group.id()};
	test::host host_b{rig_b.group.id()};
	host_a.add(dev_a.id(), 1.0f);
	host_a.add(dev_b.id(), 3.0f);
	host_b.add(dev_b.id(), 2.0f);
	scuff::activate(rig_a.group.id(), test::SAMPLE_RATE);
	scuff::activate(rig_b.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host_a, dev_a.id(), 1.0f));
	REQUIRE(settles_at(&host_b, dev_b.id(), 2.0f));
	// The two groups' cycles, in lock step, so their counts are the same. Group A's host only ever gets silence from the
	// device in group B, and doesn't change what goes into it.
	for (int i = 0; i < 200; i++) {
		host_a.process();
		host_b.process();
		REQUIRE(host_a.first_output(dev_b.id()) == 0.0f);
		REQUIRE(host_b.first_output(dev_b.id()) == doctest::Approx(2.0f));
	}
	// Events for it are dropped too.
	set_gain(&host_a, dev_b.id(), 0.5);
	for (int i = 0; i < 50; i++) {
		host_a.process();
		host_b.process();
	}
	CHECK(host_b.first_output(dev_b.id()) == doctest::Approx(2.0f));
}

TEST_CASE("audio_process for a group which doesn't exist gives the host silence") {
	std::vector<float> output(16, 1.0f);
	scuff::group_process gp;
	gp.group = scuff::id::group{987654};
	scuff::audio_output out;
	out.dev_id     = scuff::id::device{1};
	out.port_index = 0;
	out.read_from  = [&output](const float* data) { std::copy_n(data, output.size(), output.begin()); };
	gp.audio_outputs.push_back(out);
	scuff::audio_process(gp);
	CHECK(std::ranges::all_of(output, [](float f) { return f == 0.0f; }));
}

TEST_CASE("an autosave interval of zero means as often as possible, and is kept when the sandbox restarts") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	CHECK_THROWS(scuff::set_autosave_interval(dev.id(), std::chrono::milliseconds(-1)));
	scuff::set_autosave_interval(dev.id(), std::chrono::milliseconds(0));
	restart_and_wait(rig, sbox, 1);
	std::atomic<int> saves = 0;
	scuff::set_autosave_callback(dev.id(), [&saves](const scuff::bytes&) { saves++; });
	auto ui = test::make_group_ui();
	// The default interval is a second. As often as possible is much less than that. It's measured a few times, and the
	// quickest is used, so a slow moment on a busy machine doesn't fail the test.
	auto quickest = std::chrono::milliseconds::max();
	for (int i = 0; i < 3; i++) {
		saves = 0;
		const auto start = test::clock::now();
		scuff::push_event(dev.id(), test::make_param_event(dev.id(), 0, 0.1 * (i + 1)).event);
		REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return saves > 0; }));
		quickest = std::min(quickest, std::chrono::duration_cast<std::chrono::milliseconds>(test::clock::now() - start));
	}
	CHECK(quickest < std::chrono::milliseconds(scuff::DEFAULT_AUTOSAVE_MS / 2));
}
