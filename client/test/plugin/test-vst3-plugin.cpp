// A tiny VST 3 plug-in used by the client tests, so they don't depend on any particular third-party plug-in being
// installed. It's the VST 3 counterpart of test-clap-plugin.cpp, and behaves like it wherever the formats allow, so
// that the same tests can be run against both. Each plug-in is a separate processor (component) and edit controller,
// like most real VST 3 plug-ins, so the host has to keep the two in sync.
//
// Classes (the processor's class ID is the plug-in's ID, see the *_PROCESSOR_UID constants below):
// Scuff Test Gain  (Fx)              : multiplies the audio by its 'gain' parameter.
// Scuff Test Stall (Fx)              : like Gain, but sleeps for 'stall_ms' milliseconds in every process() call.
// Scuff Test Synth (Instrument|Synth): plays the notes it's given (note on/off events). Every output channel is the
//                                      gain times the sum, over the notes being held, of each one's velocity x its
//                                      volume x (1 + its pressure). A note's volume is its volume note expression
//                                      (kVolumeTypeID) as a gain, 4 x the normalized value (1 until it's given one),
//                                      and its pressure is from poly pressure events (0 until it's given one.) It maps
//                                      MIDI CC 7 (channel volume) on any channel to 'gain' (IMidiMapping.) It's the
//                                      only one with an editor (see "Editor" below.)
//
// Parameters. VST 3 parameter values are always normalized [0, 1]. "Plain" below is what the plug-in makes of them:
// continuous ones are min + normalized * (max - min), discrete ones (stepCount > 0) are the step,
// min(stepCount, floor(normalized * (stepCount + 1))), the conversion which the VST 3 documentation gives.
//   0 gain          continuous 0..2, default 1.
//   1 stall_ms      continuous 0..100000, default 0. More than 50000 makes no sense: the processor sets it to zero and
//                   says so with an output parameter change (which the host has to pass on to the controller.)
//   2 violations    read-only: the number of times the host broke the rules (see below.) The tests check that it
//                   stays at zero.
//   3 track         read-only: its text is what the controller knows about its channel (IInfoListener), as
//                   "<name>|<rrggbbaa>" (the colour is left out if there isn't one), or just the length of the name,
//                   for the value 1.
//   4 ports         discrete 0..1000, default 1: how many audio buses the plug-in has in each direction (the synth has
//                   no inputs.)
//   5 channels      discrete 1..64, default 2: how many channels each audio bus has.
//   6 extra_params  discrete 0..64, default 0: how many more parameters there are, after the fixed ones. They have IDs
//                   from 100, are continuous 0..1000, and each one's default is its number.
//   7 instances     read-only: the number of processors alive in this process. (How the tests find a leak.)
//   8 note_inputs   discrete 0..1, default 1: whether the plug-in has an event input bus (and an event output bus.)
//   9 voices        read-only: the number of notes the synth is holding.
//  10 connected     read-only, discrete 0..1: whether the controller has heard from its processor. The host has to
//                   connect the two (IConnectionPoint), and give them a host context which can make messages
//                   (IHostApplication::createInstance for IMessage and IAttributeList.)
//  11 ui_value      continuous 0..1, default 0: a controller-only setting. It's saved in the controller's own state
//                   (IEditController::getState), not the processor's, so it survives a save and load only if the host
//                   saves and restores both.
//  12 editor         read-only, discrete 0..1: whether the editor is attached to a window.
//  13 editor_ticks   read-only: how many times the editor's timer has been called back (Linux only: IRunLoop.)
//  14 editor_reads   read-only: how many times the editor's file descriptor has been called back (Linux only.)
//  15 editor_width   discrete 0..4000, default 300: the editor's width. Setting it while the editor is open makes the
//                    editor ask the host for that width (IPlugFrame::resizeView.) Its value is the width the host
//                    last gave the editor (IPlugView::onSize.)
//  16 tempo          read-only, 0..1000: the tempo in the ProcessContext of the last process() call (0 if it said there
//                    was none.)
//  17 beats          read-only, 0..1e6: the musical position (projectTimeMusic) in the last ProcessContext, in quarter
//                    notes (0 if there was none.)
//  18 transport      read-only, discrete 0..7: what the last ProcessContext said about the transport: 1 playing,
//                    2 recording, 4 looping (cycle active), added together.
//  19 reload         discrete 0..1, default 0: setting it to 1 makes the controller ask the host to reload the plug-in
//                    (restartComponent(kReloadComponent).) It's a button: the controller sets it back to 0 straight
//                    away, as an edit (performEdit), the way a plug-in's own UI would.
//  20 created        read-only: the number of processors which have been made in this process, ever. (How the tests
//                    can tell that the plug-in really was made again.)
//  21 editor_scale   read-only, 0..16: the scale the host last gave the editor (IPlugViewContentScaleSupport), or 0 if
//                    it never gave one. The editor is 300 x 200 times its scale: given a scale before it's attached, it
//                    takes that size; given one after, it asks the host for it (resizeView.) A host which gives it a
//                    scale before attaching it has to ask its size afterwards (getSize), or it would make the window the
//                    wrong size: attaching it without doing so is a violation.
//  22 bar            read-only, 0..1e6: the start of the bar (barPositionMusic) in the last ProcessContext, in quarter
//                    notes (0 if there was none.)
//  23 seconds        read-only, 0..1e6: the position in samples (projectTimeSamples) in the last ProcessContext, as
//                    seconds (0 if there was none.)
// The read-only values come from the processor while the plug-in is running. The controller reports them in
// getParamNormalized, as plain value / max (violations and instances / 1e9, voices / 64.)
//
// 'ports', 'channels', 'note_inputs' and 'extra_params' change the plug-in's structure, the way a real plug-in's can.
// The change is made by the controller when the host gives it the value (setParamNormalized, on the UI thread):
// - ports, channels, note_inputs: the controller tells the processor (with a message), and asks the host to restart it
//   (restartComponent(kIoChanged).) The processor changes its buses straight away if it's inactive, or else when it's
//   deactivated.
// - extra_params: the controller changes its parameter list and asks the host to rescan it
//   (restartComponent(kParamTitlesChanged | kParamValuesChanged).)
// The processor ignores these parameters when they come to it in process().
//
// Rules the host can break (each one adds to 'violations'):
// - Calling anything but process() or setProcessing() from a thread other than the one which created the object
//   (the UI thread.) process() must not be called on the UI thread.
// - setupProcessing, setBusArrangements or activateBus while active. setActive(true) while active, setActive(false)
//   while inactive or while processing. terminate while active. setProcessing(true) while inactive.
// - process() while not processing, before setupProcessing, or with more samples than maxSamplesPerBlock.
// - An event for a bus the plug-in doesn't have.
// - (Synth) A note expression or poly pressure event for a note it isn't holding, or with a value outside 0..1.
//
// - Calling the editor from a thread other than the UI thread. Attaching it to anything but a window of the platform's
//   type (or to nothing), or attaching it twice. Giving it a size it said it can't be (narrower or shorter than 100.)
//   Calling its timer or file descriptor back after it was removed from its window.
//
// Editor: it draws nothing. It starts out 300x200 and can be resized. When it's attached, on Linux, it asks the host's
// run loop (IRunLoop, from its frame) for a 10ms timer and to watch a pipe for reading. Each tick of the timer writes to
// the pipe, and the editor reads what's there when the host says it's readable. (See test-plugin-os-lin-vst3.cpp.)
//
// Every note expression value event (kNoteExpressionValueEvent) and poly pressure event (kPolyPressureEvent) which goes
// in comes back out as it is.
//
// A sysex event (kDataEvent, kMidiSysEx) which goes in comes back out, reversed. The plug-in only keeps the bytes it
// comes out with until the start of the next process() call (it scribbles over them then), so the host has to copy
// them before then.
//
// State: the processor's is a small header (magic, gain, stall_ms, the number of extra parameter values), the values,
// and then an arbitrary blob which the host can use to make the state as large as it likes. A state which doesn't start
// with the header is just kept as the blob. One which starts with "FAIL" can't be loaded. (Unlike the CLAP plug-in's, it
// doesn't hold ports, channels or extra_params: the controller can't ask the host to restart the plug-in while a state
// is being loaded.) The controller's state is its own magic number and ui_value.
//
// Environment variables:
// SCUFF_TEST_PLUGIN_CRASH_ON_INIT:   the module crashes when it's initialized (ModuleEntry/InitDll/bundleEntry.)
// SCUFF_TEST_PLUGIN_LINGERING_CHILD: the module starts a child process (POSIX only) which keeps the process's stdout
//                                    and stderr open for a while after the process which loaded it has gone.
// SCUFF_TEST_PLUGIN_REJECT_STATE:    every state load fails.
// SCUFF_TEST_PLUGIN_REJECT_CONTROLLER_STATE: the controller won't load its own state (IEditController::setState
//                                    fails), so a .vstpreset with one is only partly loaded: the processor's state is.
// SCUFF_TEST_PLUGIN_REJECT_SAVE:     the processor can't save its state (getState fails.)
// SCUFF_TEST_PLUGIN_MONO:            the processor's buses start out mono (1 channel), not stereo.
// SCUFF_TEST_PLUGIN_SLOW_INIT_MS:    the processor takes this many milliseconds to initialize.
// SCUFF_TEST_PLUGIN_NO_EDITOR:       the synth's controller makes no editor (createView returns null.)
// SCUFF_TEST_PLUGIN_NOTE_DELAY:      a number of process() calls, N. Every note on and note off which goes in comes back
//                                    out as it is, N process() calls later (like a MIDI delay), at the start of the
//                                    vector.
//
// Bus arrangements: the processor takes any arrangement the host proposes (setBusArrangements) in which every bus has
// the same arrangement, of 1 to 64 channels (mono, stereo, or for more, that many speakers from the first.) Its buses
// then have that many channels. It refuses anything else.
// SCUFF_TEST_PLUGIN_VIOLATION_LOG:   the path of a file to which a processor appends its violation count when it's
//                                    terminated (after which the parameter can't be asked for.)

