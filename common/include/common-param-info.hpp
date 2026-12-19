#pragma once

#include "common-types.hpp"
#include <stdint.h>

namespace scuff {

// A superset of the CLAP and VST3 parameter flags. Most of them are CLAP's, so see the CLAP headers for what they
// mean. VST3's ParameterInfo flags map onto these: kCanAutomate -> automatable, kIsReadOnly -> readonly,
// kIsWrapAround -> periodic, kIsList -> enum, kIsHidden -> hidden, kIsBypass -> bypass, kIsProgramChange ->
// program_change, and a stepCount above zero -> stepped. VST3 has no per-note, per-key, per-channel or per-port
// automation or modulation, so those flags are never set for a VST3 parameter.
enum param_flags {
	param_is_stepped                 = 1 << 0,
	param_is_periodic                = 1 << 1,
	param_is_hidden                  = 1 << 2,
	param_is_readonly                = 1 << 3,
	param_is_bypass                  = 1 << 4,
	param_is_automatable             = 1 << 5,
	param_is_automatable_per_note_id = 1 << 6,
	param_is_automatable_per_key     = 1 << 7,
	param_is_automatable_per_channel = 1 << 8,
	param_is_automatable_per_port    = 1 << 9,
	param_is_modulatable             = 1 << 10,
	param_is_modulatable_per_note_id = 1 << 11,
	param_is_modulatable_per_key     = 1 << 12,
	param_is_modulatable_per_channel = 1 << 13,
	param_is_modulatable_per_port    = 1 << 14,
	param_requires_process           = 1 << 15,
	param_is_enum                    = 1 << 16,
	// VST3 only: the parameter selects a program (preset.)
	param_is_program_change          = 1 << 17,
};

// What a plugin asks the host to forget about one of its parameters (group_ui::on_device_param_cleared.) The same as
// CLAP's clap_param_clear_flags.
enum param_clear_flags : uint32_t {
	// Everything the host has to do with the parameter: it has gone, or it means something else now.
	param_clear_all         = 1 << 0,
	// The host's automation of the parameter.
	param_clear_automations = 1 << 1,
	// The host's modulation of the parameter.
	param_clear_modulations = 1 << 2,
};

struct param_info {
	ext::id::param id; // Either a clap_id or a Steinberg::Vst::ParamID
	uint32_t flags;
	std::string name;
	double min_value;
	double max_value;
	double default_value;
	// How many steps there are between min_value and max_value, for a parameter which only has whole steps (it's
	// param_is_stepped), so a host can quantize. Zero for a continuous parameter. (A VST3 parameter's value is
	// normalized, so a continuous one goes from 0 to 1 and a stepped one from 0 to step_count.)
	uint32_t step_count = 0;
};

struct client_param_info : param_info {};

struct sbox_param_info : param_info {};

} // scuff
