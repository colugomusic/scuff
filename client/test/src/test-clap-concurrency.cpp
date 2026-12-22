// Tests of several things happening at the same time: sandboxes in one group, requests in flight, and
// plugins which don't behave.

#include "test-utils.hpp"
#include <set>

namespace {

using test::rig;
using test::make_device;
using test::settles_at;

// Calls to audio_process never take long, whatever the sandboxes are doing.
static constexpr auto AUDIO_DEADLINE = std::chrono::seconds(3);

} // namespace

TEST_CASE("several sandboxes in one group") {
	rig rig;
	std::vector<scuff::managed_device> devices;
	const auto count = 4;
	for (int i = 0; i < count; i++) {
		devices.emplace_back(make_device(rig.add_sandbox()));
	}
	test::host host{rig.group.id()};
	for (int i = 0; i < count; i++) {
		host.add(devices[i].id(), float(i + 1));
		host.events.push_back(test::make_param_event(devices[i].id(), 0, 0.5));
	}
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	// Every one of them has to take part in every cycle. If any didn't, the cycle would never end.
	REQUIRE(host.process_until([&] {
		for (int i = 0; i < count; i++) {
			if (host.first_output(devices[i].id()) != doctest::Approx(0.5f * float(i + 1))) { return false; }
		}
		return true;
	}));
	for (int i = 0; i < 200; i++) {
		CHECK(host.process() < AUDIO_DEADLINE);
	}
}

TEST_CASE("a sandbox which is added to a group which is already active") {
	rig rig;
	const auto sbox1 = rig.add_sandbox();
	const auto a = scuff::managed_device{make_device(sbox1)};
	test::host host{rig.group.id()};
	host.add(a.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, a.id(), 1.0f));
	const auto sbox2 = rig.add_sandbox();
	const auto b = scuff::managed_device{make_device(sbox2)};
	host.add(b.id(), 3.0f);
	// It activates by itself. Nobody has to call activate again.
	REQUIRE(settles_at(&host, b.id(), 3.0f));
	REQUIRE(settles_at(&host, a.id(), 1.0f));
}

TEST_CASE("several devices created at once") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	auto ui = test::make_group_ui();
	const auto count = 16;
	std::vector<scuff::create_device_result> results;
	std::vector<scuff::id::device> ids;
	for (int i = 0; i < count; i++) {
		ids.push_back(scuff::create_device_async(sbox, scuff::plugin_type::clap, {test::GAIN_PLUGIN}, [&results](scuff::create_device_result r) { results.push_back(r); }));
	}
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return results.size() >= size_t(count); }));
	// Every callback is called, once, with the device it is about.
	CHECK(results.size() == size_t(count));
	std::set<int64_t> from_callbacks;
	for (const auto& r : results) { CHECK(r.has_value()); from_callbacks.insert(scuff::device_id(r).value); }
	std::set<int64_t> expected;
	for (const auto id : ids) { expected.insert(id.value); }
	CHECK(from_callbacks == expected);
	for (const auto id : ids) { CHECK(scuff::was_created_successfully(id)); }
	for (const auto id : ids) { scuff::erase(id); }
}

TEST_CASE("several requests in flight at once") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	auto ui = test::make_group_ui();
	std::atomic<int> values = 0, texts = 0, saves = 0, loads = 0;
	const auto count = 20;
	for (int i = 0; i < count; i++) {
		scuff::get_value_async(dev.id(), {0}, [&](scuff::request_result<double> v) { if (v && *v == doctest::Approx(1.0)) { values++; } });
		scuff::get_value_text_async(dev.id(), {0}, 0.5 + i, [&, i](scuff::request_result<std::string_view> t) { if (t) { texts++; } });
		scuff::save_async(dev.id(), [&](const scuff::request_result<scuff::bytes>& b) { if (b && !b->empty()) { saves++; } });
	}
	const auto state = scuff::save(dev.id());
	for (int i = 0; i < count; i++) {
		scuff::load_async(dev.id(), state, [&](scuff::load_device_result r) { if (r.has_value()) { loads++; } });
	}
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return values == count && texts == count && saves == count && loads == count; }));
}

TEST_CASE("a sandbox can be erased while requests to it are in flight") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = make_device(sbox);
	for (int i = 0; i < 10; i++) {
		scuff::save_async(dev, [](const scuff::request_result<scuff::bytes>&) {});
	}
	CHECK_NOTHROW(scuff::erase(dev));
	CHECK(scuff::get_devices(sbox).empty());
}

TEST_CASE("a plugin which takes too long can't hang the audio thread") {
	rig rig;
	const auto good_sbox  = rig.add_sandbox();
	const auto stall_sbox = rig.add_sandbox();
	const auto good  = scuff::managed_device{make_device(good_sbox)};
	const auto stall = scuff::managed_device{make_device(stall_sbox, test::STALL_PLUGIN)};
	test::host host{rig.group.id()};
	host.add(good.id(), 1.0f);
	host.add(stall.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, good.id(), 1.0f));
	REQUIRE(settles_at(&host, stall.id(), 1.0f));
	// Now make the stall plugin sleep for a long time in every process() call.
	host.events.push_back(test::make_param_event(stall.id(), 1, 1500.0));
	std::chrono::microseconds worst{0};
	bool silenced = false;
	for (int i = 0; i < 30; i++) {
		worst = std::max(worst, host.process());
		// The cycle is given up on, and the audio is silent, rather than the host waiting for the plugin.
		silenced = silenced || host.first_output(good.id()) == 0.0f;
	}
	CHECK(worst < AUDIO_DEADLINE);
	CHECK(silenced);
	// The sandbox is still there. It's just slow.
	CHECK(scuff::is_running(stall_sbox));
	CHECK(scuff::is_running(good_sbox));
	// When the plugin comes back to its senses, everything carries on.
	host.events.push_back(test::make_param_event(stall.id(), 1, 0.0));
	REQUIRE(settles_at(&host, good.id(), 1.0f));
	REQUIRE(settles_at(&host, stall.id(), 1.0f));
}

