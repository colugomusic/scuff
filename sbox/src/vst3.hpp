#pragma once

// A VST3 plugin is a processor (the component) and an edit controller, which can be one object or two. The host keeps
// the two in sync (see "Parameters and Automation" in the VST3 documentation):
// - The host's parameter changes go to the processor in the next process() call (IParameterChanges), and to the
//   controller on the main thread (setParamNormalized), so that its GUI follows.
// - The controller's edits (performEdit, from its GUI) go to the processor in the next process() call, and to the client.
// - The processor's output parameter changes go to the controller on the main thread, and to the client.
// An inactive processor can't be processed, so the changes made while it's inactive are kept, and it's given them when
// it's next activated.
//
// Parameter values: the client sees a VST3 parameter's value normalized, 0..1, or for a stepped parameter, the
// step, 0..step_count.
//
// State: a device's state is a .vstpreset: the processor's state and the controller's own state, which are loaded
// in that order (the processor's, then the controller is given the processor's with setComponentState, then its own.)
//
// Not done yet: notes and MIDI (events are dropped), the GUI, track info (IInfoListener), and transport.

#include "common-messages.hpp"
#include "common-shm.hpp"
#include "common-util.hpp"
#include "data.hpp"
#include "device.hpp"
#include "vst3-data.hpp"
#include "vst3-module.hpp"
#include <fulog.hpp>
#include <pluginterfaces/base/funknownimpl.h>
#include <pluginterfaces/base/ibstream.h>
#include <public.sdk/source/common/memorystream.h>
#include <public.sdk/source/vst/hosting/hostclasses.h>
#include <public.sdk/source/vst/utility/stringconvert.h>
#include <public.sdk/source/vst/utility/uid.h>
#include <public.sdk/source/vst/vstpresetfile.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <limits>
#include <optional>
#include <string>

namespace scuff::sbox::op {

auto make_client_param_info(const sbox::device& dev) -> std::vector<client_param_info>;

} // namespace scuff::sbox::op

