#pragma once

// Routes the note and MIDI events which go into a device to the device's note input ports (the note-ports extension.)
//
// Each event names a port (its port_index) and is in one dialect (note events, MIDI 1.0 or MIDI 2.0.) A plugin is only
// supposed to be given events for ports it has, in a dialect the port supports, so:
// - an event for a port the plugin doesn't have is dropped. (A plugin which trusts the port index would read past the
//   end of its own port list.)
// - an event in a dialect the port doesn't support is converted into one it does, if it can be, or else dropped.
// - a note event (or note expression) whose channel or key isn't one CLAP allows (0..15 and 0..127, or -1 for any) is
//   dropped. (A plugin which trusts them would index its own tables with them.) So is a note on which doesn't say
//   exactly which note it is, or an expression whose value isn't a number.
//
// Events which aren't about notes (parameters, transport) don't go through here.

#include "common-device-info.hpp"
#include "common-events.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>

namespace scuff::sbox::note_routing {

// What is known about each of the device's note input ports: the dialects it supports (note_dialects flags.)
using port_dialects = std::span<const uint32_t>;

namespace detail {

[[nodiscard]] inline
auto supports(uint32_t dialects, uint32_t dialect) -> bool {
	return (dialects & dialect) != 0;
}

[[nodiscard]] inline
auto supports_midi1(uint32_t dialects) -> bool {
	return supports(dialects, note_dialects::midi) || supports(dialects, note_dialects::midi_mpe);
}

[[nodiscard]] inline
auto to_7bit(double value) -> uint8_t {
	if (!(value >= 0.0)) { return 0; } // (NaN too.)
	return uint8_t(std::clamp(std::lround(value * 127.0), 0L, 127L));
}

[[nodiscard]] inline
auto to_16bit(double value) -> uint16_t {
	if (!(value >= 0.0)) { return 0; }
	return uint16_t(std::clamp(std::lround(value * 65535.0), 0L, 65535L));
}

[[nodiscard]] inline
auto is_midi_channel(int16_t channel) -> bool { return channel >= 0 && channel < 16; }

[[nodiscard]] inline
auto is_midi_key(int16_t key) -> bool { return key >= 0 && key < 128; }

// A channel or key which can be given to a plugin: one of MIDI's, or -1 (any.)
[[nodiscard]] inline
auto is_channel_or_any(int16_t channel) -> bool { return channel == -1 || is_midi_channel(channel); }

[[nodiscard]] inline
auto is_key_or_any(int16_t key) -> bool { return key == -1 || is_midi_key(key); }

[[nodiscard]] inline
auto make_header(const events::header& from, events::type type) -> events::header {
	return {from.time, type, from.flags};
}

// A note event as a MIDI 1.0 message. Only notes which say exactly which channel and key they are (no wildcards) can
// be. A choke is a note off: MIDI has nothing closer.
[[nodiscard]] inline
auto note_to_midi1(const events::note& e) -> std::optional<events::midi> {
	if (!is_midi_channel(e.channel) || !is_midi_key(e.key) || e.port_index < 0) {
		return std::nullopt;
	}
	events::midi out{};
	out.header     = make_header(e.header, events::type::midi);
	out.port_index = uint16_t(e.port_index);
	out.data[1]    = uint8_t(e.key);
	if (e.header.event_type == events::type::note_on) {
		out.data[0] = uint8_t(0x90 | e.channel);
		// A MIDI note on with a velocity of zero is a note off.
		out.data[2] = std::max<uint8_t>(to_7bit(e.velocity), 1);
		return out;
	}
	if (e.header.event_type == events::type::note_off || e.header.event_type == events::type::note_choke) {
		out.data[0] = uint8_t(0x80 | e.channel);
		out.data[2] = e.header.event_type == events::type::note_off ? to_7bit(e.velocity) : 0;
		return out;
	}
	return std::nullopt;
}

// A note event as a MIDI 2.0 channel voice message (UMP message type 4), in group 0.
[[nodiscard]] inline
auto note_to_midi2(const events::note& e) -> std::optional<events::midi2> {
	if (!is_midi_channel(e.channel) || !is_midi_key(e.key) || e.port_index < 0) {
		return std::nullopt;
	}
	uint32_t status = 0;
	switch (e.header.event_type) {
		case events::type::note_on:    status = 0x90; break;
		case events::type::note_off:
		case events::type::note_choke: status = 0x80; break;
		default:                       return std::nullopt;
	}
	const auto velocity = e.header.event_type == events::type::note_choke ? uint16_t{0} : to_16bit(e.velocity);
	events::midi2 out{};
	out.header     = make_header(e.header, events::type::midi2);
	out.port_index = uint16_t(e.port_index);
	out.data[0]    = (0x4u << 28) | ((status | uint32_t(e.channel)) << 16) | (uint32_t(e.key) << 8);
	out.data[1]    = uint32_t(velocity) << 16;
	return out;
}

// A MIDI 1.0 message as a note event. Note on, note off and polyphonic key pressure can be. Nothing else can.
[[nodiscard]] inline
auto midi1_to_note(const events::midi& e) -> std::optional<scuff::event> {
	const auto status  = uint8_t(e.data[0] & 0xF0);
	const auto channel = int16_t(e.data[0] & 0x0F);
	const auto key     = int16_t(e.data[1] & 0x7F);
	const auto value   = double(e.data[2] & 0x7F) / 127.0;
	if (status == 0x90 || status == 0x80) {
		const auto on = status == 0x90 && (e.data[2] & 0x7F) > 0;
		events::note out{};
		out.header     = make_header(e.header, on ? events::type::note_on : events::type::note_off);
		out.note_id    = -1;
		out.port_index = int16_t(e.port_index);
		out.channel    = channel;
		out.key        = key;
		// A note on with a velocity of zero is a note off, with the default release velocity.
		out.velocity   = status == 0x90 && !on ? 64.0 / 127.0 : value;
		return out;
	}
	if (status == 0xA0) {
		events::note_expression out{};
		out.header     = make_header(e.header, events::type::note_expression);
		out.id         = events::note_expression_id::pressure;
		out.note_id    = -1;
		out.port_index = int16_t(e.port_index);
		out.channel    = channel;
		out.key        = key;
		out.value      = value;
		return out;
	}
	return std::nullopt;
}

// A MIDI 1.0 channel voice message which is wrapped in a MIDI 2.0 event (UMP message type 2), unwrapped. (Any other
// kind of MIDI 2.0 message can't be.)
[[nodiscard]] inline
auto midi2_to_midi1(const events::midi2& e) -> std::optional<events::midi> {
	if ((e.data[0] >> 28) != 0x2) {
		return std::nullopt;
	}
	events::midi out{};
	out.header     = make_header(e.header, events::type::midi);
	out.port_index = e.port_index;
	out.data[0]    = uint8_t(e.data[0] >> 16);
	out.data[1]    = uint8_t(e.data[0] >> 8) & 0x7F;
	out.data[2]    = uint8_t(e.data[0]) & 0x7F;
	return out;
}

// A MIDI 2.0 channel voice message (UMP message type 4) as a note event, at its full resolution. Note on, note off and
// polyphonic key pressure can be. Nothing else can. (Unlike MIDI 1.0's, a MIDI 2.0 note on with a velocity of zero is a
// note on.)
[[nodiscard]] inline
auto midi2_to_note(const events::midi2& e) -> std::optional<scuff::event> {
	if ((e.data[0] >> 28) != 0x4) {
		return std::nullopt;
	}
	const auto status  = (e.data[0] >> 20) & 0xF;
	const auto channel = int16_t((e.data[0] >> 16) & 0xF);
	const auto key     = int16_t((e.data[0] >> 8) & 0x7F);
	if (status == 0x9 || status == 0x8) {
		events::note out{};
		out.header     = make_header(e.header, status == 0x9 ? events::type::note_on : events::type::note_off);
		out.note_id    = -1;
		out.port_index = int16_t(e.port_index);
		out.channel    = channel;
		out.key        = key;
		out.velocity   = double(e.data[1] >> 16) / 65535.0;
		return out;
	}
	if (status == 0xA) {
		events::note_expression out{};
		out.header     = make_header(e.header, events::type::note_expression);
		out.id         = events::note_expression_id::pressure;
		out.note_id    = -1;
		out.port_index = int16_t(e.port_index);
		out.channel    = channel;
		out.key        = key;
		out.value      = double(e.data[1]) / 4294967295.0;
		return out;
	}
	return std::nullopt;
}

// A MIDI 2.0 channel voice message (UMP message type 4) as a MIDI 1.0 message, at MIDI 1.0's resolution (as the MIDI 2.0
// specification's translation has it.) Note on and off, polyphonic and channel pressure, control change, program change
// and pitch bend can be. The rest (registered and assignable controllers, per-note messages) have no MIDI 1.0 equivalent
// in one message, and can't be.
[[nodiscard]] inline
auto midi2_cv_to_midi1(const events::midi2& e) -> std::optional<events::midi> {
	if ((e.data[0] >> 28) != 0x4) {
		return std::nullopt;
	}
	const auto status  = (e.data[0] >> 20) & 0xF;
	const auto channel = uint8_t((e.data[0] >> 16) & 0xF);
	const auto index   = uint8_t((e.data[0] >> 8) & 0x7F); // The key, or the controller.
	const auto value   = e.data[1];
	events::midi out{};
	out.header     = make_header(e.header, events::type::midi);
	out.port_index = e.port_index;
	out.data[0]    = uint8_t((status << 4) | channel);
	switch (status) {
		case 0x9: {
			out.data[1] = index;
			// A MIDI 1.0 note on with a velocity of zero would be a note off.
			out.data[2] = std::max<uint8_t>(uint8_t(value >> 25), 1);
			return out;
		}
		case 0x8: case 0xA: case 0xB: {
			out.data[1] = index;
			out.data[2] = uint8_t(value >> 25);
			return out;
		}
		case 0xC: {
			out.data[1] = uint8_t((value >> 24) & 0x7F);
			return out;
		}
		case 0xD: {
			out.data[1] = uint8_t(value >> 25);
			return out;
		}
		case 0xE: {
			const auto bend = value >> 18; // 14 bits.
			out.data[1] = uint8_t(bend & 0x7F);
			out.data[2] = uint8_t((bend >> 7) & 0x7F);
			return out;
		}
		default: {
			return std::nullopt;
		}
	}
}

// A MIDI 1.0 message wrapped in a MIDI 2.0 event (UMP message type 2), in group 0. Only channel voice messages can be.
[[nodiscard]] inline
auto midi1_to_midi2(const events::midi& e) -> std::optional<events::midi2> {
	if (e.data[0] < 0x80 || e.data[0] >= 0xF0) {
		return std::nullopt;
	}
	events::midi2 out{};
	out.header     = make_header(e.header, events::type::midi2);
	out.port_index = e.port_index;
	out.data[0]    = (0x2u << 28) | (uint32_t(e.data[0]) << 16) | (uint32_t(e.data[1] & 0x7F) << 8) | uint32_t(e.data[2] & 0x7F);
	return out;
}

// The port the event is for. Nothing if the device doesn't have it.
[[nodiscard]] inline
auto find_port(port_dialects ports, int32_t port_index) -> std::optional<uint32_t> {
	if (port_index < 0 || size_t(port_index) >= ports.size()) {
		return std::nullopt;
	}
	return ports[size_t(port_index)];
}

// A note event (or note expression) whose port is -1 is for every port. It's left as it is if any port could take it.
[[nodiscard]] inline
auto any_port_supports(port_dialects ports, uint32_t dialect) -> bool {
	return std::ranges::any_of(ports, [dialect](uint32_t d) { return supports(d, dialect); });
}

[[nodiscard]] inline
auto route(port_dialects ports, const events::note& e) -> std::optional<scuff::event> {
	// A note end is something a plugin tells the host. It means nothing to a plugin.
	if (e.header.event_type == events::type::note_end) {
		return std::nullopt;
	}
	if (!is_channel_or_any(e.channel) || !is_key_or_any(e.key)) {
		return std::nullopt;
	}
	// A note on starts one note, so it has to say which.
	if (e.header.event_type == events::type::note_on && (!is_midi_channel(e.channel) || !is_midi_key(e.key))) {
		return std::nullopt;
	}
	if (e.port_index == -1) {
		// A note on has to be for a port. The others can be for all of them.
		if (e.header.event_type != events::type::note_on && any_port_supports(ports, note_dialects::clap)) {
			return e;
		}
		return std::nullopt;
	}
	const auto dialects = find_port(ports, e.port_index);
	if (!dialects) {
		return std::nullopt;
	}
	if (supports(*dialects, note_dialects::clap)) {
		return e;
	}
	if (supports_midi1(*dialects)) {
		if (const auto midi = note_to_midi1(e)) { return *midi; }
		return std::nullopt;
	}
	if (supports(*dialects, note_dialects::midi2)) {
		if (const auto midi = note_to_midi2(e)) { return *midi; }
		return std::nullopt;
	}
	return std::nullopt;
}

[[nodiscard]] inline
auto route(port_dialects ports, const events::note_expression& e) -> std::optional<scuff::event> {
	if (!is_channel_or_any(e.channel) || !is_key_or_any(e.key) || !std::isfinite(e.value)) {
		return std::nullopt;
	}
	if (e.port_index == -1) {
		if (any_port_supports(ports, note_dialects::clap)) { return e; }
		return std::nullopt;
	}
	const auto dialects = find_port(ports, e.port_index);
	if (dialects && supports(*dialects, note_dialects::clap)) {
		return e;
	}
	return std::nullopt;
}

[[nodiscard]] inline
auto route(port_dialects ports, const events::midi& e) -> std::optional<scuff::event> {
	const auto dialects = find_port(ports, e.port_index);
	if (!dialects) {
		return std::nullopt;
	}
	if (supports_midi1(*dialects)) {
		return e;
	}
	if (supports(*dialects, note_dialects::clap)) {
		return midi1_to_note(e);
	}
	if (supports(*dialects, note_dialects::midi2)) {
		if (const auto midi2 = midi1_to_midi2(e)) { return *midi2; }
		return std::nullopt;
	}
	return std::nullopt;
}

[[nodiscard]] inline
auto route(port_dialects ports, const events::midi_sysex& e) -> std::optional<scuff::event> {
	const auto dialects = find_port(ports, e.port_index);
	if (dialects && supports_midi1(*dialects)) {
		return e;
	}
	return std::nullopt;
}

[[nodiscard]] inline
auto route(port_dialects ports, const events::midi2& e) -> std::optional<scuff::event> {
	const auto dialects = find_port(ports, e.port_index);
	if (!dialects) {
		return std::nullopt;
	}
	if (supports(*dialects, note_dialects::midi2)) {
		return e;
	}
	// A MIDI 1.0 message, wrapped.
	if (const auto midi1 = midi2_to_midi1(e)) {
		return route(ports, *midi1);
	}
	// A MIDI 2.0 channel voice message. Its notes go as note events if the port takes them (they keep their resolution),
	// and anything else goes as MIDI 1.0, if the port takes that.
	if (supports(*dialects, note_dialects::clap)) {
		// (Routed as a note event, which checks its channel and key.)
		if (const auto converted = midi2_to_note(e)) {
			if (const auto note = std::get_if<events::note>(&*converted))            { return route(ports, *note); }
			if (const auto expr = std::get_if<events::note_expression>(&*converted)) { return route(ports, *expr); }
		}
	}
	if (supports_midi1(*dialects)) {
		if (const auto midi1 = midi2_cv_to_midi1(e)) { return *midi1; }
	}
	return std::nullopt;
}

} // detail

// Whether the event goes to a note port (and so has to be routed.)
[[nodiscard]] inline
auto is_note_event(const scuff::event& e) -> bool {
	return
		std::holds_alternative<events::note>(e) ||
		std::holds_alternative<events::note_expression>(e) ||
		std::holds_alternative<events::midi>(e) ||
		std::holds_alternative<events::midi_sysex>(e) ||
		std::holds_alternative<events::midi2>(e);
}

// The event, in a dialect its port supports. Nothing if the device can't be given it. An event which isn't about notes
// is returned as it is. Doesn't allocate (it's used on the audio thread.)
[[nodiscard]] inline
auto route(port_dialects ports, const scuff::event& e) -> std::optional<scuff::event> {
	return std::visit([ports](const auto& e) -> std::optional<scuff::event> {
		using T = std::decay_t<decltype(e)>;
		if constexpr (std::is_same_v<T, events::note> || std::is_same_v<T, events::note_expression> || std::is_same_v<T, events::midi> || std::is_same_v<T, events::midi_sysex> || std::is_same_v<T, events::midi2>) {
			return detail::route(ports, e);
		}
		else {
			return e;
		}
	}, e);
}

} // scuff::sbox::note_routing
