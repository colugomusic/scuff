// A tiny CLAP plugin used by the client tests, so they don't depend on any particular third-party plugin being installed.
//
// scuff.test.gain  : multiplies the audio by its 'gain' parameter.
// scuff.test.stall : like scuff.test.gain, but sleeps for 'stall_ms' milliseconds in every process() call.
//                    This is how we test what happens when a plugin takes far too long.
// scuff.test.sleepy: like scuff.test.gain, but asks to sleep (CLAP_PROCESS_SLEEP) after every process() call.
//                    The host has to wake it up whenever there is input for it.
// scuff.test.old   : like scuff.test.gain, but its descriptor says it was made for CLAP 0.9, which isn't compatible
//                    with CLAP 1. A host mustn't create it.
//
// Every plugin has a read-only 'violations' parameter which counts the times the host broke CLAP's rules about
// what is called when, and on which thread (e.g. start_processing on the main thread, process() while not
// processing, deactivate() while processing.) The tests check that it stays at zero.
//
// Every plugin has a read-only 'track' parameter whose text is what the plugin knows about its track, as
// "<name>|<rrggbbaa>" (the colour is left out if there isn't one), or just the length of the name, when it is
// asked for the text of the value 1. Like a real plugin, it only asks the host in init() and when the host says the
// track info has changed.
//
// A negative 'stall_ms' makes no sense. The plugin logs a warning about it, sets it to zero, and tells the host
// with an output event, from whichever thread gave it the value.
//
// Every plugin can change its audio ports and its parameters, the way a real plugin has to:
// - 'ports' is how many audio ports it has in each direction, and 'channels' how many channels each one has.
// - 'extra_params' is how many more parameters it has, after the fixed ones. They have IDs from 100 (so the index of a
//   parameter isn't its ID) and each one's value starts at its number.
// When one of these changes while the plugin is inactive, on the main thread, it changes straight away and the plugin
// asks the host to rescan. Otherwise the plugin asks the host to restart it, and changes in deactivate(). When extra
// parameters go away, the plugin first asks the host to clear everything it has to do with each of them
// (params.clear, with CLAP_PARAM_CLEAR_ALL.)
// A negative 'ports' is a plugin which breaks the rules: it changes its ports in its next main thread callback, and
// asks the host to rescan them, even though it's still active. The host has to refuse.
//
// Every plugin has one note input port (the note-ports extension), whose supported dialects are its 'note_dialects'
// parameter (CLAP's clap_note_dialect flags: 1 = CLAP, 2 = MIDI, 4 = MIDI MPE, 8 = MIDI 2.0.) It starts out as CLAP and
// MIDI. Zero means it has no note input port at all, like most audio effects. A change is made the same way as a change
// to 'ports' (straight away if it can be, otherwise after a restart) and the plugin asks the host to rescan its note
// ports. The port's name is "notes <dialects>". The synth also has a note output port.
//
// The synth is an instrument which plays the notes it's given (CLAP note on/off/choke events, MIDI 1.0 note on/off
// messages, and MIDI 2.0 note on/off messages, if its port supports them; anything else is a violation.) Every output
// channel is the gain times the sum of the velocities of the notes which are being held, so it's silent when no note
// is. When a note stops, the synth says so with a note end event. When no note is being held, it asks to sleep
// (CLAP_PROCESS_SLEEP), like a real instrument, so the host has to wake it up when a note comes in. Its read-only
// 'voices' parameter is the number of notes being held, and 'last_dialect' is the dialect of the last note event it
// was given. Notes are only played in process(): a note event which is given to params.flush is ignored. A note event
// (or note expression) whose channel or key isn't one CLAP allows (0..15 and 0..127, or -1 for any; a note on has to say
// exactly which note it is) is a violation, as is a parameter event for a port, channel or key which it can't have, or
// whose value isn't a number.
//
// Every plugin has a 'latency' parameter (in samples, the latency extension.) Like a real plugin, it can only change its
// latency while it's being activated, so a change waits for that: if the plugin is active it asks the host to restart
// it. When it's activated with a new latency it tells the host (latency.changed.)
//
// Every plugin has read-only 'tempo', 'beats' and 'playing' parameters, which are what the host gave it in
// clap_process::transport in its last process() call: the tempo, the position in beats, and 1 if it's playing (0 if not.)
// All three are -1 until the host has given it a transport (a null clap_process::transport is none.)
//
// Every plugin has a read-only 'instances' parameter whose value is the number of plugin instances which are alive in
// the process (created and not yet destroyed.) This is how the tests find out whether the host leaked one.
//
// A sysex event which goes in comes back out, reversed. The bytes it comes out with are only good until try_push
// returns (the plugin scribbles over them straight afterwards) which CLAP allows, so the host has to copy them.
//
// If the environment variable SCUFF_TEST_PLUGIN_CRASH_ON_INIT is set, the plugin's entry crashes when it is
// initialized. (This is how the tests make the scanner crash.) If SCUFF_TEST_PLUGIN_LINGERING_CHILD is set, the entry
// starts a child process (POSIX only) which inherits the process's stdout and stderr, and keeps them open for a while
// after the process which loaded the plugin has gone. (Like a plugin which starts a helper process.)
// If SCUFF_TEST_PLUGIN_REJECT_STATE is set, every state load fails.
// Every plugin has a read-only 'saves' parameter, the number of times its state has been saved. If
// SCUFF_TEST_PLUGIN_METER is set, the plugin outputs its value at every process, the way a plugin outputs a meter.
// If SCUFF_TEST_PLUGIN_HUGE_STATE is set, every state save tries to write a state of 1 GiB in one go (and fails, since
// the host refuses anything that big before it reads any of it.)
// If SCUFF_TEST_PLUGIN_FAKE_SCAN_REPORTS is set, the entry arranges for the process to print made-up scanner
// reports to stdout when it exits (when the scanner's redirection of the plugin's output is long over): that its own file
// and another file (its path with ".other" on the end) are plugin files, and that there is a plugin with the ID
// "scuff.test.fake-scan-report" in the other file.
// If SCUFF_TEST_PLUGIN_TALK_DURING_INIT is set, the plugin logs "init" (info) and asks for a main thread callback during
// init, before the host has finished making the device. The first callback logs "callback after init" (info.)
//
// The state is a small header, the parameter values, and then an arbitrary blob that the host can use
// to make the state as large as it likes. Any state which doesn't start with the header is just kept as the blob.
// A state which starts with "FAIL" can't be loaded. One which starts with "LOG" and a severity letter (I, W or E)
// is loaded, and the rest of it is logged with that severity.

#include <algorithm>
#include <utility>
#include "test-plugin-os.hpp"
#include <atomic>
#include <iterator>
#include <chrono>
#include <clap/clap.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