namespace scuff::sbox::vst3 {

namespace sv = Steinberg::Vst;

// The most channels which a plugin's audio bus is believed to have.
static constexpr int32_t MAX_BUS_CHANNELS = 256;

// Parameter values /////////////////////////////////////////////////////////////////////////////////////////////////

[[nodiscard]] static
// What a normalized value is multiplied by to get the value the client sees (see "Parameter values" above.)
auto value_scale(const scuff::param_info& info) -> double {
	return info.step_count > 0 ? double(info.step_count) : 1.0;
}

[[nodiscard]] static
auto to_normalized(const scuff::param_info& info, double value) -> sv::ParamValue {
	if (!std::isfinite(value)) {
		return 0.0;
	}
	return std::clamp(value / value_scale(info), 0.0, 1.0);
}

[[nodiscard]] static
auto from_normalized(const scuff::param_info& info, sv::ParamValue value) -> double {
	return std::clamp(value, 0.0, 1.0) * value_scale(info);
}

[[nodiscard]] static
auto make_local_param_flags(const sv::ParameterInfo& info) -> uint32_t {
	uint32_t out = 0;
	if (info.flags & sv::ParameterInfo::kCanAutomate)     { out |= scuff::param_is_automatable; }
	if (info.flags & sv::ParameterInfo::kIsReadOnly)      { out |= scuff::param_is_readonly; }
	if (info.flags & sv::ParameterInfo::kIsWrapAround)    { out |= scuff::param_is_periodic; }
	if (info.flags & sv::ParameterInfo::kIsList)          { out |= scuff::param_is_enum; }
	if (info.flags & sv::ParameterInfo::kIsHidden)        { out |= scuff::param_is_hidden; }
	if (info.flags & sv::ParameterInfo::kIsBypass)        { out |= scuff::param_is_bypass; }
	if (info.flags & sv::ParameterInfo::kIsProgramChange) { out |= scuff::param_is_program_change; }
	if (info.stepCount > 0)                               { out |= scuff::param_is_stepped; }
	return out;
}

[[nodiscard]] static
auto make_local_param_info(const sv::ParameterInfo& p) -> scuff::sbox_param_info {
	scuff::sbox_param_info info;
	info.id         = {p.id};
	info.flags      = make_local_param_flags(p);
	info.step_count = p.stepCount > 0 ? uint32_t(p.stepCount) : 0;
	info.name       = Steinberg::Vst::StringConvert::convert(p.title, 128);
	info.min_value  = 0.0;
	info.max_value  = value_scale(info);
	info.default_value = from_normalized(info, p.defaultNormalizedValue);
	return info;
}

[[nodiscard]] static
auto retrieve_params(ez::main_t, sv::IEditController* controller) -> immer::vector<sv::ParameterInfo> {
	immer::vector<sv::ParameterInfo> out;
	const auto count = controller->getParameterCount();
	for (Steinberg::int32 i = 0; i < count; i++) {
		sv::ParameterInfo info{};
		if (controller->getParameterInfo(i, info) == Steinberg::kResultOk) {
			// The plugin might not have terminated them.
			info.title[127]      = 0;
			info.shortTitle[127] = 0;
			info.units[127]      = 0;
			out = out.push_back(info);
		}
	}
	return out;
}

[[nodiscard]] static
auto init_local_params(ez::main_t, sbox::device&& dev, const immer::vector<sv::ParameterInfo>& params) -> sbox::device {
	dev.param_info  = {};
	dev.param_index = {};
	for (size_t i = 0; i < params.size(); i++) {
		dev.param_info = dev.param_info.push_back(make_local_param_info(params[i]));
		// If the plugin gives two parameters the same ID, the first one wins.
		if (!dev.param_index.find(params[i].id)) {
			dev.param_index = dev.param_index.set(params[i].id, i);
		}
	}
	if (params.empty()) { dev.flags.value &= ~scuff::device_flags::has_params; }
	else                { dev.flags.value |= scuff::device_flags::has_params; }
	return dev;
}

[[nodiscard]] static
auto make_param_value_event(uint32_t time, idx::param param, double value) -> scuff::events::param_value {
	scuff::events::param_value ev{};
	ev.header.time       = time;
	ev.header.event_type = scuff::events::type::param_value;
	ev.header.flags      = 0;
	ev.param      = param.value;
	ev.note_id    = -1;
	ev.port_index = -1;
	ev.channel    = -1;
	ev.key        = -1;
	ev.value      = value;
	return ev;
}

// The host's side of the plugin ////////////////////////////////////////////////////////////////////////////////////

// The host context which the plugin is given. The SDK's HostApplication makes the messages and attribute lists which
// the processor and the controller use to talk to each other.
class host_application : public sv::HostApplication {
public:
	Steinberg::tresult PLUGIN_API getName(sv::String128 name) override {
		return sv::StringConvert::convert("scuff", name) ? Steinberg::kResultTrue : Steinberg::kInternalError;
	}
};

[[nodiscard]] static
auto find(ez::main_t, const sbox::app& app, id::device dev_id) -> std::optional<vst3::device> {
	if (const auto dev = app.model.read(ez::main).vst3_devices.find(dev_id)) {
		return *dev;
	}
	return std::nullopt;
}

[[nodiscard]] static
auto is_active(ez::safe_t, const vst3::device& dev) -> bool {
	return dev.flags.value & device_flags::active;
}

// The client is told about the controller's edits (its GUI's), as output events, so that it can record automation.
static
auto send_edit_to_client(ez::main_t, sbox::app* app, id::device dev_id, sv::ParamID id, std::optional<double> normalized, scuff::events::type type) -> void {
	const auto dev = app->model.read(ez::main).devices.find(dev_id);
	if (!dev) {
		return;
	}
	const auto index = dev->param_index.find(id);
	if (!index) {
		return;
	}
	scuff::event event;
	if (normalized) {
		event = make_param_value_event(0, {*index}, from_normalized(dev->param_info[*index], *normalized));
	}
	else {
		scuff::events::param_gesture ev{};
		ev.header.event_type = type;
		ev.param             = *index;
		event = ev;
	}
	app->msgs_out.lock()->push_back(scuff::msg::out::device_events{dev_id.value, {event}});
}

// The plugin's controller calls these on the main thread.
class component_handler : public Steinberg::U::Implements<Steinberg::U::Directly<sv::IComponentHandler, sv::IComponentHandler2>> {
public:
	explicit component_handler(device_service_data* data) : data_{data} {}
	// The device is being destroyed. A plugin which calls after this is ignored.
	auto detach() -> void { data_ = nullptr; }
	Steinberg::tresult PLUGIN_API beginEdit(sv::ParamID id) override {
		if (!data_) { return Steinberg::kResultFalse; }
		send_edit_to_client(ez::main, data_->app, data_->dev_id, id, std::nullopt, scuff::events::type::param_gesture_begin);
		return Steinberg::kResultOk;
	}
	Steinberg::tresult PLUGIN_API performEdit(sv::ParamID id, sv::ParamValue value) override {
		if (!data_) { return Steinberg::kResultFalse; }
		value = std::clamp(value, 0.0, 1.0);
		const auto dev = find(ez::main, *data_->app, data_->dev_id);
		if (dev && is_active(ez::main, *dev)) {
			if (!data_->to_processor.try_enqueue({id, value})) {
				fu::debug_log("WARNING: A parameter edit was dropped because the processor's queue is full.");
			}
		}
		else {
			data_->pending_for_processor[id] = value;
		}
		data_->sbox_service->dirty_marker++;
		send_edit_to_client(ez::main, data_->app, data_->dev_id, id, value, scuff::events::type::param_value);
		return Steinberg::kResultOk;
	}
	Steinberg::tresult PLUGIN_API endEdit(sv::ParamID id) override {
		if (!data_) { return Steinberg::kResultFalse; }
		send_edit_to_client(ez::main, data_->app, data_->dev_id, id, std::nullopt, scuff::events::type::param_gesture_end);
		return Steinberg::kResultOk;
	}
	Steinberg::tresult PLUGIN_API restartComponent(Steinberg::int32 flags) override {
		if (!data_) { return Steinberg::kResultFalse; }
		// It's done on the main thread's next frame (see vst3::update), not here, where the plugin is in the middle of
		// something (it may well be inside a call from the host.)
		data_->restart_flags.fetch_or(flags);
		return Steinberg::kResultOk;
	}
	Steinberg::tresult PLUGIN_API setDirty(Steinberg::TBool state) override {
		if (!data_) { return Steinberg::kResultFalse; }
		if (state) { data_->sbox_service->dirty_marker++; }
		return Steinberg::kResultOk;
	}
	Steinberg::tresult PLUGIN_API requestOpenEditor(Steinberg::FIDString) override { return Steinberg::kNotImplemented; }
	Steinberg::tresult PLUGIN_API startGroupEdit() override                       { return Steinberg::kResultOk; }
	Steinberg::tresult PLUGIN_API finishGroupEdit() override                      { return Steinberg::kResultOk; }
private:
	device_service_data* data_;
};

// Buses and buffers /////////////////////////////////////////////////////////////////////////////////////////////////

[[nodiscard]] static
auto retrieve_bus_info(ez::main_t, sv::IComponent* component) -> bus_info {
	bus_info out;
	const auto get_channels = [component](sv::BusDirection dir, Steinberg::int32 index) -> int32_t {
		sv::BusInfo info{};
		// A bus whose info the plugin won't give us, or gives nonsense for, is kept (so the indices of the others don't
		// change) but it has no channels.
		if (component->getBusInfo(sv::kAudio, dir, index, info) != Steinberg::kResultOk || info.channelCount < 0 || info.channelCount > MAX_BUS_CHANNELS) {
			return 0;
		}
		return info.channelCount;
	};
	const auto audio_in_count  = std::max(0, component->getBusCount(sv::kAudio, sv::kInput));
	const auto audio_out_count = std::max(0, component->getBusCount(sv::kAudio, sv::kOutput));
	for (Steinberg::int32 i = 0; i < audio_in_count; i++)  { out.audio_inputs.push_back(get_channels(sv::kInput, i)); }
	for (Steinberg::int32 i = 0; i < audio_out_count; i++) { out.audio_outputs.push_back(get_channels(sv::kOutput, i)); }
	out.event_inputs  = std::max(0, component->getBusCount(sv::kEvent, sv::kInput));
	out.event_outputs = std::max(0, component->getBusCount(sv::kEvent, sv::kOutput));
	return out;
}

// Every bus is used. (The host has to give the plugin buffers for every bus anyway, active or not, and an inactive one
// would only mean the plugin's input is ignored.) Only while the plugin is inactive.
static
auto activate_buses(ez::main_t, sv::IComponent* component, const bus_info& buses) -> void {
	for (size_t i = 0; i < buses.audio_inputs.size(); i++)  { component->activateBus(sv::kAudio, sv::kInput, Steinberg::int32(i), true); }
	for (size_t i = 0; i < buses.audio_outputs.size(); i++) { component->activateBus(sv::kAudio, sv::kOutput, Steinberg::int32(i), true); }
	for (int32_t i = 0; i < buses.event_inputs; i++)        { component->activateBus(sv::kEvent, sv::kInput, i, true); }
	for (int32_t i = 0; i < buses.event_outputs; i++)       { component->activateBus(sv::kEvent, sv::kOutput, i, true); }
}

// The buffers for the buses in one direction. The first MAX_AUDIO_PORTS use the shared memory (see make_channel_buffers.)
static
auto make_bus_buffers(ez::main_t, const shm::audio_buffers_view& shm_buffers, const audio_config& config, const std::vector<int32_t>& channel_counts, sbox::channel_buffers* channels, device_service_audio* audio, std::vector<sv::AudioBusBuffers>* out) -> void {
	const auto shm_count = std::min(channel_counts.size(), size_t(MAX_AUDIO_PORTS));
	std::vector<uint32_t> counts;
	for (size_t i = 0; i < shm_count; i++) {
		counts.push_back(uint32_t(channel_counts[i]));
	}
	make_channel_buffers(ez::main, shm_buffers, config, counts, channels);
	out->resize(channel_counts.size());
	for (size_t i = 0; i < channel_counts.size(); i++) {
		auto& bus = (*out)[i];
		bus.numChannels  = channel_counts[i];
		bus.silenceFlags = 0;
		if (i < shm_count) {
			bus.channelBuffers32 = channels->arrays[i].data();
			continue;
		}
		auto& scratch = audio->extra_scratch.emplace_back(size_t(config.vector_size) * size_t(channel_counts[i]), 0.0f);
		auto& arr     = audio->extra_arrays.emplace_back(size_t(channel_counts[i]));
		for (int32_t c = 0; c < channel_counts[i]; c++) {
			arr[c] = scratch.data() + (size_t(config.vector_size) * c);
		}
		bus.channelBuffers32 = arr.data();
	}
}

[[nodiscard]] static
auto make_audio(ez::main_t, const shm::device& shm, const bus_info& buses) -> std::shared_ptr<device_service_audio> {
	auto audio        = std::make_shared<device_service_audio>();
	const auto config = shm::get_config(shm);
	make_bus_buffers(ez::main, shm::audio_in(shm), config, buses.audio_inputs, &audio->input_channels, audio.get(), &audio->inputs);
	make_bus_buffers(ez::main, shm::audio_out(shm), config, buses.audio_outputs, &audio->output_channels, audio.get(), &audio->outputs);
	auto& p = audio->process;
	p.processMode            = sv::kRealtime;
	p.symbolicSampleSize     = sv::kSample32;
	p.numSamples             = config.vector_size;
	p.numInputs              = Steinberg::int32(audio->inputs.size());
	p.numOutputs             = Steinberg::int32(audio->outputs.size());
	p.inputs                 = audio->inputs.empty() ? nullptr : audio->inputs.data();
	p.outputs                = audio->outputs.empty() ? nullptr : audio->outputs.data();
	p.inputParameterChanges  = &audio->input_params;
	p.outputParameterChanges = &audio->output_params;
	p.inputEvents            = &audio->input_events;
	p.outputEvents           = &audio->output_events;
	p.processContext         = &audio->context;
	return audio;
}

[[nodiscard]] static
auto make_device_port_info(ez::main_t, const vst3::device& dev) -> device_port_info {
	scuff::device_port_info info;
	info.audio_input_port_count  = std::min(dev.service.buses->audio_inputs.size(), size_t(MAX_AUDIO_PORTS));
	info.audio_output_port_count = std::min(dev.service.buses->audio_outputs.size(), size_t(MAX_AUDIO_PORTS));
	// Notes and MIDI aren't done yet, so no note ports are reported.
	return info;
}

[[nodiscard]] static
auto make_device_port_info(ez::main_t, const sbox::app& app, id::device dev_id) -> device_port_info {
	return make_device_port_info(ez::main, app.model.read(ez::main).vst3_devices.at(dev_id));
}

// The audio thread ///////////////////////////////////////////////////////////////////////////////////////////////////

[[nodiscard]] static
// Calls setProcessing(false) if the plugin is processing. The processing flag is cleared atomically, so if the
// audio thread and the main thread both try, only one of them does it. Returns true if it was this one.
auto stop_processing(ez::safe_t, const vst3::device& dev) -> bool {
	const auto& data     = *dev.service.data;
	const auto old_flags = data.atomic_flags->value.fetch_and(~int(device_atomic_flags::processing));
	if (!is_flag_set(uint32_t(old_flags), device_atomic_flags::processing)) {
		return false;
	}
	if (data.processor) {
		data.processor->setProcessing(false);
	}
	return true;
}

static
auto add_param_change(Steinberg::Vst::ParameterChanges* changes, sv::ParamID id, Steinberg::int32 offset, sv::ParamValue value) -> void {
	Steinberg::int32 index = 0;
	if (const auto queue = changes->addParameterData(id, index)) {
		queue->addPoint(offset, value, index);
	}
}

static
// The host's parameter changes for this cycle: the ones which came in the shared memory, and the ones which came from
// the main thread (the controller's edits, and those made while the device was inactive.) The controller is told about
// the ones from the shared memory.
auto prepare_input_params(ez::audio_t, const sbox::device& dev, const vst3::device& vst3_dev, device_service_audio* audio) -> void {
	auto& data = *vst3_dev.service.data;
	audio->input_params.clearQueue();
	param_change change;
	while (data.to_processor.try_dequeue(change)) {
		add_param_change(&audio->input_params, change.id, 0, change.value);
	}
	auto& source = audio->shm_input_events;
	read_shm_events_in(dev, &source);
	dev.service->shm.data->events_in.clear();
	const auto frames = audio->process.numSamples;
	for (const auto& event : source) {
		// Events come from the client, through the shared memory, so they aren't trusted. One which doesn't make sense is
		// dropped. (Only parameter values are done so far.)
		const auto pv = std::get_if<scuff::events::param_value>(&event);
		if (!pv || pv->param >= dev.param_info.size()) {
			continue;
		}
		const auto& info  = dev.param_info[pv->param];
		const auto id     = sv::ParamID(info.id.value);
		const auto value  = to_normalized(info, pv->value);
		const auto offset = Steinberg::int32(std::min<uint32_t>(pv->header.time, frames > 0 ? uint32_t(frames - 1) : 0u));
		add_param_change(&audio->input_params, id, offset, value);
		std::ignore = data.to_controller.try_enqueue({id, value});
		dev.service->dirty_marker++;
	}
}

static
// The processor's output parameter changes go to the controller, and to the client.
auto take_output_params(ez::audio_t, const sbox::device& dev, const vst3::device& vst3_dev, device_service_audio* audio) -> void {
	auto& data       = *vst3_dev.service.data;
	auto& events_out = dev.service->shm.data->events_out;
	auto& changes    = audio->output_params;
	const auto count = changes.getParameterCount();
	for (Steinberg::int32 i = 0; i < count; i++) {
		const auto queue = changes.getParameterData(i);
		if (!queue || queue->getPointCount() <= 0) {
			continue;
		}
		const auto id = queue->getParameterId();
		Steinberg::int32 offset = 0;
		sv::ParamValue value    = 0.0;
		if (queue->getPoint(queue->getPointCount() - 1, offset, value) != Steinberg::kResultOk) {
			continue;
		}
		value = std::clamp(value, 0.0, 1.0);
		std::ignore = data.to_controller.try_enqueue({id, value});
		// A parameter we don't know (yet) can't be given an index, so the client isn't told.
		const auto index = dev.param_index.find(id);
		if (!index) {
			continue;
		}
		const auto& info = dev.param_info[*index];
		// A read-only parameter (a meter) isn't part of the state.
		if (!(info.flags & scuff::param_is_readonly)) {
			dev.service->dirty_marker++;
		}
		std::ignore = events_out.push_back(make_param_value_event(uint32_t(std::max(0, offset)), {*index}, from_normalized(info, value)));
	}
	changes.clearQueue();
}

static
auto process(ez::audio_t, const sbox::app& app, const sbox::device& dev) -> void {
	const auto& vst3_dev = app.audio_model->vst3_devices.at(dev.id);
	const auto& data     = *vst3_dev.service.data;
	if (!is_active(ez::audio, vst3_dev)) {
		// It may have been deactivated while it was processing. setProcessing(false) is done on the audio thread.
		std::ignore = stop_processing(ez::safe, vst3_dev);
		pass_events_to_main(ez::audio, dev);
		zero_outputs(ez::audio, dev.service->shm);
		return;
	}
	if (!is_flag_set(*data.atomic_flags, device_atomic_flags::processing)) {
		data.processor->setProcessing(true);
		set_flags(data.atomic_flags, device_atomic_flags::processing);
	}
	const auto audio  = vst3_dev.service.audio.get();
	const auto config = shm::get_config(dev.service->shm);
	prepare_input_params(ez::audio, dev, vst3_dev, audio);
	audio->input_events.clear();
	audio->output_events.clear();
	copy_wide_inputs(ez::audio, config, audio->input_channels);
	const auto result = data.processor->process(audio->process);
	copy_wide_outputs(ez::audio, config, audio->output_channels);
	if (result != Steinberg::kResultOk) {
		// Whatever is in the output buffers isn't audio.
		zero_outputs(ez::audio, dev.service->shm);
	}
	take_output_params(ez::audio, dev, vst3_dev, audio);
	audio->output_events.clear();
	audio->context.projectTimeSamples    += audio->process.numSamples;
	audio->context.continousTimeSamples  += audio->process.numSamples;
}

static
// Calls setProcessing(false) on every device which isn't active (the main thread asked for it.)
auto stop_processing_inactive(ez::audio_t, const sbox::app& app) -> void {
	const auto m = app.model.read(ez::rt);
	for (const auto& dev : m->vst3_devices) {
		if (!is_active(ez::audio, dev)) {
			std::ignore = stop_processing(ez::safe, dev);
		}
	}
}

static
auto stop_processing_all(ez::audio_t, const sbox::app& app) -> void {
	const auto m = app.model.read(ez::rt);
	for (const auto& dev : m->vst3_devices) {
		std::ignore = stop_processing(ez::safe, dev);
	}
}

// The main thread //////////////////////////////////////////////////////////////////////////////////////////////////

[[nodiscard]] static
auto is_active(ez::main_t, const sbox::app& app, id::device dev_id) -> bool {
	const auto dev = find(ez::main, app, dev_id);
	return dev && is_active(ez::main, *dev);
}

static auto deactivate(ez::main_t, sbox::app* app, id::device dev_id) -> void;

[[nodiscard]] static
// The render mode is part of activation (see clap::activate): VST3's is part of the ProcessSetup, which can only be
// given to an inactive plugin.
auto activate(ez::main_t, sbox::app* app, id::device dev_id, double sr, scuff::render_mode mode) -> bool {
	const auto m        = app->model.read(ez::main);
	const auto dev      = m.devices.at(dev_id);
	const auto vst3_dev = m.vst3_devices.at(dev_id);
	auto& data          = *vst3_dev.service.data;
	const auto already_active = is_active(ez::main, vst3_dev);
	if (already_active && dev.sample_rate == sr && data.render_mode == mode) {
		return true;
	}
	if (already_active || is_flag_set(*data.atomic_flags, device_atomic_flags::plugin_activated)) {
		deactivate(ez::main, app, dev_id);
	}
	const auto config = shm::get_config(dev.service->shm);
	auto setup = sv::ProcessSetup{};
	setup.processMode        = mode == render_mode::offline ? sv::kOffline : sv::kRealtime;
	setup.symbolicSampleSize = sv::kSample32;
	setup.maxSamplesPerBlock = config.vector_size;
	setup.sampleRate         = sr;
	if (data.processor->setupProcessing(setup) != Steinberg::kResultOk) {
		return false;
	}
	// The audio thread doesn't touch these while the device is inactive.
	auto& audio = *vst3_dev.service.audio;
	audio.process.processMode = setup.processMode;
	audio.context             = {};
	audio.context.sampleRate  = sr;
	if (data.component->setActive(true) != Steinberg::kResultOk) {
		return false;
	}
	data.render_mode = mode;
	set_flags(data.atomic_flags, device_atomic_flags::plugin_activated);
	// The changes which were made while it was inactive.
	for (const auto& [id, value] : data.pending_for_processor) {
		std::ignore = data.to_processor.try_enqueue({id, value});
	}
	data.pending_for_processor.clear();
	app->model.update_publish(ez::main, [dev_id, sr](model&& m) {
		m.devices = m.devices.update(dev_id, [sr](sbox::device dev) {
			dev.sample_rate = sr;
			return dev;
		});
		m.vst3_devices = m.vst3_devices.update(dev_id, [](vst3::device dev) {
			dev.flags.value |= device_flags::active;
			return dev;
		});
		return m;
	});
	return true;
}

static
auto deactivate(ez::main_t, sbox::app* app, id::device dev_id) -> void {
	const auto vst3_dev = app->model.read(ez::main).vst3_devices.at(dev_id);
	const auto& data    = *vst3_dev.service.data;
	if (is_active(ez::main, vst3_dev)) {
		app->model.update_publish(ez::main, [dev_id](model&& m) {
			m.vst3_devices = m.vst3_devices.update(dev_id, [](vst3::device dev) {
				dev.flags.value &= ~device_flags::active;
				return dev;
			});
			return m;
		});
	}
	// If an earlier deactivation timed out then the plugin is still activated, and this finishes the job.
	if (!is_flag_set(*data.atomic_flags, device_atomic_flags::plugin_activated)) {
		return;
	}
	// See clap::deactivate. setProcessing(false) belongs on the audio thread, which does it when it sees that the device
	// is inactive. If it isn't running cycles, it's done here instead.
	if (!wait_for_audio_cycle(ez::main, app)) {
		throw std::runtime_error("Timed out waiting for the audio thread to let go of a device which is being deactivated.");
	}
	request_stop_processing_on_audio_thread(ez::main, app);
	std::ignore = stop_processing(ez::safe, vst3_dev);
	data.component->setActive(false);
	unset_flags(data.atomic_flags, device_atomic_flags::plugin_activated);
	// Anything the processor was going to be given which it wasn't is kept for the next activation. (The controller
	// already has it.)
	param_change change;
	while (vst3_dev.service.data->to_processor.try_dequeue(change)) {
		vst3_dev.service.data->pending_for_processor[change.id] = change.value;
	}
}

[[nodiscard]] static
auto get_latency(ez::main_t, const sbox::app& app, id::device dev_id) -> uint32_t {
	const auto dev = app.model.read(ez::main).vst3_devices.at(dev_id);
	return dev.service.data->processor->getLatencySamples();
}

[[nodiscard]] static
auto get_param_value(ez::main_t, const sbox::app& app, id::device dev_id, idx::param param_idx) -> std::optional<double> {
	const auto m   = app.model.read(ez::main);
	const auto dev = m.devices.at(dev_id);
	if (param_idx.value >= dev.param_info.size()) {
		return std::nullopt;
	}
	const auto& info = dev.param_info[param_idx.value];
	const auto value = m.vst3_devices.at(dev_id).service.data->controller->getParamNormalized(info.id.value);
	return from_normalized(info, value);
}

[[nodiscard]] static
auto get_param_value_text(ez::main_t, const sbox::app& app, id::device dev_id, idx::param param_idx, double value) -> std::optional<std::string> {
	const auto m   = app.model.read(ez::main);
	const auto dev = m.devices.at(dev_id);
	if (param_idx.value >= dev.param_info.size()) {
		return std::nullopt;
	}
	const auto& info = dev.param_info[param_idx.value];
	sv::String128 text{};
	if (m.vst3_devices.at(dev_id).service.data->controller->getParamStringByValue(info.id.value, to_normalized(info, value), text) != Steinberg::kResultOk) {
		return std::nullopt;
	}
	// The plugin might not have terminated it.
	text[127] = 0;
	return sv::StringConvert::convert(text, 128);
}

[[nodiscard]] static
// Returns nothing if the plugin couldn't save its state.
auto save(ez::main_t, sbox::app* app, id::device dev_id) -> std::optional<std::vector<std::byte>> {
	const auto dev  = app->model.read(ez::main).vst3_devices.at(dev_id);
	const auto& data = *dev.service.data;
	auto stream = Steinberg::owned(new Steinberg::MemoryStream);
	const auto cid = Steinberg::FUID::fromTUID(data.class_id.data());
	if (!sv::PresetFile::savePreset(stream, cid, data.component, data.controller)) {
		return std::nullopt;
	}
	const auto size = size_t(stream->getSize());
	if (size > MAX_STATE_SIZE) {
		throw std::runtime_error(std::format("The state of device {} is too big. The limit is {} bytes.", dev_id.value, size_t(MAX_STATE_SIZE)));
	}
	const auto bytes = reinterpret_cast<const std::byte*>(stream->getData());
	return std::vector<std::byte>(bytes, bytes + size);
}

[[nodiscard]] static
// Returns false if the state couldn't be loaded.
auto load(ez::main_t, sbox::app* app, id::device dev_id, const std::vector<std::byte>& state) -> bool {
	const auto dev   = app->model.read(ez::main).vst3_devices.at(dev_id);
	const auto& data = *dev.service.data;
	if (state.empty()) {
		return false;
	}
	// The stream reads the bytes where they are.
	auto stream = Steinberg::owned(new Steinberg::MemoryStream(const_cast<std::byte*>(state.data()), Steinberg::TSize(state.size())));
	const auto cid = Steinberg::FUID::fromTUID(data.class_id.data());
	return sv::PresetFile::loadPreset(stream, cid, data.component, data.controller);
}

// Asks the controller about its parameters again, and tells the client.
static
auto rescan_params(ez::main_t, sbox::app* app, id::device dev_id) -> void {
	const auto vst3_dev = find(ez::main, *app, dev_id);
	if (!vst3_dev) {
		return;
	}
	// The plugin is asked first, not while the model is being updated, because the plugin can call back into the host.
	const auto params = retrieve_params(ez::main, vst3_dev->service.data->controller);
	sbox::device dev;
	app->model.update_publish(ez::main, [dev_id, &params, &dev](model&& m) {
		auto v = m.vst3_devices.at(dev_id);
		v.params = params;
		dev = init_local_params(ez::main, sbox::device{m.devices.at(dev_id)}, params);
		m.vst3_devices = m.vst3_devices.insert(v);
		m.devices      = m.devices.insert(dev);
		return m;
	});
	app->msgs_out.lock()->push_back(scuff::msg::out::device_flags{dev_id.value, dev.flags.value});
	app->msgs_out.lock()->push_back(scuff::msg::out::device_param_info{dev_id.value, op::make_client_param_info(dev)});
}

// Asks the plugin about its buses again, and makes new buffers for them. Only while the device is inactive.
// Returns false if it has more than there's room for, in which case some are left out.
[[nodiscard]] static
auto rescan_buses(ez::main_t, sbox::app* app, id::device dev_id) -> bool {
	const auto m        = app->model.read(ez::main);
	const auto dev      = m.devices.at(dev_id);
	const auto vst3_dev = m.vst3_devices.at(dev_id);
	const auto buses    = retrieve_bus_info(ez::main, vst3_dev.service.data->component);
	activate_buses(ez::main, vst3_dev.service.data->component, buses);
	auto audio = make_audio(ez::main, dev.service->shm, buses);
	app->model.update_publish(ez::main, [dev_id, &buses, &audio](model&& m) {
		auto v = m.vst3_devices.at(dev_id);
		v.service.buses = buses;
		v.service.audio = audio;
		m.vst3_devices  = m.vst3_devices.insert(v);
		return m;
	});
	publish_audio_port_counts(ez::main, dev.service->shm, buses.audio_inputs.size(), buses.audio_outputs.size());
	return buses.audio_inputs.size() <= MAX_AUDIO_PORTS && buses.audio_outputs.size() <= MAX_AUDIO_PORTS;
}

// The plugin asked for something to be done (restartComponent.) What each flag asks of the host is in ivsteditcontroller.h.
static
auto do_restart(ez::main_t, sbox::app* app, id::device dev_id, int32_t flags) -> void {
	if (flags & sv::kReloadComponent) {
		app->msgs_out.lock()->push_back(scuff::msg::out::report_warning{std::format("Device {} asked to be reloaded (kReloadComponent), which isn't supported yet.", dev_id.value)});
	}
	if (flags & sv::kIoChanged) {
		// Its buses have changed. It has to be deactivated while they're read again, and then activated again.
		const auto dev        = app->model.read(ez::main).devices.at(dev_id);
		const auto vst3_dev   = app->model.read(ez::main).vst3_devices.at(dev_id);
		const auto was_active = is_active(ez::main, vst3_dev);
		if (was_active) {
			deactivate(ez::main, app, dev_id);
		}
		if (!rescan_buses(ez::main, app, dev_id)) {
			app->msgs_out.lock()->push_back(scuff::msg::out::report_warning{std::format("Device '{}' has more than {} audio ports. Only the first {} are used.", *dev.name, MAX_AUDIO_PORTS, MAX_AUDIO_PORTS)});
		}
		app->msgs_out.lock()->push_back(scuff::msg::out::device_port_info{dev_id.value, make_device_port_info(ez::main, *app, dev_id)});
		if (was_active) {
			if (activate(ez::main, app, dev_id, dev.sample_rate, vst3_dev.service.data->render_mode)) {
				set_flags(&dev.service->atomic_flags, device_atomic_flags::schedule_latency_report);
			}
			else {
				app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::format("Failed to activate device {}", dev_id.value)});
			}
		}
	}
	if (flags & sv::kLatencyChanged) {
		// The latency is read again when it's activated again (see op::restart, which reports it.)
		const auto dev = app->model.read(ez::main).devices.at(dev_id);
		set_flags(&dev.service->atomic_flags, device_atomic_flags::schedule_restart);
	}
	if (flags & sv::kParamTitlesChanged) {
		rescan_params(ez::main, app, dev_id);
	}
	// kParamValuesChanged: nothing is kept of the values, which are asked for when they're wanted. The rest (MIDI CC
	// assignments, note expressions, bus names, key switches, routing...) aren't done yet.
}

