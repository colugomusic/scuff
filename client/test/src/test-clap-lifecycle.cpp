// Tests which start real sandbox processes and run the test plugin (client/test/plugin) in them.

#include "test-utils.hpp"
#include <limits>
#include <numeric>
#include <optional>
#include <random>
#include <tuple>

namespace {

using test::rig;
using test::make_device;
using test::set_gain;
using test::settles_at;

} // namespace

TEST_CASE("a device processes audio") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, dev.id(), 0.5);
	REQUIRE(settles_at(&host, dev.id(), 0.5f));
	CHECK(host.output(dev.id()).size() == scuff::floats_per_buffer(host.config));
}

namespace {

auto check_audio_config(scuff::audio_config config) -> void {
	CAPTURE(config.vector_size);
	CAPTURE(config.channel_count);
	rig rig{config};
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id(), config};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, dev.id(), 0.25);
	REQUIRE(host.process_until([&] {
		const auto& out = host.output(dev.id());
		return out.size() == scuff::floats_per_buffer(config) && out[0] == doctest::Approx(0.25f);
	}));
	const auto& out = host.output(dev.id());
	REQUIRE(out.size() == size_t(config.vector_size) * config.channel_count);
	// The test plugin has a stereo port. Channels which exist in both the plugin and the shared memory buffer get the audio.
	// If the buffers are wider than the plugin's port, the extra channels are never written. If they are narrower, the
	// channels which don't fit are lost.
	const auto channels_with_audio = std::min<uint32_t>(2, config.channel_count);
	for (uint32_t c = 0; c < channels_with_audio; c++) {
		for (uint32_t i = 0; i < config.vector_size; i++) {
			REQUIRE(out[c * config.vector_size + i] == doctest::Approx(0.25f));
		}
	}
	for (uint32_t c = channels_with_audio; c < config.channel_count; c++) {
		for (uint32_t i = 0; i < config.vector_size; i++) {
			REQUIRE(out[c * config.vector_size + i] == 0.0f);
		}
	}
}

} // namespace

TEST_CASE("the audio config is not fixed") {
	SUBCASE("64 frames, 2 channels")  { check_audio_config({64, 2}); }
	SUBCASE("512 frames, 2 channels") { check_audio_config({512, 2}); }
	SUBCASE("256 frames, 4 channels") { check_audio_config({256, 4}); }
	SUBCASE("128 frames, 1 channel")  { check_audio_config({128, 1}); }
}

TEST_CASE("an invalid audio config is refused") {
	test::ensure_scanned();
	CHECK_THROWS(std::ignore = scuff::create_group(nullptr, {0, 2}));
	CHECK_THROWS(std::ignore = scuff::create_group(nullptr, {256, 0}));
	CHECK_THROWS(std::ignore = scuff::create_group(nullptr, {scuff::MAX_VECTOR_SIZE + 1, 2}));
}

TEST_CASE("devices in a sandbox run in the order they are connected") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto a = scuff::managed_device{make_device(sbox)};
	const auto b = scuff::managed_device{make_device(sbox)};
	const auto c = scuff::managed_device{make_device(sbox)};
	// Connect them in an order which is not the order they were made in.
	REQUIRE_NOTHROW(scuff::connect(b.id(), 0, c.id(), 0));
	REQUIRE_NOTHROW(scuff::connect(a.id(), 0, b.id(), 0));
	test::host host{rig.group.id()};
	host.add(a.id(), 1.0f);
	host.add_output_only(b.id());
	host.add_output_only(c.id());
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	for (const auto dev : {a.id(), b.id(), c.id()}) { set_gain(&host, dev, 0.5); }
	REQUIRE(settles_at(&host, c.id(), 0.125f));
	// If the devices ran in the wrong order, the input would reach the output one buffer late for each step.
	host.set_input(a.id(), 2.0f);
	host.process();
	CHECK(host.first_output(c.id()) == doctest::Approx(0.25f));
}

TEST_CASE("devices in different sandboxes can be connected") {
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
	CHECK_NOTHROW(scuff::disconnect(a.id(), 0, b.id(), 0));
	REQUIRE(settles_at(&host, b.id(), 0.0f));
}

TEST_CASE("connections to ports which don't exist are refused") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto a = scuff::managed_device{make_device(sbox)};
	const auto b = scuff::managed_device{make_device(sbox)};
	// The test plugin has one input and one output.
	CHECK_THROWS(scuff::connect(a.id(), 1, b.id(), 0));
	CHECK_THROWS(scuff::connect(a.id(), 0, b.id(), 1));
	CHECK_THROWS(scuff::connect(a.id(), 1000, b.id(), 0));
	CHECK_NOTHROW(scuff::connect(a.id(), 0, b.id(), 0));
}

TEST_CASE("more events than fit in a buffer don't break the audio thread") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	for (int i = 0; i < 1000; i++) { set_gain(&host, dev.id(), 0.5); }
	// And for a device which doesn't exist (any more.)
	for (int i = 0; i < 10; i++) { host.events.push_back(test::make_param_event(scuff::id::device{123456}, 0, 0.5)); }
	CHECK_NOTHROW(host.process());
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, dev.id(), 0.5f));
	// And with nobody to drain them (a sandbox that isn't running audio, because the group is not active.)
	scuff::deactivate(rig.group.id());
	for (int i = 0; i < 1000; i++) { set_gain(&host, dev.id(), 0.5); }
	for (int i = 0; i < 5; i++) { CHECK_NOTHROW(host.process()); }
}

