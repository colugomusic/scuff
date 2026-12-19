#pragma once

#include "common-constants.hpp"
#include "common-types.hpp"
#include <variant>

namespace scuff::events {

// This is almost just replicated from clap/events.h, since it is more or less a superset
// of VST3's events, and can be converted into VST3 events relatively easily.
//
// For documentation on this you can look at clap/events.h and find the
// corresponding struct in there.
//
// The reason for copying all this from CLAP instead of simply including clap/events.h is:
//   1. To avoid the confusion of having to interact with VST3 plugins through a CLAP API.
//   2. To avoid the CLAP dependency in the scuff headers.
//   3. To give us the flexibility to change the event format if we need to.

enum flags {
	flags_is_live     = 1 << 0,
	flags_dont_record = 1 << 1,
};

enum class type {
	note_on             = 0,
	note_off            = 1,
	note_choke          = 2,
	note_end            = 3,
	note_expression     = 4,
	param_value         = 5,
	param_mod           = 6,
	param_gesture_begin = 7,
	param_gesture_end   = 8,
	transport           = 9,
	midi                = 10,
	midi_sysex          = 11,
	midi2               = 12,
};

struct header {
	uint32_t time;
	events::type event_type;
	uint16_t flags;
};

struct note {
	events::header header;
	int32_t note_id;
	int16_t port_index;
	int16_t channel;
	int16_t key;
	double  velocity;
};

enum class note_expression_id {
	volume     = 0,
	pan        = 1,
	tuning     = 2,
	vibrato    = 3,
	expression = 4,
	brightness = 5,
	pressure   = 6,
};

// An ID which came from outside (the client, or a plugin) can be any value.
[[nodiscard]] inline
auto is_valid(note_expression_id id) -> bool {
	return int32_t(id) >= int32_t(note_expression_id::volume) && int32_t(id) <= int32_t(note_expression_id::pressure);
}

struct note_expression {
	events::header header;
	note_expression_id id;
	int32_t note_id;
	int16_t port_index;
	int16_t channel;
	int16_t key;
	double value;
};

struct param_value {
	events::header header;
	size_t param;
	int32_t note_id;
	int16_t port_index;
	int16_t channel;
	int16_t key;
	double value;
};

struct param_mod {
	events::header header;
	size_t param;
	int32_t note_id;
	int16_t port_index;
	int16_t channel;
	int16_t key;
	double amount;
};

struct param_gesture {
	events::header header;
	size_t param;
};

enum transport_flags {
	transport_flags_has_tempo            = 1 << 0,
	transport_flags_has_beats_timeline   = 1 << 1,
	transport_flags_has_seconds_timeline = 1 << 2,
	transport_flags_has_time_signature   = 1 << 3,
	transport_flags_is_playing           = 1 << 4,
	transport_flags_is_recording         = 1 << 5,
	transport_flags_is_loop_active       = 1 << 6,
	transport_flags_is_within_pre_roll   = 1 << 7,
};

// Times are fixed point, the way CLAP has them: a beattime is a number of beats (quarter notes) times BEATTIME_FACTOR, and
// a sectime is a number of seconds times SECTIME_FACTOR.
using beattime = int64_t;
using sectime  = int64_t;
static constexpr int64_t BEATTIME_FACTOR = int64_t{1} << 31;
static constexpr int64_t SECTIME_FACTOR  = int64_t{1} << 31;

struct transport {
	events::header header;
	uint32_t flags;
	beattime song_pos_beats;
	sectime  song_pos_seconds;
	double   tempo;
	double   tempo_inc;
	beattime loop_start_beats;
	beattime loop_end_beats;
	sectime  loop_start_seconds;
	sectime  loop_end_seconds;
	beattime bar_start;
	int32_t  bar_number;
	uint16_t tsig_num;
	uint16_t tsig_denom;
};

struct midi {
	events::header header;
	uint16_t port_index;
	uint8_t  data[3];
};

// The longest system exclusive message that can be sent to a device. Longer ones are dropped.
// The bytes are part of the event because events travel between processes, and a pointer to bytes in
// one process is meaningless in another.
static constexpr auto MAX_SYSEX_SIZE = 256;

struct midi_sysex {
	events::header header;
	uint16_t       port_index;
	uint32_t       size;
	uint8_t        buffer[MAX_SYSEX_SIZE];
};

struct midi2 {
	events::header header;
	uint16_t port_index;
	uint32_t data[4];
};

} // scuff::events

namespace scuff {

using event = std::variant<
	events::midi_sysex,
	events::midi,
	events::midi2,
	events::note_expression,
	events::param_gesture,
	events::param_mod,
	events::param_value,
	events::transport,
	events::note // note_on, note_off, note_choke or note_end (see header.event_type.)
>;

// Whether an event which came from another process can be used. Events cross between processes (in messages and in
// shared memory), and the other process might have gone wrong, so nothing about them is believed without checking.
// Whether the type in the event's header is one which the kind of event it is can have. (A plugin is given an event of
// whatever type its header says, so a mismatch would have it read the event as something it isn't, e.g. a midi event
// whose header says it's sysex would have it read a buffer pointer from past the end of the event.)
[[nodiscard]] inline
auto has_valid_type(const event& e) -> bool {
	using t = events::type;
	struct visitor {
		auto operator()(const events::midi_sysex& e) const -> bool      { return e.header.event_type == t::midi_sysex; }
		auto operator()(const events::midi& e) const -> bool            { return e.header.event_type == t::midi; }
		auto operator()(const events::midi2& e) const -> bool           { return e.header.event_type == t::midi2; }
		auto operator()(const events::note_expression& e) const -> bool { return e.header.event_type == t::note_expression; }
		auto operator()(const events::param_gesture& e) const -> bool   { return e.header.event_type == t::param_gesture_begin || e.header.event_type == t::param_gesture_end; }
		auto operator()(const events::param_mod& e) const -> bool       { return e.header.event_type == t::param_mod; }
		auto operator()(const events::param_value& e) const -> bool     { return e.header.event_type == t::param_value; }
		auto operator()(const events::transport& e) const -> bool       { return e.header.event_type == t::transport; }
		auto operator()(const events::note& e) const -> bool {
			switch (e.header.event_type) {
				case t::note_on: case t::note_off: case t::note_choke: case t::note_end: return true;
				default:                                                                 return false;
			}
		}
	};
	return std::visit(visitor{}, e);
}

[[nodiscard]] inline
auto is_valid(const event& e) -> bool {
	if (!has_valid_type(e)) {
		return false;
	}
	if (const auto sysex = std::get_if<events::midi_sysex>(&e)) {
		return sysex->size <= events::MAX_SYSEX_SIZE;
	}
	return true;
}

} // scuff
