#pragma once

// The VST3 part of a device (vst3::device, in the model's vst3_devices), and what goes with it. See vst3.hpp.

#include "common-constants.hpp"
#include "common-event-buffer.hpp"
#include "common-render-mode.hpp"
#include "common-types.hpp"
#include "device-data.hpp"
#include "transport.hpp"
#include <pluginterfaces/base/funknown.h>
#include <pluginterfaces/gui/iplugview.h>
#include <pluginterfaces/vst/ivstaudioprocessor.h>
#include <pluginterfaces/vst/ivstcomponent.h>
#include <pluginterfaces/vst/ivsteditcontroller.h>
#include <pluginterfaces/vst/ivstevents.h>
#include <pluginterfaces/vst/ivstmessage.h>
#include <pluginterfaces/vst/ivstmidicontrollers.h>
#include <pluginterfaces/vst/ivstprocesscontext.h>
#include <public.sdk/source/vst/hosting/eventlist.h>
#include <pluginterfaces/base/funknownimpl.h>
#include <pluginterfaces/vst/ivstparameterchanges.h>
#include <public.sdk/source/vst/utility/uid.h>
#include <boost/container/static_vector.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <optional>
#include <set>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>
#pragma warning(push, 0)
#include <immer/box.hpp>
#include <immer/vector.hpp>
#pragma warning(pop)

namespace scuff::sbox { struct device_service; }