static
// An inactive processor can't be given anything, so the host's parameter changes go to the controller now, and the
// processor is given them when it's next activated. They come from where clap::flush_inactive_device_events says.
auto flush_inactive_device_events(ez::main_t, sbox::app* app, const sbox::device& dev, const vst3::device& vst3_dev) -> void {
	scuff::event_buffer events;
	scuff::event event;
	const auto audio_running = app->audio_thread.joinable();
	if (!audio_running) {
		auto& events_in = dev.service->shm.data->events_in;
		events_in.read_into(&events);
		events_in.clear();
	}
	while (events.size() < events.capacity() && dev.service->input_events_for_main.try_dequeue(event)) {
		events.push_back(event);
	}
	while (!audio_running && events.size() < events.capacity() && dev.service->input_events_from_main.try_dequeue(event)) {
		events.push_back(event);
	}
	auto& data = *vst3_dev.service.data;
	for (const auto& e : events) {
		const auto pv = std::get_if<scuff::events::param_value>(&e);
		if (!pv || pv->param >= dev.param_info.size()) {
			continue;
		}
		const auto& info  = dev.param_info[pv->param];
		const auto id     = sv::ParamID(info.id.value);
		const auto value  = to_normalized(info, pv->value);
		data.controller->setParamNormalized(id, value);
		data.pending_for_processor[id] = value;
		dev.service->dirty_marker++;
	}
}