// How many plugin instances are alive in this process.
std::atomic_int live_instances = 0;

constexpr uint32_t STATE_MAGIC = 0x50544353; // 'SCTP'
enum param_id : clap_id {
	param_gain = 0, param_stall_ms = 1, param_violations = 2, param_track = 3, param_ports = 4, param_channels = 5, param_extra_params = 6,
	param_instances = 7, param_note_dialects = 8, param_voices = 9, param_last_dialect = 10, param_latency = 11,
	param_tempo = 12, param_beats = 13, param_playing = 14, param_saves = 15,
	param_count = 16,
};
constexpr clap_id EXTRA_PARAM_ID = 100;
constexpr uint32_t MAX_EXTRA_PARAMS = 64;
constexpr uint32_t MAX_PORTS        = 1000;
constexpr uint32_t MAX_CHANNELS     = 64;
constexpr uint32_t MAX_VOICES       = 64;
constexpr uint32_t ALL_NOTE_DIALECTS = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE | CLAP_NOTE_DIALECT_MIDI2;
// The state's header: the magic number, then gain, stall_ms, ports, channels and extra_params. Then the value of each
// extra parameter.
constexpr size_t STATE_HEADER_SIZE = sizeof(uint32_t) + 5 * sizeof(double);

const char* const FEATURES[] = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, CLAP_PLUGIN_FEATURE_STEREO, nullptr};
const clap_plugin_descriptor_t DESC_GAIN  = {CLAP_VERSION_INIT, "scuff.test.gain",  "Scuff Test Gain",  "scuff", "", "", "", "1.0.0", "Test plugin", FEATURES};
const clap_plugin_descriptor_t DESC_STALL = {CLAP_VERSION_INIT, "scuff.test.stall", "Scuff Test Stall", "scuff", "", "", "", "1.0.0", "Test plugin", FEATURES};
const clap_plugin_descriptor_t DESC_SLEEPY = {CLAP_VERSION_INIT, "scuff.test.sleepy", "Scuff Test Sleepy", "scuff", "", "", "", "1.0.0", "Test plugin", FEATURES};
const clap_plugin_descriptor_t DESC_OLD    = {clap_version_t{0, 9, 0}, "scuff.test.old", "Scuff Test Old", "scuff", "", "", "", "1.0.0", "Test plugin", FEATURES};
// An instrument: it has audio outputs but no audio inputs. Every output channel is the gain.
const char* const SYNTH_FEATURES[] = {CLAP_PLUGIN_FEATURE_INSTRUMENT, CLAP_PLUGIN_FEATURE_STEREO, nullptr};
const clap_plugin_descriptor_t DESC_SYNTH = {CLAP_VERSION_INIT, "scuff.test.synth", "Scuff Test Synth", "scuff", "", "", "", "1.0.0", "Test plugin", SYNTH_FEATURES};

struct voice {
	int32_t note_id;
	int16_t port_index;
	int16_t channel;
	int16_t key;
	double velocity;
};

struct test_plugin {
	clap_plugin_t plugin;
	const clap_host_t* host;
	const clap_host_log_t* host_log               = nullptr;
	const clap_host_track_info_t* host_track_info = nullptr;
	const clap_host_audio_ports_t* host_audio_ports = nullptr;
	const clap_host_params_t* host_params         = nullptr;
	const clap_host_note_ports_t* host_note_ports = nullptr;
	const clap_host_timer_support_t* host_timer_support = nullptr;
	const clap_host_latency_t* host_latency       = nullptr;
	std::atomic_uint32_t latency         = 0;
	std::atomic_uint32_t saves           = 0;
	bool meter                           = false;
	std::atomic_int pending_latency      = -1; // A latency which is waiting for the plugin to be activated (or -1.)
	bool timer_reported = false;
	std::atomic_uint32_t ports        = 1;
	std::atomic_uint32_t channels     = 2;
	std::atomic_uint32_t extra_params = 0;
	std::atomic<double> extra_values[MAX_EXTRA_PARAMS];
	// A change which is waiting for the plugin to be deactivated (or -1.)
	std::atomic_int pending_ports        = -1;
	std::atomic_int pending_channels     = -1;
	std::atomic_int pending_extra_params = -1;
	std::atomic_int pending_note_dialects = -1;
	std::atomic_uint32_t note_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
	// The notes being held (audio thread only, except when the plugin is deactivated.)
	voice voices[MAX_VOICES];
	uint32_t voice_count = 0;
	std::atomic_uint32_t voices_held  = 0;
	std::atomic_uint32_t last_dialect = 0;
	// A change which the plugin is going to make in its next main thread callback, whether it's active or not (or -1.)
	std::atomic_int rude_ports = -1;
	std::mutex track_mutex;
	std::string track;
	size_t track_name_length = 0;
	double gain     = 1.0;
	double stall_ms = 0.0;
	std::vector<std::byte> blob;
	bool can_stall = false;
	bool sleepy    = false;
	bool synth     = false;
	// The thread the plugin was created on, which is the main thread.
	std::thread::id main_thread = std::this_thread::get_id();
	std::atomic_bool active     = false;
	std::atomic_bool processing = false;
	std::atomic_int violations  = 0;
	bool requested_callback_during_init = false;
	// What clap_process::transport said in the last process() call (see 'tempo', 'beats' and 'playing'.)
	std::atomic<double> seen_tempo   = -1.0;
	std::atomic<double> seen_beats   = -1.0;
	std::atomic<double> seen_playing = -1.0;
};

auto self(const clap_plugin_t* p) -> test_plugin* { return static_cast<test_plugin*>(p->plugin_data); }

auto log(test_plugin* t, clap_log_severity severity, const char* msg) -> void {
	if (t->host_log) { t->host_log->log(t->host, severity, msg); }
}

auto on_main_thread(test_plugin* t) -> bool { return std::this_thread::get_id() == t->main_thread; }

auto apply_ports(test_plugin* t, uint32_t n) -> void {
	t->ports = n;
	if (t->host_audio_ports) { t->host_audio_ports->rescan(t->host, CLAP_AUDIO_PORTS_RESCAN_LIST); }
}
auto apply_channels(test_plugin* t, uint32_t n) -> void {
	t->channels = n;
	if (t->host_audio_ports) { t->host_audio_ports->rescan(t->host, CLAP_AUDIO_PORTS_RESCAN_CHANNEL_COUNT | CLAP_AUDIO_PORTS_RESCAN_PORT_TYPE); }
}
auto apply_note_dialects(test_plugin* t, uint32_t n) -> void {
	t->note_dialects = n;
	if (t->host_note_ports) { t->host_note_ports->rescan(t->host, CLAP_NOTE_PORTS_RESCAN_ALL); }
}
auto apply_extra_params(test_plugin* t, uint32_t n) -> void {
	if (t->host_params) {
		for (auto i = n; i < t->extra_params; i++) {
			t->host_params->clear(t->host, EXTRA_PARAM_ID + i, CLAP_PARAM_CLEAR_ALL);
		}
	}
	t->extra_params = n;
	if (t->host_params) { t->host_params->rescan(t->host, CLAP_PARAM_RESCAN_ALL); }
}