#include "test-plugin-os.hpp"
#include "test-plugin-os-vst3.hpp"
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/gui/iplugviewcontentscalesupport.h"
#include "pluginterfaces/vst/ivstchannelcontextinfo.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/vst/ivstnoteexpression.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "public.sdk/source/main/moduleinit.h"
#include "public.sdk/source/main/pluginfactory.h"
#include "public.sdk/source/vst/utility/stringconvert.h"
#include "public.sdk/source/vst/vstaudioeffect.h"
#include "public.sdk/source/vst/vsteditcontroller.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

// Class IDs ////////////////////////////////////////////////////////////////////////////////////////////////////////

const FUID GAIN_PROCESSOR_UID   (0x5C0FF001, 0x7E570000, 0x00000000, 0x00000001);
const FUID GAIN_CONTROLLER_UID  (0x5C0FF001, 0x7E570000, 0x00000000, 0x00000002);
const FUID STALL_PROCESSOR_UID  (0x5C0FF001, 0x7E570000, 0x00000000, 0x00000003);
const FUID STALL_CONTROLLER_UID (0x5C0FF001, 0x7E570000, 0x00000000, 0x00000004);
const FUID SYNTH_PROCESSOR_UID  (0x5C0FF001, 0x7E570000, 0x00000000, 0x00000005);
const FUID SYNTH_CONTROLLER_UID (0x5C0FF001, 0x7E570000, 0x00000000, 0x00000006);

enum class kind { gain, stall, synth };

// Parameters ///////////////////////////////////////////////////////////////////////////////////////////////////////

enum param_id : ParamID {
	param_gain = 0, param_stall_ms = 1, param_violations = 2, param_track = 3, param_ports = 4, param_channels = 5,
	param_extra_params = 6, param_instances = 7, param_note_inputs = 8, param_voices = 9, param_connected = 10,
	param_ui_value = 11, param_editor = 12, param_editor_ticks = 13, param_editor_reads = 14, param_editor_width = 15,
	param_tempo = 16, param_beats = 17, param_transport = 18, param_reload = 19, param_created = 20,
	param_editor_scale = 21, param_bar = 22, param_seconds = 23,
	param_count = 24,
};
constexpr ParamID EXTRA_PARAM_ID      = 100;
constexpr uint32 MAX_EXTRA_PARAMS     = 64;
constexpr uint32 MAX_PORTS            = 1000;
constexpr uint32 MAX_CHANNELS         = 64;
constexpr uint32 MAX_VOICES           = 64;
constexpr double MAX_COUNT            = 1e9;
constexpr double MAX_STALL_MS         = 100000.0;
constexpr double MAX_SENSIBLE_STALL_MS = 50000.0;
constexpr double MAX_EXTRA_VALUE      = 1000.0;
constexpr int32  MAX_EDITOR_SIZE      = 4000;
constexpr int32  MIN_EDITOR_SIZE      = 100;
constexpr double MAX_TEMPO            = 1000.0;
constexpr double MAX_BEATS            = 1e6;
constexpr double MAX_EDITOR_SCALE     = 16.0;
constexpr int32  EDITOR_WIDTH         = 300;
constexpr int32  EDITOR_HEIGHT        = 200;

struct param_range { double min; double max; int32 step_count; };

auto range_of(ParamID id) -> param_range {
	switch (id) {
		case param_gain:         return {0.0, 2.0, 0};
		case param_stall_ms:     return {0.0, MAX_STALL_MS, 0};
		case param_violations:   return {0.0, MAX_COUNT, 0};
		case param_track:        return {0.0, 1.0, 0};
		case param_ports:        return {0.0, double(MAX_PORTS), int32(MAX_PORTS)};
		case param_channels:     return {1.0, double(MAX_CHANNELS), int32(MAX_CHANNELS - 1)};
		case param_extra_params: return {0.0, double(MAX_EXTRA_PARAMS), int32(MAX_EXTRA_PARAMS)};
		case param_instances:    return {0.0, MAX_COUNT, 0};
		case param_note_inputs:  return {0.0, 1.0, 1};
		case param_voices:       return {0.0, double(MAX_VOICES), 0};
		case param_connected:    return {0.0, 1.0, 1};
		case param_ui_value:     return {0.0, 1.0, 0};
		case param_editor:       return {0.0, 1.0, 1};
		case param_editor_ticks: return {0.0, MAX_COUNT, 0};
		case param_editor_reads: return {0.0, MAX_COUNT, 0};
		case param_editor_width: return {0.0, double(MAX_EDITOR_SIZE), MAX_EDITOR_SIZE};
		case param_tempo:        return {0.0, MAX_TEMPO, 0};
		case param_beats:        return {0.0, MAX_BEATS, 0};
		case param_transport:    return {0.0, 7.0, 7};
		case param_reload:       return {0.0, 1.0, 1};
		case param_created:      return {0.0, MAX_COUNT, 0};
		case param_editor_scale: return {0.0, MAX_EDITOR_SCALE, 0};
		case param_bar:          return {0.0, MAX_BEATS, 0};
		case param_seconds:      return {0.0, MAX_BEATS, 0};
		default:                 return {0.0, MAX_EXTRA_VALUE, 0};
	}
}

