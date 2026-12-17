// A tiny CLAP plugin used by the client tests, so they don't depend on any particular third-party plugin being installed.
//
// scuff.test.gain  : multiplies the audio by its 'gain' parameter.
// scuff.test.stall : like scuff.test.gain, but sleeps for 'stall_ms' milliseconds in every process() call.
//                    This is how we test what happens when a plugin takes far too long.
// scuff.test.sleepy: like scuff.test.gain, but asks to sleep (CLAP_PROCESS_SLEEP) after every process() call.
//                    The host has to wake it up whenever there is input for it.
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
// The state is a small header, the parameter values, and then an arbitrary blob that the host can use
// to make the state as large as it likes. Any state which doesn't start with the header is just kept as the blob.
// A state which starts with "FAIL" can't be loaded. One which starts with "LOG" and a severity letter (I, W or E)
// is loaded, and the rest of it is logged with that severity.

#include <algorithm>
#include <atomic>
#include <iterator>
#include <chrono>
#include <clap/clap.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

constexpr uint32_t STATE_MAGIC = 0x50544353; // 'SCTP'
enum param_id : clap_id { param_gain = 0, param_stall_ms = 1, param_violations = 2, param_track = 3, param_count = 4 };

const char* const FEATURES[] = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, CLAP_PLUGIN_FEATURE_STEREO, nullptr};
const clap_plugin_descriptor_t DESC_GAIN  = {CLAP_VERSION_INIT, "scuff.test.gain",  "Scuff Test Gain",  "scuff", "", "", "", "1.0.0", "Test plugin", FEATURES};
const clap_plugin_descriptor_t DESC_STALL = {CLAP_VERSION_INIT, "scuff.test.stall", "Scuff Test Stall", "scuff", "", "", "", "1.0.0", "Test plugin", FEATURES};
const clap_plugin_descriptor_t DESC_SLEEPY = {CLAP_VERSION_INIT, "scuff.test.sleepy", "Scuff Test Sleepy", "scuff", "", "", "", "1.0.0", "Test plugin", FEATURES};

struct test_plugin {
	clap_plugin_t plugin;
	const clap_host_t* host;
	const clap_host_log_t* host_log               = nullptr;
	const clap_host_track_info_t* host_track_info = nullptr;
	std::mutex track_mutex;
	std::string track;
	size_t track_name_length = 0;
	double gain     = 1.0;
	double stall_ms = 0.0;
	std::vector<std::byte> blob;
	bool can_stall = false;
	bool sleepy    = false;
	// The thread the plugin was created on, which is the main thread.
	std::thread::id main_thread = std::this_thread::get_id();
	std::atomic_bool active     = false;
	std::atomic_bool processing = false;
	std::atomic_int violations  = 0;
};

auto self(const clap_plugin_t* p) -> test_plugin* { return static_cast<test_plugin*>(p->plugin_data); }

auto log(test_plugin* t, clap_log_severity severity, const char* msg) -> void {
	if (t->host_log) { t->host_log->log(t->host, severity, msg); }
}