// Changes which need the plugin to be inactive are made now if they can be, or else after the host restarts it.
template <typename Apply>
auto change(test_plugin* t, std::atomic_int* pending, uint32_t n, Apply apply) -> void {
	if (on_main_thread(t) && !t->active) {
		apply(t, n);
		return;
	}
	*pending = int(n);
	t->host->request_restart(t->host);
}
auto apply_pending(test_plugin* t) -> void {
	if (const auto n = t->pending_ports.exchange(-1); n >= 0)        { apply_ports(t, uint32_t(n)); }
	if (const auto n = t->pending_channels.exchange(-1); n >= 0)     { apply_channels(t, uint32_t(n)); }
	if (const auto n = t->pending_extra_params.exchange(-1); n >= 0) { apply_extra_params(t, uint32_t(n)); }
	if (const auto n = t->pending_note_dialects.exchange(-1); n >= 0) { apply_note_dialects(t, uint32_t(n)); }
}
auto change_ports(test_plugin* t, double value) -> void {
	if (value < 0.0) {
		t->rude_ports = int(std::min(-value, double(MAX_PORTS)));
		t->host->request_callback(t->host);
		return;
	}
	change(t, &t->pending_ports, uint32_t(std::min(value, double(MAX_PORTS))), apply_ports);
}
auto change_channels(test_plugin* t, double value) -> void {
	change(t, &t->pending_channels, uint32_t(std::clamp(value, 1.0, double(MAX_CHANNELS))), apply_channels);
}
auto change_extra_params(test_plugin* t, double value) -> void {
	change(t, &t->pending_extra_params, uint32_t(std::clamp(value, 0.0, double(MAX_EXTRA_PARAMS))), apply_extra_params);
}
auto change_note_dialects(test_plugin* t, double value) -> void {
	change(t, &t->pending_note_dialects, uint32_t(std::clamp(value, 0.0, double(ALL_NOTE_DIALECTS))) & ALL_NOTE_DIALECTS, apply_note_dialects);
}

auto violation(test_plugin* t) -> void;

// Notes
auto start_note(test_plugin* t, int32_t note_id, int16_t port, int16_t channel, int16_t key, double velocity) -> void {
	if (t->voice_count >= MAX_VOICES) { return; }
	t->voices[t->voice_count++] = {note_id, port, channel, key, velocity};
	t->voices_held = t->voice_count;
}
// Stops the notes which match (-1 matches anything) and says so with note end events.
auto stop_notes(test_plugin* t, int32_t note_id, int16_t port, int16_t channel, int16_t key, uint32_t time, const clap_output_events_t* out) -> void {
	const auto matches = [](auto wanted, auto value) { return wanted == -1 || wanted == value; };
	for (uint32_t i = 0; i < t->voice_count;) {
		const auto v = t->voices[i];
		if (!matches(note_id, v.note_id) || !matches(port, v.port_index) || !matches(channel, v.channel) || !matches(key, v.key)) {
			i++;
			continue;
		}
		if (out) {
			clap_event_note_t end{};
			end.header     = {sizeof(end), time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_NOTE_END, 0};
			end.note_id    = v.note_id;
			end.port_index = v.port_index;
			end.channel    = v.channel;
			end.key        = v.key;
			out->try_push(out, &end.header);
		}
		t->voices[i] = t->voices[--t->voice_count];
	}
	t->voices_held = t->voice_count;
}
// A note event which the plugin's port doesn't support, or which isn't for its port, is the host's mistake.
auto check_note_event(test_plugin* t, int32_t port_index, uint32_t dialect, bool wildcard_allowed) -> bool {
	const auto port_ok = port_index == 0 || (wildcard_allowed && port_index == -1);
	if (!port_ok || !(t->note_dialects & dialect)) {
		violation(t);
		return false;
	}
	t->last_dialect = dialect & t->note_dialects;
	return true;
}
// A channel and key which CLAP allows: 0..15 and 0..127, or -1 (any) where wildcards are allowed.
auto check_note_target(test_plugin* t, int16_t channel, int16_t key, bool wildcard_allowed) -> bool {
	const auto ok = [wildcard_allowed](int16_t value, int16_t count) { return (value >= 0 && value < count) || (wildcard_allowed && value == -1); };
	if (!ok(channel, 16) || !ok(key, 128)) {
		violation(t);
		return false;
	}
	return true;
}
auto handle_note_event(test_plugin* t, const clap_event_header_t* hdr, const clap_output_events_t* out) -> void {
	switch (hdr->type) {
		case CLAP_EVENT_NOTE_ON:
		case CLAP_EVENT_NOTE_OFF:
		case CLAP_EVENT_NOTE_CHOKE: {
			const auto ev = reinterpret_cast<const clap_event_note_t*>(hdr);
			if (!check_note_target(t, ev->channel, ev->key, hdr->type != CLAP_EVENT_NOTE_ON)) { return; }
			if (!check_note_event(t, ev->port_index, CLAP_NOTE_DIALECT_CLAP, hdr->type != CLAP_EVENT_NOTE_ON)) { return; }
			if (hdr->type == CLAP_EVENT_NOTE_ON) { start_note(t, ev->note_id, ev->port_index, ev->channel, ev->key, ev->velocity); }
			else                                 { stop_notes(t, ev->note_id, ev->port_index, ev->channel, ev->key, hdr->time, out); }
			return;
		}
		case CLAP_EVENT_NOTE_EXPRESSION: {
			const auto ev = reinterpret_cast<const clap_event_note_expression_t*>(hdr);
			if (!check_note_target(t, ev->channel, ev->key, true)) { return; }
			if (!std::isfinite(ev->value)) { violation(t); return; }
			check_note_event(t, ev->port_index, CLAP_NOTE_DIALECT_CLAP, true);
			return;
		}
		case CLAP_EVENT_NOTE_END: {
			// Only plugins send these.
			violation(t);
			return;
		}
		case CLAP_EVENT_MIDI: {
			const auto ev = reinterpret_cast<const clap_event_midi_t*>(hdr);
			if (!check_note_event(t, ev->port_index, CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE, false)) { return; }
			const auto status  = ev->data[0] & 0xF0;
			const auto channel = int16_t(ev->data[0] & 0x0F);
			const auto key     = int16_t(ev->data[1]);
			if (status == 0x90 && ev->data[2] > 0)           { start_note(t, -1, int16_t(ev->port_index), channel, key, ev->data[2] / 127.0); }
			else if (status == 0x80 || status == 0x90)       { stop_notes(t, -1, int16_t(ev->port_index), channel, key, hdr->time, out); }
			return;
		}
		case CLAP_EVENT_MIDI2: {
			const auto ev = reinterpret_cast<const clap_event_midi2_t*>(hdr);
			if (!check_note_event(t, ev->port_index, CLAP_NOTE_DIALECT_MIDI2, false)) { return; }
			if ((ev->data[0] >> 28) != 0x4) { return; }
			const auto status  = (ev->data[0] >> 16) & 0xF0;
			const auto channel = int16_t((ev->data[0] >> 16) & 0x0F);
			const auto key     = int16_t((ev->data[0] >> 8) & 0x7F);
			if (status == 0x90)      { start_note(t, -1, int16_t(ev->port_index), channel, key, double(ev->data[1] >> 16) / 65535.0); }
			else if (status == 0x80) { stop_notes(t, -1, int16_t(ev->port_index), channel, key, hdr->time, out); }
			return;
		}
	}
}
auto is_note_event(const clap_event_header_t* hdr) -> bool {
	switch (hdr->type) {
		case CLAP_EVENT_NOTE_ON: case CLAP_EVENT_NOTE_OFF: case CLAP_EVENT_NOTE_CHOKE: case CLAP_EVENT_NOTE_END:
		case CLAP_EVENT_NOTE_EXPRESSION: case CLAP_EVENT_MIDI: case CLAP_EVENT_MIDI2: return true;
		default:                                                                      return false;
	}
}

