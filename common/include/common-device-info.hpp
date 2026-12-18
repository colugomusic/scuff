#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace scuff {

struct device_flags {
	enum e {
		has_gui    = 1 << 0,
		has_params = 1 << 1,
	};
	int value = 0;
};

// The ways a note port can receive (or send) notes. (The same values as CLAP's clap_note_dialect.)
// - clap:     note events (scuff::events::note and scuff::events::note_expression.)
// - midi:     MIDI 1.0 events (scuff::events::midi and scuff::events::midi_sysex.)
// - midi_mpe: MIDI 1.0 events, in the MPE style (one note per channel.)
// - midi2:    MIDI 2.0 events (scuff::events::midi2.)
struct note_dialects {
	enum e : uint32_t {
		clap     = 1 << 0,
		midi     = 1 << 1,
		midi_mpe = 1 << 2,
		midi2    = 1 << 3,
	};
};

struct note_port_info {
	uint32_t id                 = 0;
	uint32_t supported_dialects = 0; // note_dialects flags
	uint32_t preferred_dialect  = 0; // One of note_dialects
	std::string name;
};

// A device's ports. An event's port_index is the index of a note input port. An event which goes to a port the device
// doesn't have is dropped (so a device with no note inputs, such as most audio effects, gets no note or MIDI events.)
// An event in a dialect the port doesn't support is converted, if it can be:
// - note on/off/choke events go to a MIDI-only port as MIDI note on/off messages.
// - MIDI note on/off and polyphonic key pressure messages go to a port which supports note events but not MIDI as
//   note on/off and note expression (pressure) events.
// Anything else which the port doesn't support is dropped.
struct device_port_info {
	size_t audio_input_port_count  = 0;
	size_t audio_output_port_count = 0;
	std::vector<note_port_info> note_inputs;
	std::vector<note_port_info> note_outputs;
};

} // scuff