static
// Called once a frame for each VST3 device (see op::update, which reports anything this throws.)
auto update(ez::main_t, sbox::app* app, const sbox::device& dev) -> void {
	const auto vst3_dev = find(ez::main, *app, dev.id);
	if (!vst3_dev) {
		return;
	}
	auto& data = *vst3_dev->service.data;
	// The controller is told what the host and the processor changed.
	param_change change;
	while (data.to_controller.try_dequeue(change)) {
		data.controller->setParamNormalized(change.id, change.value);
	}
	if (const auto flags = data.restart_flags.exchange(0)) {
		do_restart(ez::main, app, dev.id, flags);
	}
	if (!is_active(ez::main, *app, dev.id)) {
		flush_inactive_device_events(ez::main, app, app->model.read(ez::main).devices.at(dev.id), *vst3_dev);
	}
}

// Takes the plugin down: everything it was given is taken back, and everything made of it is let go of, in the order
// the VST3 documentation gives. (The module is let go of separately, after this.)
static
auto teardown(ez::main_t, device_service_data* data) -> void {
	if (data->handler) {
		data->handler->detach();
	}
	if (data->controller) {
		data->controller->setComponentHandler(nullptr);
	}
	if (data->component_cp && data->controller_cp) {
		data->component_cp->disconnect(data->controller_cp);
		data->controller_cp->disconnect(data->component_cp);
	}
	data->component_cp  = nullptr;
	data->controller_cp = nullptr;
	if (data->separate_controller && data->controller_initialized) {
		data->controller->terminate();
	}
	data->controller = nullptr;
	data->processor  = nullptr;
	if (data->component_initialized) {
		data->component->terminate();
	}
	data->component    = nullptr;
	data->handler      = nullptr;
	data->host_context = nullptr;
	data->component_initialized  = false;
	data->controller_initialized = false;
}