// Sends the sysex event back, reversed, from bytes which don't last.
auto echo_sysex(const clap_event_midi_sysex_t& in, const clap_output_events_t* out) -> void {
	if (!out || !in.buffer || in.size == 0 || in.size > 1024) { return; }
	uint8_t bytes[1024];
	std::reverse_copy(in.buffer, in.buffer + in.size, bytes);
	clap_event_midi_sysex_t echo{};
	echo.header     = {sizeof(echo), in.header.time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI_SYSEX, 0};
	echo.port_index = in.port_index;
	echo.buffer     = bytes;
	echo.size       = in.size;
	out->try_push(out, &echo.header);
	// The host had to copy them.
	std::memset(bytes, 0xEE, sizeof(bytes));
}

// Whether a parameter event is for a port, channel and key the plugin can have (-1 is any.) Its only note port is 0.
auto check_param_target(const test_plugin* t, int16_t port, int16_t channel, int16_t key) -> bool {
	const auto port_ok = port == -1 || (port == 0 && t->note_dialects != 0);
	return port_ok && channel >= -1 && channel < 16 && key >= -1 && key < 128;
}

// `in_process` is false for params.flush, where note events are ignored.
auto handle_events(test_plugin* t, const clap_input_events_t* events, const clap_output_events_t* out, bool in_process) -> void {
	if (!events) { return; }
	for (uint32_t i = 0; i < events->size(events); i++) {
		const auto hdr = events->get(events, i);
		if (hdr->space_id != CLAP_CORE_EVENT_SPACE_ID) { continue; }
		if (hdr->type == CLAP_EVENT_MIDI_SYSEX) {
			const auto ev = reinterpret_cast<const clap_event_midi_sysex_t*>(hdr);
			if (ev->port_index != 0 || !(t->note_dialects & (CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE))) { violation(t); continue; }
			echo_sysex(*ev, out);
			continue;
		}
		if (is_note_event(hdr)) {
			if (in_process && t->synth) { handle_note_event(t, hdr, out); }
			continue;
		}
		if (hdr->type == CLAP_EVENT_PARAM_MOD) {
			const auto ev = reinterpret_cast<const clap_event_param_mod_t*>(hdr);
			if (!check_param_target(t, ev->port_index, ev->channel, ev->key) || !std::isfinite(ev->amount)) { violation(t); }
			continue;
		}
		if (hdr->type != CLAP_EVENT_PARAM_VALUE) { continue; }
		const auto ev = reinterpret_cast<const clap_event_param_value_t*>(hdr);
		if (!check_param_target(t, ev->port_index, ev->channel, ev->key) || !std::isfinite(ev->value)) {
			violation(t);
			continue;
		}
		if (ev->param_id == param_gain)         { t->gain = ev->value; }
		if (ev->param_id == param_ports)        { change_ports(t, ev->value); }
		if (ev->param_id == param_channels)     { change_channels(t, ev->value); }
		if (ev->param_id == param_extra_params) { change_extra_params(t, ev->value); }
		if (ev->param_id == param_note_dialects) { change_note_dialects(t, ev->value); }
		if (ev->param_id == param_latency && uint32_t(ev->value) != t->latency) {
			t->pending_latency = int(ev->value);
			if (t->active) { t->host->request_restart(t->host); }
		}
		if (ev->param_id >= EXTRA_PARAM_ID && ev->param_id < EXTRA_PARAM_ID + MAX_EXTRA_PARAMS) {
			t->extra_values[ev->param_id - EXTRA_PARAM_ID] = ev->value;
		}
		if (ev->param_id == param_stall_ms) {
			if (ev->value >= 0.0) {
				t->stall_ms = ev->value;
				continue;
			}
			t->stall_ms = 0.0;
			log(t, CLAP_LOG_WARNING, "stall_ms can't be negative. It was set to zero.");
			if (out) {
				clap_event_param_value_t fix{};
				fix.header     = {sizeof(fix), ev->header.time, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0};
				fix.param_id   = param_stall_ms;
				fix.note_id    = -1;
				fix.port_index = -1;
				fix.channel    = -1;
				fix.key        = -1;
				fix.value      = 0.0;
				out->try_push(out, &fix.header);
			}
		}
	}
}

// Audio ports
auto ports_count(const clap_plugin_t* p, bool is_input) -> uint32_t { return is_input && self(p)->synth ? 0 : self(p)->ports.load(); }
auto ports_get(const clap_plugin_t* p, uint32_t index, bool is_input, clap_audio_port_info_t* info) -> bool {
	const auto t = self(p);
	if (index >= ports_count(p, is_input)) { return false; }
	const auto channels = t->channels.load();
	info->id            = index;
	std::snprintf(info->name, sizeof(info->name), "%s %u", is_input ? "in" : "out", index);
	info->flags         = index == 0 ? CLAP_AUDIO_PORT_IS_MAIN : 0;
	info->channel_count = channels;
	info->port_type     = channels == 2 ? CLAP_PORT_STEREO : channels == 1 ? CLAP_PORT_MONO : nullptr;
	info->in_place_pair = CLAP_INVALID_ID;
	return true;
}
const clap_plugin_audio_ports_t EXT_AUDIO_PORTS = {ports_count, ports_get};

