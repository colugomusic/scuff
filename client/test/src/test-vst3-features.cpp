// Tests of what a VST3 device is told about where it is: its track (IInfoListener) and the transport (ProcessContext.)
// The VST3 test plugins report both in read-only parameters (see test-vst3-plugin.cpp.)

#include "test-utils.hpp"
#include <string>

namespace {

using test::make_vst3_device;

static constexpr auto PARAM_VIOLATIONS = scuff::idx::param{2};
static constexpr auto PARAM_TRACK      = scuff::idx::param{3};
static constexpr auto PARAM_TEMPO      = scuff::idx::param{16};
static constexpr auto PARAM_BEATS      = scuff::idx::param{17};
static constexpr auto PARAM_TRANSPORT  = scuff::idx::param{18};

// The tempo and beats parameters are normalized: value / max.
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
