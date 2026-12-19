// Tests of what a VST3 device is told about where it is: its track (IInfoListener) and the transport (ProcessContext.)
// The VST3 test plugins report both in read-only parameters (see test-vst3-plugin.cpp.)

#include "test-utils.hpp"
#include <chrono>
#include <cmath>
#include <string>
#include <thread>

namespace {

using test::make_vst3_device;

static constexpr auto PARAM_VIOLATIONS = scuff::idx::param{2};
static constexpr auto PARAM_TRACK      = scuff::idx::param{3};
static constexpr auto PARAM_TEMPO      = scuff::idx::param{16};
static constexpr auto PARAM_BEATS      = scuff::idx::param{17};
static constexpr auto PARAM_TRANSPORT  = scuff::idx::param{18};
static constexpr auto PARAM_BAR        = scuff::idx::param{22};
static constexpr auto PARAM_SECONDS    = scuff::idx::param{23};

// The tempo, beats, bar and seconds parameters are normalized: value / max.
static constexpr auto MAX_TEMPO = 1000.0;
static constexpr auto MAX_BEATS = 1e6;

// What the plugin knows about its track, as "<name>|<rrggbbaa>".
[[nodiscard]]
auto track_seen_by_plugin(scuff::id::device dev) -> std::string {
	return scuff::get_value_text(dev, PARAM_TRACK, 0.0);
}

[[nodiscard]]
auto make_transport(uint32_t flags, double tempo, double beats) -> scuff::events::transport {
	scuff::events::transport t{};
	t.header.event_type = scuff::events::type::transport;
	t.flags             = flags;
	t.tempo             = tempo;
	t.song_pos_beats    = scuff::events::beattime(beats * double(scuff::events::BEATTIME_FACTOR));
	t.tsig_num          = 3;
	t.tsig_denom        = 4;
	return t;
}

[[nodiscard]]
auto to_beattime(double beats) -> scuff::events::beattime { return scuff::events::beattime(beats * double(scuff::events::BEATTIME_FACTOR)); }
[[nodiscard]]
auto to_sectime(double seconds) -> scuff::events::sectime { return scuff::events::sectime(seconds * double(scuff::events::SECTIME_FACTOR)); }

// A VST3 effect in a running group.
struct running_rig {
	test::rig rig;
	scuff::id::sandbox sbox;
	scuff::managed_device dev;
	test::host host;
	running_rig()
		: sbox{rig.add_sandbox()}
		, dev{make_vst3_device(sbox, test::VST3_GAIN_PLUGIN)}
		, host{rig.group.id()}
	{
		host.add(dev.id(), 1.0f);
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		REQUIRE(host.process_until([&] { return scuff::is_running(sbox) && !host.output(dev.id()).empty(); }));
	}
	auto send(const scuff::event& e) -> void { host.events.push_back({dev.id(), e}); }
	[[nodiscard]] auto value(scuff::idx::param param) const -> double { return scuff::get_value(dev.id(), param); }
	[[nodiscard]] auto tempo() const -> double { return value(PARAM_TEMPO) * MAX_TEMPO; }
	[[nodiscard]] auto beats() const -> double { return value(PARAM_BEATS) * MAX_BEATS; }
	[[nodiscard]] auto transport() const -> int { return int(value(PARAM_TRANSPORT)); }
	[[nodiscard]] auto bar() const -> double { return value(PARAM_BAR) * MAX_BEATS; }
	[[nodiscard]] auto seconds() const -> double { return value(PARAM_SECONDS) * MAX_BEATS; }
	// Processes until the plugin has seen something.
	[[nodiscard]] auto sees(auto pred) -> bool { return host.process_until([&] { return pred(); }); }
};

} // namespace

