#pragma once

// The VST3 part of a device (vst3::device, in the model's vst3_devices), and what goes with it. See vst3.hpp.

#include "common-constants.hpp"
#include "common-event-buffer.hpp"
#include "common-render-mode.hpp"
#include "common-types.hpp"
#include "device-data.hpp"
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
#include <public.sdk/source/vst/hosting/parameterchanges.h>
#include <public.sdk/source/vst/utility/uid.h>
#include <boost/container/static_vector.hpp>
#include <atomic>
#include <optional>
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
};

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
struct active_note {
	int16_t port;
	int16_t channel;
	int16_t key;
	int32_t note_id;
	// The client didn't give the note an ID, so the host gave it one. The client never hears of that ID: an event about
	// the note which comes out of the plugin goes back to the client without it (see from_vst3.)
	bool host_id = false;
};

static constexpr size_t MAX_ACTIVE_NOTES = 1024;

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
	Steinberg::Vst::ParameterChanges input_params{64};
	Steinberg::Vst::ParameterChanges output_params{64};
	Steinberg::Vst::EventList input_events{EVENT_PORT_SIZE};
	Steinberg::Vst::EventList output_events{EVENT_PORT_SIZE};
	Steinberg::Vst::ProcessContext context{};
	Steinberg::Vst::ProcessData process{};
	// The events which the audio thread copied out of the shared memory for this cycle. The sysex events which go to
	// the plugin point into these, so they last until the next cycle.
	scuff::event_buffer shm_input_events;
	// The input events of this cycle, made into VST3 events, before they're sorted.
	boost::container::static_vector<Steinberg::Vst::Event, EVENT_PORT_SIZE * 2> converted_events;
	boost::container::static_vector<active_note, MAX_ACTIVE_NOTES> active_notes;
	// The notes with IDs the host gave them which ended this cycle. What the plugin outputs about them in the same
	// cycle (its note offs, if it passes notes through) still has to be given back to the client without those IDs.
	boost::container::static_vector<active_note, MAX_ACTIVE_NOTES> ended_host_notes;
	// The note IDs which the host gives the notes which come without one. (Out of the way of the ones the client gives.)
	int32_t next_note_id = 0x40000000;
	// The last transport event the client sent, and how many samples have been processed since the start of the cycle
	// it came in (see make_process_context.)
	std::optional<scuff::events::transport> transport;
	int64_t transport_age = 0;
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
	// Parameter changes which the controller has to be told about: the host's changes to an active device, and the
	// processor's output parameter changes. Audio thread -> main thread.
	rwq<param_change> to_controller{1024};
	// The latest value of each parameter which was changed while the device was inactive. The processor is given them
	// when the device is activated (an inactive VST3 processor can't be processed.) Main thread only.
	std::map<Steinberg::Vst::ParamID, Steinberg::Vst::ParamValue> pending_for_processor;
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