TEST_CASE("an event which makes no sense is dropped") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	// No type in the header, a parameter which doesn't exist, and a time far past the end of the vector.
	scuff::events::param_value bad{};
	host.events.push_back({dev.id(), bad});
	auto bad_param = test::make_param_event(dev.id(), 999, 0.5);
	host.events.push_back(bad_param);
	auto late = test::make_param_event(dev.id(), 0, 0.5);
	std::get<scuff::events::param_value>(late.event).header.time = 1'000'000;
	host.events.push_back(late);
	REQUIRE(settles_at(&host, dev.id(), 0.5f));
	CHECK(scuff::is_running(sbox));
}

TEST_CASE("state round trip") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, dev.id(), 0.5);
	REQUIRE(settles_at(&host, dev.id(), 0.5f));
	const auto state = scuff::save(dev.id());
	REQUIRE(!state.empty());
	set_gain(&host, dev.id(), 1.0);
	REQUIRE(settles_at(&host, dev.id(), 1.0f));
	CHECK(scuff::load(dev.id(), state));
	REQUIRE(settles_at(&host, dev.id(), 0.5f));
}

TEST_CASE("states much bigger than the message queue") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	// The test plugin keeps anything it doesn't recognise as a blob and writes it back out when it's saved.
	std::vector<std::byte> blob(6 * 1024 * 1024);
	std::mt19937 gen{1234};
	for (auto& b : blob) { b = std::byte(gen()); }
	// Start with a byte which makes sure this isn't mistaken for the plugin's own header.
	blob[0] = std::byte{0};
	const auto start = test::clock::now();
	REQUIRE(scuff::load(dev.id(), blob));
	const auto saved = scuff::save(dev.id());
	// The sandbox survived all that, and the heartbeat didn't starve while the message was queued.
	CHECK(scuff::is_running(sbox));
	CHECK(test::clock::now() - start < std::chrono::seconds(30));
	REQUIRE(saved.size() >= blob.size());
	CHECK(std::equal(blob.begin(), blob.end(), saved.end() - blob.size()));
}

TEST_CASE("sandbox stays alive while a big state is loading") {
	// Loading a big state takes the sandbox more than one frame. It must still be answering the heartbeat.
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	std::vector<std::byte> blob(8 * 1024 * 1024, std::byte{1});
	blob[0] = std::byte{0};
	bool done = false;
	scuff::load_async(dev.id(), blob, [&done](scuff::load_device_result) { done = true; });
	const auto deadline = test::clock::now() + std::chrono::seconds(30);
	while (!done && test::clock::now() < deadline) {
		scuff::ui_update(rig.group.id(), test::make_group_ui());
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	CHECK(done);
	CHECK(scuff::is_running(sbox));
}

TEST_CASE("parameter text can be empty") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	// The test plugin's stall_ms parameter shows nothing at all when it is zero.
	std::string text = "not empty";
	const auto start = test::clock::now();
	REQUIRE_NOTHROW(text = scuff::get_value_text(dev.id(), {1}, 0.0));
	CHECK(text.empty());
	CHECK(test::clock::now() - start < std::chrono::seconds(3));
	CHECK(scuff::get_value_text(dev.id(), {1}, 5.0) == "5.000000");
}

TEST_CASE("parameter values") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	CHECK(scuff::get_param_count(dev.id()) == 16);
	CHECK(scuff::get_value(dev.id(), {0}) == doctest::Approx(1.0));
	CHECK(scuff::find(dev.id(), scuff::ext::id::param{0}).value == 0);
}

TEST_CASE("autosave") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	std::atomic<int> saves = 0;
	std::thread::id callback_thread;
	REQUIRE_NOTHROW(scuff::set_autosave_callback(dev.id(), [&](const scuff::bytes& bytes) { saves++; callback_thread = std::this_thread::get_id(); }));
	REQUIRE_NOTHROW(scuff::set_autosave_interval(dev.id(), std::chrono::milliseconds(50)));
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, dev.id(), 0.5);
	const auto ui = test::make_group_ui();
	REQUIRE(host.process_until([&] {
		scuff::ui_update(rig.group.id(), ui);
		return saves > 0;
	}));
	// The callback is called by ui_update, in the calling thread.
	CHECK(callback_thread == std::this_thread::get_id());
}

// A device is autosaved when something might have changed its state, but if its state is the same as the one the client
// was last sent, it isn't sent again. (Some plugins say they've changed when they haven't.)
TEST_CASE("an autosave which would be the same as the last one isn't sent") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	std::atomic<int> saves = 0;
	REQUIRE_NOTHROW(scuff::set_autosave_callback(dev.id(), [&](const scuff::bytes&) { saves++; }));
	REQUIRE_NOTHROW(scuff::set_autosave_interval(dev.id(), std::chrono::milliseconds(50)));
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	const auto ui = test::make_group_ui();
	const auto run_for_a_while = [&] {
		for (int i = 0; i < 30; i++) { host.process(); scuff::ui_update(rig.group.id(), ui); std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
	};
	set_gain(&host, dev.id(), 0.5);
	REQUIRE(host.process_until([&] { scuff::ui_update(rig.group.id(), ui); return saves > 0; }));
	run_for_a_while();
	saves = 0;
	// The same value again marks the device dirty, but its state hasn't changed.
	set_gain(&host, dev.id(), 0.5);
	run_for_a_while();
	CHECK(saves == 0);
	// A real change is sent.
	set_gain(&host, dev.id(), 0.25);
	CHECK(host.process_until([&] { scuff::ui_update(rig.group.id(), ui); return saves > 0; }));
}