namespace scuff::sbox::vst3 {

// A parameter's new value, normalized (0..1), the way VST3 has it.
struct param_change {
	Steinberg::Vst::ParamID id = 0;
	Steinberg::Vst::ParamValue value = 0.0;
	// For a change on its way to the processor: the device's load_generation when the change was made. A change from
	// before the latest state was loaded is out of date, and is dropped.
	uint32_t generation = 0;
};

// The latest value of each parameter which has changed, for one thread (the audio thread) to give to another (the main
// thread.) Only the latest value of a parameter matters, so a change replaces the one before it, if that hasn't been
// taken yet, and nothing is ever dropped however many changes there are (as long as there's a slot for each parameter.)
// It never allocates once it's made. A slot is given to a parameter the first time it changes, and is its slot from
// then on.
class param_slots {
public:
	// Makes room for this many parameters (or more.) Only before either thread uses it.
	auto reset(size_t params) -> void {
		slots_ = std::vector<slot>(std::bit_ceil(std::max<size_t>(params * 2, 512)));
		mask_  = slots_.size() - 1;
		any_changed_.store(false);
	}
	// Forgets the changes which haven't been taken. Consumer only.
	auto discard() -> void { take([](Steinberg::Vst::ParamID, Steinberg::Vst::ParamValue) {}); }
	// Producer only. Returns false if a parameter which doesn't have a slot can't be given one (they're all taken.)
	auto put(Steinberg::Vst::ParamID id, Steinberg::Vst::ParamValue value) -> bool {
		const auto key = uint64_t(id) + 1;
		for (size_t n = 0, i = hash(id); n < slots_.size(); n++, i = (i + 1) & mask_) {
			auto& slot = slots_[i];
			const auto k = slot.key.load(std::memory_order_relaxed); // (Only this thread writes it.)
			if (k != key && k != 0) {
				continue;
			}
			slot.value.store(value, std::memory_order_relaxed);
			slot.changed.store(true, std::memory_order_release);
			if (k == 0) {
				slot.key.store(key, std::memory_order_release);
			}
			any_changed_.store(true, std::memory_order_release);
			return true;
		}
		return false;
	}
	// Consumer only. Calls fn(id, value) for each parameter which has changed since the last time.
	template <typename Fn>
	auto take(Fn&& fn) -> void {
		if (!any_changed_.exchange(false, std::memory_order_acq_rel)) {
			return;
		}
		for (auto& slot : slots_) {
			const auto key = slot.key.load(std::memory_order_acquire);
			if (key == 0 || !slot.changed.exchange(false, std::memory_order_acq_rel)) {
				continue;
			}
			fn(Steinberg::Vst::ParamID(key - 1), slot.value.load(std::memory_order_relaxed));
		}
	}
private:
	struct slot {
		std::atomic<uint64_t> key = 0; // The parameter's ID + 1, or zero if the slot isn't anyone's yet.
		std::atomic<Steinberg::Vst::ParamValue> value = 0.0;
		std::atomic<bool> changed = false;
	};
	[[nodiscard]] auto hash(Steinberg::Vst::ParamID id) const -> size_t { return size_t(uint32_t(id) * 2654435761u) & mask_; }
	std::vector<slot> slots_;
	size_t mask_ = 0;
	std::atomic<bool> any_changed_ = false;
};

// The parameter changes of one cycle (IParameterChanges), with room for a fixed number of parameters, each with room for
// a fixed number of points. Unlike the VST3 SDK's ParameterChanges it never allocates, so it can be filled on the audio
// thread. A parameter which there's no room for is dropped. A point which there's no room for replaces the last one, if
// it comes after it (so the parameter still ends up with the value it should), or else it's dropped.
class fixed_param_queue : public Steinberg::U::ImplementsNonDestroyable<Steinberg::U::Directly<Steinberg::Vst::IParamValueQueue>> {
public:
	static constexpr Steinberg::int32 MAX_POINTS = 8;
	auto reset(Steinberg::Vst::ParamID id) -> void { id_ = id; count_ = 0; }
	Steinberg::Vst::ParamID PLUGIN_API getParameterId() override { return id_; }
	Steinberg::int32 PLUGIN_API getPointCount() override { return count_; }
	Steinberg::tresult PLUGIN_API getPoint(Steinberg::int32 index, Steinberg::int32& offset, Steinberg::Vst::ParamValue& value) override {
		if (index < 0 || index >= count_) { return Steinberg::kInvalidArgument; }
		offset = points_[index].offset;
		value  = points_[index].value;
		return Steinberg::kResultTrue;
	}
	// In order of offset. A point at the same offset as one which is there already replaces it.
	Steinberg::tresult PLUGIN_API addPoint(Steinberg::int32 offset, Steinberg::Vst::ParamValue value, Steinberg::int32& index) override {
		auto dest = count_;
		for (Steinberg::int32 i = 0; i < count_; i++) {
			if (points_[i].offset == offset) {
				points_[i].value = value;
				index = i;
				return Steinberg::kResultTrue;
			}
			if (points_[i].offset > offset) {
				dest = i;
				break;
			}
		}
		if (count_ == MAX_POINTS) {
			if (dest < count_) {
				return Steinberg::kResultFalse;
			}
			dest = count_ - 1;
		}
		else {
			std::move_backward(points_.begin() + dest, points_.begin() + count_, points_.begin() + count_ + 1);
			count_++;
		}
		points_[dest] = {offset, value};
		index = dest;
		return Steinberg::kResultTrue;
	}
private:
	struct point { Steinberg::int32 offset = 0; Steinberg::Vst::ParamValue value = 0.0; };
	Steinberg::Vst::ParamID id_ = 0;
	Steinberg::int32 count_ = 0;
	std::array<point, MAX_POINTS> points_;
};

class fixed_param_changes : public Steinberg::U::ImplementsNonDestroyable<Steinberg::U::Directly<Steinberg::Vst::IParameterChanges>> {
public:
	explicit fixed_param_changes(size_t max_params) : queues_(max_params) {}
	auto clear() -> void { count_ = 0; }
	Steinberg::int32 PLUGIN_API getParameterCount() override { return count_; }
	Steinberg::Vst::IParamValueQueue* PLUGIN_API getParameterData(Steinberg::int32 index) override {
		return index >= 0 && index < count_ ? &queues_[size_t(index)] : nullptr;
	}
	Steinberg::Vst::IParamValueQueue* PLUGIN_API addParameterData(const Steinberg::Vst::ParamID& id, Steinberg::int32& index) override {
		for (Steinberg::int32 i = 0; i < count_; i++) {
			if (queues_[size_t(i)].getParameterId() == id) {
				index = i;
				return &queues_[size_t(i)];
			}
		}
		if (size_t(count_) == queues_.size()) {
			return nullptr;
		}
		queues_[size_t(count_)].reset(id);
		index = count_;
		return &queues_[size_t(count_++)];
	}
private:
	std::vector<fixed_param_queue> queues_;
	Steinberg::int32 count_ = 0;
};

// How many of the changes from the main thread (to_processor) the processor is given in one cycle, at most. The rest
// wait for the next cycle. With the host's events (each of which is at most one parameter change), this is what bounds
// the number of parameters which can change in one cycle.
static constexpr size_t MAX_CHANGES_FROM_MAIN = 256;
// Room for every parameter which can change in one cycle (see above), so none of the host's changes are dropped.
static constexpr size_t MAX_INPUT_PARAM_CHANGES = MAX_CHANGES_FROM_MAIN + 2 * EVENT_PORT_SIZE;
// The processor's own (meters, and the like.)
static constexpr size_t MAX_OUTPUT_PARAM_CHANGES = 256;

// The plugin's buses, as it described them.
struct bus_info {
	// The number of channels of each audio bus.
	std::vector<int32_t> audio_inputs;
	std::vector<int32_t> audio_outputs;
	// The names of the event buses, which are the device's note ports. (Only the first MAX_NOTE_PORTS of them.)
	std::vector<std::string> event_inputs;
	std::vector<std::string> event_outputs;
	// The dialects which each event input takes (scuff::note_dialects flags), for note_routing. VST3 has no dialects:
	// the host converts note events and MIDI into VST3 events itself, so every port takes both.
	std::vector<uint32_t> input_dialects;
	// How many event buses the plugin really has. They all have to be activated, even the ones which aren't used.
	int32_t event_input_count  = 0;
	int32_t event_output_count = 0;
};

// The parameter which each MIDI controller is mapped to, on each event input bus and channel (IMidiMapping.) MIDI CC,
// pitch bend, channel pressure and program change aren't events in VST3: the host has to turn them into parameter
// changes. The controller can only be asked on the main thread, so the table is made there, and the audio thread
// looks things up in it.
struct midi_mapping {
	static constexpr int32_t CHANNELS    = 16;
	static constexpr int32_t CONTROLLERS = Steinberg::Vst::kCountCtrlNumber;
	int32_t buses = 0;
	std::vector<int64_t> ids; // [bus][channel][controller]: the ParamID, or -1.
	[[nodiscard]] auto find(int32_t bus, int32_t channel, int32_t controller) const -> std::optional<Steinberg::Vst::ParamID> {
		if (bus < 0 || bus >= buses || channel < 0 || channel >= CHANNELS || controller < 0 || controller >= CONTROLLERS) {
			return std::nullopt;
		}
		const auto id = ids[(size_t(bus) * CHANNELS + size_t(channel)) * CONTROLLERS + size_t(controller)];
		if (id < 0) {
			return std::nullopt;
		}
		return Steinberg::Vst::ParamID(id);
	}
};

// A note which the plugin is holding, as far as the host knows. VST3 addresses a note's expressions (and its note off)
// by its note ID, but scuff's events can address a note by its port, channel and key instead, so the host has to know
// the ID of each note it has started.
//
// The host gives every note it starts an ID of its own, which is the one the plugin knows it by, whether or not the
// client gave it one. The client's IDs can be anything, so if they went to the plugin as they are, one could be the same
// as an ID the host gave a note which came without one, and the plugin would have two notes with the same ID. The client
// never hears of the host's IDs: an event about the note which comes out of the plugin goes back to the client with
// the client's ID, or if it didn't give it one, without an ID (see from_vst3.)
struct active_note {
	int16_t port;
	int16_t channel;
	int16_t key;
	int32_t note_id;   // The host's, which the plugin knows the note by.
	int32_t client_id; // The client's, or -1 if it didn't give it one.
};

static constexpr size_t MAX_ACTIVE_NOTES = 1024;
// The note IDs which the host gives notes start here, and go back here after the largest int32_t. (They're out of the
// way of the ones clients usually use, which makes the plugin's output, and a plugin's log, easier to follow. It isn't
// needed to keep them apart: the plugin never sees the client's IDs, see active_note.)
static constexpr int32_t FIRST_HOST_NOTE_ID = 0x40000000;
// The notes which ended most recently: the last MAX_ACTIVE_NOTES of them, the oldest forgotten first. What the plugin
// outputs about a note after it has ended (its note off, if it passes notes through, or anything a note effect such as
// a MIDI delay or an arpeggiator outputs later) still has to be given back to the client with the client's ID. The
// host's IDs only go up (until they wrap, after about 2^30 notes), so an old note here can't be taken for a new one.
class ended_notes {
public:
	auto clear() -> void { size_ = 0; next_ = 0; }
	// Returns the note which was forgotten to make room, if one was.
	auto push(const active_note& note) -> std::optional<active_note> {
		std::optional<active_note> forgotten;
		if (size_ == notes_.size()) {
			forgotten = notes_[next_];
		}
		notes_[next_] = note;
		next_ = (next_ + 1) % notes_.size();
		size_ = std::min(size_ + 1, notes_.size());
		return forgotten;
	}
	[[nodiscard]] auto size() const -> size_t { return size_; }
	// The note with this host ID, newest first, or null.
	[[nodiscard]] auto find(int32_t note_id) const -> const active_note* {
		for (size_t i = 0; i < size_; i++) {
			const auto& note = notes_[(next_ + notes_.size() - 1 - i) % notes_.size()];
			if (note.note_id == note_id) {
				return &note;
			}
		}
		return nullptr;
	}
private:
	std::array<active_note, MAX_ACTIVE_NOTES> notes_{};
	size_t size_ = 0;
	size_t next_ = 0;
};

// The notes the host knows of (the active ones and the ones which ended recently), by their host IDs, so that the
// plugin's output can be matched to them quickly (see find_note): the audio thread does it for every event the plugin
// outputs, and going through every note the host knows of (up to about two thousand) would take too long. A note's slot
// is its ID modulo the number of slots. The host gives IDs out in order, and knows of fewer notes than there are slots,
// so two notes it knows of only want the same slot if one of them was started thousands of notes after the other, and
// the other is still held. Then the newer one takes the slot, and the table can't be relied on to find every note any
// more, until it's cleared (when the device is activated again): `complete` says so, and the notes have to be searched.
class note_index {
public:
	static constexpr size_t SLOTS = 4096;
	static_assert(SLOTS > 2 * MAX_ACTIVE_NOTES);
	auto clear() -> void {
		slots_.fill(active_note{});
		complete_ = true;
	}
	auto add(const active_note& note) -> void {
		auto& slot = slots_[slot_of(note.note_id)];
		if (slot.note_id != 0) {
			complete_ = false; // The note in the slot is still known of.
		}
		slot = note;
	}
	auto remove(int32_t note_id) -> void {
		auto& slot = slots_[slot_of(note_id)];
		if (slot.note_id == note_id) {
			slot = active_note{};
		}
	}
	// The note with this host ID, or null if the host doesn't know of one (but see complete.)
	[[nodiscard]] auto find(int32_t note_id) const -> const active_note* {
		const auto& slot = slots_[slot_of(note_id)];
		return note_id != 0 && slot.note_id == note_id ? &slot : nullptr;
	}
	// Whether find can be relied on to find every note the host knows of.
	[[nodiscard]] auto complete() const -> bool { return complete_; }
private:
	[[nodiscard]] static auto slot_of(int32_t note_id) -> size_t { return size_t(uint32_t(note_id)) % SLOTS; }
	// An empty slot has a note ID of 0, which the host never gives (see FIRST_HOST_NOTE_ID.)
	std::array<active_note, SLOTS> slots_{};
	bool complete_ = true;
};

// The most VST3 events which the plugin is given in a cycle. (One of the host's events can become many: a note off with
// wildcards is one for each note it's about.)
static constexpr size_t CONVERTED_EVENTS = EVENT_PORT_SIZE * 2;

struct device_flags {
	enum e {
		active = 1 << 0, // The audio thread may process it.
	};
	int value = 0;
};

struct device_service_data;

// What the plugin's controller calls to tell the host things (IComponentHandler), one per device. Its calls come on
// the main thread (the VST3 "UI thread".)
class component_handler;
class plug_frame;

// The plugin's buffers and the ProcessData which points at them. Made on the main thread while the device is inactive,
// then used only by the audio thread, which changes what's in them on every cycle.
struct device_service_audio {
	device_service_audio()                                       = default;
	device_service_audio(const device_service_audio&)            = delete;
	device_service_audio& operator=(const device_service_audio&) = delete;
	sbox::channel_buffers input_channels;
	sbox::channel_buffers output_channels;
	// The channels of the buses past MAX_AUDIO_PORTS, which have no shared memory. (The plugin has to be given buffers
	// for every bus it has.) Nothing goes into them, and what comes out of them is lost.
	std::vector<std::vector<float>> extra_scratch;
	std::vector<std::vector<float*>> extra_arrays;
	std::vector<Steinberg::Vst::AudioBusBuffers> inputs;
	std::vector<Steinberg::Vst::AudioBusBuffers> outputs;
	fixed_param_changes input_params{MAX_INPUT_PARAM_CHANGES};
	fixed_param_changes output_params{MAX_OUTPUT_PARAM_CHANGES};
	// (As many as converted_events can hold, which are what go into it.)
	Steinberg::Vst::EventList input_events{int32_t(CONVERTED_EVENTS)};
	Steinberg::Vst::EventList output_events{EVENT_PORT_SIZE};
	Steinberg::Vst::ProcessContext context{};
	Steinberg::Vst::ProcessData process{};
	// The events which the audio thread copied out of the shared memory for this cycle. The sysex events which go to
	// the plugin point into these, so they last until the next cycle.
	scuff::event_buffer shm_input_events;
	// The input events of this cycle, made into VST3 events, before they're sorted.
	boost::container::static_vector<Steinberg::Vst::Event, CONVERTED_EVENTS> converted_events;
	boost::container::static_vector<active_note, MAX_ACTIVE_NOTES> active_notes;
	// The notes which ended most recently (see ended_notes.)
	ended_notes ended;
	// The notes in active_notes and ended, by ID (see note_index.)
	note_index notes_by_id;
	// The next note ID for the host to give a note (see make_host_note_id.)
	int32_t next_note_id = FIRST_HOST_NOTE_ID;
	// Whether next_note_id has gone back to FIRST_HOST_NOTE_ID. Until it has, every ID it gives is one it hasn't given
	// before, so it doesn't have to look for the ID among the notes it knows of (see make_host_note_id.)
	bool note_ids_wrapped = false;
	// The last transport event the client sent, and when (see transport.hpp.)
	std::optional<sbox::transport::last_event> transport;
	// The samples processed since the device was activated (ProcessContext::continousTimeSamples.)
	int64_t continuous_time = 0;
};

struct device_service_data {
	device_service_data()                                      = default;
	device_service_data(const device_service_data&)            = delete;
	device_service_data& operator=(const device_service_data&) = delete;
	sbox::app* app = nullptr;
	id::device dev_id;
	// The device's generic service, which has its log queue, timers and atomic flags.
	std::shared_ptr<sbox::device_service> sbox_service;
	device_atomic_flags* atomic_flags = nullptr;
	// The module which the plugin came from. It's let go of (see release_module) when the device is destroyed.
	std::filesystem::path module_path;
	// The plugin's processor class, whose ID is the plugin's ID. (A .vstpreset says which class it's for.)
	VST3::UID class_id;
	// The plugin. These are let go of when the device is destroyed, however many copies of the device the model still
	// has (they only have a pointer to this.)
	Steinberg::IPtr<Steinberg::Vst::IComponent> component;
	Steinberg::IPtr<Steinberg::Vst::IAudioProcessor> processor;
	Steinberg::IPtr<Steinberg::Vst::IEditController> controller;
	Steinberg::IPtr<Steinberg::Vst::IConnectionPoint> component_cp;
	Steinberg::IPtr<Steinberg::Vst::IConnectionPoint> controller_cp;
	Steinberg::IPtr<Steinberg::FUnknown> host_context;
	Steinberg::IPtr<component_handler> handler;
	// The plugin's editor, while it's open, and the frame it's in (the host's side of it.) Main thread only.
	Steinberg::IPtr<Steinberg::IPlugView> view;
	Steinberg::IPtr<plug_frame> frame;
	bool component_initialized  = false;
	bool controller_initialized = false;
	bool separate_controller    = false; // The controller is an object of its own, not the component.
	// The restartComponent flags which the plugin asked for, for the main thread (see vst3::update.)
	std::atomic<int32_t> restart_flags = 0;
	// Parameter changes for the processor which didn't come with the events of a cycle: the controller's edits
	// (performEdit), and the changes which were made while the device was inactive. Main thread -> audio thread.
	rwq<param_change> to_processor{1024};
	// The controller's edits which didn't fit in to_processor. They're tried again on the next frame (see vst3::update.)
	// Main thread only.
	std::map<Steinberg::Vst::ParamID, Steinberg::Vst::ParamValue> waiting_for_processor;
	// Counts the states which have been loaded. Changes on their way to the processor from before the latest one are
	// dropped (see param_change.) Written by the main thread.
	std::atomic<uint32_t> load_generation = 0;
	// Parameter changes which the controller has to be told about: the host's changes to an active device, and the
	// processor's output parameter changes. Audio thread -> main thread. Made with room for the plugin's parameters.
	// A parameter which there's no room for (the plugin has more parameters than it had when it was made) goes in
	// to_controller_overflow instead, which drops changes when it's full.
	param_slots to_controller;
	rwq<param_change> to_controller_overflow{1024};
	// The latest value of each parameter which was changed while the device was inactive. The processor is given them
	// when the device is activated (an inactive VST3 processor can't be processed.) Main thread only.
	std::map<Steinberg::Vst::ParamID, Steinberg::Vst::ParamValue> pending_for_processor;
	// While a state is being loaded (see vst3::load): the parameters the controller edited (performEdit) meanwhile. If
	// the load fails, the changes it took away are put back, but not over these, which are later. Main thread only.
	std::optional<std::set<Steinberg::Vst::ParamID>> edited_during_load;
	// The render mode it was last set up with.
	scuff::render_mode render_mode = scuff::render_mode::realtime;
	// The plugin asked to be reloaded (kReloadComponent.) Main thread only.
	bool reload_requested = false;
};

struct device_service {
	std::shared_ptr<device_service_data> data;
	std::shared_ptr<device_service_audio> audio;
	immer::box<vst3::bus_info> buses;
};

struct device {
	id::device id;
	device_flags flags;
	immer::box<std::string> name;
	// The controller's parameters, in its order. dev.param_info is made from these, so the indices are the same.
	immer::vector<Steinberg::Vst::ParameterInfo> params;
	immer::box<vst3::midi_mapping> midi_map;
	device_service service;
};

} // scuff::sbox::vst3