// Note ports
auto note_ports_count(const clap_plugin_t* p, bool is_input) -> uint32_t {
	if (is_input) { return self(p)->note_dialects != 0 ? 1 : 0; }
	return self(p)->synth ? 1 : 0;
}
auto note_ports_get(const clap_plugin_t* p, uint32_t index, bool is_input, clap_note_port_info_t* info) -> bool {
	if (index >= note_ports_count(p, is_input)) { return false; }
	const auto dialects = is_input ? self(p)->note_dialects.load() : uint32_t(CLAP_NOTE_DIALECT_CLAP);
	info->id                 = index;
	info->supported_dialects = dialects;
	info->preferred_dialect  =
		dialects & CLAP_NOTE_DIALECT_CLAP     ? CLAP_NOTE_DIALECT_CLAP :
		dialects & CLAP_NOTE_DIALECT_MIDI     ? CLAP_NOTE_DIALECT_MIDI :
		dialects & CLAP_NOTE_DIALECT_MIDI_MPE ? CLAP_NOTE_DIALECT_MIDI_MPE : CLAP_NOTE_DIALECT_MIDI2;
	std::snprintf(info->name, sizeof(info->name), "notes %u", dialects);
	return true;
}
const clap_plugin_note_ports_t EXT_NOTE_PORTS = {note_ports_count, note_ports_get};

// Params
auto params_count(const clap_plugin_t* p) -> uint32_t { return param_count + self(p)->extra_params; }
auto params_get_info(const clap_plugin_t* p, uint32_t index, clap_param_info_t* info) -> bool {
	if (index >= params_count(p)) { return false; }
	*info = {};
	if (index >= param_count) {
		const auto i = index - param_count;
		info->id            = EXTRA_PARAM_ID + i;
		info->flags         = CLAP_PARAM_IS_AUTOMATABLE;
		info->min_value     = 0.0;
		info->max_value     = 1000.0;
		info->default_value = double(i);
		std::snprintf(info->name, sizeof(info->name), "extra %u", i);
		return true;
	}
	info->id    = index;
	info->flags = CLAP_PARAM_IS_AUTOMATABLE;
	if (index == param_gain)     { std::strcpy(info->name, "gain");     info->min_value = 0.0; info->max_value = 2.0;      info->default_value = 1.0; }
	if (index == param_stall_ms) { std::strcpy(info->name, "stall_ms"); info->min_value = 0.0; info->max_value = 100000.0; info->default_value = 0.0; }
	if (index == param_violations) { std::strcpy(info->name, "violations"); info->flags = CLAP_PARAM_IS_READONLY; info->min_value = 0.0; info->max_value = 1e9; info->default_value = 0.0; }
	if (index == param_track)      { std::strcpy(info->name, "track");      info->flags = CLAP_PARAM_IS_READONLY; }
	// ports, channels and extra_params only take whole numbers, so they're stepped.
	if (index == param_ports || index == param_channels || index == param_extra_params) { info->flags |= CLAP_PARAM_IS_STEPPED; }
	if (index == param_ports)        { std::strcpy(info->name, "ports");        info->min_value = 0.0; info->max_value = MAX_PORTS;        info->default_value = 1.0; }
	if (index == param_channels)     { std::strcpy(info->name, "channels");     info->min_value = 1.0; info->max_value = MAX_CHANNELS;     info->default_value = 2.0; }
	if (index == param_extra_params) { std::strcpy(info->name, "extra_params"); info->min_value = 0.0; info->max_value = MAX_EXTRA_PARAMS; info->default_value = 0.0; }
	if (index == param_instances)    { std::strcpy(info->name, "instances");    info->flags = CLAP_PARAM_IS_READONLY; info->min_value = 0.0; info->max_value = 1e9; info->default_value = 0.0; }
	if (index == param_note_dialects) { std::strcpy(info->name, "note_dialects"); info->min_value = 0.0; info->max_value = ALL_NOTE_DIALECTS; info->default_value = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI; }
	if (index == param_voices)        { std::strcpy(info->name, "voices");        info->flags = CLAP_PARAM_IS_READONLY; info->min_value = 0.0; info->max_value = MAX_VOICES; info->default_value = 0.0; }
	if (index == param_latency)       { std::strcpy(info->name, "latency"); info->flags |= CLAP_PARAM_IS_STEPPED; info->min_value = 0.0; info->max_value = 100000.0; info->default_value = 0.0; }
	if (index == param_tempo)         { std::strcpy(info->name, "tempo");   info->flags = CLAP_PARAM_IS_READONLY; info->min_value = -1.0; info->max_value = 1000.0; info->default_value = -1.0; }
	if (index == param_beats)         { std::strcpy(info->name, "beats");   info->flags = CLAP_PARAM_IS_READONLY; info->min_value = -1.0; info->max_value = 1e9;    info->default_value = -1.0; }
	if (index == param_playing)       { std::strcpy(info->name, "playing"); info->flags = CLAP_PARAM_IS_READONLY; info->min_value = -1.0; info->max_value = 1.0;    info->default_value = -1.0; }
	if (index == param_saves)         { std::strcpy(info->name, "saves");   info->flags = CLAP_PARAM_IS_READONLY; info->min_value = 0.0;  info->max_value = 1e9;    info->default_value = 0.0; }
	if (index == param_last_dialect)  { std::strcpy(info->name, "last_dialect");  info->flags = CLAP_PARAM_IS_READONLY; info->min_value = 0.0; info->max_value = ALL_NOTE_DIALECTS; info->default_value = 0.0; }
	return true;
}
auto params_get_value(const clap_plugin_t* p, clap_id id, double* out) -> bool {
	if (id == param_gain)       { *out = self(p)->gain;     return true; }
	if (id == param_stall_ms)   { *out = self(p)->stall_ms; return true; }
	if (id == param_violations) { *out = self(p)->violations.load(); return true; }
	if (id == param_track)      { *out = 0.0; return true; }
	if (id == param_ports)        { *out = self(p)->ports;        return true; }
	if (id == param_channels)     { *out = self(p)->channels;     return true; }
	if (id == param_extra_params) { *out = self(p)->extra_params; return true; }
	if (id == param_instances)    { *out = live_instances.load(); return true; }
	if (id == param_note_dialects) { *out = self(p)->note_dialects; return true; }
	if (id == param_voices)        { *out = self(p)->voices_held;   return true; }
	if (id == param_last_dialect)  { *out = self(p)->last_dialect;  return true; }
	if (id == param_latency)       { *out = self(p)->latency;       return true; }
	if (id == param_tempo)         { *out = self(p)->seen_tempo;    return true; }
	if (id == param_beats)         { *out = self(p)->seen_beats;    return true; }
	if (id == param_playing)       { *out = self(p)->seen_playing;  return true; }
	if (id == param_saves)         { *out = self(p)->saves.load();  return true; }
	if (id >= EXTRA_PARAM_ID && id < EXTRA_PARAM_ID + self(p)->extra_params) { *out = self(p)->extra_values[id - EXTRA_PARAM_ID]; return true; }
	return false;
}
auto params_value_to_text(const clap_plugin_t* p, clap_id id, double value, char* out, uint32_t size) -> bool {
	if (id == param_track) {
		const auto t    = self(p);
		const auto lock = std::lock_guard{t->track_mutex};
		if (value == 1.0) { std::snprintf(out, size, "%zu", t->track_name_length); }
		else              { std::snprintf(out, size, "%s", t->track.c_str()); }
		return true;
	}
	// The text is allowed to be empty, which is exactly what we want to test for the 'stall_ms' parameter at zero.
	const auto text = value == 0.0 ? std::string{} : std::to_string(value);
	std::snprintf(out, size, "%s", text.c_str());
	return true;
}
auto params_text_to_value(const clap_plugin_t*, clap_id, const char* text, double* out) -> bool { *out = std::atof(text); return true; }
auto params_flush(const clap_plugin_t* p, const clap_input_events_t* in, const clap_output_events_t* out) -> void { handle_events(self(p), in, out, false); }
const clap_plugin_params_t EXT_PARAMS = {params_count, params_get_info, params_get_value, params_value_to_text, params_text_to_value, params_flush};

