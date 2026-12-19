// Tests of notes and MIDI going to (and coming from) VST3 devices. The host makes scuff's note events and MIDI into
// VST3 events, and MIDI controllers into parameter changes, as the plugin's controller maps them (IMidiMapping.)
//
// The VST3 test synth's output is its gain times the sum, over the notes it's holding, of each one's velocity x its
// volume (note expression) x (1 + its pressure). It maps MIDI CC 7 on any channel to its gain. Every VST3 test plugin
// has one event bus each way (unless 'note_inputs' is 0), sends back any sysex it's given, reversed, and sends back
// every note expression and poly pressure event as it is. See test-vst3-plugin.cpp.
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

[[nodiscard]]
auto expression(scuff::events::note_expression_id id, double value, int32_t note_id, int16_t key = -1, int16_t channel = -1, int16_t port = -1) -> scuff::events::note_expression {
	scuff::events::note_expression e{};
	e.header.event_type = scuff::events::type::note_expression;
	e.id                = id;
	e.note_id           = note_id;
	e.port_index        = port;
	e.channel           = channel;
	e.key               = key;
	e.value             = value;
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
	// The note expressions which have come out of the device so far.
	[[nodiscard]] auto expressions_out() const -> std::vector<scuff::events::note_expression> {
		std::vector<scuff::events::note_expression> out;
		for (const auto& e : host.output_events) {
			if (const auto x = std::get_if<scuff::events::note_expression>(&e.event); x && e.device_id == dev.id()) { out.push_back(*x); }
		}
		return out;
	}
	// Processes until `count` note expressions have come out.
	[[nodiscard]] auto wait_for_expressions(size_t count) -> std::vector<scuff::events::note_expression> {
		std::ignore = host.process_until([&] { return expressions_out().size() >= count; });
		return expressions_out();
	}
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

TEST_CASE("vst3 notes: a panic stops every note, even more than can be stopped in one cycle") {
	synth_rig r;
	// The host knows of every note it was given, but the synth only holds 64. The notes are on every channel and key,
	// a few at a time (one cycle can only take so many events.)
	const auto send_notes = [&r](int first, int count) {
		for (int i = first; i < first + count; i++) {
			r.send(note_on(int16_t(i % 128), 0.01, -1, 0, int16_t(i / 128)));
			if ((i - first) % 64 == 63) { r.host.process(); }
		}
		r.host.process();
	};
	// The first 64 are held, and the next 300 aren't (the synth is full.)
	send_notes(0, 64 + 300);
	REQUIRE(r.holds(64));
	// Now the synth holds nothing, and then holds the last 64. They're the last of the 364 notes which the host knows of.
	for (int i = 0; i < 64; i++) {
		r.send(note_off(int16_t(i % 128), -1, 0, int16_t(i / 128)));
	}
	REQUIRE(r.holds(0));
	send_notes(364, 64);
	REQUIRE(r.holds(64));
	scuff::panic();
	CHECK(r.holds(0));
	CHECK(r.settles_at(0.0f));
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

TEST_CASE("vst3 notes: note expressions go to the notes they're about, and come back out") {
	using eid = scuff::events::note_expression_id;
	synth_rig r;
	SUBCASE("a note with the client's own ID") {
		r.send(note_on(60, 0.5, 7));
		r.send(note_on(60, 0.25, 8));
		CHECK(r.settles_at(0.75f));
		// A volume of 2 (a gain) on note 7 only, though the other note has the same key.
		r.send(expression(eid::volume, 2.0, 7));
		CHECK(r.settles_at(1.25f));
		const auto out = r.wait_for_expressions(1);
		REQUIRE(out.size() == 1);
		CHECK(out[0].id == eid::volume);
		CHECK(out[0].value == doctest::Approx(2.0));
		CHECK(out[0].note_id == 7);
	}
	SUBCASE("notes without IDs, by port, channel and key, or with wildcards") {
		r.send(note_on(60, 0.5, -1, 0, 3));
		r.send(note_on(64, 0.25, -1, 0, 3));
		CHECK(r.settles_at(0.75f));
		r.send(expression(eid::volume, 2.0, -1, 60, 3, 0));
		CHECK(r.settles_at(1.25f));
		// The host gave the note an ID of its own (VST3 addresses expressions by ID only), which the client never hears
		// of: what comes back is about the note's port, channel and key.
		auto out = r.wait_for_expressions(1);
		REQUIRE(out.size() == 1);
		CHECK(out[0].note_id == -1);
		CHECK(out[0].port_index == 0);
		CHECK(out[0].channel == 3);
		CHECK(out[0].key == 60);
		CHECK(out[0].value == doctest::Approx(2.0));
		// Any key on channel 3: both notes.
		r.send(expression(eid::volume, 0.0, -1, -1, 3, 0));
		CHECK(r.settles_at(0.0f));
		out = r.wait_for_expressions(3);
		REQUIRE(out.size() == 3);
		CHECK(((out[1].key == 60 && out[2].key == 64) || (out[1].key == 64 && out[2].key == 60)));
		// A note which isn't there gets nothing (the plugin counts an expression for a note it isn't holding as a
		// violation.)
		r.send(expression(eid::volume, 2.0, -1, 61, 3, 0));
		r.send(expression(eid::volume, 2.0, 99));
		for (int i = 0; i < 20; i++) { r.host.process(); }
		CHECK(r.expressions_out().size() == 3);
	}
	SUBCASE("each kind of expression keeps its value, there and back") {
		r.send(note_on(60, 1.0, 5));
		CHECK(r.settles_at(1.0f));
		const std::vector<std::pair<eid, double>> sent{
			{eid::volume, 0.5}, {eid::pan, 0.25}, {eid::tuning, -12.0}, {eid::tuning, 7.5}, {eid::vibrato, 0.75},
			{eid::expression, 0.125}, {eid::brightness, 1.0},
		};
		for (const auto& [id, value] : sent) {
			r.send(expression(id, value, 5));
		}
		const auto out = r.wait_for_expressions(sent.size());
		REQUIRE(out.size() == sent.size());
		for (size_t i = 0; i < sent.size(); i++) {
			CAPTURE(i);
			CHECK(out[i].id == sent[i].first);
			CHECK(out[i].value == doctest::Approx(sent[i].second));
			CHECK(out[i].note_id == 5);
		}
		CHECK(r.settles_at(0.5f));
	}
	SUBCASE("values out of range are clamped") {
		r.send(note_on(60, 1.0, 5));
		CHECK(r.settles_at(1.0f));
		r.send(expression(eid::volume, 10.0, 5));
		r.send(expression(eid::pan, -1.0, 5));
		const auto out = r.wait_for_expressions(2);
		REQUIRE(out.size() == 2);
		CHECK(out[0].value == doctest::Approx(4.0));
		CHECK(out[1].value == doctest::Approx(0.0));
		CHECK(r.settles_at(4.0f));
	}
	CHECK(r.violations() == 0.0);
}

TEST_CASE("vst3 notes: pressure is a poly pressure event") {
	using eid = scuff::events::note_expression_id;
	synth_rig r;
	r.send(note_on(60, 0.5, -1, 0, 2));
	r.send(note_on(62, 0.25, 9, 0, 2));
	CHECK(r.settles_at(0.75f));
	r.send(expression(eid::pressure, 1.0, -1, 60, 2, 0));
	CHECK(r.settles_at(1.25f));
	r.send(expression(eid::pressure, 0.5, 9));
	CHECK(r.settles_at(1.375f));
	const auto out = r.wait_for_expressions(2);
	REQUIRE(out.size() == 2);
	CHECK(out[0].id == eid::pressure);
	CHECK(out[0].value == doctest::Approx(1.0));
	// (The host's own ID for the note without one isn't given back.)
	CHECK(out[0].note_id == -1);
	CHECK(out[0].channel == 2);
	CHECK(out[0].key == 60);
	CHECK(out[1].value == doctest::Approx(0.5));
	CHECK(out[1].note_id == 9);
	// An expression goes with its note: a new note on the same key starts with none.
	r.send(note_off(60, -1, 0, 2));
	r.send(note_on(60, 0.5, -1, 0, 2));
	CHECK(r.settles_at(0.875f));
	CHECK(r.violations() == 0.0);
}

// VST3 plugins don't get MIDI channel mode messages (they aren't events, and plugins don't map them to parameters), so
// the host ends the notes itself.
TEST_CASE("vst3 notes: MIDI All Notes Off and All Sound Off end the notes on their channel") {
	synth_rig r;
	r.send(note_on(60, 0.5, -1, 0, 0));
	r.send(note_on(62, 0.25, 5, 0, 0));
	r.send(midi(0x91, 64, 127));
	CHECK(r.settles_at(1.75f));
	REQUIRE(r.holds(3));
	SUBCASE("All Notes Off (CC 123)") {
		r.send(midi(0xB0, 123, 0));
	}
	SUBCASE("All Sound Off (CC 120)") {
		r.send(midi(0xB0, 120, 0));
	}
	SUBCASE("All Notes Off in MIDI 2.0 (UMP message type 4)") {
		scuff::events::midi2 e{};
		e.header.event_type = scuff::events::type::midi2;
		e.data[0]           = (0x4u << 28) | (0xB0u << 16) | (123u << 8);
		r.send(e);
	}
	// Only the note on channel 1 is left.
	CHECK(r.settles_at(1.0f));
	CHECK(r.holds(1));
	r.send(midi(0xB1, 123, 0));
	CHECK(r.settles_at(0.0f));
	CHECK(r.holds(0));
	CHECK(r.violations() == 0.0);
}

// The host gives a note which comes without an ID one of its own. The client's IDs can be anything, including one the
// host has given a note.
TEST_CASE("vst3 notes: a note ID of the client's which the host has also given a note only means the client's note") {
	synth_rig r;
	// The host gives this one the first of its IDs.
	r.send(note_on(60, 0.5));
	CHECK(r.settles_at(0.5f));
	// The client's note with the same ID.
	static constexpr auto FIRST_HOST_NOTE_ID = 0x40000000;
	r.send(note_on(62, 0.25, FIRST_HOST_NOTE_ID));
	CHECK(r.settles_at(0.75f));
	// Its note off ends the client's note, not the host's.
	r.send(note_off(62, FIRST_HOST_NOTE_ID));
	CHECK(r.settles_at(0.5f));
	CHECK(r.holds(1));
	r.send(note_off(60));
	CHECK(r.settles_at(0.0f));
	SUBCASE("and the host doesn't give a note an ID which one of the client's notes has") {
		r.send(note_on(64, 0.25, FIRST_HOST_NOTE_ID + 1));
		r.send(note_on(65, 0.5)); // The host would have given it FIRST_HOST_NOTE_ID + 1.
		CHECK(r.settles_at(0.75f));
		r.send(note_off(64, FIRST_HOST_NOTE_ID + 1));
		CHECK(r.settles_at(0.5f));
		r.send(note_off(65));
		CHECK(r.settles_at(0.0f));
	}
	CHECK(r.violations() == 0.0);
}

// A note effect (a MIDI delay, an arpeggiator) can output something about a note after the note has ended. The plugin
// only knows the note by the host's ID, but the client still gets its own ID back (or none, if it didn't give one.)
TEST_CASE("vst3 notes: what a plugin outputs about a note after it has ended still has the client's ID") {
	test::set_env("SCUFF_TEST_PLUGIN_NOTE_DELAY", "20");
	synth_rig r;
	test::set_env("SCUFF_TEST_PLUGIN_NOTE_DELAY", nullptr);
	const auto notes_out = [&r] {
		std::vector<scuff::events::note> out;
		for (const auto& e : r.host.output_events) {
			if (const auto n = std::get_if<scuff::events::note>(&e.event); n && e.device_id == r.dev.id()) { out.push_back(*n); }
		}
		return out;
	};
	r.send(note_on(60, 0.5, 7));
	r.send(note_on(62, 0.25));
	CHECK(r.settles_at(0.75f));
	r.send(note_off(60, 7));
	r.send(note_off(62));
	CHECK(r.settles_at(0.0f));
	// The note offs come out 20 cycles after the notes ended.
	REQUIRE(r.host.process_until([&] { return notes_out().size() >= 4; }));
	const auto out = notes_out();
	REQUIRE(out.size() == 4);
	for (const auto& n : out) {
		CAPTURE(n.key);
		CAPTURE(int(n.header.event_type));
		if (n.key == 60) { CHECK(n.note_id == 7); }
		else             { CHECK(n.key == 62); CHECK(n.note_id == -1); }
	}
	CHECK(std::ranges::count_if(out, [](const auto& n) { return n.header.event_type == scuff::events::type::note_off; }) == 2);
	CHECK(r.violations() == 0.0);
}