// The conversions which the VST 3 documentation gives (Parameters and Automation.)
auto to_plain(ParamID id, ParamValue normalized) -> double {
	const auto r = range_of(id);
	normalized   = std::clamp(normalized, 0.0, 1.0);
	if (r.step_count > 0) {
		return r.min + std::min(double(r.step_count), std::floor(normalized * (r.step_count + 1)));
	}
	return r.min + normalized * (r.max - r.min);
}
auto to_normalized(ParamID id, double plain) -> ParamValue {
	const auto r = range_of(id);
	if (r.step_count > 0) {
		return std::clamp((plain - r.min) / r.step_count, 0.0, 1.0);
	}
	return std::clamp((plain - r.min) / (r.max - r.min), 0.0, 1.0);
}

// What the processor and the controller of one plug-in instance share ////////////////////////////////////////////////

// How many processors are alive in this process.
std::atomic_int live_instances = 0;
// How many processors have been made in this process.
std::atomic_int created_instances = 0;

// The processor makes it, and tells the controller which one it is when they're connected. (They're in the same process
// because the host makes both, but they only find each other through the host's connection.)
struct shared_block {
	std::atomic_int violations = 0;
	std::atomic_uint32_t voices = 0;
	// What the last ProcessContext said (see the tempo, beats and transport parameters.)
	std::atomic<double> tempo = 0.0;
	std::atomic<double> beats = 0.0;
	std::atomic<double> bar = 0.0;
	std::atomic<double> seconds = 0.0;
	std::atomic_int transport = 0;
};

std::mutex shared_blocks_mutex;
std::map<int64, std::weak_ptr<shared_block>> shared_blocks;
std::atomic<int64> next_shared_block_id = 1;

constexpr auto MSG_SHARED = "scuff.test.shared"; // Processor -> controller: "id" (int.)
constexpr auto MSG_CONFIG = "scuff.test.config"; // Controller -> processor: "ports", "channels", "note_inputs" (ints.)

auto register_shared_block(const std::shared_ptr<shared_block>& block) -> int64 {
	const auto id   = next_shared_block_id++;
	const auto lock = std::lock_guard{shared_blocks_mutex};
	shared_blocks[id] = block;
	return id;
}
auto find_shared_block(int64 id) -> std::shared_ptr<shared_block> {
	const auto lock = std::lock_guard{shared_blocks_mutex};
	const auto pos  = shared_blocks.find(id);
	return pos != shared_blocks.end() ? pos->second.lock() : nullptr;
}
auto unregister_shared_block(int64 id) -> void {
	const auto lock = std::lock_guard{shared_blocks_mutex};
	shared_blocks.erase(id);
}

// Buses ////////////////////////////////////////////////////////////////////////////////////////////////////////////

auto arrangement_for(uint32 channels) -> SpeakerArrangement {
	if (channels == 1) { return SpeakerArr::kMono; }
	if (channels == 2) { return SpeakerArr::kStereo; }
	if (channels >= 64) { return ~SpeakerArrangement{0}; }
	return (SpeakerArrangement{1} << channels) - 1;
}

auto u16(const std::string& s) -> std::u16string { return Steinberg::Vst::StringConvert::convert(s); }

struct config {
	uint32 ports       = 1;
	uint32 channels    = 2;
	bool   note_inputs = true;
	auto operator<=>(const config&) const = default;
};

// State ////////////////////////////////////////////////////////////////////////////////////////////////////////////

constexpr uint32 PROCESSOR_STATE_MAGIC  = 0x33564353; // 'SCV3'
constexpr uint32 CONTROLLER_STATE_MAGIC = 0x43564353; // 'SCVC'

auto write_all(IBStream* stream, const void* data, size_t size) -> bool {
	auto bytes = static_cast<const char*>(data);
	while (size > 0) {
		int32 written = 0;
		if (stream->write(const_cast<char*>(bytes), int32(std::min<size_t>(size, 1 << 30)), &written) != kResultOk || written <= 0) {
			return false;
		}
		bytes += written;
		size  -= size_t(written);
	}
	return true;
}
auto read_all(IBStream* stream, std::vector<std::byte>* out) -> bool {
	std::byte chunk[65536];
	for (;;) {
		int32 n = 0;
		if (stream->read(chunk, sizeof(chunk), &n) != kResultOk) { return false; }
		if (n <= 0) { return true; }
		out->insert(out->end(), chunk, chunk + n);
	}
}

struct processor_state {
	double gain     = 1.0;
	double stall_ms = 0.0;
	std::vector<double> extra_values;
	std::vector<std::byte> blob;
};
constexpr size_t PROCESSOR_STATE_HEADER_SIZE = sizeof(uint32) + 3 * sizeof(double);

// Returns nothing if the bytes can't be loaded.
auto parse_processor_state(const std::vector<std::byte>& bytes) -> std::optional<processor_state> {
	if (bytes.size() >= 4 && std::memcmp(bytes.data(), "FAIL", 4) == 0) {
		return std::nullopt;
	}
	auto state  = processor_state{};
	uint32 magic = 0;
	if (bytes.size() >= PROCESSOR_STATE_HEADER_SIZE) { std::memcpy(&magic, bytes.data(), sizeof(magic)); }
	if (magic != PROCESSOR_STATE_MAGIC) {
		state.blob = bytes;
		return state;
	}
	double header[3];
	std::memcpy(header, bytes.data() + sizeof(uint32), sizeof(header));
	const auto extra = size_t(std::clamp(header[2], 0.0, double(MAX_EXTRA_PARAMS)));
	auto offset      = PROCESSOR_STATE_HEADER_SIZE;
	if (bytes.size() < offset + extra * sizeof(double)) { return std::nullopt; }
	state.gain     = header[0];
	state.stall_ms = header[1];
	state.extra_values.resize(extra);
	std::memcpy(state.extra_values.data(), bytes.data() + offset, extra * sizeof(double));
	offset += extra * sizeof(double);
	state.blob.assign(bytes.begin() + ptrdiff_t(offset), bytes.end());
	return state;
}

auto write_to_file(const char* path, std::string_view text) -> void {
	std::ofstream file{path, std::ios::app | std::ios::binary};
	file << text;
}

// Processor ////////////////////////////////////////////////////////////////////////////////////////////////////////

struct voice {
	int32 note_id;
	int16 channel;
	int16 pitch;
	float velocity;
	float volume   = 1.0f;
	float pressure = 0.0f;
};

class test_processor : public AudioEffect {
public:
	explicit test_processor(kind k) : kind_{k} {
		live_instances++;
		created_instances++;
		setControllerClass(k == kind::gain ? GAIN_CONTROLLER_UID : k == kind::stall ? STALL_CONTROLLER_UID : SYNTH_CONTROLLER_UID);
		if (std::getenv("SCUFF_TEST_PLUGIN_MONO")) { wanted_.channels = 1; }
		if (const auto delay = std::getenv("SCUFF_TEST_PLUGIN_NOTE_DELAY")) { note_delay_ = std::atoi(delay); }
		for (uint32 i = 0; i < MAX_EXTRA_PARAMS; i++) { extra_values_[i] = double(i); }
	}
	~test_processor() override {
		unregister_shared_block(shared_id_);
		live_instances--;
	}

