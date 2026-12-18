// Tests of notes and MIDI going to (and coming from) VST3 devices. The host makes scuff's note events and MIDI into
// VST3 events, and MIDI controllers into parameter changes, as the plugin's controller maps them (IMidiMapping.)
//
// The VST3 test synth's output is its gain times the sum of the velocities of the notes it's holding. It maps MIDI CC 7
// on any channel to its gain. Every VST3 test plugin has one event bus each way (unless 'note_inputs' is 0), and sends
// back any sysex it's given, reversed. See test-vst3-plugin.cpp.
//
// A VST3 device's note ports take note events, MIDI 1.0 and MIDI 2.0.

#include "test-utils.hpp"
#include <algorithm>
#include <optional>
#include <vector>

namespace {

using test::make_vst3_device;

static constexpr auto PARAM_GAIN        = scuff::idx::param{0};
static constexpr auto PARAM_VIOLATIONS  = scuff::idx::param{2};
static constexpr auto PARAM_NOTE_INPUTS = scuff::idx::param{8};
static constexpr auto PARAM_VOICES      = scuff::idx::param{9};

[[nodiscard]]
auto make_note(scuff::events::type type, int16_t key, double velocity, int32_t note_id = -1, int16_t port = 0, int16_t channel = 0) -> scuff::events::note {
	scuff::events::note e{};
	e.header.event_type = type;
	e.note_id           = note_id;
	e.port_index        = port;
	e.channel           = channel;
	e.key               = key;
	e.velocity          = velocity;
	return e;
}

[[nodiscard]]
auto note_on(int16_t key, double velocity, int32_t note_id = -1, int16_t port = 0, int16_t channel = 0) -> scuff::events::note {
	return make_note(scuff::events::type::note_on, key, velocity, note_id, port, channel);
}

[[nodiscard]]
auto note_off(int16_t key, int32_t note_id = -1, int16_t port = 0, int16_t channel = 0) -> scuff::events::note {
	return make_note(scuff::events::type::note_off, key, 0.0, note_id, port, channel);
}

[[nodiscard]]
auto midi(uint8_t status, uint8_t data1, uint8_t data2, uint16_t port = 0) -> scuff::events::midi {
	scuff::events::midi e{};
	e.header.event_type = scuff::events::type::midi;
	e.port_index        = port;
	e.data[0]           = status;
	e.data[1]           = data1;
	e.data[2]           = data2;
	return e;
}

// A MIDI 2.0 note on or off (UMP message type 4) in group 0, channel 0.
[[nodiscard]]
auto midi2_note(bool on, uint8_t key, uint16_t velocity) -> scuff::events::midi2 {
	scuff::events::midi2 e{};
	e.header.event_type = scuff::events::type::midi2;
	e.port_index        = 0;
	e.data[0]           = (0x4u << 28) | (uint32_t(on ? 0x90 : 0x80) << 16) | (uint32_t(key) << 8);
	e.data[1]           = uint32_t(velocity) << 16;
	return e;
}

// A VST3 synth in a running group, holding no notes.
struct synth_rig {
	test::rig rig;
	scuff::id::sandbox sbox;
	scuff::managed_device dev;
	test::host host;
	explicit synth_rig(const char* plugin = test::VST3_SYNTH_PLUGIN)
		: sbox{rig.add_sandbox()}
		, dev{make_vst3_device(sbox, plugin)}
		, host{rig.group.id()}
	{
		host.add_output_only(dev.id());
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		REQUIRE(host.process_until([&] { return scuff::is_running(sbox) && !host.output(dev.id()).empty(); }));
		REQUIRE(test::settles_at(&host, dev.id(), 0.0f));
	}
	auto send(const scuff::event& e) -> void { host.events.push_back({dev.id(), e}); }
	[[nodiscard]] auto settles_at(float expected) -> bool { return test::settles_at(&host, dev.id(), expected); }
	[[nodiscard]] auto voices() const -> double { return scuff::get_value(dev.id(), PARAM_VOICES); }
	[[nodiscard]] auto violations() const -> double { return scuff::get_value(dev.id(), PARAM_VIOLATIONS); }
	// The plugin reports voices as a count / 64.
	[[nodiscard]] auto holds(int count) -> bool { return test::wait_until([&] { host.process(); return voices() == doctest::Approx(count / 64.0); }); }
};

} // namespace

TEST_CASE("vst3 notes: each event bus is a note port, which takes note events and MIDI") {
	test::rig rig;
	const auto sbox  = rig.add_sandbox();
	const auto synth = scuff::managed_device{make_vst3_device(sbox, test::VST3_SYNTH_PLUGIN)};
	const auto info  = scuff::get_port_info(synth.id());
	CHECK(info.audio_input_port_count == 0);
	CHECK(info.audio_output_port_count == 1);
	REQUIRE(info.note_inputs.size() == 1);
	CHECK(info.note_inputs[0].id == 0);
	CHECK(info.note_inputs[0].name == "notes in");
	CHECK(info.note_inputs[0].supported_dialects == (scuff::note_dialects::clap | scuff::note_dialects::midi | scuff::note_dialects::midi2));
	CHECK(info.note_inputs[0].preferred_dialect == scuff::note_dialects::clap);
	REQUIRE(info.note_outputs.size() == 1);
	CHECK(info.note_outputs[0].name == "notes out");
	// Without its event buses, it has no note ports.
	scuff::push_event(synth.id(), test::make_param_event(synth.id(), PARAM_NOTE_INPUTS.value, 0.0).event);
	CHECK(test::wait_until([&] { return scuff::get_port_info(synth.id()).note_inputs.empty(); }));
	CHECK(scuff::get_port_info(synth.id()).note_outputs.empty());
}

