#pragma once

#include <cstdint>

namespace scuff {

static constexpr auto CLAP_EXT                  = ".clap";
static constexpr auto CLAP_SYMBOL_ENTRY         = "clap_entry";
// See scuff::audio_config.
static constexpr auto DEFAULT_CHANNEL_COUNT     = 2;
static constexpr auto DEFAULT_VECTOR_SIZE       = 256;
static constexpr auto MAX_CHANNEL_COUNT         = 64;
static constexpr auto MAX_VECTOR_SIZE           = 16384;
// How often to save dirty device states.
static constexpr auto DEFAULT_AUTOSAVE_MS       = 1000;
// Max number of audio events per vector.
static constexpr auto EVENT_PORT_SIZE           = 128;
static constexpr auto GC_INTERVAL_MS            = 1000;
static constexpr auto HEARTBEAT_INTERVAL_MS     = 1000;
// A sandbox quits straight away if the client process has gone. This is for a client which is still alive but has
// stopped sending heartbeats (e.g. it's stuck), and is long, because a client which is just busy (or being debugged)
// shouldn't lose its plugins.
static constexpr auto HEARTBEAT_TIMEOUT_MS      = 60000;
// The client terminates a sandbox whose main thread hasn't moved on for this long (see sandbox_data::sandbox_heartbeat),
// and reports it as a crash. The main thread is legitimately blocked while a plugin is loading, or a state is being
// saved or loaded, or when a plugin is being debugged, so this is as long as the client's own heartbeat timeout, and as
// long as a plugin is given to load (CREATE_REQUEST_TIMEOUT_MS.) The sandbox moves the heartbeat on before each of
// those things, not just once a frame, so this is how long any one of them can take.
static constexpr auto SANDBOX_HEARTBEAT_TIMEOUT_MS = 60000;
// How long the sandbox waits for its audio thread to stop. A plugin which is stuck in its process function would make
// it wait for ever. The sandbox can't carry on with the audio thread in an unknown state, so it exits, and the client
// reports it as a crash. This is longer than the offline cycle timeout (OFFLINE_CYCLE_TIMEOUT_MS), since a cycle that
// slow is still a cycle.
static constexpr auto AUDIO_STOP_TIMEOUT_MS     = 15000;
// Every line which the scanner writes for the client starts with this. Anything else in its output was written by a
// plugin (from a thread of its own, say) and is ignored.
static constexpr auto SCAN_OUTPUT_PREFIX        = "scuff-scan:";
static constexpr auto INVALID_INDEX             = SIZE_MAX;
// The audio thread waits at most this many vector durations for the sandboxes.
static constexpr auto CYCLE_TIMEOUT_VECTORS     = 8;
static constexpr auto MAX_AUDIO_PORTS           = 16;
// The most audio ports (CLAP) or buses (VST3) in each direction which a plugin is believed to have. A count which no real
// plugin would have is a bug in the plugin, and believing it would mean allocating gigabytes for nothing, so only this
// many are looked at. (More than MAX_AUDIO_PORTS is still too many for a device which is being created, see create_device.)
static constexpr auto MAX_PLUGIN_AUDIO_PORTS    = 256;
// A device with more note ports than this (in either direction) only gets the first MAX_NOTE_PORTS of them.
static constexpr auto MAX_NOTE_PORTS            = 64;
static constexpr auto MIN_CYCLE_TIMEOUT_MS      = 20;
static constexpr auto OFFLINE_CYCLE_TIMEOUT_MS  = 10000;
// Size of each of the two message rings between the client and a sandbox.
static constexpr auto MSG_BUFFER_SIZE           = 1 << 20;
// Messages larger than this are treated as a corrupt stream.
static constexpr auto MAX_MSG_SIZE              = 256 << 20;
// The largest device state which fits in a message (with room for the rest of it.)
static constexpr auto MAX_STATE_SIZE            = MAX_MSG_SIZE - (64 << 10);
static constexpr auto PARAM_ID_MAX              = 32;
static constexpr auto POLL_INTERVAL_MS          = 10;
// How often a sandbox's main loop looks for messages from the client.
static constexpr auto SBOX_FRAME_INTERVAL_MS    = 10;
// How long a sandbox has to shut down cleanly before it is killed.
static constexpr auto SANDBOX_QUIT_TIMEOUT_MS   = 2000;
// How long the client waits for a sandbox to answer a request before it gives up on it. (A sandbox which is alive but
// hung would otherwise never answer.) Requests are answered in order, so these allow for the ones ahead of them.
// Parameter values and text.
static constexpr auto REQUEST_TIMEOUT_MS        = 30000;
// Device creation (loading a plugin can be slow.)
static constexpr auto CREATE_REQUEST_TIMEOUT_MS = 60000;
// Saving and loading, plus 1 ms per KiB of state.
static constexpr auto STATE_REQUEST_TIMEOUT_MS  = 60000;
static constexpr auto VST3_EXT                  = ".vst3";

} // scuff