	tresult PLUGIN_API initialize(FUnknown* context) override {
		check_main_thread();
		if (const auto ms = std::getenv("SCUFF_TEST_PLUGIN_SLOW_INIT_MS")) {
			std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(ms)));
		}
		const auto result = AudioEffect::initialize(context);
		if (result != kResultOk) { return result; }
		rebuild_buses();
		return kResultOk;
	}
	tresult PLUGIN_API terminate() override {
		check_main_thread();
		if (active_) { violation(); }
		if (const auto path = std::getenv("SCUFF_TEST_PLUGIN_VIOLATION_LOG")) {
			write_to_file(path, std::format("{}\n", shared_->violations.load()));
		}
		return AudioEffect::terminate();
	}
	tresult PLUGIN_API connect(IConnectionPoint* other) override {
		check_main_thread();
		const auto result = AudioEffect::connect(other);
		if (result != kResultOk) { return result; }
		// Tell the controller where to find the values which only the processor knows.
		if (const auto msg = owned(allocateMessage())) {
			msg->setMessageID(MSG_SHARED);
			msg->getAttributes()->setInt("id", shared_id_);
			sendMessage(msg);
		}
		return kResultOk;
	}
	tresult PLUGIN_API notify(IMessage* message) override {
		check_main_thread();
		if (!message || std::strcmp(message->getMessageID(), MSG_CONFIG) != 0) {
			return AudioEffect::notify(message);
		}
		int64 ports = 0, channels = 0, note_inputs = 0;
		const auto attrs = message->getAttributes();
		if (!attrs || attrs->getInt("ports", ports) != kResultOk || attrs->getInt("channels", channels) != kResultOk || attrs->getInt("note_inputs", note_inputs) != kResultOk) {
			return kResultFalse;
		}
		wanted_ = config{uint32(std::clamp<int64>(ports, 0, MAX_PORTS)), uint32(std::clamp<int64>(channels, 1, MAX_CHANNELS)), note_inputs != 0};
		if (!active_) { rebuild_buses(); }
		return kResultOk;
	}
	tresult PLUGIN_API setupProcessing(ProcessSetup& setup) override {
		check_main_thread();
		if (active_) { violation(); }
		setup_done_ = true;
		return AudioEffect::setupProcessing(setup);
	}
	tresult PLUGIN_API setBusArrangements(SpeakerArrangement* inputs, int32 num_ins, SpeakerArrangement* outputs, int32 num_outs) override {
		check_main_thread();
		if (active_) { violation(); }
		// The same arrangement for every bus, which has to be one of its own.
		if (num_ins != int32(audioInputs.size()) || num_outs != int32(audioOutputs.size()) || num_ins + num_outs == 0) { return kResultFalse; }
		const auto arr      = num_outs > 0 ? outputs[0] : inputs[0];
		const auto channels = uint32(SpeakerArr::getChannelCount(arr));
		if (channels < 1 || channels > MAX_CHANNELS || arr != arrangement_for(channels)) { return kResultFalse; }
		for (int32 i = 0; i < num_ins; i++)  { if (inputs[i] != arr)  { return kResultFalse; } }
		for (int32 i = 0; i < num_outs; i++) { if (outputs[i] != arr) { return kResultFalse; } }
		if (channels != current_.channels) {
			wanted_.channels = channels;
			rebuild_buses();
		}
		return kResultTrue;
	}
	tresult PLUGIN_API activateBus(MediaType type, BusDirection dir, int32 index, TBool state) override {
		check_main_thread();
		if (active_) { violation(); }
		return AudioEffect::activateBus(type, dir, index, state);
	}
	tresult PLUGIN_API setActive(TBool state) override {
		check_main_thread();
		if (bool(state) == active_ || (!state && processing_)) { violation(); }
		active_ = state;
		if (!state) {
			voice_count_ = 0;
			shared_->voices = 0;
			// The change which was waiting for this.
			if (wanted_ != current_) { rebuild_buses(); }
		}
		return AudioEffect::setActive(state);
	}
	tresult PLUGIN_API setProcessing(TBool state) override {
		// The UI thread or the processing thread. Either is fine.
		if (state && !active_) { violation(); }
		processing_ = state;
		return kResultOk;
	}
	tresult PLUGIN_API process(ProcessData& data) override {
		if (on_main_thread() || !processing_ || !setup_done_ || data.numSamples > processSetup.maxSamplesPerBlock) { violation(); }
		// The bytes of the last sysex event which went out only had to last until now.
		std::memset(sysex_out_, 0xEE, sizeof(sysex_out_));
		handle_param_changes(data);
		send_delayed_notes(data);
		handle_events(data);
		handle_context(data);
		if (kind_ == kind::stall && stall_ms_ > 0.0) {
			std::this_thread::sleep_for(std::chrono::microseconds(int64(stall_ms_ * 1000.0)));
		}
		if (data.numSamples <= 0) {
			return kResultOk; // A parameter flush.
		}
		if (kind_ == kind::synth) {
			float velocities = 0.0f;
			for (uint32 i = 0; i < voice_count_; i++) { velocities += voices_[i].velocity * voices_[i].volume * (1.0f + voices_[i].pressure); }
			for (int32 bus = 0; bus < data.numOutputs; bus++) {
				auto& out = data.outputs[bus];
				out.silenceFlags = 0;
				for (int32 c = 0; c < out.numChannels; c++) {
					if (out.channelBuffers32 && out.channelBuffers32[c]) {
						std::fill(out.channelBuffers32[c], out.channelBuffers32[c] + data.numSamples, float(gain_ * velocities));
					}
				}
			}
			return kResultOk;
		}
		// Every bus is its input times the gain.
		for (int32 bus = 0; bus < data.numOutputs; bus++) {
			auto& out = data.outputs[bus];
			out.silenceFlags = 0;
			const auto in = bus < data.numInputs ? &data.inputs[bus] : nullptr;
			for (int32 c = 0; c < out.numChannels; c++) {
				if (!out.channelBuffers32 || !out.channelBuffers32[c]) { continue; }
				const auto src = in && c < in->numChannels && in->channelBuffers32 ? in->channelBuffers32[c] : nullptr;
				for (int32 i = 0; i < data.numSamples; i++) {
					out.channelBuffers32[c][i] = src ? src[i] * float(gain_) : 0.0f;
				}
			}
		}
		return kResultOk;
	}
	tresult PLUGIN_API setState(IBStream* stream) override {
		check_main_thread();
		if (!stream || std::getenv("SCUFF_TEST_PLUGIN_REJECT_STATE")) { return kResultFalse; }
		std::vector<std::byte> bytes;
		if (!read_all(stream, &bytes)) { return kResultFalse; }
		const auto state = parse_processor_state(bytes);
		if (!state) { return kResultFalse; }
		gain_     = state->gain;
		stall_ms_ = state->stall_ms;
		for (size_t i = 0; i < state->extra_values.size(); i++) { extra_values_[i] = state->extra_values[i]; }
		blob_ = state->blob;
		return kResultOk;
	}
	tresult PLUGIN_API getState(IBStream* stream) override {
		check_main_thread();
		if (!stream || std::getenv("SCUFF_TEST_PLUGIN_REJECT_SAVE")) { return kResultFalse; }
		const double header[3] = {gain_, stall_ms_, double(MAX_EXTRA_PARAMS)};
		const auto ok =
			write_all(stream, &PROCESSOR_STATE_MAGIC, sizeof(PROCESSOR_STATE_MAGIC)) &&
			write_all(stream, header, sizeof(header)) &&
			write_all(stream, extra_values_, sizeof(extra_values_)) &&
			(blob_.empty() || write_all(stream, blob_.data(), blob_.size()));
		return ok ? kResultOk : kResultFalse;
	}

