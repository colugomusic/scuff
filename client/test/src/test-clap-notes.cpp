// Tests for instruments, and for the note-ports extension: which events a device is given, and in which dialect.
//
// The test synth's output is its gain times the sum of the velocities of the notes it's holding, and it sleeps when it
// isn't holding any (see test-clap-plugin.cpp.) Every test plugin has one note input port whose dialects can be changed.

#include "test-utils.hpp"
#include <algorithm>
#include <atomic>
#include <limits>
#include <optional>

namespace {

using test::rig;
using test::make_device;
using test::set_gain;
using test::settles_at;

static constexpr auto SYNTH_PLUGIN = "scuff.test.synth";

// The test plugin's parameters.
static constexpr auto PARAM_VIOLATIONS    = scuff::idx::param{2};
static constexpr auto PARAM_NOTE_DIALECTS = scuff::idx::param{8};
static constexpr auto PARAM_VOICES        = scuff::idx::param{9};
static constexpr auto PARAM_LAST_DIALECT  = scuff::idx::param{10};

static constexpr auto CLAP     = uint32_t{scuff::note_dialects::clap};
static constexpr auto MIDI     = uint32_t{scuff::note_dialects::midi};
static constexpr auto MIDI_MPE = uint32_t{scuff::note_dialects::midi_mpe};
static constexpr auto MIDI2    = uint32_t{scuff::note_dialects::midi2};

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
auto note_on(int16_t key, double velocity, int32_t note_id = -1, int16_t port = 0) -> scuff::events::note {
	return make_note(scuff::events::type::note_on, key, velocity, note_id, port);
}

[[nodiscard]]
auto note_off(int16_t key, int32_t note_id = -1, int16_t port = 0) -> scuff::events::note {
	return make_note(scuff::events::type::note_off, key, 0.0, note_id, port);
}

[[nodiscard]]
auto midi(uint8_t status, uint8_t key, uint8_t velocity, uint16_t port = 0) -> scuff::events::midi {
	scuff::events::midi e{};
	e.header.event_type = scuff::events::type::midi;
	e.port_index        = port;
	e.data[0]           = status;
	e.data[1]           = key;
	e.data[2]           = velocity;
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
auto note_inputs(scuff::id::device dev) -> std::vector<scuff::note_port_info> {
	return scuff::get_port_info(dev).note_inputs;
}

[[nodiscard]]
auto input_dialects(scuff::id::device dev) -> std::optional<uint32_t> {
	const auto inputs = note_inputs(dev);
	if (inputs.empty()) { return std::nullopt; }
	return inputs[0].supported_dialects;
}

// Changes the dialects of the device's note input port (zero takes the port away), and waits for the client to hear
// about it. The device's group isn't active, so the plugin makes the change straight away and asks for a rescan.
auto set_note_dialects(scuff::id::device dev, uint32_t dialects) -> void {
	scuff::push_event(dev, test::make_param_event(dev, PARAM_NOTE_DIALECTS.value, double(dialects)).event);
	REQUIRE(test::wait_until([&] {
		const auto d = input_dialects(dev);
		return dialects == 0 ? !d.has_value() : d == dialects;
	}));
}

[[nodiscard]]
auto is_note_end(const scuff::output_event& e, scuff::id::device dev, int16_t key) -> bool {
	const auto note = std::get_if<scuff::events::note>(&e.event);
	return e.device_id == dev && note && note->header.event_type == scuff::events::type::note_end && note->key == key;
}

// A synth in a running group, holding no notes.
struct synth_rig {
	test::rig rig;
	scuff::id::sandbox sbox;
	scuff::managed_device dev;
	test::host host;
	explicit synth_rig(std::optional<uint32_t> dialects = std::nullopt)
		: sbox{rig.add_sandbox()}
		, dev{make_device(sbox, SYNTH_PLUGIN)}
		, host{rig.group.id()}
	{
		if (dialects) {
			set_note_dialects(dev.id(), *dialects);
		}
		host.add_output_only(dev.id());
		scuff::activate(rig.group.id(), test::SAMPLE_RATE);
		// It's running, and silent because it isn't holding a note.
		REQUIRE(host.process_until([&] { return scuff::is_running(sbox) && !host.output(dev.id()).empty(); }));
		REQUIRE(test::settles_at(&host, dev.id(), 0.0f));
	}
	auto send(const scuff::event& e) -> void { host.events.push_back({dev.id(), e}); }
	[[nodiscard]] auto settles_at(float expected) -> bool { return test::settles_at(&host, dev.id(), expected); }
	[[nodiscard]] auto voices() const -> double { return scuff::get_value(dev.id(), PARAM_VOICES); }
	[[nodiscard]] auto last_dialect() const -> uint32_t { return uint32_t(scuff::get_value(dev.id(), PARAM_LAST_DIALECT)); }
	[[nodiscard]] auto violations() const -> double { return scuff::get_value(dev.id(), PARAM_VIOLATIONS); }
};

} // namespace

TEST_CASE("an instrument's note ports are in its port info") {
	rig rig;
	const auto sbox  = rig.add_sandbox();
	const auto synth = scuff::managed_device{make_device(sbox, SYNTH_PLUGIN)};
	const auto info  = scuff::get_port_info(synth.id());
	CHECK(info.audio_input_port_count == 0);
	CHECK(info.audio_output_port_count == 1);
	REQUIRE(info.note_inputs.size() == 1);
	CHECK(info.note_inputs[0].id == 0);
	CHECK(info.note_inputs[0].supported_dialects == (CLAP | MIDI));
	CHECK(info.note_inputs[0].preferred_dialect == CLAP);
	CHECK(info.note_inputs[0].name == "notes 3");
	REQUIRE(info.note_outputs.size() == 1);
	CHECK(info.note_outputs[0].supported_dialects == CLAP);
	// An effect has the ports it says it has, too.
	const auto effect = scuff::managed_device{make_device(sbox)};
	CHECK(scuff::get_port_info(effect.id()).note_inputs.size() == 1);
	CHECK(scuff::get_port_info(effect.id()).note_outputs.empty());
}

TEST_CASE("when a plugin rescans its note ports, the host hears about the new ones") {
	rig rig;
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox, SYNTH_PLUGIN)};
	int changes = 0;
	auto ui = test::make_group_ui();
	ui.on_device_ports_changed = [&](scuff::id::device id) { if (id == dev.id()) { changes++; } };
	scuff::push_event(dev.id(), test::make_param_event(dev.id(), PARAM_NOTE_DIALECTS.value, double(MIDI2)).event);
	REQUIRE(test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return input_dialects(dev.id()) == MIDI2 && changes > 0; }));
	CHECK(note_inputs(dev.id())[0].name == "notes 8");
	CHECK(note_inputs(dev.id())[0].preferred_dialect == MIDI2);
	// No note input port at all.
	set_note_dialects(dev.id(), 0);
	CHECK(note_inputs(dev.id()).empty());
	CHECK(scuff::get_value(dev.id(), PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("an instrument plays a note, and stops when it's let go of") {
	synth_rig r;
	r.send(note_on(60, 0.5, 7));
	REQUIRE(r.settles_at(0.5f));
	CHECK(r.voices() == 1.0);
	CHECK(r.last_dialect() == CLAP);
	// A second note is added to the first.
	r.send(note_on(64, 0.25, 8));
	REQUIRE(r.settles_at(0.75f));
	CHECK(r.voices() == 2.0);
	// The gain still works.
	set_gain(&r.host, r.dev.id(), 2.0);
	REQUIRE(r.settles_at(1.5f));
	set_gain(&r.host, r.dev.id(), 1.0);
	REQUIRE(r.settles_at(0.75f));
	r.send(note_off(60, 7));
	REQUIRE(r.settles_at(0.25f));
	r.send(note_off(64, 8));
	REQUIRE(r.settles_at(0.0f));
	CHECK(r.voices() == 0.0);
	// The plugin said that both notes ended, and the host heard it.
	const auto ended = [&](int16_t key) { return std::ranges::any_of(r.host.output_events, [&](const auto& e) { return is_note_end(e, r.dev.id(), key); }); };
	CHECK(r.host.process_until([&] { return ended(60) && ended(64); }));
	const auto end = std::ranges::find_if(r.host.output_events, [&](const auto& e) { return is_note_end(e, r.dev.id(), 60); });
	REQUIRE(end != r.host.output_events.end());
	const auto& note = std::get<scuff::events::note>(end->event);
	CHECK(note.note_id == 7);
	CHECK(note.port_index == 0);
	CHECK(note.channel == 0);
	CHECK(r.violations() == 0.0);
}

TEST_CASE("an instrument which has gone to sleep is woken up by a note") {
	synth_rig r;
	// It sleeps between notes, so each note has to wake it up again.
	for (int i = 0; i < 3; i++) {
		r.send(note_on(60, 1.0));
		REQUIRE(r.settles_at(1.0f));
		r.send(note_off(60));
		REQUIRE(r.settles_at(0.0f));
		// Let it fall asleep.
		for (int j = 0; j < 5; j++) { r.host.process(); }
	}
	CHECK(r.violations() == 0.0);
}

TEST_CASE("a note which is on and off in the same cycle doesn't get stuck") {
	synth_rig r;
	auto on  = note_on(60, 1.0);
	auto off = note_off(60);
	on.header.time  = 0;
	off.header.time = 10;
	// The host gives them in the wrong order. The plugin gets them in time order.
	r.send(off);
	r.send(on);
	for (int i = 0; i < 20; i++) { r.host.process(); }
	CHECK(r.settles_at(0.0f));
	CHECK(r.voices() == 0.0);
	CHECK(r.violations() == 0.0);
}

TEST_CASE("notes sent while a group is being activated arrive in order") {
	// Until the client hears that the sandbox is processing, events go by message. After that they're written straight
	// to the shared memory. A note-on which went by message used to be able to arrive after a later note-off which went
	// the other way, and get stuck. The race needs the timing to be just so, so this goes round several times.
	synth_rig r;
	for (int round = 0; round < 8; round++) {
		CAPTURE(round);
		scuff::deactivate(r.rig.group.id());
		scuff::activate(r.rig.group.id(), test::SAMPLE_RATE);
		for (int i = 0; i < 40; i++) {
			r.send(i % 2 == 0 ? note_on(60, 1.0) : note_off(60));
			r.host.process();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		// The last one was a note-off.
		REQUIRE(r.settles_at(0.0f));
		CHECK(r.voices() == 0.0);
	}
	CHECK(r.violations() == 0.0);
}

TEST_CASE("panic silences an instrument") {
	synth_rig r;
	r.send(note_on(60, 1.0));
	r.send(note_on(62, 1.0));
	REQUIRE(r.settles_at(2.0f));
	scuff::panic();
	CHECK(r.settles_at(0.0f));
	CHECK(r.voices() == 0.0);
	CHECK(r.violations() == 0.0);
}

TEST_CASE("an instrument plays a note which comes straight after its state is loaded") {
	synth_rig r;
	set_gain(&r.host, r.dev.id(), 0.5);
	r.send(note_on(60, 1.0));
	REQUIRE(r.settles_at(0.5f));
	const auto state = scuff::save(r.dev.id());
	r.send(note_off(60));
	set_gain(&r.host, r.dev.id(), 1.0);
	REQUIRE(r.settles_at(0.0f));
	REQUIRE(scuff::load(r.dev.id(), state).has_value());
	r.send(note_on(62, 1.0));
	CHECK(r.settles_at(0.5f));
	CHECK(r.violations() == 0.0);
}

TEST_CASE("an instrument gets notes in a dialect its note port supports") {
	SUBCASE("note events to a port which supports them") {
		synth_rig r{CLAP};
		r.send(note_on(60, 1.0));
		REQUIRE(r.settles_at(1.0f));
		CHECK(r.last_dialect() == CLAP);
		r.send(note_off(60));
		CHECK(r.settles_at(0.0f));
		CHECK(r.violations() == 0.0);
	}
	SUBCASE("MIDI to a port which supports it") {
		synth_rig r{MIDI};
		r.send(midi(0x90, 60, 127));
		REQUIRE(r.settles_at(1.0f));
		CHECK(r.last_dialect() == MIDI);
		r.send(midi(0x80, 60, 0));
		CHECK(r.settles_at(0.0f));
		CHECK(r.violations() == 0.0);
	}
	SUBCASE("note events to a MIDI-only port become MIDI") {
		synth_rig r{MIDI};
		r.send(note_on(60, 1.0));
		REQUIRE(r.settles_at(1.0f));
		CHECK(r.last_dialect() == MIDI);
		r.send(note_off(60));
		CHECK(r.settles_at(0.0f));
		// A choke is a note off, as far as MIDI is concerned.
		r.send(note_on(61, 1.0));
		REQUIRE(r.settles_at(1.0f));
		r.send(make_note(scuff::events::type::note_choke, 61, 0.0));
		CHECK(r.settles_at(0.0f));
		CHECK(r.violations() == 0.0);
	}
	SUBCASE("note events to an MPE-only port become MIDI") {
		synth_rig r{MIDI_MPE};
		r.send(note_on(60, 1.0));
		REQUIRE(r.settles_at(1.0f));
		CHECK(r.last_dialect() == MIDI_MPE);
		r.send(note_off(60));
		CHECK(r.settles_at(0.0f));
		CHECK(r.violations() == 0.0);
	}
	SUBCASE("MIDI to a port which only supports note events becomes note events") {
		synth_rig r{CLAP};
		r.send(midi(0x90, 60, 127));
		REQUIRE(r.settles_at(1.0f));
		CHECK(r.last_dialect() == CLAP);
		// A note on with no velocity is a note off.
		r.send(midi(0x90, 60, 0));
		CHECK(r.settles_at(0.0f));
		r.send(midi(0x91, 62, 127));
		REQUIRE(r.settles_at(1.0f));
		r.send(midi(0x81, 62, 64));
		CHECK(r.settles_at(0.0f));
		CHECK(r.violations() == 0.0);
	}
	SUBCASE("MIDI 2.0 to a port which supports it") {
		synth_rig r{MIDI2};
		r.send(midi2_note(true, 60, 0xFFFF));
		REQUIRE(r.settles_at(1.0f));
		CHECK(r.last_dialect() == MIDI2);
		r.send(midi2_note(false, 60, 0));
		CHECK(r.settles_at(0.0f));
		CHECK(r.violations() == 0.0);
	}
	SUBCASE("note events and MIDI to a MIDI 2.0-only port become MIDI 2.0") {
		synth_rig r{MIDI2};
		r.send(note_on(60, 1.0));
		REQUIRE(r.settles_at(1.0f));
		CHECK(r.last_dialect() == MIDI2);
		r.send(note_off(60));
		REQUIRE(r.settles_at(0.0f));
		// MIDI 1.0 goes in a MIDI 2.0 wrapper, which the plugin can read (but the test synth only plays MIDI 2.0
		// notes, so it doesn't play this.)
		r.send(midi(0x90, 62, 127));
		for (int i = 0; i < 10; i++) { r.host.process(); }
		CHECK(r.violations() == 0.0);
	}
	SUBCASE("wrapped MIDI 1.0 to a port which doesn't support MIDI 2.0 is unwrapped") {
		synth_rig r{MIDI};
		scuff::events::midi2 e{};
		e.header.event_type = scuff::events::type::midi2;
		e.data[0]           = (0x2u << 28) | (0x90u << 16) | (60u << 8) | 127u;
		r.send(e);
		REQUIRE(r.settles_at(1.0f));
		CHECK(r.last_dialect() == MIDI);
		e.data[0] = (0x2u << 28) | (0x80u << 16) | (60u << 8);
		r.send(e);
		CHECK(r.settles_at(0.0f));
		CHECK(r.violations() == 0.0);
	}
}

TEST_CASE("note events which a device can't be given are dropped") {
	SUBCASE("a port the device doesn't have") {
		synth_rig r;
		r.send(note_on(60, 1.0, -1, 1));
		r.send(midi(0x90, 61, 127, 5));
		r.send(note_on(62, 1.0, -1, -1)); // A note on has to be for a port.
		for (int i = 0; i < 20; i++) { r.host.process(); }
		CHECK(r.settles_at(0.0f));
		CHECK(r.voices() == 0.0);
		CHECK(r.violations() == 0.0);
	}
	SUBCASE("a device which has no note ports") {
		synth_rig r{0};
		r.send(note_on(60, 1.0));
		r.send(midi(0x90, 61, 127));
		scuff::events::midi_sysex sysex{};
		sysex.header.event_type = scuff::events::type::midi_sysex;
		sysex.size              = 2;
		r.send(sysex);
		for (int i = 0; i < 20; i++) { r.host.process(); }
		CHECK(r.settles_at(0.0f));
		CHECK(r.voices() == 0.0);
		CHECK(r.violations() == 0.0);
		// Nothing came back: the plugin echoes any sysex it gets.
		CHECK(std::ranges::none_of(r.host.output_events, [](const auto& e) { return std::holds_alternative<scuff::events::midi_sysex>(e.event); }));
	}
	SUBCASE("MIDI which can't be turned into note events") {
		synth_rig r{CLAP};
		r.send(midi(0xB0, 1, 64));  // A controller.
		r.send(midi(0xF8, 0, 0));   // A clock.
		scuff::events::midi_sysex sysex{};
		sysex.header.event_type = scuff::events::type::midi_sysex;
		sysex.size              = 2;
		r.send(sysex);
		for (int i = 0; i < 20; i++) { r.host.process(); }
		CHECK(r.violations() == 0.0);
		CHECK(r.last_dialect() == 0);
	}
	SUBCASE("a note end, which only a plugin can send") {
		synth_rig r;
		r.send(make_note(scuff::events::type::note_end, 60, 0.0));
		for (int i = 0; i < 20; i++) { r.host.process(); }
		CHECK(r.violations() == 0.0);
	}
}

TEST_CASE("note and parameter events which a plugin couldn't make sense of are dropped") {
	// The test synth counts anything which CLAP doesn't allow as a violation.
	SUBCASE("a note whose channel or key is out of range") {
		synth_rig r{CLAP};
		r.send(make_note(scuff::events::type::note_on, 300, 1.0, -1, 0, 0));
		r.send(make_note(scuff::events::type::note_on, 60, 1.0, -1, 0, 40));
		r.send(make_note(scuff::events::type::note_on, 60, 1.0, -1, 0, -1)); // A note on has to say which note.
		r.send(make_note(scuff::events::type::note_on, -1, 1.0, -1, 0, 0));
		r.send(make_note(scuff::events::type::note_off, 200, 0.0, -1, 0, 0));
		for (int i = 0; i < 20; i++) { r.host.process(); }
		CHECK(r.settles_at(0.0f));
		CHECK(r.voices() == 0.0);
		CHECK(r.violations() == 0.0);
	}
	SUBCASE("a note expression whose key is out of range, or whose value isn't a number") {
		synth_rig r{CLAP};
		scuff::events::note_expression e{};
		e.header.event_type = scuff::events::type::note_expression;
		e.id                = scuff::events::note_expression_id::pressure;
		e.note_id           = -1;
		e.port_index        = 0;
		e.channel           = 0;
		e.key               = 200;
		e.value             = 0.5;
		r.send(e);
		e.key   = 60;
		e.value = std::numeric_limits<double>::quiet_NaN();
		r.send(e);
		for (int i = 0; i < 20; i++) { r.host.process(); }
		CHECK(r.violations() == 0.0);
	}
	SUBCASE("a parameter event for a channel, key or port which can't be, or whose value isn't a number") {
		synth_rig r{CLAP};
		r.send(note_on(60, 1.0));
		REQUIRE(r.settles_at(1.0f));
		auto gain = std::get<scuff::events::param_value>(test::make_param_event(r.dev.id(), 0, 0.5).event);
		auto bad  = gain;
		bad.channel = 99;
		r.send(bad);
		bad = gain;
		bad.key = 128;
		r.send(bad);
		bad = gain;
		bad.port_index = 3;
		r.send(bad);
		bad = gain;
		bad.value = std::numeric_limits<double>::quiet_NaN();
		r.send(bad);
		scuff::events::param_mod mod{};
		mod.header.event_type = scuff::events::type::param_mod;
		mod.param             = 0;
		mod.note_id           = -1;
		mod.port_index        = -1;
		mod.channel           = 16;
		mod.key               = -1;
		mod.amount            = 0.5;
		r.send(mod);
		for (int i = 0; i < 20; i++) { r.host.process(); }
		// None of them reached the plugin, so the gain is what it was.
		CHECK(r.settles_at(1.0f));
		CHECK(r.violations() == 0.0);
		// One which makes sense does.
		r.send(gain);
		CHECK(r.settles_at(0.5f));
		CHECK(r.violations() == 0.0);
	}
}

TEST_CASE("MIDI 2.0 channel voice messages reach a port which doesn't support MIDI 2.0") {
	SUBCASE("as note events, at their full resolution") {
		synth_rig r{CLAP};
		r.send(midi2_note(true, 60, 0x8000));
		REQUIRE(r.settles_at(float(0x8000) / 65535.0f));
		CHECK(r.last_dialect() == CLAP);
		r.send(midi2_note(false, 60, 0));
		CHECK(r.settles_at(0.0f));
		CHECK(r.violations() == 0.0);
	}
	SUBCASE("as MIDI 1.0") {
		synth_rig r{MIDI};
		r.send(midi2_note(true, 60, 0xFFFF));
		REQUIRE(r.settles_at(1.0f));
		CHECK(r.last_dialect() == MIDI);
		r.send(midi2_note(false, 60, 0));
		CHECK(r.settles_at(0.0f));
		CHECK(r.violations() == 0.0);
	}
	SUBCASE("a message which can't be a note event isn't given to a port which only takes note events") {
		synth_rig r{CLAP};
		scuff::events::midi2 cc{};
		cc.header.event_type = scuff::events::type::midi2;
		cc.data[0]           = (0x4u << 28) | (0xB0u << 16) | (1u << 8);
		cc.data[1]           = 0x80000000u;
		r.send(cc);
		for (int i = 0; i < 20; i++) { r.host.process(); }
		CHECK(r.violations() == 0.0);
		CHECK(r.last_dialect() == 0);
	}
}

TEST_CASE("a note off for every port reaches the instrument") {
	synth_rig r;
	r.send(note_on(60, 1.0));
	REQUIRE(r.settles_at(1.0f));
	r.send(note_off(60, -1, -1));
	CHECK(r.settles_at(0.0f));
	CHECK(r.violations() == 0.0);
}

TEST_CASE("an active instrument which changes its note ports is restarted, and goes on playing") {
	synth_rig r;
	// The plugin is active, so it asks to be restarted, and changes its port when it's deactivated.
	r.host.events.push_back(test::make_param_event(r.dev.id(), PARAM_NOTE_DIALECTS.value, double(MIDI)));
	REQUIRE(r.host.process_until([&] { return input_dialects(r.dev.id()) == MIDI; }));
	r.send(note_on(60, 1.0));
	REQUIRE(r.settles_at(1.0f));
	CHECK(r.last_dialect() == MIDI);
	r.send(note_off(60));
	CHECK(r.settles_at(0.0f));
	CHECK(r.violations() == 0.0);
}

TEST_CASE("instruments in different sandboxes play at the same time") {
	rig rig;
	const auto a = scuff::managed_device{make_device(rig.add_sandbox(), SYNTH_PLUGIN)};
	const auto b = scuff::managed_device{make_device(rig.add_sandbox(), SYNTH_PLUGIN)};
	test::host host{rig.group.id()};
	host.add_output_only(a.id());
	host.add_output_only(b.id());
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	host.events.push_back({a.id(), note_on(60, 0.5)});
	host.events.push_back({b.id(), note_on(60, 0.25)});
	REQUIRE(settles_at(&host, a.id(), 0.5f));
	REQUIRE(settles_at(&host, b.id(), 0.25f));
	// Each one only got its own note.
	host.events.push_back({a.id(), note_off(60)});
	REQUIRE(settles_at(&host, a.id(), 0.0f));
	CHECK(settles_at(&host, b.id(), 0.25f));
	CHECK(scuff::get_value(a.id(), PARAM_VIOLATIONS) == 0.0);
	CHECK(scuff::get_value(b.id(), PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("an instrument's notes and state survive its sandbox being restarted") {
	synth_rig r;
	std::atomic<int> saves = 0;
	scuff::set_autosave_callback(r.dev.id(), [&saves](const scuff::bytes&) { saves++; });
	set_gain(&r.host, r.dev.id(), 0.5);
	r.send(note_on(60, 1.0));
	REQUIRE(r.settles_at(0.5f));
	// A restarted sandbox gets back the last state which was autosaved.
	auto ui = test::make_group_ui();
	REQUIRE(r.host.process_until([&] { scuff::ui_update(r.rig.group.id(), ui); return saves > 0; }));
	test::restart_and_wait(r.rig, r.sbox, 1);
	// The notes which were being held are gone (the plugin is a new instance) but its state isn't, and it plays.
	REQUIRE(r.host.process_until([&] { return scuff::is_running(r.sbox); }));
	CHECK(r.settles_at(0.0f));
	r.send(note_on(60, 1.0));
	CHECK(r.settles_at(0.5f));
	CHECK(r.violations() == 0.0);
}

// A real, third-party instrument. It has to be installed where the scanner looks (e.g. ~/.clap), and the external
// plugin tests have to be turned on (SCUFF_TEST_EXTERNAL_PLUGINS.)
TEST_CASE("a real instrument (Surge XT) plays notes" * doctest::skip(!test::external_plugins_enabled())) {
	rig rig;
	const auto plugin = scuff::find(scuff::ext::id::plugin{"org.surge-synth-team.surge-xt"});
	REQUIRE(plugin.value != scuff::id::plugin{}.value);
	CHECK(scuff::has_instrument_features(plugin));
	const auto sbox = rig.add_sandbox();
	const auto dev  = scuff::managed_device{make_device(sbox, "org.surge-synth-team.surge-xt")};
	const auto info = scuff::get_port_info(dev.id());
	REQUIRE(info.note_inputs.size() >= 1);
	CHECK((info.note_inputs[0].supported_dialects & CLAP) != 0);
	MESSAGE("Surge XT's first note input: '", info.note_inputs[0].name, "', dialects ", info.note_inputs[0].supported_dialects, ", preferred ", info.note_inputs[0].preferred_dialect);
	test::host host{rig.group.id()};
	host.add_output_only(dev.id());
	scuff::activate(rig.group.id(), test::SAMPLE_RATE);
	const auto peak  = [&] { const auto& o = host.output(dev.id()); float p = 0.0f; for (const auto f : o) { p = std::max(p, std::abs(f)); } return p; };
	const auto loud  = [&] { return peak() > 0.01f; };
	const auto quiet = [&] { return !host.output(dev.id()).empty() && peak() < 0.0001f; };
	REQUIRE(host.process_until([&] { return scuff::is_running(sbox) && quiet(); }));
	// Note events.
	host.events.push_back({dev.id(), note_on(60, 1.0, 1)});
	CHECK(host.process_until(loud));
	host.events.push_back({dev.id(), note_off(60, 1)});
	CHECK(host.process_until(quiet));
	CHECK(std::ranges::any_of(host.output_events, [&](const auto& e) { return is_note_end(e, dev.id(), 60); }));
	// MIDI.
	host.events.push_back({dev.id(), midi(0x90, 64, 100)});
	CHECK(host.process_until(loud));
	host.events.push_back({dev.id(), midi(0x80, 64, 0)});
	CHECK(host.process_until(quiet));
	// Its state can be saved and loaded.
	host.events.push_back({dev.id(), note_on(65, 1.0, 3)});
	CHECK(host.process_until(loud));
	host.events.push_back({dev.id(), note_off(65, 3)});
	CHECK(host.process_until(quiet));
	const auto state = scuff::save(dev.id());
	CHECK(!state.empty());
	CHECK(scuff::load(dev.id(), state).has_value());
	// Surge XT applies a loaded state on its audio thread, over the next few cycles, and a note which comes in before
	// it's done is lost. (That's the plugin: the test synth shows that scuff passes such a note on.)
	for (int i = 0; i < 200; i++) { host.process(); }
	host.events.push_back({dev.id(), note_on(67, 1.0, 2)});
	CHECK(host.process_until(loud));
	scuff::panic();
	CHECK(host.process_until(quiet));
	// What the plugin asked for that scuff doesn't do, and anything else it reported.
	auto ui = test::make_group_ui();
	ui.on_sbox_warning = [](scuff::id::sandbox, std::string_view text) { MESSAGE("warning: ", text); };
	ui.on_sbox_error   = [](scuff::id::sandbox, std::string_view text) { MESSAGE("error: ", text); };
	scuff::ui_update(rig.group.id(), ui);
}