auto handle_events(test_plugin* t, const clap_input_events_t* events, const clap_output_events_t* out) -> void {
	if (!events) { return; }
	for (uint32_t i = 0; i < events->size(events); i++) {
		const auto hdr = events->get(events, i);
		if (hdr->space_id != CLAP_CORE_EVENT_SPACE_ID || hdr->type != CLAP_EVENT_PARAM_VALUE) { continue; }
		const auto ev = reinterpret_cast<const clap_event_param_value_t*>(hdr);
		if (ev->param_id == param_gain)     { t->gain     = ev->value; }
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
auto ports_count(const clap_plugin_t*, bool) -> uint32_t { return 1; }
auto ports_get(const clap_plugin_t*, uint32_t index, bool is_input, clap_audio_port_info_t* info) -> bool {
	if (index != 0) { return false; }
	info->id            = 0;
	std::strcpy(info->name, is_input ? "in" : "out");
	info->flags         = CLAP_AUDIO_PORT_IS_MAIN;
	info->channel_count = 2;
	info->port_type     = CLAP_PORT_STEREO;
	info->in_place_pair = CLAP_INVALID_ID;
	return true;
}
const clap_plugin_audio_ports_t EXT_AUDIO_PORTS = {ports_count, ports_get};

// Params
auto params_count(const clap_plugin_t*) -> uint32_t { return param_count; }
auto params_get_info(const clap_plugin_t*, uint32_t index, clap_param_info_t* info) -> bool {
	if (index >= param_count) { return false; }
	*info = {};
	info->id    = index;
	info->flags = CLAP_PARAM_IS_AUTOMATABLE;
	if (index == param_gain)     { std::strcpy(info->name, "gain");     info->min_value = 0.0; info->max_value = 2.0;      info->default_value = 1.0; }
	if (index == param_stall_ms) { std::strcpy(info->name, "stall_ms"); info->min_value = 0.0; info->max_value = 100000.0; info->default_value = 0.0; }
	if (index == param_violations) { std::strcpy(info->name, "violations"); info->flags = CLAP_PARAM_IS_READONLY; info->min_value = 0.0; info->max_value = 1e9; info->default_value = 0.0; }
	if (index == param_track)      { std::strcpy(info->name, "track");      info->flags = CLAP_PARAM_IS_READONLY; }
	return true;
}
auto params_get_value(const clap_plugin_t* p, clap_id id, double* out) -> bool {
	if (id == param_gain)       { *out = self(p)->gain;     return true; }
	if (id == param_stall_ms)   { *out = self(p)->stall_ms; return true; }
	if (id == param_violations) { *out = self(p)->violations.load(); return true; }
	if (id == param_track)      { *out = 0.0; return true; }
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
auto params_flush(const clap_plugin_t* p, const clap_input_events_t* in, const clap_output_events_t* out) -> void { handle_events(self(p), in, out); }
const clap_plugin_params_t EXT_PARAMS = {params_count, params_get_info, params_get_value, params_value_to_text, params_text_to_value, params_flush};

// State
auto state_save(const clap_plugin_t* p, const clap_ostream_t* stream) -> bool {
	const auto t = self(p);
	std::vector<std::byte> bytes(sizeof(uint32_t) + 2 * sizeof(double));
	std::memcpy(bytes.data(), &STATE_MAGIC, sizeof(uint32_t));
	std::memcpy(bytes.data() + sizeof(uint32_t), &t->gain, sizeof(double));
	std::memcpy(bytes.data() + sizeof(uint32_t) + sizeof(double), &t->stall_ms, sizeof(double));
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
	std::vector<std::byte> bytes;
	std::byte chunk[65536];
	for (;;) {
		const auto n = stream->read(stream, chunk, sizeof(chunk));
		if (n < 0) { return false; }
		if (n == 0) { break; }
		bytes.insert(bytes.end(), chunk, chunk + n);
	}
	uint32_t magic = 0;
	if (bytes.size() >= sizeof(uint32_t) + 2 * sizeof(double)) { std::memcpy(&magic, bytes.data(), sizeof(uint32_t)); }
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
		std::memcpy(&t->gain, bytes.data() + sizeof(uint32_t), sizeof(double));
		std::memcpy(&t->stall_ms, bytes.data() + sizeof(uint32_t) + sizeof(double), sizeof(double));
		t->blob.assign(bytes.begin() + sizeof(uint32_t) + 2 * sizeof(double), bytes.end());
	}
	else {
		t->blob = std::move(bytes);
	}
	return true;
}
const clap_plugin_state_t EXT_STATE = {state_save, state_load};

// Plugin
auto violation(test_plugin* t) -> void { t->violations++; }
auto on_main_thread(test_plugin* t) -> bool { return std::this_thread::get_id() == t->main_thread; }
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
	fetch_track_info(t);
	return true;
}
auto destroy(const clap_plugin_t* p) -> void { delete self(p); }
auto activate(const clap_plugin_t* p, double, uint32_t, uint32_t) -> bool {
	const auto t = self(p);
	if (!on_main_thread(t) || t->active) { violation(t); }
	t->active = true;
	return true;
}
auto deactivate(const clap_plugin_t* p) -> void {
	const auto t = self(p);
	if (!on_main_thread(t) || !t->active || t->processing) { violation(t); }
	t->active = false;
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
auto reset(const clap_plugin_t*) -> void {}
auto process(const clap_plugin_t* p, const clap_process_t* proc) -> clap_process_status {
	const auto t = self(p);
	if (on_main_thread(t) || !t->processing) { violation(t); }
	handle_events(t, proc->in_events, proc->out_events);
	if (t->can_stall && t->stall_ms > 0.0) {
		std::this_thread::sleep_for(std::chrono::microseconds(int64_t(t->stall_ms * 1000.0)));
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
auto get_extension(const clap_plugin_t*, const char* id) -> const void* {
	if (!std::strcmp(id, CLAP_EXT_AUDIO_PORTS)) { return &EXT_AUDIO_PORTS; }
	if (!std::strcmp(id, CLAP_EXT_PARAMS))      { return &EXT_PARAMS; }
	if (!std::strcmp(id, CLAP_EXT_STATE))       { return &EXT_STATE; }
	if (!std::strcmp(id, CLAP_EXT_TRACK_INFO))  { return &EXT_TRACK_INFO; }
	return nullptr;
}
auto on_main_thread_callback(const clap_plugin_t*) -> void {}

// Factory
const clap_plugin_descriptor_t* const DESCRIPTORS[] = {&DESC_GAIN, &DESC_STALL, &DESC_SLEEPY};
auto factory_count(const clap_plugin_factory_t*) -> uint32_t { return uint32_t(std::size(DESCRIPTORS)); }
auto factory_desc(const clap_plugin_factory_t*, uint32_t i) -> const clap_plugin_descriptor_t* { return i < std::size(DESCRIPTORS) ? DESCRIPTORS[i] : nullptr; }
auto factory_create(const clap_plugin_factory_t*, const clap_host_t* host, const char* id) -> const clap_plugin_t* {
	const clap_plugin_descriptor_t* desc = nullptr;
	for (const auto d : DESCRIPTORS) { if (!std::strcmp(id, d->id)) { desc = d; } }
	if (!desc) { return nullptr; }
	auto t = new test_plugin{};
	t->host      = host;
	t->can_stall = desc == &DESC_STALL;
	t->sleepy    = desc == &DESC_SLEEPY;
	t->plugin    = {desc, t, init, destroy, activate, deactivate, start_processing, stop_processing, reset, process, get_extension, on_main_thread_callback};
	return &t->plugin;
}
const clap_plugin_factory_t FACTORY = {factory_count, factory_desc, factory_create};

// The entry must not be initialized twice without being deinitialized in between.
std::atomic_int entry_inits = 0;
auto entry_init(const char*) -> bool { return ++entry_inits == 1; }
auto entry_deinit() -> void { --entry_inits; }
auto entry_get_factory(const char* id) -> const void* { return !std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) ? &FACTORY : nullptr; }

} // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry = {CLAP_VERSION_INIT, entry_init, entry_deinit, entry_get_factory};