TEST_CASE("vst3 features: the plugin is told its track's name and colour, and still knows them after a restart") {
	test::rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_vst3_device(sbox, test::VST3_GAIN_PLUGIN)};
	CHECK(track_seen_by_plugin(dev.id()) == "|");
	scuff::set_track_name(dev.id(), "Drums");
	scuff::set_track_color(dev.id(), scuff::rgba32{0xff, 0x80, 0x00, 0x40});
	CHECK(test::wait_until([&] { return track_seen_by_plugin(dev.id()) == "Drums|ff800040"; }));
	scuff::set_track_color(dev.id(), std::nullopt);
	CHECK(test::wait_until([&] { return track_seen_by_plugin(dev.id()) == "Drums|"; }));
	// VST3 doesn't limit the length of the name. (The value text for 1 is the length of the name it was given.)
	scuff::set_track_name(dev.id(), std::string(200, 'x'));
	CHECK(test::wait_until([&] { return scuff::get_value_text(dev.id(), PARAM_TRACK, 1.0) == "200"; }));
	// Not just ASCII.
	scuff::set_track_name(dev.id(), "B\xc3\xa4ss");
	scuff::set_track_color(dev.id(), scuff::rgba32{1, 2, 3, 4});
	REQUIRE(test::wait_until([&] { return track_seen_by_plugin(dev.id()) == "B\xc3\xa4ss|01020304"; }));
	// The restarted sandbox is told again.
	test::restart_and_wait(rig, sbox, 1);
	CHECK(test::wait_until([&] { return track_seen_by_plugin(dev.id()) == "B\xc3\xa4ss|01020304"; }));
	CHECK(scuff::get_value(dev.id(), PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("vst3 features: the plugin is told about the transport") {
	using namespace scuff::events;
	running_rig r;
	// Before the client has said anything, it's stopped, with no tempo.
	CHECK(r.tempo() == 0.0);
	CHECK(r.transport() == 0);
	r.send(make_transport(transport_flags_has_tempo | transport_flags_has_beats_timeline | transport_flags_has_time_signature | transport_flags_is_playing, 120.0, 4.0));
	CHECK(r.sees([&] { return r.tempo() == doctest::Approx(120.0) && r.transport() == 1 && r.beats() >= 4.0; }));
	SUBCASE("while it's playing, the position moves on, though the client hasn't said so") {
		const auto before = r.beats();
		CHECK(r.sees([&] { return r.beats() > before; }));
	}
	SUBCASE("when it stops, the position stays where it was put") {
		r.send(make_transport(transport_flags_has_tempo | transport_flags_has_beats_timeline, 120.0, 8.0));
		CHECK(r.sees([&] { return r.transport() == 0 && r.beats() == doctest::Approx(8.0); }));
		for (int i = 0; i < 20; i++) { r.host.process(); }
		CHECK(r.beats() == doctest::Approx(8.0));
	}
	SUBCASE("recording and looping") {
		r.send(make_transport(transport_flags_has_tempo | transport_flags_is_recording | transport_flags_is_loop_active, 90.0, 0.0));
		CHECK(r.sees([&] { return r.transport() == 6 && r.tempo() == doctest::Approx(90.0); }));
		// It said nothing about the beats this time.
		CHECK(r.beats() == 0.0);
	}
	CHECK(r.value(PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("vst3 features: a transport sent while the device is inactive is kept for when it's active") {
	using namespace scuff::events;
	test::rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_vst3_device(sbox, test::VST3_GAIN_PLUGIN)};
	// The group isn't active. This used to be dropped, and the plugin saw a stopped transport until the next one.
	scuff::push_event(dev.id(), make_transport(transport_flags_has_tempo | transport_flags_has_beats_timeline | transport_flags_has_time_signature, 140.0, 2.0));
	// A round trip, so that the sandbox has had the event before the group is activated.
	std::ignore = scuff::save(dev.id());
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	const auto tempo = [&] { return scuff::get_value(dev.id(), PARAM_TEMPO) * MAX_TEMPO; };
	const auto beats = [&] { return scuff::get_value(dev.id(), PARAM_BEATS) * MAX_BEATS; };
	CHECK(host.process_until([&] { return tempo() == doctest::Approx(140.0) && beats() == doctest::Approx(2.0); }));
	CHECK(scuff::get_value(dev.id(), PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("vst3 features: a device which a restarted sandbox makes again is given the transport, where it is now") {
	using namespace scuff::events;
	running_rig r;
	r.send(make_transport(transport_flags_has_tempo | transport_flags_has_beats_timeline | transport_flags_is_playing, 120.0, 4.0));
	REQUIRE(r.sees([&] { return r.tempo() == doctest::Approx(120.0) && r.transport() == 1; }));
	for (int i = 0; i < 50; i++) { r.host.process(); }
	const auto before = r.beats();
	REQUIRE(before > 4.0);
	test::restart_and_wait(r.rig, r.sbox, 1);
	CHECK(r.sees([&] { return r.tempo() == doctest::Approx(120.0) && r.transport() == 1 && r.beats() >= before; }));
	CHECK(r.value(PARAM_VIOLATIONS) == 0.0);
}

// The client says where the transport is only once. While it plays, the positions move on (see above), and when they pass
// the end of the loop they go back to its start. The bar position moves on with them.
TEST_CASE("vst3 features: the transport's positions wrap around the loop, and the bar moves on") {
	using namespace scuff::events;
	running_rig r;
	// 120 bpm is 2 quarter notes a second. 3/4 time, with a bar starting at beat 3: bars start at 3, 6, 9...
	auto t = make_transport(transport_flags_has_tempo | transport_flags_has_beats_timeline | transport_flags_has_time_signature | transport_flags_is_playing, 120.0, 0.0);
	t.bar_start = to_beattime(3.0);
	const auto seen_playing = [&](int transport) { return r.sees([&] { return r.transport() == transport && r.beats() > 0.0; }); };
	// Every 8th block (reading the values takes a while), until `done`, or for up to 1000 blocks. A loop below is
	// about 170 blocks long. The values are read between blocks, while the sandbox is idle, so they all come from the
	// same one.
	const auto each_block = [&](auto check, auto done) {
		for (int i = 1; i <= 1000; i++) {
			r.host.process();
			if (i % 8 != 0) { continue; }
			check();
			if (done()) { return true; }
		}
		return false;
	};
	SUBCASE("looping: the beats and the seconds wrap around the loop") {
		// The loop is half a beat long (a quarter of a second), from beat 4 (2 seconds.)
		t.flags            |= transport_flags_is_loop_active;
		t.song_pos_beats    = to_beattime(4.25);
		t.loop_start_beats  = to_beattime(4.0);
		t.loop_end_beats    = to_beattime(4.5);
		SUBCASE("with a seconds timeline, which has its own loop") {
			t.flags              |= transport_flags_has_seconds_timeline;
			t.song_pos_seconds    = to_sectime(2.125);
			t.loop_start_seconds  = to_sectime(2.0);
			t.loop_end_seconds    = to_sectime(2.25);
		}
		SUBCASE("without a seconds timeline (the seconds come from the beats)") {}
		r.send(t);
		REQUIRE(seen_playing(5));
		auto wraps = 0;
		auto last  = r.beats();
		CHECK(each_block([&] {
			const auto beats = r.beats();
			CHECK(beats >= 4.0);
			CHECK(beats < 4.5);
			// Seconds and beats wrap together (2 beats a second.) (The seconds are a whole number of samples.)
			CHECK(r.seconds() == doctest::Approx(beats / 2.0).epsilon(1e-4));
			CHECK(r.bar() == doctest::Approx(3.0));
			if (beats < last) { wraps++; }
			last = beats;
		}, [&] { return wraps >= 3; }));
	}
	SUBCASE("not looping: the bar moves on when the position passes into the next one") {
		t.song_pos_beats = to_beattime(5.5);
		r.send(t);
		REQUIRE(seen_playing(1));
		CHECK(r.bar() == doctest::Approx(3.0));
		CHECK(each_block([&] {
			CHECK(r.bar() == doctest::Approx(r.beats() < 6.0 ? 3.0 : 6.0));
			CHECK(r.seconds() == doctest::Approx(r.beats() / 2.0).epsilon(1e-4));
		}, [&] { return r.beats() >= 6.25; }));
	}
	SUBCASE("a position which started after the end of the loop isn't in it, and doesn't wrap") {
		t.flags           |= transport_flags_is_loop_active;
		t.song_pos_beats   = to_beattime(5.0);
		t.loop_start_beats = to_beattime(4.0);
		t.loop_end_beats   = to_beattime(4.5);
		r.send(t);
		REQUIRE(seen_playing(5));
		CHECK(each_block([&] { CHECK(r.beats() >= 5.0); }, [&] { return r.beats() >= 5.5; }));
	}
	CHECK(r.value(PARAM_VIOLATIONS) == 0.0);
}

// The plugin's buffers are made again when its buses change (kIoChanged) and when it's reloaded (kReloadComponent.) The
// transport the client sent last time still holds afterwards: the client doesn't have to send it again.
TEST_CASE("vst3 features: the transport carries on when the plugin's buses change, or it's reloaded") {
	using namespace scuff::events;
	static constexpr auto PARAM_PORTS   = scuff::idx::param{4};
	static constexpr auto PARAM_RELOAD  = scuff::idx::param{19};
	static constexpr auto PARAM_CREATED = scuff::idx::param{20};
	running_rig r;
	r.send(make_transport(transport_flags_has_tempo | transport_flags_has_beats_timeline | transport_flags_is_playing, 120.0, 4.0));
	REQUIRE(r.sees([&] { return r.tempo() == doctest::Approx(120.0) && r.transport() == 1; }));
	SUBCASE("the buses change") {
		r.send(test::make_param_event(r.dev.id(), PARAM_PORTS.value, 2.0).event);
		REQUIRE(r.sees([&] { return scuff::get_port_info(r.dev.id()).audio_output_port_count == 2; }));
	}
	SUBCASE("it's reloaded") {
		const auto created = [&] { return r.value(PARAM_CREATED); };
		const auto before  = created();
		r.send(test::make_param_event(r.dev.id(), PARAM_RELOAD.value, 1.0).event);
		REQUIRE(r.sees([&] { return created() > before; }));
	}
	// The new buffers have been processed a few times, and the plugin still sees the transport playing.
	const auto beats_before = r.beats();
	CHECK(r.sees([&] { return r.beats() > beats_before + 0.1; }));
	CHECK(r.tempo() == doctest::Approx(120.0));
	CHECK(r.transport() == 1);
	CHECK(r.value(PARAM_VIOLATIONS) == 0.0);
}

// The transport moves on while a device is inactive (while it's reloaded, say), as it does for the other devices: when
// it's processed again, it's where the others are, not where it was when it stopped.
TEST_CASE("vst3 features: a device which was reloaded isn't behind the transport") {
	using namespace scuff::events;
	static constexpr auto PARAM_RELOAD  = scuff::idx::param{19};
	static constexpr auto PARAM_CREATED = scuff::idx::param{20};
	// The reload takes a while, during which the sandbox processes the other device.
	test::set_env("SCUFF_TEST_PLUGIN_SLOW_INIT_MS", "500");
	test::rig rig;
	const auto sbox  = rig.add_sandbox();
	const auto dev   = scuff::managed_device{make_vst3_device(sbox, test::VST3_GAIN_PLUGIN)};
	const auto other = scuff::managed_device{make_vst3_device(sbox, test::VST3_GAIN_PLUGIN)};
	test::set_env("SCUFF_TEST_PLUGIN_SLOW_INIT_MS", nullptr);
	test::host host{rig.group.id()};
	host.add(dev.id(), 1.0f);
	host.add(other.id(), 1.0f);
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	REQUIRE(host.process_until([&] { return scuff::is_running(sbox) && !host.output(dev.id()).empty(); }));
	const auto beats = [](scuff::id::device d) { return scuff::get_value(d, PARAM_BEATS) * MAX_BEATS; };
	const auto transport = make_transport(transport_flags_has_tempo | transport_flags_has_beats_timeline | transport_flags_is_playing, 120.0, 4.0);
	host.events.push_back({dev.id(), transport});
	host.events.push_back({other.id(), transport});
	REQUIRE(host.process_until([&] { return beats(dev.id()) > 4.0 && beats(other.id()) > 4.0; }));
	const auto created = scuff::get_value(dev.id(), PARAM_CREATED);
	host.events.push_back(test::make_param_event(dev.id(), PARAM_RELOAD.value, 1.0));
	// Cycles go on being processed while it's reloaded. (Nothing is asked of the sandbox meanwhile: it would only answer
	// once the reload was done.)
	const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
	while (std::chrono::steady_clock::now() < until) {
		host.process();
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	REQUIRE(scuff::get_value(dev.id(), PARAM_CREATED) > created);
	// Half a second at 120 BPM is a beat. (A cycle is about a hundredth of one, and the two values are read at slightly
	// different times.)
	CHECK(host.process_until([&] { return beats(dev.id()) > 4.0 && std::abs(beats(dev.id()) - beats(other.id())) < 0.1; }, std::chrono::seconds(2)));
	CHECK(scuff::get_value(dev.id(), PARAM_VIOLATIONS) == 0.0);
}