TEST_CASE("several groups can be processed at the same time") {
	static constexpr auto COUNT = 3;
	std::vector<rig> rigs(COUNT);
	std::vector<scuff::managed_device> devices;
	std::vector<test::host> hosts;
	for (auto& rig : rigs) {
		devices.emplace_back(make_device(rig.add_sandbox(), test::STALL_PLUGIN));
		hosts.emplace_back(rig.group.id()).add(devices.back().id(), float(devices.size()));
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	}
	const auto is_ok = [&](size_t i) { return hosts[i].first_output(devices[i].id()) == float(i + 1); };
	const auto wait_for_all = [&] {
		return test::wait_until([&] {
			test::process_together(hosts);
			return is_ok(0) && is_ok(1) && is_ok(2);
		}, std::chrono::seconds(20));
	};
	REQUIRE(wait_for_all());
	SUBCASE("it takes as long as the slowest one, not as long as all of them") {
		for (size_t i = 0; i < COUNT; i++) {
			// So that the slow cycles aren't given up on.
			scuff::set_render_mode(rigs[i].group.id(), scuff::render_mode::offline);
			hosts[i].events.push_back(test::make_param_event(devices[i].id(), 1, 200.0));
		}
		REQUIRE(wait_for_all());
		for (int i = 0; i < 3; i++) {
			const auto took = test::process_together(hosts);
			CHECK(took >= std::chrono::milliseconds(190));
			CHECK(took < std::chrono::milliseconds(400));
			CHECK((is_ok(0) && is_ok(1) && is_ok(2)));
		}
	}
	SUBCASE("one which is late doesn't silence the others, and slow ones don't add up") {
		hosts[0].events.push_back(test::make_param_event(devices[0].id(), 1, 1500.0));
		bool silenced = false;
		for (int i = 0; i < 30; i++) {
			CHECK(test::process_together(hosts) < AUDIO_DEADLINE);
			silenced = silenced || !is_ok(0);
			CHECK((is_ok(1) && is_ok(2)));
		}
		CHECK(silenced);
		hosts[0].events.push_back(test::make_param_event(devices[0].id(), 1, 0.0));
		CHECK(wait_for_all());
	}
	SUBCASE("one which doesn't exist is silent") {
		hosts[1].group = {};
		test::process_together(hosts);
		CHECK(is_ok(0));
		CHECK(hosts[1].first_output(devices[1].id()) == 0.0f);
		CHECK(is_ok(2));
	}
	SUBCASE("there can be none") {
		CHECK_NOTHROW(scuff::audio_process(std::span<const scuff::group_process>{}));
	}
}

TEST_CASE("audio carries on while a group is deactivated") {
	rig rig;
	const auto sbox1 = rig.add_sandbox();
	const auto sbox2 = rig.add_sandbox();
	const auto a = scuff::managed_device{make_device(sbox1)};
	const auto b = scuff::managed_device{make_device(sbox2)};
	test::host host{rig.group.id()};
	host.add(a.id(), 1.0f);
	host.add(b.id(), 1.0f);
	for (int round = 0; round < 3; round++) {
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		REQUIRE(settles_at(&host, a.id(), 1.0f));
		REQUIRE(settles_at(&host, b.id(), 1.0f));
		// The host never stops calling audio_process. This must not wait for sandboxes which have stopped.
		scuff::deactivate(rig.group.id());
		for (int i = 0; i < 100; i++) {
			REQUIRE(host.process() < AUDIO_DEADLINE);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		CHECK(host.first_output(a.id()) == 0.0f);
		CHECK(host.first_output(b.id()) == 0.0f);
	}
}

TEST_CASE("deactivating while audio is being processed on another thread") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox)};
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(settles_at(&host, dev.id(), 1.0f));
	std::atomic<bool> stop = false;
	std::atomic<long long> worst_us = 0;
	std::thread audio{[&] {
		test::host h{rig.group.id()};
		h.add(dev.id(), 1.0f);
		while (!stop) {
			const auto us = h.process().count();
			auto prev = worst_us.load();
			while (us > prev && !worst_us.compare_exchange_weak(prev, us)) {}
		}
	}};
	for (int i = 0; i < 10; i++) {
		scuff::deactivate(rig.group.id());
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
	}
	stop = true;
	audio.join();
	CHECK(std::chrono::microseconds(worst_us) < AUDIO_DEADLINE);
	REQUIRE(settles_at(&host, dev.id(), 1.0f));
}

TEST_CASE("the model isn't corrupted by threads which use the api at the same time") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	std::vector<std::thread> threads;
	std::atomic<int> failures = 0;
	for (int t = 0; t < 4; t++) {
		threads.emplace_back([&] {
			try {
				for (int i = 0; i < 5; i++) {
					const auto result = scuff::create_device(sbox, scuff::plugin_type::clap, {test::GAIN_PLUGIN});
					if (!result.has_value()) { failures++; }
					scuff::erase(scuff::device_id(result));
				}
			}
			catch (...) { failures++; }
		});
	}
	for (auto& t : threads) { t.join(); }
	CHECK(failures == 0);
	// None of the devices that were created at the same time got lost from the sandbox, or left behind in it.
	CHECK(scuff::get_devices(sbox).empty());
}