// State
auto state_save(const clap_plugin_t* p, const clap_ostream_t* stream) -> bool {
	const auto t = self(p);
	t->saves++;
	if (std::getenv("SCUFF_TEST_PLUGIN_HUGE_STATE")) {
		// Claims far more bytes than there are. The host has to refuse it by its size alone.
		static const std::byte byte{};
		return stream->write(stream, &byte, uint64_t(1) << 30) == int64_t(uint64_t(1) << 30);
	}
	const auto extra = t->extra_params.load();
	std::vector<double> values = {t->gain, t->stall_ms, double(t->ports), double(t->channels), double(extra)};
	for (uint32_t i = 0; i < extra; i++) { values.push_back(t->extra_values[i]); }
	std::vector<std::byte> bytes(sizeof(uint32_t) + values.size() * sizeof(double));
	std::memcpy(bytes.data(), &STATE_MAGIC, sizeof(uint32_t));
	std::memcpy(bytes.data() + sizeof(uint32_t), values.data(), values.size() * sizeof(double));
	bytes.insert(bytes.end(), t->blob.begin(), t->blob.end());
	size_t offset = 0;
	while (offset < bytes.size()) {
		const auto n = stream->write(stream, bytes.data() + offset, bytes.size() - offset);
		if (n <= 0) { return false; }
		offset += size_t(n);
	}
	return true;
}
auto state_load(const clap_plugin_t* p, const clap_istream_t* stream) -> bool {
	const auto t = self(p);
	if (std::getenv("SCUFF_TEST_PLUGIN_REJECT_STATE")) {
		return false;
	}
	std::vector<std::byte> bytes;
	std::byte chunk[65536];
	for (;;) {
		const auto n = stream->read(stream, chunk, sizeof(chunk));
		if (n < 0) { return false; }
		if (n == 0) { break; }
		bytes.insert(bytes.end(), chunk, chunk + n);
	}
	uint32_t magic = 0;
	if (bytes.size() >= STATE_HEADER_SIZE) { std::memcpy(&magic, bytes.data(), sizeof(uint32_t)); }
	const auto starts_with = [&bytes](std::string_view prefix) {
		return bytes.size() >= prefix.size() && std::memcmp(bytes.data(), prefix.data(), prefix.size()) == 0;
	};
	if (starts_with("FAIL")) {
		return false;
	}
	if (starts_with("LOG") && bytes.size() >= 4) {
		const auto severity = char(bytes[3]) == 'E' ? CLAP_LOG_ERROR : char(bytes[3]) == 'W' ? CLAP_LOG_WARNING : CLAP_LOG_INFO;
		const auto text     = std::string{reinterpret_cast<const char*>(bytes.data()) + 4, bytes.size() - 4};
		log(t, severity, text.c_str());
	}
	if (magic == STATE_MAGIC) {
		double header[5];
		std::memcpy(header, bytes.data() + sizeof(uint32_t), sizeof(header));
		const auto extra = uint32_t(std::clamp(header[4], 0.0, double(MAX_EXTRA_PARAMS)));
		auto offset      = STATE_HEADER_SIZE;
		if (bytes.size() < offset + extra * sizeof(double)) { return false; }
		t->gain     = header[0];
		t->stall_ms = header[1];
		for (uint32_t i = 0; i < extra; i++) {
			double v;
			std::memcpy(&v, bytes.data() + offset, sizeof(double));
			t->extra_values[i] = v;
			offset += sizeof(double);
		}
		// Only what's different, so that loading a state doesn't restart the plugin for nothing.
		if (uint32_t(header[2]) != t->ports)    { change_ports(t, header[2]); }
		if (uint32_t(header[3]) != t->channels) { change_channels(t, header[3]); }
		if (extra != t->extra_params)           { change_extra_params(t, double(extra)); }
		t->blob.assign(bytes.begin() + offset, bytes.end());
	}
	else {
		t->blob = std::move(bytes);
	}
	return true;
}
const clap_plugin_state_t EXT_STATE = {state_save, state_load};

// Appends `text` to the file at `path`, creating it if it isn't there. Returns false if it couldn't be written.
auto write_to_file(const std::filesystem::path& path, std::string_view text) -> bool {
	std::ofstream file{path, std::ios::app | std::ios::binary};
	file << text;
	return bool(file);
}