private:
	auto on_main_thread() const -> bool { return std::this_thread::get_id() == main_thread_; }
	auto violation() -> void { shared_->violations++; }
	auto check_main_thread() -> void { if (!on_main_thread()) { violation(); } }

	auto rebuild_buses() -> void {
		current_ = wanted_;
		removeAllBusses();
		const auto arr = arrangement_for(current_.channels);
		for (uint32 i = 0; i < current_.ports; i++) {
			const auto bus_type = i == 0 ? kMain : kAux;
			if (kind_ != kind::synth) { addAudioInput(u16(std::format("in {}", i)).c_str(), arr, bus_type); }
			addAudioOutput(u16(std::format("out {}", i)).c_str(), arr, bus_type);
		}
		if (current_.note_inputs) {
			addEventInput(STR16("notes in"), 16);
			addEventOutput(STR16("notes out"), 16);
		}
	}

	auto handle_param_changes(ProcessData& data) -> void {
		if (!data.inputParameterChanges) { return; }
		for (int32 i = 0; i < data.inputParameterChanges->getParameterCount(); i++) {
			const auto queue = data.inputParameterChanges->getParameterData(i);
			if (!queue || queue->getPointCount() <= 0) { continue; }
			int32 offset     = 0;
			ParamValue value = 0.0;
			if (queue->getPoint(queue->getPointCount() - 1, offset, value) != kResultOk) { continue; }
			const auto id    = queue->getParameterId();
			const auto plain = to_plain(id, value);
			if (id == param_gain) { gain_ = plain; }
			if (id >= EXTRA_PARAM_ID && id < EXTRA_PARAM_ID + MAX_EXTRA_PARAMS) { extra_values_[id - EXTRA_PARAM_ID] = plain; }
			if (id == param_stall_ms) {
				if (plain <= MAX_SENSIBLE_STALL_MS) {
					stall_ms_ = plain;
					continue;
				}
				// Nonsense. It's set to zero, and the host is told.
				stall_ms_ = 0.0;
				if (data.outputParameterChanges) {
					int32 index = 0;
					if (const auto out = data.outputParameterChanges->addParameterData(param_stall_ms, index)) {
						out->addPoint(offset, 0.0, index);
					}
				}
			}
		}
	}

	auto handle_context(ProcessData& data) -> void {
		if (!shared_) { return; }
		const auto c = data.processContext;
		if (!c) {
			shared_->tempo = 0.0;
			shared_->beats = 0.0;
			shared_->bar = 0.0;
			shared_->seconds = 0.0;
			shared_->transport = 0;
			return;
		}
		shared_->bar     = (c->state & ProcessContext::kBarPositionValid) ? c->barPositionMusic : 0.0;
		shared_->seconds = c->sampleRate > 0.0 ? double(c->projectTimeSamples) / c->sampleRate : 0.0;
		shared_->tempo = (c->state & ProcessContext::kTempoValid) ? c->tempo : 0.0;
		shared_->beats = (c->state & ProcessContext::kProjectTimeMusicValid) ? c->projectTimeMusic : 0.0;
		shared_->transport =
			((c->state & ProcessContext::kPlaying)     ? 1 : 0) |
			((c->state & ProcessContext::kRecording)   ? 2 : 0) |
			((c->state & ProcessContext::kCycleActive) ? 4 : 0);
	}

	auto start_note(int32 note_id, int16 channel, int16 pitch, float velocity) -> void {
		if (voice_count_ >= MAX_VOICES) { return; }
		voices_[voice_count_++] = {note_id, channel, pitch, velocity};
		shared_->voices = voice_count_;
	}
	auto stop_notes(int32 note_id, int16 channel, int16 pitch) -> void {
		for (uint32 i = 0; i < voice_count_;) {
			const auto& v       = voices_[i];
			const auto matches  = note_id != -1 ? v.note_id == note_id : (v.channel == channel && v.pitch == pitch);
			if (matches) { voices_[i] = voices_[--voice_count_]; }
			else         { i++; }
		}
		shared_->voices = voice_count_;
	}

	auto handle_events(ProcessData& data) -> void {
		if (!data.inputEvents) { return; }
		for (int32 i = 0; i < data.inputEvents->getEventCount(); i++) {
			Event e{};
			if (data.inputEvents->getEvent(i, e) != kResultOk) { continue; }
			if (e.busIndex != 0 || !current_.note_inputs) {
				violation();
				continue;
			}
			switch (e.type) {
				case Event::kNoteOnEvent: {
					if (kind_ == kind::synth) { start_note(e.noteOn.noteId, e.noteOn.channel, e.noteOn.pitch, e.noteOn.velocity); }
					delay_note(e);
					break;
				}
				case Event::kNoteOffEvent: {
					if (kind_ == kind::synth) { stop_notes(e.noteOff.noteId, e.noteOff.channel, e.noteOff.pitch); }
					delay_note(e);
					break;
				}
				case Event::kNoteExpressionValueEvent: {
					if (kind_ == kind::synth) { note_expression(e.noteExpressionValue); }
					echo(data, e);
					break;
				}
				case Event::kPolyPressureEvent: {
					if (kind_ == kind::synth) { poly_pressure(e.polyPressure); }
					echo(data, e);
					break;
				}
				case Event::kDataEvent: {
					if (e.data.type == DataEvent::kMidiSysEx) { echo_sysex(data, e); }
					break;
				}
				default: break;
			}
		}
	}

	// The voice which the host means: the one with the note ID, or else the one on the channel and key.
	auto find_voice(int32 note_id, int16 channel, int16 pitch) -> voice* {
		for (uint32 i = 0; i < voice_count_; i++) {
			auto& v = voices_[i];
			if (note_id != -1 ? v.note_id == note_id : (v.channel == channel && v.pitch == pitch)) { return &v; }
		}
		return nullptr;
	}
	auto note_expression(const NoteExpressionValueEvent& e) -> void {
		const auto v = find_voice(e.noteId, -1, -1);
		if (!v || e.noteId == -1 || !(e.value >= 0.0 && e.value <= 1.0)) {
			violation();
			return;
		}
		if (e.typeId == kVolumeTypeID) { v->volume = float(4.0 * e.value); }
	}
	auto poly_pressure(const PolyPressureEvent& e) -> void {
		const auto v = find_voice(e.noteId, e.channel, e.pitch);
		if (!v || !(e.pressure >= 0.0f && e.pressure <= 1.0f)) {
			violation();
			return;
		}
		v->pressure = e.pressure;
	}
	// See SCUFF_TEST_PLUGIN_NOTE_DELAY.
	auto delay_note(const Event& e) -> void {
		if (note_delay_ <= 0 || delayed_count_ >= delayed_.size()) { return; }
		delayed_[delayed_count_++] = {e, note_delay_};
	}
	auto send_delayed_notes(ProcessData& data) -> void {
		for (size_t i = 0; i < delayed_count_;) {
			if (--delayed_[i].cycles_left > 0) {
				i++;
				continue;
			}
			auto out = delayed_[i].event;
			out.sampleOffset = 0;
			if (data.outputEvents) { data.outputEvents->addEvent(out); }
			std::move(delayed_.begin() + i + 1, delayed_.begin() + delayed_count_, delayed_.begin() + i);
			delayed_count_--;
		}
	}
	auto echo(ProcessData& data, const Event& in) -> void {
		auto out = in;
		if (data.outputEvents) { data.outputEvents->addEvent(out); }
	}
	auto echo_sysex(ProcessData& data, const Event& in) -> void {
		if (!data.outputEvents || !in.data.bytes || in.data.size == 0 || in.data.size > sizeof(sysex_out_)) { return; }
		std::reverse_copy(in.data.bytes, in.data.bytes + in.data.size, sysex_out_);
		Event out{};
		out.busIndex     = 0;
		out.sampleOffset = in.sampleOffset;
		out.type         = Event::kDataEvent;
		out.data.type    = DataEvent::kMidiSysEx;
		out.data.size    = in.data.size;
		out.data.bytes   = sysex_out_;
		data.outputEvents->addEvent(out);
	}

	const kind kind_;
	const std::thread::id main_thread_ = std::this_thread::get_id();
	const std::shared_ptr<shared_block> shared_ = std::make_shared<shared_block>();
	const int64 shared_id_ = register_shared_block(shared_);
	config current_;
	config wanted_;
	bool active_      = false;
	bool setup_done_  = false;
	std::atomic_bool processing_ = false;
	double gain_      = 1.0;
	double stall_ms_  = 0.0;
	double extra_values_[MAX_EXTRA_PARAMS];
	std::vector<std::byte> blob_;
	voice voices_[MAX_VOICES];
	uint32 voice_count_ = 0;
	struct delayed_note { Event event; int cycles_left; };
	int note_delay_ = 0;
	std::array<delayed_note, 256> delayed_{};
	size_t delayed_count_ = 0;
	uint8 sysex_out_[1024];
};