// The autosave which was scheduled with the old interval isn't waited for when the interval is made shorter.
TEST_CASE("a shorter autosave interval takes effect straight away") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	std::atomic<int> saves = 0;
	REQUIRE_NOTHROW(scuff::set_autosave_callback(dev.id(), [&](const scuff::bytes&) { saves++; }));
	REQUIRE_NOTHROW(scuff::set_autosave_interval(dev.id(), std::chrono::hours(1)));
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	const auto ui = test::make_group_ui();
	// Long enough for the sandbox to have scheduled the next autosave an hour from now, even if it first scheduled one
	// with the default interval (before it was told the interval.)
	const auto until = test::clock::now() + std::chrono::milliseconds(1500);
	CHECK(host.process_until([&] { scuff::ui_update(rig.group.id(), ui); return test::clock::now() > until; }));
	set_gain(&host, dev.id(), 0.5);
	const auto before = saves.load();
	REQUIRE_NOTHROW(scuff::set_autosave_interval(dev.id(), std::chrono::milliseconds(50)));
	CHECK(host.process_until([&] { scuff::ui_update(rig.group.id(), ui); return saves > before; }, std::chrono::seconds(3)));
}

// A plugin's read-only parameters are outputs (meters and the like), so a change to one isn't a change to its state, and
// the plugin isn't asked to save it for one.
TEST_CASE("a meter doesn't make a CLAP plugin save its state") {
	static constexpr auto PARAM_SAVES = scuff::idx::param{15};
	rig rig;
	test::set_env("SCUFF_TEST_PLUGIN_METER", "1");
	const auto sbox = rig.add_sandbox();
	test::set_env("SCUFF_TEST_PLUGIN_METER", nullptr);
	const auto dev = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	REQUIRE_NOTHROW(scuff::set_autosave_interval(dev.id(), std::chrono::milliseconds(20)));
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	const auto is_meter = [&dev](const scuff::output_event& e) {
		const auto pv = std::get_if<scuff::events::param_value>(&e.event);
		return e.device_id == dev.id() && pv && pv->param == PARAM_SAVES.value;
	};
	REQUIRE(host.process_until([&] { return std::ranges::count_if(host.output_events, is_meter) > 10; }));
	const auto saves = scuff::get_value(dev.id(), PARAM_SAVES);
	const auto meters = std::ranges::count_if(host.output_events, is_meter);
	for (int i = 0; i < 50; i++) { host.process(); std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
	REQUIRE(std::ranges::count_if(host.output_events, is_meter) > meters);
	CHECK(scuff::get_value(dev.id(), PARAM_SAVES) == saves);
	// A real change is still saved.
	set_gain(&host, dev.id(), 0.5);
	CHECK(host.process_until([&] { return scuff::get_value(dev.id(), PARAM_SAVES) > saves; }));
}

// Duplicating a device asks its sandbox for its state, which the client gives to the copy but doesn't keep as the
// source's saved state. The source's next autosave has to be sent even though it's the same bytes.
TEST_CASE("a device changed and then duplicated is still autosaved") {
	rig rig;
	const auto sbox1 = rig.add_sandbox();
	const auto sbox2 = rig.add_sandbox();
	const auto src   = scuff::managed_device{make_device(sbox1)};
	test::host host{rig.group.id()};
	host.add(src.id(), 1.0f);
	std::atomic<int> saves = 0;
	REQUIRE_NOTHROW(scuff::set_autosave_callback(src.id(), [&](const scuff::bytes&) { saves++; }));
	// No autosave yet.
	REQUIRE_NOTHROW(scuff::set_autosave_interval(src.id(), std::chrono::hours(1)));
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, src.id(), 0.5);
	REQUIRE(settles_at(&host, src.id(), 0.5f));
	const auto result = scuff::duplicate(src.id(), sbox2);
	REQUIRE(result.has_value());
	const auto dst = scuff::managed_device{scuff::device_id(result)};
	// Now the change is autosaved.
	REQUIRE_NOTHROW(scuff::set_autosave_interval(src.id(), std::chrono::milliseconds(50)));
	const auto ui = test::make_group_ui();
	CHECK(host.process_until([&] { scuff::ui_update(rig.group.id(), ui); return saves > 0; }));
}

TEST_CASE("duplicate a device") {
	rig rig;
	const auto sbox1 = rig.add_sandbox();
	const auto sbox2 = rig.add_sandbox();
	const auto src = scuff::managed_device{make_device(sbox1)};
	test::host host{rig.group.id()};
	host.add(src.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, src.id(), 0.5);
	REQUIRE(settles_at(&host, src.id(), 0.5f));
	const auto result = scuff::duplicate(src.id(), sbox2);
	REQUIRE(result.has_value());
	const auto dst = scuff::managed_device{scuff::device_id(result)};
	// The result only arrives once the state has been loaded, so the copy already has the same state.
	CHECK(std::abs(scuff::get_value(dst.id(), {0}) - 0.5) < 1e-9);
}