static
auto destroy(ez::main_t, sbox::app* app, const vst3::device& vst3_dev) -> void {
	// The order is: setProcessing(false), setActive(false), terminate. The plugin must not be processing, and the audio
	// thread must not be anywhere near it, by the time we get here.
	auto& data = *vst3_dev.service.data;
	if (data.processor) {
		std::ignore = stop_processing(ez::safe, vst3_dev);
	}
	if (data.component && is_flag_set(*data.atomic_flags, device_atomic_flags::plugin_activated)) {
		data.component->setActive(false);
		unset_flags(data.atomic_flags, device_atomic_flags::plugin_activated);
	}
	teardown(ez::main, &data);
	release_module(ez::main, app, data.module_path);
}

[[nodiscard]] static
auto equals_case_insensitive(std::string_view a, std::string_view b) -> bool {
	return std::ranges::equal(a, b, [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); });
}

[[nodiscard]] static
// The plugin's processor class, by its ID as the scanner gave it (see VST3::UID::toString.) "ANY" is the first one.
auto find_class(const VST3::Hosting::PluginFactory& factory, std::string_view plugin_id) -> std::optional<VST3::Hosting::ClassInfo> {
	for (const auto& info : factory.classInfos()) {
		if (info.category() != kVstAudioEffectClass) {
			continue;
		}
		if (plugin_id == "ANY" || equals_case_insensitive(info.ID().toString(), plugin_id)) {
			return info;
		}
	}
	return std::nullopt;
}