// Controller ///////////////////////////////////////////////////////////////////////////////////////////////////////

// Editor ///////////////////////////////////////////////////////////////////////////////////////////////////////////

// What the editor tells the controller about itself.
struct editor_stats {
	bool attached = false;
	int ticks     = 0;
	int reads     = 0;
	int width     = EDITOR_WIDTH;
	double scale  = 0.0;
};

class test_editor : public EditorView, public IPlugViewContentScaleSupport {
public:
	test_editor(EditController* controller, editor_stats* stats, std::function<void()> violation)
		: EditorView{controller, nullptr}, stats_{stats}, violation_{std::move(violation)}
	{
		rect = ViewRect{0, 0, EDITOR_WIDTH, EDITOR_HEIGHT};
		stats_->width = EDITOR_WIDTH;
		stats_->scale = 0.0;
	}
	DEFINE_INTERFACES
		DEF_INTERFACE(IPlugViewContentScaleSupport)
	END_DEFINE_INTERFACES(EditorView)
	REFCOUNT_METHODS(EditorView)

	tresult PLUGIN_API setContentScaleFactor(ScaleFactor factor) override {
		check_main_thread();
		if (!std::isfinite(factor) || factor <= 0.0f || factor > float(MAX_EDITOR_SCALE)) {
			violation_();
			return kInvalidArgument;
		}
		stats_->scale  = factor;
		size_asked_    = false;
		const auto w   = std::clamp(int32(std::lround(EDITOR_WIDTH * factor)), MIN_EDITOR_SIZE, MAX_EDITOR_SIZE);
		const auto h   = std::clamp(int32(std::lround(EDITOR_HEIGHT * factor)), MIN_EDITOR_SIZE, MAX_EDITOR_SIZE);
		if (stats_->attached) {
			if (plugFrame) {
				auto r = ViewRect{0, 0, w, h};
				plugFrame->resizeView(this, &r);
			}
		}
		else {
			rect = ViewRect{0, 0, w, h};
			stats_->width = w;
		}
		return kResultTrue;
	}
	tresult PLUGIN_API getSize(ViewRect* r) override {
		check_main_thread();
		size_asked_ = true;
		return EditorView::getSize(r);
	}
	~test_editor() override { close_run_loop(); }

	tresult PLUGIN_API isPlatformTypeSupported(FIDString type) override {
		check_main_thread();
		return type && std::strcmp(type, plugin_os::vst3_platform_type()) == 0 ? kResultTrue : kResultFalse;
	}
	tresult PLUGIN_API attached(void* parent, FIDString type) override {
		check_main_thread();
		if (!parent || !type || std::strcmp(type, plugin_os::vst3_platform_type()) != 0 || stats_->attached) {
			violation_();
			return kResultFalse;
		}
		if (stats_->scale > 0.0 && !size_asked_) {
			// The host gave it a scale but didn't ask its size afterwards.
			violation_();
		}
		stats_->attached = true;
		open_run_loop();
		return EditorView::attached(parent, type);
	}
	tresult PLUGIN_API removed() override {
		check_main_thread();
		close_run_loop();
		stats_->attached = false;
		return EditorView::removed();
	}
	tresult PLUGIN_API canResize() override { check_main_thread(); return kResultTrue; }
	tresult PLUGIN_API checkSizeConstraint(ViewRect* r) override {
		check_main_thread();
		if (!r) { return kInvalidArgument; }
		r->right  = r->left + std::clamp(r->getWidth(), MIN_EDITOR_SIZE, MAX_EDITOR_SIZE);
		r->bottom = r->top + std::clamp(r->getHeight(), MIN_EDITOR_SIZE, MAX_EDITOR_SIZE);
		return kResultTrue;
	}
	tresult PLUGIN_API onSize(ViewRect* r) override {
		check_main_thread();
		if (!r) { return kInvalidArgument; }
		if (r->getWidth() < MIN_EDITOR_SIZE || r->getHeight() < MIN_EDITOR_SIZE) {
			violation_();
		}
		stats_->width = r->getWidth();
		return EditorView::onSize(r);
	}
	// Asks the host for a new width.
	auto request_width(int32 width) -> void {
		if (!plugFrame || !stats_->attached) { return; }
		auto r = ViewRect{0, 0, std::clamp(width, MIN_EDITOR_SIZE, MAX_EDITOR_SIZE), rect.getHeight()};
		plugFrame->resizeView(this, &r);
	}

private:
	auto check_main_thread() -> void {
		if (std::this_thread::get_id() != main_thread_) { violation_(); }
	}
	// (A callback after the editor was removed would be the host's mistake.)
	auto open_run_loop() -> void {
		const auto on_tick = [this] {
			check_main_thread();
			if (!stats_->attached) { violation_(); return; }
			stats_->ticks++;
		};
		const auto on_read = [this] {
			check_main_thread();
			if (!stats_->attached) { violation_(); return; }
			stats_->reads++;
		};
		run_loop_ = plugin_os::open_editor_run_loop(plugFrame, on_tick, on_read);
	}
	auto close_run_loop() -> void { run_loop_.reset(); }
	std::unique_ptr<plugin_os::editor_run_loop> run_loop_;
	bool size_asked_ = false; // Since the last scale.
	editor_stats* stats_;
	std::function<void()> violation_;
	const std::thread::id main_thread_ = std::this_thread::get_id();
};

class test_controller : public EditController, public IMidiMapping, public ChannelContext::IInfoListener {
public:
	explicit test_controller(kind k) : kind_{k} {}