TEST_CASE("a duplicate is connected and named before its source's state has arrived") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto src  = scuff::managed_device{make_device(sbox)};
	std::optional<scuff::create_device_result> created;
	const auto dup = scuff::managed_device{scuff::duplicate_async(src.id(), sbox, [&created](scuff::create_device_result r) { created = r; })};
	// The duplicate doesn't exist in the sandbox yet: it's waiting for the source's state. These used to be sent to the
	// sandbox straight away, which didn't have the device, and were lost.
	REQUIRE_NOTHROW(scuff::connect(src.id(), 0, dup.id(), 0));
	REQUIRE_NOTHROW(scuff::set_track_name(dup.id(), "dup"));
	REQUIRE_NOTHROW(scuff::set_autosave_interval(dup.id(), std::chrono::seconds(5)));
	std::vector<std::string> errors;
	auto ui = test::make_group_ui();
	ui.on_sbox_error = [&errors](scuff::id::sandbox, std::string_view error) { errors.emplace_back(error); };
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return created.has_value(); }));
	REQUIRE(created->has_value());
	test::host host{rig.group.id()};
	host.add(src.id(), 1.0f);
	host.add_output_only(dup.id());
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, src.id(), 0.5);
	set_gain(&host, dup.id(), 0.5);
	REQUIRE(settles_at(&host, dup.id(), 0.25f));
	scuff::ui_update(rig.group.id(), ui);
	CHECK(errors.empty());
	// Disconnecting works too, now that the sandbox knows about the connection.
	CHECK_NOTHROW(scuff::disconnect(src.id(), 0, dup.id(), 0));
	REQUIRE(settles_at(&host, dup.id(), 0.0f));
	scuff::ui_update(rig.group.id(), ui);
	CHECK(errors.empty());
}

TEST_CASE("asking for a plugin which isn't known fails straight away, async too") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	std::optional<scuff::create_device_result> created;
	const auto dev = scuff::create_device_async(sbox, scuff::plugin_type::clap, {"no.such.plugin"}, [&created](scuff::create_device_result r) { created = r; });
	auto ui = test::make_group_ui();
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return created.has_value(); }));
	REQUIRE(!created->has_value());
	CHECK(created->error().error == scuff::request_error::plugin_not_found);
	CHECK(created->error().id == dev);
	// Things set on it are kept for if it's ever created, and aren't sent to a sandbox which doesn't have it.
	const auto other = scuff::managed_device{make_device(sbox)};
	std::vector<std::string> errors;
	ui.on_sbox_error = [&errors](scuff::id::sandbox, std::string_view error) { errors.emplace_back(error); };
	CHECK_NOTHROW(scuff::connect(other.id(), 0, dev, 0));
	CHECK_NOTHROW(scuff::set_track_name(dev, "x"));
	CHECK_NOTHROW(scuff::disconnect(other.id(), 0, dev, 0));
	// A round trip: the sandbox handles messages in order, so any error it had about them has arrived by the time this returns.
	std::ignore = scuff::save(other.id());
	scuff::ui_update(rig.group.id(), ui);
	CHECK(errors.empty());
	scuff::erase(dev);
}

TEST_CASE("a duplicate whose plugin rejects the state says so, and still exists") {
	rig rig;
	const auto sbox1 = rig.add_sandbox();
	test::set_env("SCUFF_TEST_PLUGIN_REJECT_STATE", "1");
	const auto sbox2 = rig.add_sandbox();
	test::set_env("SCUFF_TEST_PLUGIN_REJECT_STATE", nullptr);
	const auto src = scuff::managed_device{make_device(sbox1)};
	SUBCASE("synchronous") {
		const auto result = scuff::duplicate(src.id(), sbox2);
		REQUIRE_FALSE(result.has_value());
		CHECK(result.error().error == scuff::request_error::state_load_failed);
		const auto dst = scuff::managed_device{result.error().id};
		const auto devices = scuff::get_devices(sbox2);
		CHECK(std::ranges::find(devices, dst.id()) != devices.end());
	}
	SUBCASE("asynchronous") {
		std::optional<scuff::create_device_result> result;
		const auto dst = scuff::managed_device{scuff::duplicate_async(src.id(), sbox2, [&](scuff::create_device_result r) { result = r; })};
		auto ui = test::make_group_ui();
		REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return result.has_value(); }));
		REQUIRE_FALSE(result->has_value());
		CHECK(result->error().error == scuff::request_error::state_load_failed);
		CHECK(result->error().id == dst.id());
	}
}

TEST_CASE("erasing a device removes it from its sandbox") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	auto a = scuff::create_device(sbox, scuff::plugin_type::clap, {test::GAIN_PLUGIN});
	auto b = scuff::create_device(sbox, scuff::plugin_type::clap, {test::GAIN_PLUGIN});
	REQUIRE(a.has_value());
	REQUIRE(b.has_value());
	CHECK(scuff::get_devices(sbox).size() == 2);
	REQUIRE_NOTHROW(scuff::connect(scuff::device_id(a), 0, scuff::device_id(b), 0));
	REQUIRE_NOTHROW(scuff::erase(scuff::device_id(a)));
	CHECK(scuff::get_devices(sbox).size() == 1);
	CHECK_THROWS(std::ignore = scuff::get_port_info(scuff::device_id(a)));
	// The sandbox is fine, and the remaining device still works.
	test::host host{rig.group.id()};
	host.add(scuff::device_id(b), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, scuff::device_id(b), 0.5);
	REQUIRE(settles_at(&host, scuff::device_id(b), 0.5f));
	CHECK(scuff::is_running(sbox));
	REQUIRE_NOTHROW(scuff::erase(scuff::device_id(b)));
}

TEST_CASE("managed handles don't throw when the thing they refer to is already gone") {
	test::ensure_scanned();
	const auto group = scuff::create_group(nullptr);
	const auto sbox  = scuff::create_sandbox(group, test::sbox_exe_path());
	const auto dev   = scuff::create_device(sbox, scuff::plugin_type::clap, {test::GAIN_PLUGIN});
	REQUIRE(dev.has_value());
	{
		scuff::managed_group g{group};
		scuff::managed_sandbox s{sbox};
		scuff::managed_device d{scuff::device_id(dev)};
		// Erase them out from under the handles. If the destructors threw, they would terminate the program.
		scuff::erase(scuff::device_id(dev));
		scuff::erase(sbox);
		scuff::erase(group);
	}
	CHECK(true);
}