static
auto create_device(ez::main_t, sbox::app* app, id::device dev_id, const std::filesystem::path& plugfile_path, std::string_view plugin_id) -> void {
	const auto module = acquire_module(ez::main, app, plugfile_path);
	// Anything that goes wrong from here has to let go of the module, after the plugin has been taken down.
	auto module_guard = vst3::module_guard{app, plugfile_path};
	const auto& factory = module->getFactory();
	const auto info = find_class(factory, plugin_id);
	if (!info) {
		throw std::runtime_error(std::format("The VST3 module has no plugin with the ID '{}'.", plugin_id));
	}
	// The generic part of the device is made first: the plugin can log while it's being created, and it goes there.
	auto dev  = sbox::device{};
	auto data = std::make_shared<device_service_data>();
	data->app          = app;
	data->dev_id       = dev_id;
	data->sbox_service = dev.service;
	data->atomic_flags = &dev.service->atomic_flags;
	data->module_path  = plugfile_path;
	data->class_id     = info->ID();
	data->host_context = Steinberg::owned(static_cast<Steinberg::Vst::IHostApplication*>(new host_application));
	struct teardown_guard { device_service_data* data; bool armed = true; ~teardown_guard() { if (armed) { teardown(ez::main, data); } } } teardown_guard{data.get()};
	factory.setHostContext(data->host_context);
	data->component = factory.createInstance<sv::IComponent>(info->ID());
	if (!data->component) {
		throw std::runtime_error("The plugin's component couldn't be created.");
	}
	if (data->component->initialize(data->host_context) != Steinberg::kResultOk) {
		throw std::runtime_error("IComponent::initialize failed");
	}
	data->component_initialized = true;
	data->processor = Steinberg::U::cast<sv::IAudioProcessor>(data->component);
	if (!data->processor) {
		throw std::runtime_error("The plugin has no audio processor.");
	}
	if (data->processor->canProcessSampleSize(sv::kSample32) != Steinberg::kResultTrue) {
		throw std::runtime_error("The plugin can't process 32-bit audio.");
	}
	// The controller is a class of its own, or the component is its own controller.
	Steinberg::TUID controller_cid;
	if (data->component->getControllerClassId(controller_cid) == Steinberg::kResultOk) {
		data->controller          = factory.createInstance<sv::IEditController>(VST3::UID::fromTUID(controller_cid));
		data->separate_controller = data->controller != nullptr;
	}
	if (!data->controller) {
		data->controller = Steinberg::U::cast<sv::IEditController>(data->component);
	}
	if (!data->controller) {
		throw std::runtime_error("The plugin's edit controller couldn't be created.");
	}
	if (data->separate_controller) {
		if (data->controller->initialize(data->host_context) != Steinberg::kResultOk) {
			throw std::runtime_error("IEditController::initialize failed");
		}
		data->controller_initialized = true;
		data->component_cp  = Steinberg::U::cast<sv::IConnectionPoint>(data->component);
		data->controller_cp = Steinberg::U::cast<sv::IConnectionPoint>(data->controller);
		if (data->component_cp && data->controller_cp) {
			data->component_cp->connect(data->controller_cp);
			data->controller_cp->connect(data->component_cp);
		}
	}
	data->handler = Steinberg::owned(new component_handler(data.get()));
	data->controller->setComponentHandler(data->handler);
	// The controller starts out knowing what the processor knows.
	if (data->separate_controller) {
		auto stream = Steinberg::owned(new Steinberg::MemoryStream);
		if (data->component->getState(stream) == Steinberg::kResultOk) {
			stream->seek(0, Steinberg::IBStream::kIBSeekSet, nullptr);
			data->controller->setComponentState(stream);
		}
	}
	const auto buses = retrieve_bus_info(ez::main, data->component);
	if (buses.audio_inputs.size() > MAX_AUDIO_PORTS || buses.audio_outputs.size() > MAX_AUDIO_PORTS) {
		throw std::runtime_error("The plugin has too many audio ports.");
	}
	activate_buses(ez::main, data->component, buses);
	dev.id           = dev_id;
	dev.type         = plugin_type::vst3;
	dev.service->shm = make_shm_device(ez::main, app->shm_sbox.seg.id, dev_id, get_audio_config(*app));
	publish_audio_port_counts(ez::main, dev.service->shm, buses.audio_inputs.size(), buses.audio_outputs.size());
	auto vst3_dev          = vst3::device{};
	vst3_dev.id            = dev_id;
	vst3_dev.name          = info->name();
	vst3_dev.params        = retrieve_params(ez::main, data->controller);
	vst3_dev.service.buses = buses;
	vst3_dev.service.audio = make_audio(ez::main, dev.service->shm, buses);
	vst3_dev.service.data  = data;
	dev.name = vst3_dev.name;
	dev      = init_local_params(ez::main, std::move(dev), vst3_dev.params);
	app->model.update_publish(ez::main, [&dev, &vst3_dev](model&& m) {
		m.devices      = m.devices.insert(dev);
		m.vst3_devices = m.vst3_devices.insert(vst3_dev);
		return m;
	});
	// The device owns the plugin and its use of the module now. (They're let go of in vst3::destroy.)
	teardown_guard.armed = false;
	module_guard.disarm();
	// The client takes over the shared memory when it hears that the device was created (see make_shm_device.)
	if (app->mode == sbox::mode::sandbox) {
		dev.service->shm.seg.remove_when_done = false;
	}
}

// The render mode is part of the ProcessSetup, which can only be given to an inactive plugin, so an active one is
// deactivated and activated again.
static
auto set_render_mode(ez::main_t, sbox::app* app, id::device dev_id, scuff::render_mode mode) -> void {
	const auto vst3_dev = app->model.read(ez::main).vst3_devices.at(dev_id);
	if (!is_active(ez::main, vst3_dev) || vst3_dev.service.data->render_mode == mode) {
		return;
	}
	const auto dev = app->model.read(ez::main).devices.at(dev_id);
	if (!activate(ez::main, app, dev_id, dev.sample_rate, mode)) {
		throw std::runtime_error(std::format("Failed to activate device {}", dev_id.value));
	}
}

} // scuff::sbox::vst3