	tresult PLUGIN_API initialize(FUnknown* context) override {
		check_main_thread();
		const auto result = EditController::initialize(context);
		if (result != kResultOk) { return result; }
		add_param(param_gain,         "gain",         1.0, ParameterInfo::kCanAutomate);
		add_param(param_stall_ms,     "stall_ms",     0.0, ParameterInfo::kCanAutomate);
		add_param(param_violations,   "violations",   0.0, ParameterInfo::kIsReadOnly);
		add_param(param_track,        "track",        0.0, ParameterInfo::kIsReadOnly);
		add_param(param_ports,        "ports",        1.0, ParameterInfo::kCanAutomate);
		add_param(param_channels,     "channels",     2.0, ParameterInfo::kCanAutomate);
		add_param(param_extra_params, "extra_params", 0.0, ParameterInfo::kCanAutomate);
		add_param(param_instances,    "instances",    0.0, ParameterInfo::kIsReadOnly);
		add_param(param_note_inputs,  "note_inputs",  1.0, ParameterInfo::kCanAutomate);
		add_param(param_voices,       "voices",       0.0, ParameterInfo::kIsReadOnly);
		add_param(param_connected,    "connected",    0.0, ParameterInfo::kIsReadOnly);
		add_param(param_ui_value,     "ui_value",     0.0, ParameterInfo::kCanAutomate);
		add_param(param_editor,       "editor",       0.0, ParameterInfo::kIsReadOnly);
		add_param(param_editor_ticks, "editor_ticks", 0.0, ParameterInfo::kIsReadOnly);
		add_param(param_editor_reads, "editor_reads", 0.0, ParameterInfo::kIsReadOnly);
		add_param(param_editor_width, "editor_width", 300.0, ParameterInfo::kCanAutomate);
		add_param(param_tempo,        "tempo",        0.0, ParameterInfo::kIsReadOnly);
		add_param(param_beats,        "beats",        0.0, ParameterInfo::kIsReadOnly);
		add_param(param_transport,    "transport",    0.0, ParameterInfo::kIsReadOnly);
		add_param(param_reload,       "reload",       0.0, ParameterInfo::kCanAutomate);
		add_param(param_created,      "created",      0.0, ParameterInfo::kIsReadOnly);
		add_param(param_editor_scale, "editor_scale", 0.0, ParameterInfo::kIsReadOnly);
		add_param(param_bar,          "bar",          0.0, ParameterInfo::kIsReadOnly);
		add_param(param_seconds,      "seconds",      0.0, ParameterInfo::kIsReadOnly);
		return kResultOk;
	}
	tresult PLUGIN_API terminate() override {
		check_main_thread();
		return EditController::terminate();
	}
	tresult PLUGIN_API notify(IMessage* message) override {
		check_main_thread();
		if (!message || std::strcmp(message->getMessageID(), MSG_SHARED) != 0) {
			return EditController::notify(message);
		}
		int64 id = 0;
		if (!message->getAttributes() || message->getAttributes()->getInt("id", id) != kResultOk) { return kResultFalse; }
		shared_ = find_shared_block(id);
		return shared_ ? kResultOk : kResultFalse;
	}
	tresult PLUGIN_API setComponentState(IBStream* stream) override {
		check_main_thread();
		if (!stream) { return kResultFalse; }
		std::vector<std::byte> bytes;
		if (!read_all(stream, &bytes)) { return kResultFalse; }
		const auto state = parse_processor_state(bytes);
		if (!state) { return kResultFalse; }
		// Only the values. (The host mustn't be called from here, so nothing which changes the structure.)
		set_plain(param_gain, state->gain);
		set_plain(param_stall_ms, state->stall_ms);
		for (size_t i = 0; i < state->extra_values.size(); i++) {
			set_plain(EXTRA_PARAM_ID + ParamID(i), state->extra_values[i]);
		}
		return kResultOk;
	}
	tresult PLUGIN_API setState(IBStream* stream) override {
		check_main_thread();
		if (!stream || std::getenv("SCUFF_TEST_PLUGIN_REJECT_CONTROLLER_STATE")) { return kResultFalse; }
		std::vector<std::byte> bytes;
		if (!read_all(stream, &bytes)) { return kResultFalse; }
		uint32 magic = 0;
		double value = 0.0;
		if (bytes.size() < sizeof(magic) + sizeof(value)) { return kResultFalse; }
		std::memcpy(&magic, bytes.data(), sizeof(magic));
		std::memcpy(&value, bytes.data() + sizeof(magic), sizeof(value));
		if (magic != CONTROLLER_STATE_MAGIC) { return kResultFalse; }
		set_plain(param_ui_value, value);
		return kResultOk;
	}
	tresult PLUGIN_API getState(IBStream* stream) override {
		check_main_thread();
		if (!stream) { return kResultFalse; }
		const auto value = to_plain(param_ui_value, EditController::getParamNormalized(param_ui_value));
		return write_all(stream, &CONTROLLER_STATE_MAGIC, sizeof(CONTROLLER_STATE_MAGIC)) && write_all(stream, &value, sizeof(value)) ? kResultOk : kResultFalse;
	}
	ParamValue PLUGIN_API getParamNormalized(ParamID id) override {
		check_main_thread();
		switch (id) {
			case param_violations: return to_normalized(id, double(violations_ + (shared_ ? shared_->violations.load() : 0)));
			case param_instances:  return to_normalized(id, double(live_instances.load()));
			case param_voices:     return to_normalized(id, shared_ ? double(shared_->voices.load()) : 0.0);
			case param_connected:  return shared_ ? 1.0 : 0.0;
			case param_editor:       return editor_.attached ? 1.0 : 0.0;
			case param_editor_ticks: return to_normalized(id, double(editor_.ticks));
			case param_editor_reads: return to_normalized(id, double(editor_.reads));
			case param_editor_width: return to_normalized(id, double(editor_.width));
			case param_tempo:        return to_normalized(id, shared_ ? shared_->tempo.load() : 0.0);
			case param_beats:        return to_normalized(id, shared_ ? shared_->beats.load() : 0.0);
			case param_transport:    return to_normalized(id, shared_ ? double(shared_->transport.load()) : 0.0);
			case param_created:      return to_normalized(id, double(created_instances.load()));
			case param_editor_scale: return to_normalized(id, editor_.scale);
			case param_bar:          return to_normalized(id, shared_ ? shared_->bar.load() : 0.0);
			case param_seconds:      return to_normalized(id, shared_ ? shared_->seconds.load() : 0.0);
			default:               return EditController::getParamNormalized(id);
		}
	}
	tresult PLUGIN_API setParamNormalized(ParamID id, ParamValue value) override {
		check_main_thread();
		const auto old_plain = to_plain(id, EditController::getParamNormalized(id));
		const auto result    = EditController::setParamNormalized(id, value);
		if (result != kResultOk) { return result; }
		const auto plain = to_plain(id, value);
		if (plain == old_plain) { return kResultOk; }
		if (id == param_ports || id == param_channels || id == param_note_inputs) {
			send_config();
			restart(kIoChanged);
		}
		if (id == param_reload && plain == 1.0) {
			restart(kReloadComponent);
			EditController::setParamNormalized(param_reload, 0.0);
			if (const auto handler = getComponentHandler()) {
				handler->beginEdit(param_reload);
				handler->performEdit(param_reload, 0.0);
				handler->endEdit(param_reload);
			}
		}
		if (id == param_editor_width && view_) {
			view_->request_width(int32(plain));
		}
		if (id == param_extra_params) {
			set_extra_param_count(uint32(plain));
			restart(kParamTitlesChanged | kParamValuesChanged);
		}
		return kResultOk;
	}
	tresult PLUGIN_API getParamStringByValue(ParamID id, ParamValue value, String128 string) override {
		check_main_thread();
		auto text = std::string{};
		if (id == param_track) {
			text = value == 1.0 ? std::to_string(track_name_length_) : track_;
		}
		else {
			// Empty at zero, like the CLAP plug-in's (the text is allowed to be empty.)
			const auto plain = to_plain(id, value);
			text = plain == 0.0 ? std::string{} : std::to_string(plain);
		}
		const auto u = u16(text);
		const auto n = std::min<size_t>(u.size(), 127);
		std::copy_n(u.data(), n, string);
		string[n] = 0;
		return kResultOk;
	}

	IPlugView* PLUGIN_API createView(FIDString name) override {
		check_main_thread();
		if (kind_ != kind::synth || !name || std::strcmp(name, ViewType::kEditor) != 0) { return nullptr; }
		if (std::getenv("SCUFF_TEST_PLUGIN_NO_EDITOR")) { return nullptr; }
		// The host may make an editor just to find out whether there is one, so each one is new.
		view_ = new test_editor(this, &editor_, [this] { violation(); });
		return view_;
	}
	void editorDestroyed(EditorView* view) override {
		if (view == view_) { view_ = nullptr; }
	}

	// IMidiMapping
	tresult PLUGIN_API getMidiControllerAssignment(int32 bus_index, int16 channel, CtrlNumber number, ParamID& id) override {
		check_main_thread();
		if (kind_ != kind::synth || bus_index != 0 || channel < 0 || channel > 15 || number != kCtrlVolume) { return kResultFalse; }
		id = param_gain;
		return kResultTrue;
	}

