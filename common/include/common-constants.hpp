#pragma once

#include <cstdint>

namespace scuff {

static constexpr auto CLAP_EXT              = ".clap";
static constexpr auto DEFAULT_CHANNEL_COUNT = 2;            // See scuff::audio_config.
static constexpr auto DEFAULT_VECTOR_SIZE   = 256;          // See scuff::audio_config.
static constexpr auto MAX_CHANNEL_COUNT     = 64;
static constexpr auto MAX_VECTOR_SIZE       = 16384;
static constexpr auto CLAP_SYMBOL_ENTRY     = "clap_entry";
static constexpr auto DEFAULT_AUTOSAVE_MS   = 1000;         // How often to save dirty device states.
static constexpr auto EVENT_PORT_SIZE       = 128;          // Max number of audio events per vector.
static constexpr auto GC_INTERVAL_MS        = 1000;
static constexpr auto HEARTBEAT_INTERVAL_MS = 1000;
static constexpr auto HEARTBEAT_TIMEOUT_MS  = 5000;
static constexpr auto INVALID_INDEX         = SIZE_MAX;
static constexpr auto CYCLE_TIMEOUT_VECTORS  = 8;           // The audio thread waits at most this many vector durations for the sandboxes.
static constexpr auto MAX_AUDIO_PORTS       = 16;
static constexpr auto MIN_CYCLE_TIMEOUT_MS  = 20;
static constexpr auto OFFLINE_CYCLE_TIMEOUT_MS = 10000;
static constexpr auto MSG_BUFFER_SIZE       = 1 << 20;     // Size of each of the two message rings between the client and a sandbox.
static constexpr auto MAX_MSG_SIZE          = 256 << 20;    // Messages larger than this are treated as a corrupt stream.
static constexpr auto PARAM_ID_MAX          = 32;
static constexpr auto POLL_INTERVAL_MS      = 10;
static constexpr auto STACK_FN_CAPACITY     = 32;
static constexpr auto VST3_EXT              = ".vst3";

} // scuff