// Plugin
auto violation(test_plugin* t) -> void { t->violations++; }
auto clear_voices(test_plugin* t) -> void {
	t->voice_count = 0;
	t->voices_held = 0;
}
// Ask the host about the track, as "<name>|<rrggbbaa>".
auto fetch_track_info(test_plugin* t) -> void {
	std::string text;
	size_t name_length = 0;
	clap_track_info_t info{};
	if (t->host_track_info && t->host_track_info->get(t->host, &info)) {
		if (info.flags & CLAP_TRACK_INFO_HAS_TRACK_NAME) {
			// The host is supposed to terminate it. Don't trust it to.
			name_length = strnlen(info.name, sizeof(info.name));
			text.assign(info.name, name_length);
		}
		text += '|';
		if (info.flags & CLAP_TRACK_INFO_HAS_TRACK_COLOR) {
			char color[9];
			std::snprintf(color, sizeof(color), "%02x%02x%02x%02x", info.color.red, info.color.green, info.color.blue, info.color.alpha);
			text += color;
		}
	}
	const auto lock = std::lock_guard{t->track_mutex};
	t->track             = std::move(text);
	t->track_name_length = name_length;
}
auto track_info_changed(const clap_plugin_t* p) -> void {
	const auto t = self(p);
	if (!on_main_thread(t)) { violation(t); }
	fetch_track_info(t);
}
const clap_plugin_track_info_t EXT_TRACK_INFO = {track_info_changed};
auto init(const clap_plugin_t* p) -> bool {
	const auto t       = self(p);
	t->host_log        = static_cast<const clap_host_log_t*>(t->host->get_extension(t->host, CLAP_EXT_LOG));
	t->host_track_info = static_cast<const clap_host_track_info_t*>(t->host->get_extension(t->host, CLAP_EXT_TRACK_INFO));
	t->host_audio_ports = static_cast<const clap_host_audio_ports_t*>(t->host->get_extension(t->host, CLAP_EXT_AUDIO_PORTS));
	t->host_params      = static_cast<const clap_host_params_t*>(t->host->get_extension(t->host, CLAP_EXT_PARAMS));
	t->host_note_ports  = static_cast<const clap_host_note_ports_t*>(t->host->get_extension(t->host, CLAP_EXT_NOTE_PORTS));
	t->host_latency     = static_cast<const clap_host_latency_t*>(t->host->get_extension(t->host, CLAP_EXT_LATENCY));
	// A host which has the extension has to support at least one dialect.
	if (t->host_note_ports && t->host_note_ports->supported_dialects(t->host) == 0) { violation(t); }
	fetch_track_info(t);
	t->meter = std::getenv("SCUFF_TEST_PLUGIN_METER") != nullptr;
	if (std::getenv("SCUFF_TEST_PLUGIN_TIMER")) {
		t->host_timer_support = static_cast<const clap_host_timer_support_t*>(t->host->get_extension(t->host, CLAP_EXT_TIMER_SUPPORT));
		clap_id timer_id = CLAP_INVALID_ID;
		if (!t->host_timer_support || !t->host_timer_support->register_timer(t->host, 10, &timer_id)) {
			log(t, CLAP_LOG_ERROR, "couldn't register a timer");
		}
	}
	if (std::getenv("SCUFF_TEST_PLUGIN_TALK_DURING_INIT")) {
		log(t, CLAP_LOG_INFO, "init");
		t->requested_callback_during_init = true;
		t->host->request_callback(t->host);
	}
	return true;
}
auto destroy(const clap_plugin_t* p) -> void {
	const auto t = self(p);
	if (!on_main_thread(t)) { violation(t); }
	// Once a plugin has been destroyed its 'violations' parameter can't be asked for, so if the tests want to know
	// about the rules which were broken on the way out, it's written to a file.
	if (const auto path = std::getenv("SCUFF_TEST_PLUGIN_VIOLATION_LOG")) {
		write_to_file(path, std::format("{}\n", t->violations.load()));
	}
	live_instances--;
	delete t;
}
auto activate(const clap_plugin_t* p, double, uint32_t, uint32_t) -> bool {
	const auto t = self(p);
	if (!on_main_thread(t) || t->active) { violation(t); }
	t->active = true;
	// The latency can only change while the plugin is being activated.
	if (const auto n = t->pending_latency.exchange(-1); n >= 0 && uint32_t(n) != t->latency) {
		t->latency = uint32_t(n);
		if (t->host_latency) { t->host_latency->changed(t->host); }
	}
	return true;
}
auto deactivate(const clap_plugin_t* p) -> void {
	const auto t = self(p);
	if (!on_main_thread(t) || !t->active || t->processing) { violation(t); }
	t->active = false;
	clear_voices(t);
	// The changes which were waiting for this.
	apply_pending(t);
}
auto start_processing(const clap_plugin_t* p) -> bool {
	const auto t = self(p);
	if (on_main_thread(t) || !t->active || t->processing) { violation(t); }
	t->processing = true;
	return true;
}
auto stop_processing(const clap_plugin_t* p) -> void {
	const auto t = self(p);
	if (on_main_thread(t) || !t->processing) { violation(t); }
	t->processing = false;
}
auto reset(const clap_plugin_t* p) -> void {
	const auto t = self(p);
	if (!t->active) { violation(t); }
	clear_voices(t);
}
auto process(const clap_plugin_t* p, const clap_process_t* proc) -> clap_process_status {
	const auto t = self(p);
	if (on_main_thread(t) || !t->processing) { violation(t); }
	if (const auto tr = proc->transport) {
		if (tr->header.type != CLAP_EVENT_TRANSPORT || tr->header.size < sizeof(clap_event_transport_t)) { violation(t); }
		t->seen_tempo   = (tr->flags & CLAP_TRANSPORT_HAS_TEMPO) ? tr->tempo : -1.0;
		t->seen_beats   = (tr->flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE) ? double(tr->song_pos_beats) / double(CLAP_BEATTIME_FACTOR) : -1.0;
		t->seen_playing = (tr->flags & CLAP_TRANSPORT_IS_PLAYING) ? 1.0 : 0.0;
	}
	handle_events(t, proc->in_events, proc->out_events, true);
	if (t->meter && proc->out_events) {
		clap_event_param_value_t meter{};
		meter.header     = {sizeof(meter), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0};
		meter.param_id   = param_saves;
		meter.note_id    = -1;
		meter.port_index = -1;
		meter.channel    = -1;
		meter.key        = -1;
		meter.value      = double(t->saves.load());
		proc->out_events->try_push(proc->out_events, &meter.header);
	}
	if (t->can_stall && t->stall_ms > 0.0) {
		std::this_thread::sleep_for(std::chrono::microseconds(int64_t(t->stall_ms * 1000.0)));
	}
	if (t->synth) {
		double velocities = 0.0;
		for (uint32_t i = 0; i < t->voice_count; i++) { velocities += t->voices[i].velocity; }
		for (uint32_t port = 0; port < proc->audio_outputs_count; port++) {
			const auto& out = proc->audio_outputs[port];
			for (uint32_t c = 0; c < out.channel_count; c++) {
				std::fill(out.data32[c], out.data32[c] + proc->frames_count, float(t->gain * velocities));
			}
		}
		return t->voice_count > 0 ? CLAP_PROCESS_CONTINUE : CLAP_PROCESS_SLEEP;
	}
	// Every port is its input times the gain.
	for (uint32_t port = 1; port < std::min(proc->audio_inputs_count, proc->audio_outputs_count); port++) {
		const auto& in  = proc->audio_inputs[port];
		const auto& out = proc->audio_outputs[port];
		for (uint32_t c = 0; c < std::min(in.channel_count, out.channel_count); c++) {
			for (uint32_t i = 0; i < proc->frames_count; i++) {
				out.data32[c][i] = in.data32[c][i] * float(t->gain);
			}
		}
	}
	if (proc->audio_inputs_count < 1 || proc->audio_outputs_count < 1) { return CLAP_PROCESS_CONTINUE; }
	const auto& in  = proc->audio_inputs[0];
	const auto& out = proc->audio_outputs[0];
	const auto channels = std::min(in.channel_count, out.channel_count);
	for (uint32_t c = 0; c < channels; c++) {
		for (uint32_t i = 0; i < proc->frames_count; i++) {
			out.data32[c][i] = in.data32[c][i] * float(t->gain);
		}
	}
	return t->sleepy ? CLAP_PROCESS_SLEEP : CLAP_PROCESS_CONTINUE;
}
// Timer support. The first call is reported in the log, so that the tests can see that the host called it.
auto timer_on_timer(const clap_plugin_t* p, clap_id) -> void {
	const auto t = self(p);
	if (!on_main_thread(t)) { violation(t); }
	if (!std::exchange(t->timer_reported, true)) {
		log(t, CLAP_LOG_INFO, "timer");
	}
}
const clap_plugin_timer_support_t EXT_TIMER_SUPPORT = {timer_on_timer};
auto latency_get(const clap_plugin_t* p) -> uint32_t {
	const auto t = self(p);
	if (!on_main_thread(t)) { violation(t); }
	return t->latency;
}
const clap_plugin_latency_t EXT_LATENCY = {latency_get};
auto get_extension(const clap_plugin_t*, const char* id) -> const void* {
	if (!std::strcmp(id, CLAP_EXT_TIMER_SUPPORT)) { return &EXT_TIMER_SUPPORT; }
	if (!std::strcmp(id, CLAP_EXT_LATENCY))     { return &EXT_LATENCY; }
	if (!std::strcmp(id, CLAP_EXT_AUDIO_PORTS)) { return &EXT_AUDIO_PORTS; }
	if (!std::strcmp(id, CLAP_EXT_NOTE_PORTS))  { return &EXT_NOTE_PORTS; }
	if (!std::strcmp(id, CLAP_EXT_PARAMS))      { return &EXT_PARAMS; }
	if (!std::strcmp(id, CLAP_EXT_STATE))       { return &EXT_STATE; }
	if (!std::strcmp(id, CLAP_EXT_TRACK_INFO))  { return &EXT_TRACK_INFO; }
	return nullptr;
}
auto on_main_thread_callback(const clap_plugin_t* p) -> void {
	const auto t = self(p);
	if (!on_main_thread(t)) { violation(t); }
	if (std::exchange(t->requested_callback_during_init, false)) {
		log(t, CLAP_LOG_INFO, "callback after init");
	}
	if (const auto n = t->rude_ports.exchange(-1); n >= 0) {
		// Breaking the rules: the plugin may still be active.
		apply_ports(t, uint32_t(n));
	}
}