	// IInfoListener
	tresult PLUGIN_API setChannelContextInfos(IAttributeList* list) override {
		check_main_thread();
		if (!list) { return kResultFalse; }
		std::string text;
		size_t name_length = 0;
		TChar name[256] = {};
		if (list->getString(ChannelContext::kChannelNameKey, name, sizeof(name)) == kResultOk) {
			name[255]   = 0;
			const auto utf8 = Steinberg::Vst::StringConvert::convert(name);
			name_length = utf8.size();
			text        = utf8;
		}
		text += '|';
		int64 color = 0;
		if (list->getInt(ChannelContext::kChannelColorKey, color) == kResultOk) {
			const auto c = ChannelContext::ColorSpec(color);
			text += std::format("{:02x}{:02x}{:02x}{:02x}", ChannelContext::GetRed(c), ChannelContext::GetGreen(c), ChannelContext::GetBlue(c), ChannelContext::GetAlpha(c));
		}
		track_             = std::move(text);
		track_name_length_ = name_length;
		return kResultOk;
	}

	OBJ_METHODS(test_controller, EditController)
	DEFINE_INTERFACES
		DEF_INTERFACE(IMidiMapping)
		DEF_INTERFACE(ChannelContext::IInfoListener)
	END_DEFINE_INTERFACES(EditController)
	REFCOUNT_METHODS(EditController)

private:
	auto on_main_thread() const -> bool { return std::this_thread::get_id() == main_thread_; }
	auto violation() -> void {
		if (shared_) { shared_->violations++; }
		else         { violations_++; }
	}
	auto check_main_thread() -> void {
		if (!on_main_thread()) { violation(); }
	}
	auto add_param(ParamID id, const std::string& name, double default_plain, int32 flags) -> void {
		const auto r = range_of(id);
		parameters.addParameter(new RangeParameter(u16(name).c_str(), id, nullptr, r.min, r.max, default_plain, r.step_count, flags));
	}
	auto set_plain(ParamID id, double plain) -> void {
		if (const auto p = parameters.getParameter(id)) { p->setNormalized(to_normalized(id, plain)); }
	}
	auto set_extra_param_count(uint32 count) -> void {
		count = std::min(count, MAX_EXTRA_PARAMS);
		// The parameter container can't remove single parameters, so it's built again.
		std::vector<std::pair<ParamID, ParamValue>> values;
		for (int32 i = 0; i < parameters.getParameterCount(); i++) {
			const auto p = parameters.getParameterByIndex(i);
			values.emplace_back(p->getInfo().id, p->getNormalized());
		}
		parameters.removeAll();
		for (const auto& [id, value] : values) {
			if (id >= EXTRA_PARAM_ID) { continue; }
			const auto r = range_of(id);
			const auto flags = id == param_violations || id == param_track || id == param_instances || id == param_voices || id == param_connected || id == param_editor || id == param_editor_ticks || id == param_editor_reads || id == param_tempo || id == param_beats || id == param_transport || id == param_created || id == param_editor_scale || id == param_bar || id == param_seconds ? ParameterInfo::kIsReadOnly : ParameterInfo::kCanAutomate;
			static constexpr std::array<const char*, param_count> names{"gain", "stall_ms", "violations", "track", "ports", "channels", "extra_params", "instances", "note_inputs", "voices", "connected", "ui_value", "editor", "editor_ticks", "editor_reads", "editor_width", "tempo", "beats", "transport", "reload", "created", "editor_scale", "bar", "seconds"};
			parameters.addParameter(new RangeParameter(u16(names[id]).c_str(), id, nullptr, r.min, r.max, r.min, r.step_count, flags))->setNormalized(value);
		}
		for (uint32 i = 0; i < count; i++) {
			const auto id = EXTRA_PARAM_ID + i;
			auto p = new RangeParameter(u16(std::format("extra {}", i)).c_str(), id, nullptr, 0.0, MAX_EXTRA_VALUE, double(i), 0, ParameterInfo::kCanAutomate);
			const auto old = std::ranges::find_if(values, [id](const auto& v) { return v.first == id; });
			parameters.addParameter(p)->setNormalized(old != values.end() ? old->second : to_normalized(id, double(i)));
		}
	}
	auto send_config() -> void {
		if (const auto msg = owned(allocateMessage())) {
			msg->setMessageID(MSG_CONFIG);
			msg->getAttributes()->setInt("ports",       int64(to_plain(param_ports,       EditController::getParamNormalized(param_ports))));
			msg->getAttributes()->setInt("channels",    int64(to_plain(param_channels,    EditController::getParamNormalized(param_channels))));
			msg->getAttributes()->setInt("note_inputs", int64(to_plain(param_note_inputs, EditController::getParamNormalized(param_note_inputs))));
			sendMessage(msg);
		}
	}
	auto restart(int32 flags) -> void {
		if (const auto handler = getComponentHandler()) { handler->restartComponent(flags); }
	}

	const kind kind_;
	const std::thread::id main_thread_ = std::this_thread::get_id();
	std::shared_ptr<shared_block> shared_;
	int violations_ = 0; // Before the controller has found its processor's shared block.
	std::string track_;
	size_t track_name_length_ = 0;
	editor_stats editor_;
	test_editor* view_ = nullptr; // The latest editor, while it's alive.
};

// Factory //////////////////////////////////////////////////////////////////////////////////////////////////////////

template <kind K> auto create_processor(void*) -> FUnknown*  { return static_cast<IAudioProcessor*>(new test_processor{K}); }
template <kind K> auto create_controller(void*) -> FUnknown* { return static_cast<IEditController*>(new test_controller{K}); }

// The module's initialization, which the host triggers with ModuleEntry (Linux), InitDll (Windows) or bundleEntry
// (macOS) before it asks for the factory.
ModuleInitializer test_hooks([] {
	if (std::getenv("SCUFF_TEST_PLUGIN_CRASH_ON_INIT")) {
		std::abort();
	}
	if (std::getenv("SCUFF_TEST_PLUGIN_LINGERING_CHILD")) {
		plugin_os::start_lingering_child();
	}
});

} // namespace

BEGIN_FACTORY_DEF("scuff", "https://github.com/colugomusic/scuff", "")
	DEF_CLASS2(INLINE_UID_FROM_FUID(GAIN_PROCESSOR_UID), PClassInfo::kManyInstances, kVstAudioEffectClass, "Scuff Test Gain",
		Vst::kDistributable, PlugType::kFx, "1.0.0", kVstVersionString, create_processor<kind::gain>)
	DEF_CLASS2(INLINE_UID_FROM_FUID(GAIN_CONTROLLER_UID), PClassInfo::kManyInstances, kVstComponentControllerClass, "Scuff Test Gain Controller",
		0, "", "1.0.0", kVstVersionString, create_controller<kind::gain>)
	DEF_CLASS2(INLINE_UID_FROM_FUID(STALL_PROCESSOR_UID), PClassInfo::kManyInstances, kVstAudioEffectClass, "Scuff Test Stall",
		Vst::kDistributable, PlugType::kFx, "1.0.0", kVstVersionString, create_processor<kind::stall>)
	DEF_CLASS2(INLINE_UID_FROM_FUID(STALL_CONTROLLER_UID), PClassInfo::kManyInstances, kVstComponentControllerClass, "Scuff Test Stall Controller",
		0, "", "1.0.0", kVstVersionString, create_controller<kind::stall>)
	DEF_CLASS2(INLINE_UID_FROM_FUID(SYNTH_PROCESSOR_UID), PClassInfo::kManyInstances, kVstAudioEffectClass, "Scuff Test Synth",
		Vst::kDistributable, PlugType::kInstrumentSynth, "1.0.0", kVstVersionString, create_processor<kind::synth>)
	DEF_CLASS2(INLINE_UID_FROM_FUID(SYNTH_CONTROLLER_UID), PClassInfo::kManyInstances, kVstComponentControllerClass, "Scuff Test Synth Controller",
		0, "", "1.0.0", kVstVersionString, create_controller<kind::synth>)
END_FACTORY