TEST_CASE("using handles after the group is gone is an error, not a crash") {
	test::ensure_scanned();
	const auto group = scuff::create_group(nullptr);
	scuff::erase(group);
	CHECK_THROWS(std::ignore = scuff::create_sandbox(group, test::sbox_exe_path()));
	CHECK_THROWS(scuff::activate(group, 44100.0));
	// Except this one, which a host may keep calling until its own teardown.
	CHECK_NOTHROW(scuff::ui_update(group, test::make_group_ui()));
}

TEST_CASE("a sandbox can be restarted with several devices") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	std::vector<scuff::managed_device> devices;
	for (int i = 0; i < 3; i++) { devices.emplace_back(make_device(sbox)); }
	test::host host{rig.group.id()};
	for (const auto& d : devices) { host.add(d.id(), 1.0f); }
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, devices[0].id(), 0.5);
	set_gain(&host, devices[1].id(), 0.25);
	REQUIRE(settles_at(&host, devices[0].id(), 0.5f));
	REQUIRE(settles_at(&host, devices[1].id(), 0.25f));
	// Save the state of devices 0 and 1 (device 2 is never saved, so there is nothing to restore for it.)
	std::ignore = scuff::save(devices[0].id());
	std::ignore = scuff::save(devices[1].id());
	int late_created = 0;
	auto ui = test::make_group_ui();
	ui.on_device_late_create = [&](scuff::create_device_result r) { if (r.has_value()) { late_created++; } };
	scuff::panic();
	REQUIRE_NOTHROW(scuff::restart(sbox, test::sbox_exe_path()));
	const auto deadline = test::clock::now() + std::chrono::seconds(20);
	while (late_created < 3 && test::clock::now() < deadline) {
		scuff::ui_update(rig.group.id(), ui);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	CHECK(late_created == 3);
	for (const auto& d : devices) { CHECK(scuff::was_created_successfully(d.id())); }
	// The saved states are put back, once the load has gone through.
	REQUIRE(settles_at(&host, devices[0].id(), 0.5f));
	REQUIRE(settles_at(&host, devices[1].id(), 0.25f));
	CHECK(scuff::is_running(sbox));
}

TEST_CASE("a sandbox which has crashed can be restarted") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, dev.id(), 0.5);
	REQUIRE(settles_at(&host, dev.id(), 0.5f));
	std::ignore = scuff::save(dev.id());
	// Something goes wrong in the sandbox. Audio carries on (silently) while that's the case.
	test::kill_all_sandboxes();
	REQUIRE(test::wait_until([&] { return !scuff::is_running(sbox); }));
	for (int i = 0; i < 5; i++) {
		CHECK_NOTHROW(host.process());
		CHECK(host.first_output(dev.id()) == 0.0f);
	}
	bool restored = false;
	auto ui = test::make_group_ui();
	ui.on_device_late_create = [&](scuff::create_device_result r) { restored = r.has_value(); };
	REQUIRE_NOTHROW(scuff::restart(sbox, test::sbox_exe_path()));
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return restored; }, std::chrono::seconds(20)));
	REQUIRE(settles_at(&host, dev.id(), 0.5f));
}

TEST_CASE("a sandbox restarted after a state was loaded brings back that state") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto a    = scuff::managed_device{make_device(sbox)};
	const auto b    = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(a.id(), 1.0f);
	host.add(b.id(), 1.0f);
	// So that the only saves of b are the ones the test makes.
	REQUIRE_NOTHROW(scuff::set_autosave_interval(b.id(), std::chrono::hours(1)));
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, a.id(), 0.5);
	set_gain(&host, b.id(), 0.25);
	REQUIRE(settles_at(&host, a.id(), 0.5f));
	REQUIRE(settles_at(&host, b.id(), 0.25f));
	const auto state_a = scuff::save(a.id());
	std::ignore        = scuff::save(b.id());
	// The plugin doesn't say that its state has changed, because it was the host which changed it.
	REQUIRE(scuff::load(b.id(), state_a).has_value());
	REQUIRE(settles_at(&host, b.id(), 0.5f));
	test::kill_all_sandboxes();
	REQUIRE(test::wait_until([&] { return !scuff::is_running(sbox); }));
	int restored = 0;
	auto ui = test::make_group_ui();
	ui.on_device_late_create = [&](scuff::create_device_result r) { restored += r.has_value(); };
	REQUIRE_NOTHROW(scuff::restart(sbox, test::sbox_exe_path()));
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return restored == 2; }, std::chrono::seconds(20)));
	CHECK(settles_at(&host, b.id(), 0.5f));
}

TEST_CASE("a device is autosaved after a state is loaded into it") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	std::atomic<int> saves = 0;
	REQUIRE_NOTHROW(scuff::set_autosave_callback(dev.id(), [&](const scuff::bytes&) { saves++; }));
	REQUIRE_NOTHROW(scuff::set_autosave_interval(dev.id(), std::chrono::milliseconds(50)));
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	const auto ui = test::make_group_ui();
	set_gain(&host, dev.id(), 0.5);
	REQUIRE(host.process_until([&] { scuff::ui_update(rig.group.id(), ui); return saves > 0; }));
	const auto state = scuff::save(dev.id());
	// Nothing changes now, so there's nothing more to autosave.
	for (int i = 0; i < 20; i++) { host.process(); scuff::ui_update(rig.group.id(), ui); std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
	saves = 0;
	for (int i = 0; i < 20; i++) { host.process(); scuff::ui_update(rig.group.id(), ui); std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
	REQUIRE(saves == 0);
	REQUIRE(scuff::load(dev.id(), state).has_value());
	CHECK(host.process_until([&] { scuff::ui_update(rig.group.id(), ui); return saves > 0; }));
}

TEST_CASE("restarting a group which was never activated doesn't activate it at zero hertz") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	REQUIRE_NOTHROW(scuff::restart(sbox, test::sbox_exe_path()));
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
	CHECK(scuff::is_running(sbox));
	// Now the group is activated for real and it works.
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	REQUIRE(test::wait_until([&] { return scuff::was_created_successfully(dev.id()); }));
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, dev.id(), 1.0f));
}