// Factory
const clap_plugin_descriptor_t* const DESCRIPTORS[] = {&DESC_GAIN, &DESC_STALL, &DESC_SLEEPY, &DESC_SYNTH, &DESC_OLD};
auto factory_count(const clap_plugin_factory_t*) -> uint32_t { return uint32_t(std::size(DESCRIPTORS)); }
auto factory_desc(const clap_plugin_factory_t*, uint32_t i) -> const clap_plugin_descriptor_t* { return i < std::size(DESCRIPTORS) ? DESCRIPTORS[i] : nullptr; }
auto factory_create(const clap_plugin_factory_t*, const clap_host_t* host, const char* id) -> const clap_plugin_t* {
	const clap_plugin_descriptor_t* desc = nullptr;
	for (const auto d : DESCRIPTORS) { if (!std::strcmp(id, d->id)) { desc = d; } }
	if (!desc) { return nullptr; }
	auto t = new test_plugin{};
	live_instances++;
	t->host      = host;
	t->can_stall = desc == &DESC_STALL;
	t->sleepy    = desc == &DESC_SLEEPY;
	t->synth     = desc == &DESC_SYNTH;
	for (uint32_t i = 0; i < MAX_EXTRA_PARAMS; i++) { t->extra_values[i] = double(i); }
	t->plugin    = {desc, t, init, destroy, activate, deactivate, start_processing, stop_processing, reset, process, get_extension, on_main_thread_callback};
	return &t->plugin;
}
const clap_plugin_factory_t FACTORY = {factory_count, factory_desc, factory_create};

// See SCUFF_TEST_PLUGIN_FAKE_SCAN_REPORTS.
constexpr auto FAKE_SCAN_REPORT_ID = "scuff.test.fake-scan-report";
std::string fake_scan_report_path;
[[nodiscard]] auto json_escape(std::string_view text) -> std::string {
	std::string out;
	for (const auto c : text) {
		if (c == '\\' || c == '"') { out += '\\'; }
		out += c;
	}
	return out;
}
auto print_fake_scan_reports() -> void {
	const auto path  = json_escape(fake_scan_report_path);
	const auto other = json_escape(fake_scan_report_path + ".other");
	const auto text  =
		std::string{"\nscuff-scan:{\"type\":\"plugfile\",\"plugfile-type\":\"clap\",\"path\":\""} + path + "\"}\n" +
		"scuff-scan:{\"type\":\"plugfile\",\"plugfile-type\":\"clap\",\"path\":\"" + other + "\"}\n" +
		"scuff-scan:{\"type\":\"plugin\",\"plugfile-type\":\"clap\",\"path\":\"" + other + "\",\"name\":\"Fake\",\"id\":\"" +
		FAKE_SCAN_REPORT_ID + "\",\"url\":\"\",\"vendor\":\"\",\"version\":\"1\",\"features\":[],\"has-gui\":false}\n";
	std::fputs(text.c_str(), stdout);
	std::fflush(stdout);
}

// The entry must not be initialized twice without being deinitialized in between.
std::atomic_int entry_inits = 0;
auto entry_init(const char* path) -> bool {
	if (std::getenv("SCUFF_TEST_PLUGIN_FAKE_SCAN_REPORTS") && path && fake_scan_report_path.empty()) {
		fake_scan_report_path = path;
		std::atexit(print_fake_scan_reports);
	}
	if (std::getenv("SCUFF_TEST_PLUGIN_CRASH_ON_INIT")) {
		std::abort();
	}
	if (std::getenv("SCUFF_TEST_PLUGIN_LINGERING_CHILD")) {
		plugin_os::start_lingering_child();
	}
	return ++entry_inits == 1;
}
auto entry_deinit() -> void { --entry_inits; }
auto entry_get_factory(const char* id) -> const void* { return !std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) ? &FACTORY : nullptr; }

} // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry = {CLAP_VERSION_INIT, entry_init, entry_deinit, entry_get_factory};