TEST_CASE("vst3 notes: a synth plays the notes it's given, and stops them") {
	synth_rig r;
	r.send(note_on(60, 0.5));
	CHECK(r.settles_at(0.5f));
	CHECK(r.holds(1));
	r.send(note_on(64, 0.25));
	CHECK(r.settles_at(0.75f));
	SUBCASE("a note off without a note ID stops the note with that key (the host knows which note ID it gave it)") {
		r.send(note_off(60));
		CHECK(r.settles_at(0.25f));
		CHECK(r.holds(1));
		r.send(note_off(64));
		CHECK(r.settles_at(0.0f));
		CHECK(r.holds(0));
	}
	SUBCASE("a note off with a wildcard key stops every note") {
		r.send(note_off(-1));
		CHECK(r.settles_at(0.0f));
		CHECK(r.holds(0));
	}
	SUBCASE("panic stops every note") {
		scuff::panic();
		CHECK(r.settles_at(0.0f));
		CHECK(r.holds(0));
	}
	CHECK(r.violations() == 0.0);
}

TEST_CASE("vst3 notes: notes with the client's own note IDs") {
	synth_rig r;
	r.send(note_on(60, 0.5, 7));
	r.send(note_on(60, 0.25, 8));
	CHECK(r.settles_at(0.75f));
	// Only the one with that ID stops, though they have the same key.
	r.send(note_off(60, 8));
	CHECK(r.settles_at(0.5f));
	r.send(note_off(60, 7));
	CHECK(r.settles_at(0.0f));
	CHECK(r.violations() == 0.0);
}

TEST_CASE("vst3 notes: MIDI note messages are notes") {
	synth_rig r;
	r.send(midi(0x93, 60, 127));
	CHECK(r.settles_at(1.0f));
	// A note on with a velocity of zero is a note off.
	r.send(midi(0x93, 60, 0));
	CHECK(r.settles_at(0.0f));
	SUBCASE("and MIDI 2.0 ones, with their 16-bit velocities") {
		r.send(midi2_note(true, 62, 0x8000));
		CHECK(r.settles_at(float(0x8000) / 65535.0f));
		r.send(midi2_note(false, 62, 0));
		CHECK(r.settles_at(0.0f));
	}
	SUBCASE("and MIDI 1.0 ones wrapped in MIDI 2.0") {
		scuff::events::midi2 e{};
		e.header.event_type = scuff::events::type::midi2;
		e.data[0]           = (0x2u << 28) | (0x90u << 16) | (62u << 8) | 127u;
		r.send(e);
		CHECK(r.settles_at(1.0f));
	}
	CHECK(r.violations() == 0.0);
}

TEST_CASE("vst3 notes: a MIDI controller goes to the parameter the plugin maps it to") {
	synth_rig r;
	r.send(note_on(60, 1.0));
	CHECK(r.settles_at(1.0f));
	// CC 7 (channel volume), on any channel, is the synth's gain. Its value is normalized, and gain is 0..2.
	r.send(midi(0xB5, 7, 127));
	CHECK(r.settles_at(2.0f));
	CHECK(test::wait_until([&] { return scuff::get_value(r.dev.id(), PARAM_GAIN) == doctest::Approx(1.0); }));
	r.send(midi(0xB0, 7, 0));
	CHECK(r.settles_at(0.0f));
	// A controller it doesn't map to anything does nothing.
	r.send(midi(0xB0, 1, 127));
	r.send(midi(0xE0, 0x7F, 0x7F));
	for (int i = 0; i < 20; i++) { r.host.process(); }
	CHECK(r.settles_at(0.0f));
	CHECK(r.violations() == 0.0);
}

TEST_CASE("vst3 notes: sysex goes to the plugin, and what it sends back comes out") {
	synth_rig r{test::VST3_GAIN_PLUGIN};
	scuff::events::midi_sysex in{};
	in.header.event_type = scuff::events::type::midi_sysex;
	in.port_index        = 0;
	in.size              = 5;
	const uint8_t bytes[] = {0xF0, 0x01, 0x02, 0x03, 0xF7};
	std::copy(std::begin(bytes), std::end(bytes), in.buffer);
	r.send(in);
	std::optional<scuff::events::midi_sysex> out;
	CHECK(r.host.process_until([&] {
		for (const auto& e : r.host.output_events) {
			if (const auto s = std::get_if<scuff::events::midi_sysex>(&e.event); s && e.device_id == r.dev.id()) { out = *s; return true; }
		}
		return false;
	}));
	REQUIRE(out.has_value());
	REQUIRE(out->size == 5);
	CHECK(std::vector<uint8_t>(out->buffer, out->buffer + 5) == std::vector<uint8_t>{0xF7, 0x03, 0x02, 0x01, 0xF0});
	CHECK(r.violations() == 0.0);
}

TEST_CASE("vst3 notes: an event for a port the plugin doesn't have isn't given to it") {
	synth_rig r;
	// The plugin counts an event for a bus it doesn't have as the host breaking the rules.
	r.send(note_on(60, 1.0, -1, 1));
	r.send(midi(0x90, 61, 100, 3));
	for (int i = 0; i < 20; i++) { r.host.process(); }
	CHECK(r.settles_at(0.0f));
	CHECK(r.violations() == 0.0);
}