TEST_CASE("a plugin which isn't known yet") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev = scuff::create_device(sbox, scuff::plugin_type::clap, {"no.such.plugin"});
	REQUIRE(!dev.has_value());
	CHECK(dev.error().error == scuff::request_error::plugin_not_found);
	CHECK(!scuff::was_created_successfully(scuff::device_id(dev)));
	CHECK(std::string{scuff::get_error(scuff::device_id(dev))} == "Plugin not found.");
	// Restarting a sandbox with a device like that can't restore it, but it doesn't make the restart fail.
	CHECK_NOTHROW(scuff::restart(sbox, test::sbox_exe_path()));
	CHECK(scuff::is_running(sbox));
	scuff::erase(scuff::device_id(dev));
}

TEST_CASE("calls that don't have a device") {
	test::ensure_scanned();
	CHECK_THROWS(std::ignore = scuff::get_value({scuff::id::device{99999}}, {0}));
	CHECK_THROWS(std::ignore = scuff::save(scuff::id::device{99999}));
	CHECK_THROWS(std::ignore = scuff::load(scuff::id::device{99999}, {}));
	CHECK_THROWS(scuff::set_autosave_callback(scuff::id::device{99999}, [](const scuff::bytes&) {}));
	CHECK_THROWS(scuff::set_autosave_interval(scuff::id::device{99999}, std::chrono::seconds(1)));
}

TEST_CASE("device_state can be waited for on the ui thread") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	// This used to wait for a ui_update which couldn't happen because this thread was the one waiting.
	const auto state = scuff::device_state::save_async(dev.id());
	REQUIRE(state);
	CHECK(!state.get_bytes().empty());
	CHECK(state.is_ready());
}

TEST_CASE("the library can't be used before init, or after shutdown") {
	scuff::shutdown();
	CHECK_THROWS(std::ignore = scuff::create_group(nullptr));
	CHECK_THROWS(std::ignore = scuff::get_working_plugins());
	CHECK_THROWS(scuff::ui_update(test::make_general_ui()));
	// This one is called from audio threads, which can be a moment behind. It isn't an error.
	scuff::group_process gp;
	gp.group = scuff::id::group{1};
	CHECK_NOTHROW(scuff::audio_process(gp));
	// Handles being let go of is not an error either, whatever the state of the library.
	CHECK_NOTHROW(scuff::unref(scuff::id::group{1}));
	scuff::init();
	CHECK_NOTHROW(std::ignore = scuff::create_group(nullptr));
}

TEST_CASE("ui_update insists on every callback being there") {
	test::ensure_scanned();
	scuff::managed_group group{scuff::create_group(nullptr)};
	auto general = test::make_general_ui();
	general.on_scan_started = nullptr;
	CHECK_THROWS(scuff::ui_update(general));
	auto group_ui = test::make_group_ui();
	group_ui.on_device_late_create = nullptr;
	CHECK_THROWS(scuff::ui_update(group.id(), group_ui));
	CHECK_NOTHROW(scuff::ui_update(group.id(), test::make_group_ui()));
}

TEST_CASE("scanning again doesn't make a second copy of everything") {
	test::ensure_scanned();
	const auto count_before = scuff::get_working_plugins().size();
	const auto id_before    = scuff::find(scuff::ext::id::plugin{test::GAIN_PLUGIN});
	REQUIRE(count_before > 0);
	// Scan the same files again.
	bool complete = false;
	auto ui = test::make_general_ui();
	ui.on_scan_complete = [&complete](bool) { complete = true; };
	REQUIRE_NOTHROW(scuff::scan(test::scan_exe_path(), {}));
	REQUIRE(test::wait_until([&] { scuff::ui_update(ui); return complete; }, std::chrono::seconds(60)));
	CHECK(scuff::get_working_plugins().size() == count_before);
	// It's the same plugin. Anything which holds its ID is still holding the right one.
	CHECK(scuff::find(scuff::ext::id::plugin{test::GAIN_PLUGIN}) == id_before);
}

TEST_CASE("a plugin which is found after a device asked for it is created late") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	// Ask for a plugin which exists but pretend we haven't scanned for it by using the id of a plugin which doesn't exist yet.
	// (We can't hide the test plugin, so this only checks that nothing bad happens to a device whose plugin never turns up.)
	const auto dev = scuff::create_device(sbox, scuff::plugin_type::clap, {"never.found"});
	CHECK(!dev.has_value());
	bool complete = false;
	auto ui = test::make_general_ui();
	ui.on_scan_complete = [&complete](bool) { complete = true; };
	REQUIRE_NOTHROW(scuff::scan(test::scan_exe_path(), {scuff::scan_flags::retry_failed_devices}));
	REQUIRE(test::wait_until([&] { scuff::ui_update(ui); return complete; }, std::chrono::seconds(60)));
	CHECK(!scuff::was_created_successfully(scuff::device_id(dev)));
	scuff::erase(scuff::device_id(dev));
}

TEST_CASE("the host is told when a sandbox has started") {
	rig rig;
	std::vector<scuff::id::sandbox> started;
	auto ui = test::make_group_ui();
	ui.on_sbox_started = [&](scuff::id::sandbox sbox) { started.push_back(sbox); };
	const auto sbox = rig.add_sandbox();
	scuff::ui_update(rig.group.id(), ui);
	REQUIRE(started.size() == 1);
	CHECK(started[0] == sbox);
}

namespace {

// Processes until the device's output settles at `expected`. Says whether any cycle on the way had the output which the
// test plugin makes with its default state (a gain of 1, with an input of 1.)
[[nodiscard]]
auto settles_without_default_state(test::host* host, scuff::id::device dev, float expected, bool* saw_default) -> bool {
	return host->process_until([&] {
		const auto& out = host->output(dev);
		if (std::ranges::any_of(out, [](float f) { return f == doctest::Approx(1.0f); })) {
			*saw_default = true;
		}
		return !out.empty() && std::ranges::all_of(out, [expected](float f) { return f == doctest::Approx(expected); });
	});
}

} // namespace

TEST_CASE("a device which a restarted sandbox makes again never plays with the plugin's default state") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, dev.id(), 0.5);
	REQUIRE(settles_at(&host, dev.id(), 0.5f));
	// So that it's restored with this state.
	std::ignore = scuff::save(dev.id());
	test::kill_all_sandboxes();
	REQUIRE(test::wait_until([&] { return !scuff::is_running(sbox); }));
	bool restored = false;
	auto ui = test::make_group_ui();
	ui.on_device_late_create = [&](scuff::create_device_result r) { restored = r.has_value(); };
	REQUIRE_NOTHROW(scuff::restart(sbox, test::sbox_exe_path()));
	bool saw_default = false;
	REQUIRE(settles_without_default_state(&host, dev.id(), 0.5f, &saw_default));
	CHECK(!saw_default);
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return restored; }));
}

TEST_CASE("a duplicate never plays with the plugin's default state") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto src  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(src.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	set_gain(&host, src.id(), 0.5);
	REQUIRE(settles_at(&host, src.id(), 0.5f));
	std::optional<scuff::create_device_result> result;
	const auto dup = scuff::managed_device{scuff::duplicate_async(src.id(), sbox, [&](scuff::create_device_result r) { result = r; })};
	host.add(dup.id(), 1.0f);
	bool saw_default = false;
	REQUIRE(settles_without_default_state(&host, dup.id(), 0.5f, &saw_default));
	CHECK(!saw_default);
	const auto ui = test::make_group_ui();
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return result.has_value(); }));
	CHECK(result->has_value());
}

TEST_CASE("a group can't be activated at a sample rate which isn't a positive number") {
	rig rig;
	CHECK_THROWS(scuff::activate(rig.group.id(), 0.0));
	CHECK_THROWS(scuff::activate(rig.group.id(), -44100.0));
	CHECK_THROWS(scuff::activate(rig.group.id(), std::numeric_limits<double>::quiet_NaN()));
	CHECK_THROWS(scuff::activate(rig.group.id(), std::numeric_limits<double>::infinity()));
	CHECK_NOTHROW(scuff::activate(rig.group.id(), test::SAMPLE_RATE));
}

TEST_CASE("asking about a device which its sandbox doesn't have fails straight away, and doesn't bother the sandbox") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{scuff::device_id(scuff::create_device(sbox, scuff::plugin_type::clap, {"no.such.plugin"}))};
	std::vector<std::string> errors;
	auto ui = test::make_group_ui();
	ui.on_sbox_error = [&errors](scuff::id::sandbox, std::string_view error) { errors.emplace_back(error); };
	CHECK_THROWS(std::ignore = scuff::get_value(dev.id(), {0}));
	CHECK_THROWS(std::ignore = scuff::get_value_text(dev.id(), {0}, 0.5));
	CHECK_THROWS(std::ignore = scuff::save(dev.id()));
	CHECK_NOTHROW(scuff::gui_show(dev.id()));
	CHECK_NOTHROW(scuff::gui_hide(dev.id()));
	std::optional<scuff::request_result<double>> value;
	std::optional<scuff::request_result<std::string>> text;
	std::optional<scuff::request_result<scuff::bytes>> state;
	scuff::get_value_async(dev.id(), {0}, [&](scuff::request_result<double> r) { value = r; });
	scuff::get_value_text_async(dev.id(), {0}, 0.5, [&](scuff::request_result<std::string_view> r) { text = r.transform([](std::string_view t) { return std::string{t}; }); });
	scuff::save_async(dev.id(), [&](const scuff::request_result<scuff::bytes>& r) { state = r; });
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return value && text && state; }));
	CHECK(value->error() == scuff::request_error::plugin_not_found);
	CHECK(text->error() == scuff::request_error::plugin_not_found);
	CHECK(state->error() == scuff::request_error::plugin_not_found);
	// A round trip: the sandbox handles messages in order, so any error it had has arrived by the time this returns.
	const auto other = scuff::managed_device{make_device(sbox)};
	std::ignore = scuff::save(other.id());
	scuff::ui_update(rig.group.id(), ui);
	CHECK(errors.empty());
}

TEST_CASE("a scan which is stopped by another one says that it didn't complete, and the other one says it did") {
	test::ensure_scanned();
	std::vector<bool> completions;
	int started = 0;
	auto ui = test::make_general_ui();
	ui.on_scan_started  = [&started] { started++; };
	ui.on_scan_complete = [&completions](bool completed) { completions.push_back(completed); };
	REQUIRE_NOTHROW(scuff::scan(test::scan_exe_path(), {}));
	REQUIRE_NOTHROW(scuff::scan(test::scan_exe_path(), {}));
	REQUIRE(test::wait_until([&] { scuff::ui_update(ui); return completions.size() == 2; }, std::chrono::seconds(60)));
	CHECK(started == 2);
	CHECK(completions[0] == false);
	CHECK(completions[1] == true);
}

// This one starts the library again, which forgets every plugin which was scanned, so it can have a device whose plugin
// isn't known yet, and then find it.
TEST_CASE("a state loaded into a device whose plugin isn't known yet is kept, and the device is created with it when the plugin is found") {
	scuff::bytes state;
	{
		rig rig;
		const auto sbox = rig.add_sandbox();
		const auto dev  = scuff::managed_device{make_device(sbox)};
		test::host host{rig.group.id()};
		host.add(dev.id(), 1.0f);
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		set_gain(&host, dev.id(), 0.5);
		REQUIRE(settles_at(&host, dev.id(), 0.5f));
		state = scuff::save(dev.id());
	}
	scuff::shutdown();
	scuff::init();
	REQUIRE(!scuff::find(scuff::ext::id::plugin{test::GAIN_PLUGIN}));
	const auto group   = scuff::managed_group{scuff::create_group(nullptr)};
	const auto sbox    = scuff::managed_sandbox{scuff::create_sandbox(group.id(), test::sbox_exe_path())};
	const auto created = scuff::create_device(sbox.id(), scuff::plugin_type::clap, {test::GAIN_PLUGIN});
	REQUIRE(!created.has_value());
	REQUIRE(created.error().error == scuff::request_error::plugin_not_found);
	const auto dev = scuff::managed_device{scuff::device_id(created)};
	// It has no state yet.
	CHECK_THROWS(std::ignore = scuff::save(dev.id()));
	REQUIRE(scuff::load(dev.id(), state).has_value());
	CHECK(scuff::save(dev.id()) == state);
	std::vector<std::string> errors;
	std::optional<scuff::create_device_result> late;
	auto group_ui = test::make_group_ui();
	group_ui.on_sbox_error         = [&errors](scuff::id::sandbox, std::string_view error) { errors.emplace_back(error); };
	group_ui.on_device_late_create = [&late](scuff::create_device_result r) { late = r; };
	std::optional<bool> completed;
	auto general_ui = test::make_general_ui();
	general_ui.on_scan_complete = [&completed](bool c) { completed = c; };
	REQUIRE_NOTHROW(scuff::scan(test::scan_exe_path(), {scuff::scan_flags::retry_failed_devices}));
	REQUIRE(test::wait_until([&] { scuff::ui_update(general_ui); return completed.has_value(); }, std::chrono::seconds(60)));
	CHECK(*completed);
	REQUIRE(test::wait_until([&] { scuff::ui_update(group.id(), group_ui); return late.has_value(); }));
	REQUIRE(late->has_value());
	test::host host{group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(group.id(), test::SAMPLE_RATE);
	CHECK(settles_at(&host, dev.id(), 0.5f));
	scuff::ui_update(group.id(), group_ui);
	CHECK(errors.empty());
}

// Like the one above, but the device's sandbox has stopped when the plugin is found. There's nobody to create it then:
// it's created when the sandbox is restarted, and that's the only thing the host hears about its creation.
TEST_CASE("a device whose plugin is found while its sandbox is stopped is created when the sandbox is restarted") {
	scuff::shutdown();
	scuff::init();
	REQUIRE(!scuff::find(scuff::ext::id::plugin{test::GAIN_PLUGIN}));
	const auto group   = scuff::managed_group{scuff::create_group(nullptr)};
	const auto sbox    = scuff::managed_sandbox{scuff::create_sandbox(group.id(), test::sbox_exe_path())};
	const auto created = scuff::create_device(sbox.id(), scuff::plugin_type::clap, {test::GAIN_PLUGIN});
	REQUIRE(!created.has_value());
	REQUIRE(created.error().error == scuff::request_error::plugin_not_found);
	const auto dev = scuff::managed_device{scuff::device_id(created)};
	std::vector<scuff::create_device_result> late;
	bool crashed = false;
	auto group_ui = test::make_group_ui();
	group_ui.on_device_late_create = [&late](scuff::create_device_result r) { late.push_back(r); };
	group_ui.on_sbox_crashed       = [&crashed](scuff::id::sandbox, std::string_view) { crashed = true; };
	// (The crash is reported once the client has dealt with the process stopping.)
	test::kill_all_sandboxes();
	REQUIRE(test::wait_until([&] { scuff::ui_update(group.id(), group_ui); return crashed; }));
	std::optional<bool> completed;
	auto general_ui = test::make_general_ui();
	general_ui.on_scan_complete = [&completed](bool c) { completed = c; };
	REQUIRE_NOTHROW(scuff::scan(test::scan_exe_path(), {scuff::scan_flags::retry_failed_devices}));
	REQUIRE(test::wait_until([&] { scuff::ui_update(general_ui); return completed.has_value(); }, std::chrono::seconds(60)));
	CHECK(*completed);
	scuff::ui_update(group.id(), group_ui);
	CHECK(late.empty());
	CHECK(!scuff::was_created_successfully(dev.id()));
	REQUIRE_NOTHROW(scuff::restart(sbox.id(), test::sbox_exe_path()));
	REQUIRE(test::wait_until([&] { scuff::ui_update(group.id(), group_ui); return !late.empty(); }));
	// A round trip, so that anything else which was going to be reported about it has been.
	std::ignore = scuff::save(dev.id());
	scuff::ui_update(group.id(), group_ui);
	REQUIRE(late.size() == 1);
	CHECK(late[0].has_value());
	CHECK(scuff::was_created_successfully(dev.id()));
}
