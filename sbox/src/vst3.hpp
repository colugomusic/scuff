#pragma once

// A VST3 plugin is a processor (the component) and an edit controller, which can be one object or two. The host keeps
// the two in sync (see "Parameters and Automation" in the VST3 documentation):
// - The host's parameter changes go to the processor in the next process() call (IParameterChanges), and to the
//   controller on the main thread (setParamNormalized), so that its GUI follows.
// - The controller's edits (performEdit, from its GUI) go to the processor in the next process() call, and to the client.
// - The processor's output parameter changes go to the controller on the main thread, and to the client.
// An inactive processor can't be processed, so the changes made while it's inactive are kept, and it's given them when
// it's next activated. Loading a state forgets the changes which haven't reached the processor or the controller yet:
// they came before the state.
//
// Parameter values: the client sees a VST3 parameter's value normalized, 0..1, or for a stepped parameter, the
// step, 0..step_count.
//
// State: a device's state is a .vstpreset: the processor's state and the controller's own state, which are loaded
// in that order (the processor's, then the controller is given the processor's with setComponentState, then its own.)
//
// Notes and MIDI: each event bus is a note port, which takes note events, MIDI 1.0 and MIDI 2.0, and they're made into VST3 events
// here (see prepare_inputs.) MIDI CC, pitch bend, channel pressure and program change aren't events in VST3: they're
// made into parameter changes, as the controller maps them (IMidiMapping.)
//
// The editor (IPlugView) goes in a window which the host makes (see gui.hpp.) On Linux the host gives it a run loop
// (IRunLoop, on the frame), whose timers and file descriptors are run by the main loop (see os-lin.cpp.) The editor is
// given its window's scale (IPlugViewContentScaleSupport) before it's asked its size, and again when the scale changes
// (see os::get_editor_scale; not on macOS.)
//
// Track info: the controller is told its track's name and colour (IInfoListener.) Transport: the client's transport
// events become the ProcessContext which the plugin is given each cycle (see make_process_context.)

#include "common-messages.hpp"
#include "common-shm.hpp"
#include "common-util.hpp"
#include "data.hpp"
#include "device.hpp"
#include "note-routing.hpp"
#include "os.hpp"
#include "vst3-data.hpp"
#include "vst3-module.hpp"
#include "transport.hpp"
#include <fulog.hpp>
#include <pluginterfaces/base/funknownimpl.h>
#include <pluginterfaces/base/ibstream.h>
#include <pluginterfaces/gui/iplugview.h>
#include <pluginterfaces/gui/iplugviewcontentscalesupport.h>
#include <pluginterfaces/vst/ivstchannelcontextinfo.h>
#include <pluginterfaces/vst/ivstnoteexpression.h>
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

static auto make_client_param_info(const sbox::device& dev) -> std::vector<client_param_info>;

} // namespace scuff::sbox::op

namespace scuff::sbox::vst3 {

namespace sv = Steinberg::Vst;

// The most channels which a plugin's audio bus is believed to have.
static constexpr int32_t MAX_BUS_CHANNELS = 256;

// The dialects which a VST3 device's note ports take. VST3 has no dialects (and no MIDI 2.0 events): the host makes
// note events, MIDI 1.0 and MIDI 2.0 channel voice messages into VST3 events (or parameter changes) itself.
static constexpr uint32_t VST3_NOTE_DIALECTS = scuff::note_dialects::clap | scuff::note_dialects::midi | scuff::note_dialects::midi2;

// Parameter values /////////////////////////////////////////////////////////////////////////////////////////////////

[[nodiscard]] static
// What a normalized value is multiplied by to get the value the client sees (see "Parameter values" above.)
auto value_scale(const scuff::param_info& info) -> double {
	return info.step_count > 0 ? double(info.step_count) : 1.0;
}

[[nodiscard]] static
// 0..1. (NaN is 0: std::clamp would let it through.)
auto unit(double value) -> double {
	return std::isfinite(value) ? std::clamp(value, 0.0, 1.0) : 0.0;
}

[[nodiscard]] static
auto to_normalized(const scuff::param_info& info, double value) -> sv::ParamValue {
	if (!std::isfinite(value)) {
		return 0.0;
	}
	return unit(value / value_scale(info));
}

[[nodiscard]] static
// A stepped parameter's normalized value is the step which VST3 makes of it (ToDiscrete in vstparameters.h): each step
// has an equal share of 0..1. (The other way, a step is step / step_count, as to_normalized has it.)
auto from_normalized(const scuff::param_info& info, sv::ParamValue value) -> double {
	value = unit(value);
	if (info.step_count > 0) {
		const auto steps = double(info.step_count);
		return std::min(steps, std::floor(value * (steps + 1.0)));
	}
	return value;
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

// Parameter changes between the processor and the controller ///////////////////////////////////////////////////////

static
// A change for an active processor, from the main thread. It's given to the processor in the next cycle. If there's no
// room for it in the queue then it waits on the main thread (see retry_waiting_changes), as do any later changes to the
// same parameter, so that they reach the processor in order.
auto send_to_processor(ez::main_t, device_service_data* data, sv::ParamID id, sv::ParamValue value) -> void {
	const auto generation = data->load_generation.load(std::memory_order_relaxed);
	if (data->waiting_for_processor.contains(id) || !data->to_processor.try_enqueue({id, value, generation})) {
		data->waiting_for_processor[id] = value;
	}
}

static
// Once a frame, while the device is active: the changes which didn't fit in the processor's queue are tried again.
auto retry_waiting_changes(ez::main_t, device_service_data* data) -> void {
	const auto generation = data->load_generation.load(std::memory_order_relaxed);
	auto& waiting = data->waiting_for_processor;
	while (!waiting.empty()) {
		const auto it = waiting.begin();
		if (!data->to_processor.try_enqueue({it->first, it->second, generation})) {
			return;
		}
		waiting.erase(it);
	}
}

static
// A change which the controller has to be told about, from the audio thread. It's told on the main thread's next frame
// (see vst3::update.) Only the latest value of each parameter is kept until then.
auto send_to_controller(ez::audio_t, device_service_data* data, sv::ParamID id, sv::ParamValue value) -> void {
	if (!data->to_controller.put(id, value)) {
		std::ignore = data->to_controller_overflow.try_enqueue({id, value});
	}
}

static
// The changes which the controller hasn't been told about yet are forgotten. (A state has been loaded, which they
// came before.)
auto discard_changes_for_controller(ez::main_t, device_service_data* data) -> void {
	data->to_controller.discard();
	param_change change;
	while (data->to_controller_overflow.try_dequeue(change)) {}
}

static
// The controller is told what the host and the processor changed.
auto tell_controller(ez::main_t, device_service_data* data) -> void {
	data->to_controller.take([data](sv::ParamID id, sv::ParamValue value) {
		data->controller->setParamNormalized(id, value);
	});
	param_change change;
	while (data->to_controller_overflow.try_dequeue(change)) {
		data->controller->setParamNormalized(change.id, change.value);
	}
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

// The plugin's controller calls these on the main thread (the VST3 "UI thread".) A call from any other thread is
// ignored, because they touch things which only the main thread may, and the plugin's mistake is reported (once for
// each function.)
class component_handler : public Steinberg::U::Implements<Steinberg::U::Directly<sv::IComponentHandler, sv::IComponentHandler2>> {
public:
	explicit component_handler(device_service_data* data) : data_{data} {}
	// The device is being destroyed. A plugin which calls after this is ignored.
	auto detach() -> void { data_.store(nullptr); }
	Steinberg::tresult PLUGIN_API beginEdit(sv::ParamID id) override {
		if (!usable(fn::begin_edit)) { return Steinberg::kResultFalse; }
		send_edit_to_client(ez::main, d()->app, d()->dev_id, id, std::nullopt, scuff::events::type::param_gesture_begin);
		return Steinberg::kResultOk;
	}
	Steinberg::tresult PLUGIN_API performEdit(sv::ParamID id, sv::ParamValue value) override {
		if (!usable(fn::perform_edit)) { return Steinberg::kResultFalse; }
		value = unit(value);
		const auto dev = find(ez::main, *d()->app, d()->dev_id);
		if (dev && is_active(ez::main, *dev)) {
			send_to_processor(ez::main, d(), id, value);
		}
		else {
			d()->pending_for_processor[id] = value;
		}
		if (d()->edited_during_load) {
			d()->edited_during_load->insert(id);
		}
		d()->sbox_service->dirty_marker++;
		send_edit_to_client(ez::main, d()->app, d()->dev_id, id, value, scuff::events::type::param_value);
		return Steinberg::kResultOk;
	}
	Steinberg::tresult PLUGIN_API endEdit(sv::ParamID id) override {
		if (!usable(fn::end_edit)) { return Steinberg::kResultFalse; }
		send_edit_to_client(ez::main, d()->app, d()->dev_id, id, std::nullopt, scuff::events::type::param_gesture_end);
		return Steinberg::kResultOk;
	}
	Steinberg::tresult PLUGIN_API restartComponent(Steinberg::int32 flags) override {
		if (!usable(fn::restart_component)) { return Steinberg::kResultFalse; }
		// It's done on the main thread's next frame (see vst3::update), not here, where the plugin is in the middle of
		// something (it may well be inside a call from the host.)
		d()->restart_flags.fetch_or(flags);
		return Steinberg::kResultOk;
	}
	Steinberg::tresult PLUGIN_API setDirty(Steinberg::TBool state) override {
		if (!usable(fn::set_dirty)) { return Steinberg::kResultFalse; }
		if (state) { d()->sbox_service->dirty_marker++; }
		return Steinberg::kResultOk;
	}
	Steinberg::tresult PLUGIN_API requestOpenEditor(Steinberg::FIDString) override { return Steinberg::kNotImplemented; }
	Steinberg::tresult PLUGIN_API startGroupEdit() override                       { return Steinberg::kResultOk; }
	Steinberg::tresult PLUGIN_API finishGroupEdit() override                      { return Steinberg::kResultOk; }
private:
	// Only on the main thread (once usable has said so), where nothing else changes it.
	[[nodiscard]] auto d() const -> device_service_data* { return data_.load(std::memory_order_relaxed); }
	enum class fn { begin_edit, perform_edit, end_edit, restart_component, set_dirty };
	// Whether the call can be acted on: the device is still there, and it's the main thread.
	auto usable(fn f) -> bool {
		const auto data = data_.load();
		if (!data) {
			return false;
		}
		if (data->app->main_thread_id == std::this_thread::get_id()) {
			return true;
		}
		const auto bit = 1u << uint32_t(f);
		if (!(reported_.fetch_or(bit) & bit)) {
			static constexpr const char* names[] = {"beginEdit", "performEdit", "endEdit", "restartComponent", "setDirty"};
			std::array<char, 256> text;
			const auto end = std::format_to_n(text.data(), text.size() - 1, "Device {} called IComponentHandler::{} from a thread other than the UI thread. The call was ignored.", data->dev_id.value, names[uint32_t(f)]).out;
			*end = '\0';
			sbox::log(ez::safe, data->app, data->sbox_service.get(), log_severity::warning, text.data());
		}
		return false;
	}
	// Atomic because a plugin which calls from the wrong thread reads it there (see usable), while the main thread may be
	// detaching it. The calls which act on it only do so on the main thread.
	std::atomic<device_service_data*> data_;
	std::atomic<uint32_t> reported_ = 0;
};

// The editor's frame /////////////////////////////////////////////////////////////////////////////////////////////

// What the editor is in: the host's side of it. The editor asks it for a new size (resizeView.) A platform can give it
// more (see os::make_vst3_frame_ext): on Linux, it's also the editor's run loop.
class plug_frame : public Steinberg::U::Implements<Steinberg::U::Directly<Steinberg::IPlugFrame>> {
public:
	plug_frame(device_service_data* data, Steinberg::IPlugView* view)
		: data_{data}, view_{view}, ext_{os::make_vst3_frame_ext(data->sbox_service.get(), this)} {}
	Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override {
		const auto result = Steinberg::U::Implements<Steinberg::U::Directly<Steinberg::IPlugFrame>>::queryInterface(iid, obj);
		if (result == Steinberg::kResultOk || !ext_) {
			return result;
		}
		return ext_->query_interface(iid, obj);
	}
	// The editor is being closed. A call after this is ignored.
	auto detach() -> void {
		if (ext_) {
			ext_->detach();
		}
		data_ = nullptr;
		view_ = nullptr;
	}
	Steinberg::tresult PLUGIN_API resizeView(Steinberg::IPlugView* view, Steinberg::ViewRect* new_size) override {
		if (!data_ || !view || view != view_ || !new_size) { return Steinberg::kInvalidArgument; }
		const auto width  = new_size->getWidth();
		const auto height = new_size->getHeight();
		if (width <= 0 || height <= 0) { return Steinberg::kInvalidArgument; }
		// The window is resized on the main loop's next frame. The editor has to be told its new size in this call,
		// though, if it's different (see iplugview.h.)
		data_->sbox_service->scheduled_window_resize = window_size_u32{uint32_t(width), uint32_t(height)};
		Steinberg::ViewRect current;
		if (view->getSize(&current) != Steinberg::kResultOk || current.getWidth() != width || current.getHeight() != height) {
			auto rect = Steinberg::ViewRect{0, 0, width, height};
			view->onSize(&rect);
		}
		return Steinberg::kResultTrue;
	}
private:
	device_service_data* data_;
	Steinberg::IPlugView* view_;
	std::unique_ptr<os::vst3_frame_ext> ext_;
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
	const auto get_name = [component](sv::BusDirection dir, Steinberg::int32 index) -> std::string {
		sv::BusInfo info{};
		if (component->getBusInfo(sv::kEvent, dir, index, info) != Steinberg::kResultOk) {
			return {};
		}
		// The plugin might not have terminated it.
		info.name[127] = 0;
		return sv::StringConvert::convert(info.name, 128);
	};
	const auto audio_in_count  = std::clamp<Steinberg::int32>(component->getBusCount(sv::kAudio, sv::kInput), 0, MAX_PLUGIN_AUDIO_PORTS);
	const auto audio_out_count = std::clamp<Steinberg::int32>(component->getBusCount(sv::kAudio, sv::kOutput), 0, MAX_PLUGIN_AUDIO_PORTS);
	for (Steinberg::int32 i = 0; i < audio_in_count; i++)  { out.audio_inputs.push_back(get_channels(sv::kInput, i)); }
	for (Steinberg::int32 i = 0; i < audio_out_count; i++) { out.audio_outputs.push_back(get_channels(sv::kOutput, i)); }
	out.event_input_count  = std::max(0, component->getBusCount(sv::kEvent, sv::kInput));
	out.event_output_count = std::max(0, component->getBusCount(sv::kEvent, sv::kOutput));
	for (Steinberg::int32 i = 0; i < std::min<Steinberg::int32>(out.event_input_count, MAX_NOTE_PORTS); i++) {
		out.event_inputs.push_back(get_name(sv::kInput, i));
		out.input_dialects.push_back(VST3_NOTE_DIALECTS);
	}
	for (Steinberg::int32 i = 0; i < std::min<Steinberg::int32>(out.event_output_count, MAX_NOTE_PORTS); i++) {
		out.event_outputs.push_back(get_name(sv::kOutput, i));
	}
	return out;
}

[[nodiscard]] static
// The arrangement of a bus with this many channels, if there's one which goes without saying.
auto speaker_arrangement_for(uint32_t channels) -> std::optional<sv::SpeakerArrangement> {
	if (channels == 1) { return sv::SpeakerArr::kMono; }
	if (channels == 2) { return sv::SpeakerArr::kStereo; }
	return std::nullopt;
}

static
// The host proposes the arrangement it wants before the plugin is first activated (setBusArrangements), so that, say, a
// plugin whose buses are mono until it's told otherwise doesn't play on the left channel only. Every audio bus is
// proposed the group's channel count, if that's mono or stereo (there's no one arrangement for more channels than that,
// so the plugin is left as it is then.) A plugin which won't have that for every bus is asked about its main buses only
// (the first each way), and one which won't have that either keeps what it has (or what it chose instead.) Only while the
// plugin is inactive, and only when it's made: a plugin which changes its buses later (kIoChanged) has chosen to.
auto propose_bus_arrangements(ez::main_t, sv::IComponent* component, sv::IAudioProcessor* processor, uint32_t channel_count) -> void {
	const auto wanted = speaker_arrangement_for(channel_count);
	if (!wanted) {
		return;
	}
	const auto ins  = std::max(0, component->getBusCount(sv::kAudio, sv::kInput));
	const auto outs = std::max(0, component->getBusCount(sv::kAudio, sv::kOutput));
	auto in_arrs    = std::vector<sv::SpeakerArrangement>(size_t(ins));
	auto out_arrs   = std::vector<sv::SpeakerArrangement>(size_t(outs));
	const auto read_current = [&] {
		auto all_wanted = true;
		for (Steinberg::int32 i = 0; i < ins; i++) {
			if (processor->getBusArrangement(sv::kInput, i, in_arrs[size_t(i)]) != Steinberg::kResultOk) { in_arrs[size_t(i)] = sv::SpeakerArr::kEmpty; }
			all_wanted = all_wanted && in_arrs[size_t(i)] == *wanted;
		}
		for (Steinberg::int32 i = 0; i < outs; i++) {
			if (processor->getBusArrangement(sv::kOutput, i, out_arrs[size_t(i)]) != Steinberg::kResultOk) { out_arrs[size_t(i)] = sv::SpeakerArr::kEmpty; }
			all_wanted = all_wanted && out_arrs[size_t(i)] == *wanted;
		}
		return all_wanted;
	};
	if (ins + outs == 0 || read_current()) {
		return;
	}
	const auto propose = [&] {
		return processor->setBusArrangements(in_arrs.data(), ins, out_arrs.data(), outs) == Steinberg::kResultTrue;
	};
	std::ranges::fill(in_arrs, *wanted);
	std::ranges::fill(out_arrs, *wanted);
	if (propose()) {
		return;
	}
	// The plugin may have changed some of its buses to what it could do instead, so it's asked again from there.
	std::ignore = read_current();
	if (ins > 0)  { in_arrs[0]  = *wanted; }
	if (outs > 0) { out_arrs[0] = *wanted; }
	std::ignore = propose();
}

// Every bus is used. (The host has to give the plugin buffers for every bus anyway, active or not, and an inactive one
// would only mean the plugin's input is ignored.) Only while the plugin is inactive.
static
auto activate_buses(ez::main_t, sv::IComponent* component, const bus_info& buses) -> void {
	for (size_t i = 0; i < buses.audio_inputs.size(); i++)  { component->activateBus(sv::kAudio, sv::kInput, Steinberg::int32(i), true); }
	for (size_t i = 0; i < buses.audio_outputs.size(); i++) { component->activateBus(sv::kAudio, sv::kOutput, Steinberg::int32(i), true); }
	for (int32_t i = 0; i < buses.event_input_count; i++)   { component->activateBus(sv::kEvent, sv::kInput, i, true); }
	for (int32_t i = 0; i < buses.event_output_count; i++)  { component->activateBus(sv::kEvent, sv::kOutput, i, true); }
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

static
// What a device's audio holds which isn't about its buses: the transport the client last sent (a client doesn't have to
// send it every cycle, so it would otherwise be stopped until the next one), and the next note ID. For when the buffers
// are made again (the buses changed, or the plugin was reloaded.) Only while the device is inactive, when the audio
// thread doesn't touch either of them.
auto keep_state_of_audio(ez::main_t, const device_service_audio& from, device_service_audio* to) -> void {
	to->transport        = from.transport;
	to->next_note_id     = from.next_note_id;
	to->note_ids_wrapped = from.note_ids_wrapped;
}

[[nodiscard]] static
// Asks the controller which parameter each MIDI controller is mapped to (see midi_mapping.)
auto retrieve_midi_mapping(ez::main_t, sv::IEditController* controller, const bus_info& buses) -> midi_mapping {
	midi_mapping out;
	const auto mapping = Steinberg::U::cast<sv::IMidiMapping>(controller);
	if (!mapping || buses.event_inputs.empty()) {
		return out;
	}
	out.buses = int32_t(buses.event_inputs.size());
	out.ids.assign(size_t(out.buses) * midi_mapping::CHANNELS * midi_mapping::CONTROLLERS, -1);
	for (int32_t bus = 0; bus < out.buses; bus++) {
		for (int16_t channel = 0; channel < midi_mapping::CHANNELS; channel++) {
			for (int32_t ctrl = 0; ctrl < midi_mapping::CONTROLLERS; ctrl++) {
				sv::ParamID id = 0;
				if (mapping->getMidiControllerAssignment(bus, channel, sv::CtrlNumber(ctrl), id) == Steinberg::kResultTrue) {
					out.ids[(size_t(bus) * midi_mapping::CHANNELS + size_t(channel)) * midi_mapping::CONTROLLERS + size_t(ctrl)] = id;
				}
			}
		}
	}
	return out;
}

[[nodiscard]] static
auto make_device_port_info(ez::main_t, const vst3::device& dev) -> device_port_info {
	scuff::device_port_info info;
	info.audio_input_port_count  = std::min(dev.service.buses->audio_inputs.size(), size_t(MAX_AUDIO_PORTS));
	info.audio_output_port_count = std::min(dev.service.buses->audio_outputs.size(), size_t(MAX_AUDIO_PORTS));
	const auto to_ports = [](const std::vector<std::string>& names) {
		std::vector<scuff::note_port_info> out;
		for (size_t i = 0; i < names.size(); i++) {
			scuff::note_port_info port;
			port.id                 = uint32_t(i);
			port.supported_dialects = VST3_NOTE_DIALECTS;
			port.preferred_dialect  = scuff::note_dialects::clap;
			port.name               = names[i];
			out.push_back(std::move(port));
		}
		return out;
	};
	info.note_inputs  = to_ports(dev.service.buses->event_inputs);
	info.note_outputs = to_ports(dev.service.buses->event_outputs);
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
auto add_param_change(fixed_param_changes* changes, sv::ParamID id, Steinberg::int32 offset, sv::ParamValue value) -> void {
	Steinberg::int32 index = 0;
	if (const auto queue = changes->addParameterData(id, index)) {
		queue->addPoint(offset, value, index);
	}
}

// Notes and MIDI in ///////////////////////////////////////////////////////////////////////////////////////////////

// Returns false if there's no room for it this cycle.
static
auto add_event(device_service_audio* audio, const sv::Event& event) -> bool {
	if (audio->converted_events.size() < audio->converted_events.capacity()) {
		audio->converted_events.push_back(event);
		return true;
	}
	return false;
}

[[nodiscard]] static
auto make_event(Steinberg::int32 offset, int16_t port, sv::Event::EventTypes type) -> sv::Event {
	sv::Event e{};
	e.busIndex     = port;
	e.sampleOffset = offset;
	e.flags        = sv::Event::kIsLive;
	e.type         = Steinberg::uint16(type);
	return e;
}

// Whether an event which may have wildcards (-1) for its port, channel and key is about this note. An event's note ID
// is the client's.
[[nodiscard]] static
auto matches(const active_note& note, int32_t note_id, int16_t port, int16_t channel, int16_t key) -> bool {
	if (note_id != -1) {
		return note.client_id == note_id;
	}
	return (port == -1 || note.port == port) && (channel == -1 || note.channel == channel) && (key == -1 || note.key == key);
}

[[nodiscard]] static
// (Including the notes which ended recently: what the plugin outputs about them still has to be told apart.)
auto is_note_id_in_use(const device_service_audio& audio, int32_t note_id) -> bool {
	if (audio.notes_by_id.complete()) {
		return audio.notes_by_id.find(note_id) != nullptr;
	}
	const auto has_it = [note_id](const active_note& note) { return note.note_id == note_id; };
	return std::ranges::any_of(audio.active_notes, has_it) || audio.ended.find(note_id);
}

[[nodiscard]] static
// A note ID for the plugin to know a note by (see active_note) which none of the notes the host knows of has.
auto make_host_note_id(device_service_audio* audio) -> int32_t {
	const auto advance = [audio] {
		const auto id = audio->next_note_id;
		if (id == std::numeric_limits<int32_t>::max()) {
			audio->next_note_id     = FIRST_HOST_NOTE_ID;
			audio->note_ids_wrapped = true;
		}
		else {
			audio->next_note_id = id + 1;
		}
		return id;
	};
	// An ID which has never been given out can't be in use. (Looking for it would mean going through every note the host
	// knows of, about two thousand once enough notes have ended, for every note.)
	if (!audio->note_ids_wrapped) {
		return advance();
	}
	// (There are fewer active notes than IDs to try, so one of these is free.)
	for (size_t i = 0; i <= audio->active_notes.size() + audio->ended.size(); i++) {
		if (const auto id = advance(); !is_note_id_in_use(*audio, id)) {
			return id;
		}
	}
	return advance();
}

[[nodiscard]] static
// A velocity the plugin can take: 0..1, but not 0, which some plugins take to mean a note off (as MIDI 1.0 does.)
auto note_on_velocity(double velocity) -> float {
	static constexpr auto MIN_VELOCITY = 1.0 / 65535.0; // The smallest MIDI 2.0 velocity.
	if (!(velocity >= MIN_VELOCITY)) { return float(MIN_VELOCITY); } // (NaN too.)
	return float(std::min(velocity, 1.0));
}

static
auto note_on(device_service_audio* audio, Steinberg::int32 offset, const scuff::events::note& e) -> void {
	if (e.port_index < 0 || e.channel < 0 || e.channel > 15 || e.key < 0 || e.key > 127) {
		return;
	}
	// If the host can't keep track of the note, it goes with the client's ID as it is (which might, very rarely, be the
	// same as one of the host's.) One without an ID goes without one, so that its note off (which can only say which
	// note it's for by its port, channel and key) is for the same note.
	const auto tracked = audio->active_notes.size() < audio->active_notes.capacity();
	const auto note_id = tracked ? make_host_note_id(audio) : e.note_id;
	auto ev = make_event(offset, e.port_index, sv::Event::kNoteOnEvent);
	ev.noteOn.channel  = e.channel;
	ev.noteOn.pitch    = e.key;
	ev.noteOn.tuning   = 0.0f;
	ev.noteOn.velocity = note_on_velocity(e.velocity);
	ev.noteOn.length   = 0;
	ev.noteOn.noteId   = note_id;
	// A note which there's no room for this cycle never reaches the plugin, so the host doesn't hold it either.
	if (add_event(audio, ev) && tracked) {
		audio->active_notes.push_back({e.port_index, e.channel, e.key, note_id, e.note_id});
		audio->notes_by_id.add(audio->active_notes.back());
	}
}

// A note off (or choke) goes to every note it's about: VST3 has no wildcards, so one with any is a note off for each of
// the notes the host knows of which it matches. A note is only forgotten once its note off has gone, so if there isn't
// room for them all this cycle, the rest are still known of (and a panic gets them next time.) Returns false if any
// were left.
static
auto note_off(device_service_audio* audio, Steinberg::int32 offset, int32_t note_id, int16_t port, int16_t channel, int16_t key, double velocity) -> bool {
	auto& notes = audio->active_notes;
	auto found  = false;
	for (size_t i = 0; i < notes.size();) {
		if (!matches(notes[i], note_id, port, channel, key)) {
			i++;
			continue;
		}
		found = true;
		auto ev = make_event(offset, notes[i].port, sv::Event::kNoteOffEvent);
		ev.noteOff.channel  = notes[i].channel;
		ev.noteOff.pitch    = notes[i].key;
		ev.noteOff.velocity = float(unit(velocity));
		ev.noteOff.noteId   = notes[i].note_id;
		ev.noteOff.tuning   = 0.0f;
		if (!add_event(audio, ev)) {
			return false;
		}
		if (const auto forgotten = audio->ended.push(notes[i])) {
			audio->notes_by_id.remove(forgotten->note_id);
		}
		notes.erase(notes.begin() + std::ptrdiff_t(i));
	}
	// A note the host didn't start (or has forgotten), which says exactly which it is, still gets its note off.
	if (!found && port >= 0 && channel >= 0 && channel <= 15 && key >= 0 && key <= 127) {
		auto ev = make_event(offset, port, sv::Event::kNoteOffEvent);
		ev.noteOff.channel  = channel;
		ev.noteOff.pitch    = key;
		ev.noteOff.velocity = float(unit(velocity));
		ev.noteOff.noteId   = note_id;
		return add_event(audio, ev);
	}
	return true;
}

// VST3's note expression types (ivstnoteexpression.h), and how a value of scuff's (CLAP's) is made into one of VST3's.
// Pressure isn't a note expression in VST3, it's an event of its own (kPolyPressureEvent.)
[[nodiscard]] static
auto to_vst3_expression(scuff::events::note_expression_id id, double value) -> std::optional<std::pair<sv::NoteExpressionTypeID, double>> {
	using eid = scuff::events::note_expression_id;
	switch (id) {
		// CLAP's volume is a gain, 0..4. VST3's is normalized: plain = 20 * log(4 * norm), so norm = gain / 4.
		case eid::volume:     { return std::pair{sv::NoteExpressionTypeID(sv::kVolumeTypeID), std::clamp(value / 4.0, 0.0, 1.0)}; }
		case eid::pan:        { return std::pair{sv::NoteExpressionTypeID(sv::kPanTypeID), std::clamp(value, 0.0, 1.0)}; }
		// CLAP's tuning is in semitones, -120..120. VST3's is normalized, with 0.5 meaning none, over 240 semitones.
		case eid::tuning:     { return std::pair{sv::NoteExpressionTypeID(sv::kTuningTypeID), std::clamp(0.5 + value / 240.0, 0.0, 1.0)}; }
		// VST3 gives these no fixed range (it's the plugin's), so CLAP's 0..1 goes as it is.
		case eid::vibrato:    { return std::pair{sv::NoteExpressionTypeID(sv::kVibratoTypeID), std::clamp(value, 0.0, 1.0)}; }
		case eid::expression: { return std::pair{sv::NoteExpressionTypeID(sv::kExpressionTypeID), std::clamp(value, 0.0, 1.0)}; }
		case eid::brightness: { return std::pair{sv::NoteExpressionTypeID(sv::kBrightnessTypeID), std::clamp(value, 0.0, 1.0)}; }
		default:              { return std::nullopt; }
	}
}

// An expression goes to every note it's about (see note_off.) VST3 addresses a note's expressions by its note ID only.
static
auto note_expression(device_service_audio* audio, Steinberg::int32 offset, const scuff::events::note_expression& e) -> void {
	const auto value = std::isfinite(e.value) ? e.value : 0.0;
	for (const auto& note : audio->active_notes) {
		if (!matches(note, e.note_id, e.port_index, e.channel, e.key)) {
			continue;
		}
		if (e.id == scuff::events::note_expression_id::pressure) {
			auto ev = make_event(offset, note.port, sv::Event::kPolyPressureEvent);
			ev.polyPressure.channel  = note.channel;
			ev.polyPressure.pitch    = note.key;
			ev.polyPressure.pressure = float(std::clamp(value, 0.0, 1.0));
			ev.polyPressure.noteId   = note.note_id;
			add_event(audio, ev);
			continue;
		}
		const auto converted = to_vst3_expression(e.id, value);
		if (!converted) {
			return;
		}
		auto ev = make_event(offset, note.port, sv::Event::kNoteExpressionValueEvent);
		ev.noteExpressionValue.typeId = converted->first;
		ev.noteExpressionValue.noteId = note.note_id;
		ev.noteExpressionValue.value  = converted->second;
		add_event(audio, ev);
	}
}

static
auto note(device_service_audio* audio, Steinberg::int32 offset, const scuff::events::note& e) -> void {
	switch (e.header.event_type) {
		case scuff::events::type::note_on:    { note_on(audio, offset, e); return; }
		case scuff::events::type::note_off:   { std::ignore = note_off(audio, offset, e.note_id, e.port_index, e.channel, e.key, e.velocity); return; }
		case scuff::events::type::note_choke: { std::ignore = note_off(audio, offset, e.note_id, e.port_index, e.channel, e.key, 0.0); return; }
		default:                              { return; }
	}
}

// The MIDI channel mode messages which end every note on the channel: All Sound Off (CC 120), All Notes Off (123), and
// Omni Off, Omni On, Mono On and Poly On (124-127), which imply All Notes Off. They aren't events in VST3, and plugins
// hardly ever map them to parameters (IMidiMapping), because it's the host's job to end the notes, so the host does.
// (They still go to the controller's mapping afterwards, like any other controller, for a plugin which did map one.
// Reset All Controllers, 121, and Local Control, 122, don't end notes: they only go to the mapping.)
[[nodiscard]] static
auto is_all_notes_off(int32_t controller) -> bool {
	return controller == 120 || (controller >= 123 && controller <= 127);
}

static
// Ends every note the host knows of on the port and channel (see note_off.) If there are more than there's room for
// this cycle, the rest are left playing: the client can send it again, or a panic.
auto all_notes_off(device_service_audio* audio, Steinberg::int32 offset, int16_t port, int16_t channel) -> void {
	std::ignore = note_off(audio, offset, -1, port, channel, -1, 0.0);
}

// A MIDI controller (or pitch bend, channel pressure or program change) goes to the parameter it's mapped to, if it's
// mapped to one. The controller is told too.
static
auto midi_controller(const sbox::device& dev, const vst3::device& vst3_dev, device_service_audio* audio, Steinberg::int32 offset, int32_t port, int32_t channel, int32_t controller, double value) -> void {
	const auto id = vst3_dev.midi_map->find(port, channel, controller);
	if (!id) {
		return;
	}
	add_param_change(&audio->input_params, *id, offset, value);
	send_to_controller(ez::audio, vst3_dev.service.data.get(), *id, value);
	dev.service->dirty_marker++;
}

static
auto midi(const sbox::device& dev, const vst3::device& vst3_dev, device_service_audio* audio, Steinberg::int32 offset, const scuff::events::midi& e) -> void {
	const auto status  = int32_t(e.data[0] & 0xF0);
	const auto channel = int32_t(e.data[0] & 0x0F);
	const auto data1   = int32_t(e.data[1] & 0x7F);
	const auto data2   = int32_t(e.data[2] & 0x7F);
	switch (status) {
		case 0x80: case 0x90: case 0xA0: {
			// Note on, note off and polyphonic key pressure are events in VST3. They go the same way as scuff's own.
			const auto converted = note_routing::detail::midi1_to_note(e);
			if (!converted) { return; }
			if (const auto n = std::get_if<scuff::events::note>(&*converted))            { note(audio, offset, *n); }
			if (const auto x = std::get_if<scuff::events::note_expression>(&*converted)) { note_expression(audio, offset, *x); }
			return;
		}
		case 0xB0: {
			if (is_all_notes_off(data1)) {
				all_notes_off(audio, offset, int16_t(e.port_index), int16_t(channel));
			}
			midi_controller(dev, vst3_dev, audio, offset, e.port_index, channel, data1, double(data2) / 127.0);
			return;
		}
		case 0xD0: { midi_controller(dev, vst3_dev, audio, offset, e.port_index, channel, sv::kAfterTouch, double(data1) / 127.0); return; }
		case 0xE0: { midi_controller(dev, vst3_dev, audio, offset, e.port_index, channel, sv::kPitchBend, double(data1 | (data2 << 7)) / 16383.0); return; }
		case 0xC0: {
			// The program is a step of the parameter it's mapped to.
			const auto id = vst3_dev.midi_map->find(e.port_index, channel, sv::kCtrlProgramChange);
			if (!id) { return; }
			const auto index = dev.param_index.find(*id);
			const auto steps = index ? dev.param_info[*index].step_count : 0u;
			const auto value = steps > 0 ? double(std::min<uint32_t>(uint32_t(data1), steps)) / double(steps) : double(data1) / 127.0;
			midi_controller(dev, vst3_dev, audio, offset, e.port_index, channel, sv::kCtrlProgramChange, value);
			return;
		}
		default: {
			return;
		}
	}
}

static
// A MIDI 2.0 message. One which wraps a MIDI 1.0 channel voice message (UMP message type 2) goes as that. A MIDI 2.0
// channel voice message (type 4) goes the same way, with its higher resolution values. Nothing else means anything to a
// VST3 plugin.
auto midi2(const sbox::device& dev, const vst3::device& vst3_dev, device_service_audio* audio, Steinberg::int32 offset, const scuff::events::midi2& e) -> void {
	const auto message_type = e.data[0] >> 28;
	if (message_type == 0x2) {
		if (const auto m = note_routing::detail::midi2_to_midi1(e)) {
			midi(dev, vst3_dev, audio, offset, *m);
		}
		return;
	}
	if (message_type != 0x4) {
		return;
	}
	const auto status   = int32_t((e.data[0] >> 20) & 0xF);
	const auto channel  = int16_t((e.data[0] >> 16) & 0xF);
	const auto index    = int32_t((e.data[0] >> 8) & 0x7F); // The key, or the controller.
	const auto value32  = double(e.data[1]) / 4294967295.0;
	switch (status) {
		case 0x9: case 0x8: case 0xA: {
			// Note on, note off and polyphonic key pressure go the same way as scuff's own note events.
			const auto converted = note_routing::detail::midi2_to_note(e);
			if (!converted) { return; }
			if (const auto n = std::get_if<scuff::events::note>(&*converted))            { note(audio, offset, *n); }
			if (const auto x = std::get_if<scuff::events::note_expression>(&*converted)) { note_expression(audio, offset, *x); }
			return;
		}
		case 0xB: {
			if (is_all_notes_off(index)) {
				all_notes_off(audio, offset, int16_t(e.port_index), channel);
			}
			midi_controller(dev, vst3_dev, audio, offset, e.port_index, channel, index, value32);
			return;
		}
		case 0xD: { midi_controller(dev, vst3_dev, audio, offset, e.port_index, channel, sv::kAfterTouch, value32); return; }
		case 0xE: { midi_controller(dev, vst3_dev, audio, offset, e.port_index, channel, sv::kPitchBend, value32); return; }
		case 0xC: {
			// The program is in the second word. It's a step of the parameter it's mapped to.
			const auto program = int32_t((e.data[1] >> 24) & 0x7F);
			const auto id      = vst3_dev.midi_map->find(e.port_index, channel, sv::kCtrlProgramChange);
			if (!id) { return; }
			const auto param = dev.param_index.find(*id);
			const auto steps = param ? dev.param_info[*param].step_count : 0u;
			const auto value = steps > 0 ? double(std::min<uint32_t>(uint32_t(program), steps)) / double(steps) : double(program) / 127.0;
			midi_controller(dev, vst3_dev, audio, offset, e.port_index, channel, sv::kCtrlProgramChange, value);
			return;
		}
		default: {
			return;
		}
	}
}

static
// `bytes` has to last until the plugin has processed the event.
auto sysex(device_service_audio* audio, Steinberg::int32 offset, uint16_t port, const uint8_t* bytes, uint32_t size) -> void {
	if (size == 0 || size > scuff::events::MAX_SYSEX_SIZE) {
		return;
	}
	auto ev = make_event(offset, int16_t(port), sv::Event::kDataEvent);
	ev.data.type  = sv::DataEvent::kMidiSysEx;
	ev.data.size  = size;
	ev.data.bytes = bytes;
	add_event(audio, ev);
}

static
// The host's events for this cycle: the parameter changes go into the processor's input parameter changes, along with the
// ones which came from the main thread (the controller's edits, and those made while the device was inactive), and the
// notes and MIDI become VST3 events. The controller is told about the parameter changes from the shared memory.
// `epoch` is the client's cycle (see app::audio_epoch.)
auto prepare_inputs(ez::audio_t, const sbox::device& dev, const vst3::device& vst3_dev, device_service_audio* audio, uint64_t epoch) -> void {
	auto& data = *vst3_dev.service.data;
	audio->input_params.clear();
	audio->input_events.clear();
	audio->converted_events.clear();
	param_change change;
	const auto generation = data.load_generation.load(std::memory_order_relaxed);
	for (size_t n = 0; n < MAX_CHANGES_FROM_MAIN && data.to_processor.try_dequeue(change); n++) {
		// A change from before the latest state was loaded would undo part of the state.
		if (change.generation == generation) {
			add_param_change(&audio->input_params, change.id, 0, change.value);
		}
	}
	// The plugin was asked to stop every note (panic.) VST3 has no reset, so it's given a note off for each one the host
	// knows of. If there are more than there's room for this cycle, the rest go next cycle.
	if (is_flag_set(*data.atomic_flags, device_atomic_flags::schedule_panic)) {
		unset_flags(data.atomic_flags, device_atomic_flags::schedule_panic);
		if (!note_off(audio, 0, -1, -1, -1, -1, 0.0)) {
			set_flags(data.atomic_flags, device_atomic_flags::schedule_panic);
		}
	}
	auto& source = audio->shm_input_events;
	read_shm_events_in(dev, &source);
	dev.service->shm.data->events_in.clear();
	const auto frames   = audio->process.numSamples;
	const auto& ports   = vst3_dev.service.buses->input_dialects;
	for (const auto& event : source) {
		// Events come from the client, through the shared memory, so they aren't trusted. One which doesn't make sense is
		// dropped. An event which is timed after the end of the vector would never be seen by the plugin.
		const auto time   = std::visit([](const auto& e) { return e.header.time; }, event);
		const auto offset = Steinberg::int32(std::min<uint32_t>(time, frames > 0 ? uint32_t(frames - 1) : 0u));
		if (const auto pv = std::get_if<scuff::events::param_value>(&event)) {
			if (pv->param >= dev.param_info.size()) {
				continue;
			}
			const auto& info = dev.param_info[pv->param];
			const auto id    = sv::ParamID(info.id.value);
			const auto value = to_normalized(info, pv->value);
			add_param_change(&audio->input_params, id, offset, value);
			send_to_controller(ez::audio, &data, id, value);
			dev.service->dirty_marker++;
			continue;
		}
		if (const auto t = std::get_if<scuff::events::transport>(&event)) {
			// A VST3 plugin is told about the transport once a cycle (ProcessContext), not at a time within it, so the
			// last one of the cycle is the one it gets.
			audio->transport = sbox::transport::last_event{*t, epoch, uint32_t(offset)};
			continue;
		}
		if (!note_routing::is_note_event(event)) {
			continue; // (Parameter modulation and gestures have no VST3 equivalent.)
		}
		// A note or MIDI event goes to one of the plugin's event buses (or is dropped if it doesn't have that one.)
		const auto routed = note_routing::route({ports.data(), ports.size()}, event);
		if (!routed) {
			continue;
		}
		if (const auto n = std::get_if<scuff::events::note>(&*routed))            { note(audio, offset, *n); continue; }
		if (const auto x = std::get_if<scuff::events::note_expression>(&*routed)) { note_expression(audio, offset, *x); continue; }
		if (const auto m = std::get_if<scuff::events::midi>(&*routed))            { midi(dev, vst3_dev, audio, offset, *m); continue; }
		if (const auto m = std::get_if<scuff::events::midi2>(&*routed))           { midi2(dev, vst3_dev, audio, offset, *m); continue; }
		// The bytes of a sysex event have to be somewhere which lasts until the plugin has processed it. The routed
		// copy isn't, but the original (in shm_input_events) is.
		if (const auto s = std::get_if<scuff::events::midi_sysex>(&event); s && std::holds_alternative<scuff::events::midi_sysex>(*routed)) {
			sysex(audio, offset, s->port_index, s->buffer, s->size);
			continue;
		}
	}
	// Plugins expect events in order.
	std::stable_sort(audio->converted_events.begin(), audio->converted_events.end(), [](const sv::Event& a, const sv::Event& b) { return a.sampleOffset < b.sampleOffset; });
	for (auto& e : audio->converted_events) {
		audio->input_events.addEvent(e);
	}
}

// Notes and MIDI out //////////////////////////////////////////////////////////////////////////////////////////////

[[nodiscard]] static
auto from_vst3_expression(sv::NoteExpressionTypeID type, double value) -> std::optional<std::pair<scuff::events::note_expression_id, double>> {
	using eid = scuff::events::note_expression_id;
	switch (type) {
		case sv::kVolumeTypeID:     { return std::pair{eid::volume, value * 4.0}; }
		case sv::kPanTypeID:        { return std::pair{eid::pan, value}; }
		case sv::kTuningTypeID:     { return std::pair{eid::tuning, (value - 0.5) * 240.0}; }
		case sv::kVibratoTypeID:    { return std::pair{eid::vibrato, value}; }
		case sv::kExpressionTypeID: { return std::pair{eid::expression, value}; }
		case sv::kBrightnessTypeID: { return std::pair{eid::brightness, value}; }
		default:                    { return std::nullopt; }
	}
}

[[nodiscard]] static
// The note which the host gave this ID to (see active_note), if it did. It may have ended (see ended_notes.)
auto find_note(const device_service_audio& audio, int32_t note_id) -> const active_note* {
	// The host's IDs are never below FIRST_HOST_NOTE_ID, so the IDs a plugin gives its own notes (usually small ones)
	// don't have to be looked for. Nor do the ones the host hasn't given out yet.
	if (note_id < FIRST_HOST_NOTE_ID || (!audio.note_ids_wrapped && note_id >= audio.next_note_id)) {
		return nullptr;
	}
	if (audio.notes_by_id.complete()) {
		return audio.notes_by_id.find(note_id);
	}
	// (Rarely: see note_index.)
	if (const auto note = audio.notes_by_id.find(note_id)) {
		return note;
	}
	const auto is_it = [note_id](const active_note& note) { return note.note_id == note_id; };
	if (const auto it = std::ranges::find_if(audio.active_notes, is_it); it != audio.active_notes.end()) {
		return &*it;
	}
	return audio.ended.find(note_id);
}

[[nodiscard]] static
// The event the plugin output, as one of scuff's. Nothing if there's no such thing.
// An event about a note the host started has the client's ID for it instead of the host's (see active_note), or no ID if
// the client didn't give it one, and is then addressed by the note's port, channel and key. That holds for a while after
// the note has ended (see ended_notes), for a plugin which outputs something about it later. The IDs of notes the plugin
// starts itself go to the client as they are, unless the plugin gives one an ID which the host gave a note it still
// knows of: the plugin knows the note by that ID, so the host can't tell the two apart, and takes it to be the host's.
// (The host's IDs start at FIRST_HOST_NOTE_ID, out of the way of the small ones plugins usually use.)
auto from_vst3(const device_service_audio& audio, const sv::Event& e) -> std::optional<scuff::event> {
	using t = scuff::events::type;
	const auto header = [&e](t type) { return scuff::events::header{uint32_t(std::max(0, e.sampleOffset)), type, 0}; };
	const auto port   = int16_t(e.busIndex);
	switch (e.type) {
		case sv::Event::kNoteOnEvent:
		case sv::Event::kNoteOffEvent: {
			const auto on = e.type == sv::Event::kNoteOnEvent;
			scuff::events::note out{};
			out.header     = header(on ? t::note_on : t::note_off);
			out.note_id    = on ? e.noteOn.noteId : e.noteOff.noteId;
			out.port_index = port;
			out.channel    = on ? e.noteOn.channel : e.noteOff.channel;
			out.key        = on ? e.noteOn.pitch : e.noteOff.pitch;
			out.velocity   = on ? e.noteOn.velocity : e.noteOff.velocity;
			if (const auto note = find_note(audio, out.note_id)) {
				out.note_id = note->client_id;
			}
			return out;
		}
		case sv::Event::kPolyPressureEvent: {
			scuff::events::note_expression out{};
			out.header     = header(t::note_expression);
			out.id         = scuff::events::note_expression_id::pressure;
			out.note_id    = e.polyPressure.noteId;
			out.port_index = port;
			out.channel    = e.polyPressure.channel;
			out.key        = e.polyPressure.pitch;
			out.value      = e.polyPressure.pressure;
			if (const auto note = find_note(audio, out.note_id)) {
				out.note_id = note->client_id;
			}
			return out;
		}
		case sv::Event::kNoteExpressionValueEvent: {
			const auto converted = from_vst3_expression(e.noteExpressionValue.typeId, e.noteExpressionValue.value);
			if (!converted) {
				return std::nullopt;
			}
			// Addressed by note ID only, as VST3 does it.
			scuff::events::note_expression out{};
			out.header     = header(t::note_expression);
			out.id         = converted->first;
			out.note_id    = e.noteExpressionValue.noteId;
			out.port_index = port;
			out.channel    = -1;
			out.key        = -1;
			out.value      = converted->second;
			if (const auto note = find_note(audio, out.note_id)) {
				out.note_id = note->client_id;
				if (out.note_id == -1) {
					out.port_index = note->port;
					out.channel    = note->channel;
					out.key        = note->key;
				}
			}
			return out;
		}
		case sv::Event::kDataEvent: {
			// The plugin only keeps the bytes until its next process() call, so they're copied now.
			if (e.data.type != sv::DataEvent::kMidiSysEx || !e.data.bytes || e.data.size == 0 || e.data.size > scuff::events::MAX_SYSEX_SIZE) {
				return std::nullopt;
			}
			scuff::events::midi_sysex out{};
			out.header     = header(t::midi_sysex);
			out.port_index = uint16_t(std::max<int16_t>(port, 0));
			out.size       = e.data.size;
			std::copy_n(e.data.bytes, e.data.size, out.buffer);
			return out;
		}
		case sv::Event::kLegacyMIDICCOutEvent: {
			const auto& cc      = e.midiCCOut;
			const auto channel  = uint8_t(cc.channel & 0x0F);
			scuff::events::midi out{};
			out.header     = header(t::midi);
			out.port_index = uint16_t(std::max<int16_t>(port, 0));
			if (cc.controlNumber < 128) {
				out.data[0] = uint8_t(0xB0 | channel);
				out.data[1] = uint8_t(cc.controlNumber);
				out.data[2] = uint8_t(cc.value & 0x7F);
			}
			else if (cc.controlNumber == sv::kAfterTouch) {
				out.data[0] = uint8_t(0xD0 | channel);
				out.data[1] = uint8_t(cc.value & 0x7F);
			}
			else if (cc.controlNumber == sv::kPitchBend) {
				out.data[0] = uint8_t(0xE0 | channel);
				out.data[1] = uint8_t(cc.value & 0x7F);
				out.data[2] = uint8_t(cc.value2 & 0x7F);
			}
			else if (cc.controlNumber == sv::kCtrlProgramChange) {
				out.data[0] = uint8_t(0xC0 | channel);
				out.data[1] = uint8_t(cc.value & 0x7F);
			}
			else {
				return std::nullopt;
			}
			return out;
		}
		default: {
			return std::nullopt;
		}
	}
}

// Transport /////////////////////////////////////////////////////////////////////////////////////////////////////////

static
// The ProcessContext for this cycle, which is how a VST3 plugin is told about the transport: what the last transport
// event the client sent said, moved on by the time which has passed since (see transport.hpp.) Before the client has
// sent one, the transport is stopped at the start. `epoch` is the client's cycle (see app::audio_epoch.)
auto make_process_context(ez::audio_t, device_service_audio* audio, uint64_t epoch) -> void {
	auto& c  = audio->context;
	const auto sr = c.sampleRate;
	c.state                = sv::ProcessContext::kContTimeValid;
	c.continousTimeSamples = audio->continuous_time;
	c.projectTimeSamples   = 0;
	if (!audio->transport) {
		return;
	}
	using namespace scuff::events;
	const auto samples   = sbox::transport::samples_since(*audio->transport, epoch, uint32_t(std::max(0, audio->process.numSamples)));
	const auto moved     = sbox::transport::move_on(audio->transport->event, samples, sr);
	const auto& t        = moved.event;
	const auto playing   = (t.flags & transport_flags_is_playing) != 0;
	const auto looping   = (t.flags & transport_flags_is_loop_active) != 0;
	const auto has_tempo = (t.flags & transport_flags_has_tempo) != 0 && std::isfinite(t.tempo) && t.tempo > 0.0;
	const auto has_beats = (t.flags & transport_flags_has_beats_timeline) != 0;
	const auto has_tsig  = (t.flags & transport_flags_has_time_signature) != 0 && t.tsig_num > 0 && t.tsig_denom > 0;
	const auto beats     = [](beattime b) { return double(b) / double(BEATTIME_FACTOR); };
	if (playing)                                { c.state |= sv::ProcessContext::kPlaying; }
	if (t.flags & transport_flags_is_recording) { c.state |= sv::ProcessContext::kRecording; }
	if (looping)                                { c.state |= sv::ProcessContext::kCycleActive; }
	if (has_tempo) {
		c.state |= sv::ProcessContext::kTempoValid;
		c.tempo  = t.tempo;
	}
	if (has_tsig) {
		c.state             |= sv::ProcessContext::kTimeSigValid;
		c.timeSigNumerator   = t.tsig_num;
		c.timeSigDenominator = t.tsig_denom;
	}
	if (has_beats) {
		c.state            |= sv::ProcessContext::kProjectTimeMusicValid | sv::ProcessContext::kBarPositionValid;
		c.projectTimeMusic  = beats(t.song_pos_beats);
		c.barPositionMusic  = beats(t.bar_start);
		if (looping) {
			c.state          |= sv::ProcessContext::kCycleValid;
			c.cycleStartMusic = beats(t.loop_start_beats);
			c.cycleEndMusic   = beats(t.loop_end_beats);
		}
	}
	// The position in samples is always given (VST3 has no flag for it.)
	if (std::isfinite(moved.seconds) && std::abs(moved.seconds * sr) < 9.0e18) {
		c.projectTimeSamples = Steinberg::Vst::TSamples(std::llround(moved.seconds * sr));
	}
}

static
// The plugin's output events go to the client, through the shared memory.
auto take_output_events(ez::audio_t, const sbox::device& dev, device_service_audio* audio) -> void {
	auto& events_out = dev.service->shm.data->events_out;
	const auto count = audio->output_events.getEventCount();
	for (Steinberg::int32 i = 0; i < count; i++) {
		sv::Event e{};
		if (audio->output_events.getEvent(i, e) != Steinberg::kResultOk) {
			continue;
		}
		if (const auto converted = from_vst3(*audio, e)) {
			if (!events_out.push_back(*converted)) {
				break;
			}
		}
	}
	audio->output_events.clear();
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
		// Only the last point of the cycle is passed on. The processor's own changes are meters and the like, which the
		// controller and the client only need the latest value of. (The client can't record the processor's automation
		// at a finer grain than a cycle.)
		Steinberg::int32 offset = 0;
		sv::ParamValue value    = 0.0;
		if (queue->getPoint(queue->getPointCount() - 1, offset, value) != Steinberg::kResultOk) {
			continue;
		}
		value = unit(value);
		send_to_controller(ez::audio, &data, id, value);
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
	changes.clear();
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
	zero_outputs_if_scheduled(ez::audio, dev);
	if (!is_flag_set(*data.atomic_flags, device_atomic_flags::processing)) {
		data.processor->setProcessing(true);
		set_flags(data.atomic_flags, device_atomic_flags::processing);
	}
	const auto audio  = vst3_dev.service.audio.get();
	const auto config = shm::get_config(dev.service->shm);
	const auto epoch  = app.audio_epoch.load(std::memory_order_relaxed);
	prepare_inputs(ez::audio, dev, vst3_dev, audio, epoch);
	make_process_context(ez::audio, audio, epoch);
	audio->output_events.clear();
	copy_wide_inputs(ez::audio, config, audio->input_channels);
	const auto result = data.processor->process(audio->process);
	copy_wide_outputs(ez::audio, config, audio->output_channels);
	if (result != Steinberg::kResultOk) {
		// Whatever is in the output buffers isn't audio.
		zero_outputs(ez::audio, dev.service->shm);
	}
	take_output_params(ez::audio, dev, vst3_dev, audio);
	take_output_events(ez::audio, dev, audio);
	audio->continuous_time += audio->process.numSamples;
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

// Gives an inactive device the transport (see msg::in::device_transport.) Returns false for an active one, whose
// audio belongs to the audio thread. (The audio is made again when the buses change, and keeps it, see
// keep_state_of_audio.)
static
auto set_transport(ez::main_t, const sbox::app& app, id::device dev_id, const sbox::transport::last_event& last) -> bool {
	const auto dev = find(ez::main, app, dev_id);
	if (!dev || is_active(ez::main, *dev) || !dev->service.audio) {
		return false;
	}
	dev->service.audio->transport = last;
	return true;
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
	audio.continuous_time     = 0;
	// A plugin which is activated again starts with no notes.
	audio.active_notes.clear();
	audio.ended.clear();
	audio.notes_by_id.clear();
	if (data.component->setActive(true) != Steinberg::kResultOk) {
		return false;
	}
	data.render_mode = mode;
	set_flags(data.atomic_flags, device_atomic_flags::plugin_activated);
	// A panic which was asked for before it was deactivated (and wasn't done) is moot now: it has no notes.
	unset_flags(data.atomic_flags, device_atomic_flags::schedule_panic);
	set_flags(data.atomic_flags, device_atomic_flags::schedule_zero_outputs);
	// The changes which were made while it was inactive.
	for (const auto& [id, value] : data.pending_for_processor) {
		send_to_processor(ez::main, &data, id, value);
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
	auto& d = *vst3_dev.service.data;
	const auto generation = d.load_generation.load(std::memory_order_relaxed);
	param_change change;
	while (d.to_processor.try_dequeue(change)) {
		if (change.generation == generation) {
			d.pending_for_processor[change.id] = change.value;
		}
	}
	// (Later than anything in the queue for the same parameter.)
	for (const auto& [id, value] : d.waiting_for_processor) {
		d.pending_for_processor[id] = value;
	}
	d.waiting_for_processor.clear();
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

enum class load_result {
	loaded,
	rejected, // Nothing was loaded: the plugin is as it was.
	partly,   // The processor (the component) took the state, but the controller didn't: they now disagree.
};

[[nodiscard]] static
// Loads a state (a .vstpreset) into the plugin. The same as the SDK's PresetFile::loadPreset, except that it says how far
// it got: the component's state is loaded first, then the controller is given it (and its own state, if there is one.)
auto load_state(ez::main_t, const device_service_data& data, const std::vector<std::byte>& state) -> load_result {
	if (state.empty()) {
		return load_result::rejected;
	}
	// The stream reads the bytes where they are.
	auto stream = Steinberg::owned(new Steinberg::MemoryStream(const_cast<std::byte*>(state.data()), Steinberg::TSize(state.size())));
	auto file   = sv::PresetFile{stream};
	if (!file.readChunkList() || file.getClassID() != Steinberg::FUID::fromTUID(data.class_id.data())) {
		return load_result::rejected;
	}
	if (!file.restoreComponentState(data.component)) {
		return load_result::rejected;
	}
	if (!file.restoreComponentState(data.controller)) {
		return load_result::partly;
	}
	if (file.contains(sv::kControllerState) && !file.restoreControllerState(data.controller)) {
		return load_result::partly;
	}
	return load_result::loaded;
}

[[nodiscard]] static
// Returns false if the state couldn't be loaded.
auto load(ez::main_t, sbox::app* app, id::device dev_id, const std::vector<std::byte>& state) -> bool {
	const auto dev = app->model.read(ez::main).vst3_devices.at(dev_id);
	auto& data     = *dev.service.data;
	// The parameter changes which are on their way to the processor came before the state, and would undo part of it
	// (and leave the processor and the controller disagreeing.) They're dropped before the state is loaded, not after:
	// the audio thread carries on while the plugin loads it, and would give the processor the ones in its queue.
	auto pending = std::exchange(data.pending_for_processor, {});
	auto waiting = std::exchange(data.waiting_for_processor, {});
	data.load_generation.fetch_add(1, std::memory_order_relaxed);
	// The controller may edit parameters while it loads the state (some do, from setState.) Those edits are later than
	// the changes taken away above.
	data.edited_during_load.emplace();
	struct load_guard { device_service_data* data; ~load_guard() { data->edited_during_load.reset(); } } load_guard{&data};
	const auto result = load_state(ez::main, data, state);
	if (result == load_result::rejected) {
		// The plugin is as it was, so the changes which haven't reached the processor still have to, unless the controller
		// has edited the same parameters since. (Those which were in the audio thread's queue are lost. It's emptied every
		// cycle, so there are rarely any.)
		for (const auto& [id, value] : data.pending_for_processor) {
			pending[id] = value;
		}
		data.pending_for_processor = std::move(pending);
		for (const auto& [id, value] : waiting) {
			if (!data.edited_during_load->contains(id)) {
				send_to_processor(ez::main, &data, id, value);
			}
		}
		return false;
	}
	if (result == load_result::partly) {
		// The processor has the new state and the controller has the old one. The old changes would undo part of the new
		// state in the processor, so they stay dropped. Whatever the controller tells the client from now on is what it
		// has, and the plugin's whole state is autosaved (see op::load), so the client has what the plugin really has.
		discard_changes_for_controller(ez::main, &data);
		app->msgs_out.lock()->push_back(scuff::msg::out::report_warning{std::format("Device {} only partly took the state it was given: its processor did, but its controller didn't.", dev_id.value)});
		return false;
	}
	// The same goes for the controller. (The host's changes which the audio thread passed on while the state was being
	// loaded go too: the processor may have had them before or after the state, so there's no telling which is right.)
	discard_changes_for_controller(ez::main, &data);
	return true;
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
	auto audio      = make_audio(ez::main, dev.service->shm, buses);
	keep_state_of_audio(ez::main, *vst3_dev.service.audio, audio.get());
	const auto map  = retrieve_midi_mapping(ez::main, vst3_dev.service.data->controller, buses);
	app->model.update_publish(ez::main, [dev_id, &buses, &audio, &map](model&& m) {
		auto v = m.vst3_devices.at(dev_id);
		v.service.buses = buses;
		v.service.audio = audio;
		v.midi_map      = map;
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
		// It's reloaded by op::reload, which closes its editor first. Anything else it asked for is moot: the plugin it
		// was asked about is going.
		if (const auto vst3_dev = find(ez::main, *app, dev_id)) {
			vst3_dev->service.data->reload_requested = true;
		}
		return;
	}
	// Whether the kIoChanged branch has just deactivated and activated the device again (which reads its latency again.)
	auto restarted = false;
	if (flags & sv::kIoChanged) {
		// Its buses have changed. It has to be deactivated while they're read again, and then activated again.
		const auto dev        = app->model.read(ez::main).devices.at(dev_id);
		const auto vst3_dev   = app->model.read(ez::main).vst3_devices.at(dev_id);
		const auto was_active = is_active(ez::main, vst3_dev);
		restarted             = was_active;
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
	if ((flags & sv::kLatencyChanged) && !restarted) {
		// The latency is read again when it's activated again (see op::restart, which reports it.) If the kIoChanged
		// branch has just done that, its latency report is already scheduled.
		const auto dev = app->model.read(ez::main).devices.at(dev_id);
		set_flags(&dev.service->atomic_flags, device_atomic_flags::schedule_restart);
	}
	if (flags & (sv::kParamValuesChanged | sv::kParamTitlesChanged)) {
		// The plugin changed its own state (a preset chosen in its own UI, say), and it may not have said so with
		// setDirty (IComponentHandler2 is optional.) If the device weren't marked dirty, it wouldn't be autosaved, and a
		// restart after a crash would bring back the state from before.
		app->model.read(ez::main).devices.at(dev_id).service->dirty_marker++;
	}
	if (flags & sv::kParamTitlesChanged) {
		rescan_params(ez::main, app, dev_id);
	}
	if ((flags & sv::kMidiCCAssignmentChanged) && !(flags & sv::kIoChanged)) {
		// (A rescan of the buses, above, made a new table already.)
		const auto vst3_dev = app->model.read(ez::main).vst3_devices.at(dev_id);
		const auto map      = retrieve_midi_mapping(ez::main, vst3_dev.service.data->controller, *vst3_dev.service.buses);
		app->model.update_publish(ez::main, [dev_id, &map](model&& m) {
			m.vst3_devices = m.vst3_devices.update(dev_id, [&map](vst3::device v) { v.midi_map = map; return v; });
			return m;
		});
	}
	if (flags & sv::kIoTitlesChanged) {
		// The names of the note ports may have changed. (Nothing is done about the audio buses' names, which aren't used.)
		const auto vst3_dev = app->model.read(ez::main).vst3_devices.at(dev_id);
		auto buses          = *vst3_dev.service.buses;
		const auto latest   = retrieve_bus_info(ez::main, vst3_dev.service.data->component);
		for (size_t i = 0; i < std::min(buses.event_inputs.size(), latest.event_inputs.size()); i++)   { buses.event_inputs[i] = latest.event_inputs[i]; }
		for (size_t i = 0; i < std::min(buses.event_outputs.size(), latest.event_outputs.size()); i++) { buses.event_outputs[i] = latest.event_outputs[i]; }
		app->model.update_publish(ez::main, [dev_id, &buses](model&& m) {
			m.vst3_devices = m.vst3_devices.update(dev_id, [&buses](vst3::device v) { v.service.buses = buses; return v; });
			return m;
		});
		app->msgs_out.lock()->push_back(scuff::msg::out::device_port_info{dev_id.value, make_device_port_info(ez::main, *app, dev_id)});
	}
	// kParamValuesChanged: nothing is kept of the values, which are asked for when they're wanted. (The device was marked
	// dirty, above.) The rest (note expressions, key switches, routing...) aren't done yet.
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
		if (const auto t = std::get_if<scuff::events::transport>(&e)) {
			// Kept for when it's active again (a client doesn't have to send the transport every cycle), as it would have
			// been if the device had been processing. The audio thread doesn't touch an inactive device's audio. (Its
			// audio is made again when its buses change, and keeps this, see keep_state_of_audio.)
			if (vst3_dev.service.audio) {
				const auto epoch = app->audio_epoch.load(std::memory_order_relaxed);
				vst3_dev.service.audio->transport = sbox::transport::last_event{*t, epoch, 0};
			}
			continue;
		}
		const auto pv = std::get_if<scuff::events::param_value>(&e);
		if (!pv || pv->param >= dev.param_info.size()) {
			continue;
		}
		const auto& info  = dev.param_info[pv->param];
		const auto id     = sv::ParamID(info.id.value);
		const auto value  = to_normalized(info, pv->value);
		// Kept for the processor first: the controller may change the value itself when it's told (performEdit, e.g. a
		// button which goes back to off by itself), and then that's the latest.
		data.pending_for_processor[id] = value;
		data.controller->setParamNormalized(id, value);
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
	tell_controller(ez::main, &data);
	if (const auto flags = data.restart_flags.exchange(0)) {
		do_restart(ez::main, app, dev.id, flags);
	}
	if (is_active(ez::main, *app, dev.id)) {
		retry_waiting_changes(ez::main, &data);
	}
	else {
		flush_inactive_device_events(ez::main, app, app->model.read(ez::main).devices.at(dev.id), *vst3_dev);
	}
}

// Takes the plugin down: everything it was given is taken back, and everything made of it is let go of, in the order
// the VST3 documentation gives. (The module is let go of separately, after this.)
static
auto teardown(ez::main_t, device_service_data* data) -> void {
	// (The editor is normally closed before the device is destroyed, but it's made sure of here.)
	if (data->view) {
		data->view->removed();
		data->view->setFrame(nullptr);
		data->view = nullptr;
	}
	if (data->frame) {
		data->frame->detach();
		data->frame = nullptr;
	}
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

// Track info ///////////////////////////////////////////////////////////////////////////////////////////////////////

static
// Tells the controller its track's name and colour, if it wants to know (IInfoListener.)
auto track_info_changed(ez::main_t, sbox::app* app, id::device dev_id) -> void {
	const auto m        = app->model.read(ez::main);
	const auto dev      = m.devices.find(dev_id);
	const auto vst3_dev = m.vst3_devices.find(dev_id);
	if (!dev || !vst3_dev) {
		return;
	}
	const auto listener = Steinberg::U::cast<sv::ChannelContext::IInfoListener>(vst3_dev->service.data->controller);
	if (!listener) {
		return;
	}
	const auto list = sv::HostAttributeList::make();
	const auto name = sv::StringConvert::convert(*dev->track_name);
	list->setString(sv::ChannelContext::kChannelNameKey, reinterpret_cast<const Steinberg::Vst::TChar*>(name.c_str()));
	list->setInt(sv::ChannelContext::kChannelNameLengthKey, Steinberg::int64(name.size()));
	if (dev->track_color) {
		const auto& c = *dev->track_color;
		// ARGB (see ChannelContext::GetRed and the rest.)
		const auto spec = sv::ChannelContext::ColorSpec((uint32_t(c.a) << 24) | (uint32_t(c.r) << 16) | (uint32_t(c.g) << 8) | uint32_t(c.b));
		list->setInt(sv::ChannelContext::kChannelColorKey, Steinberg::int64(spec));
	}
	listener->setChannelContextInfos(list);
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

// A plugin, made and set up as far as it can be before it's part of a device: its component and controller, connected,
// with its buses activated. (Made by create_device, and again by reload.)
struct instance {
	std::shared_ptr<device_service_data> data;
	std::string name;
	bus_info buses;
	immer::vector<sv::ParameterInfo> params;
	midi_mapping midi_map;
};

[[nodiscard]] static
// The instance owns its use of the module. (It's let go of in vst3::destroy, or by teardown_instance.) Throws if the
// plugin can't be made.
auto make_instance(ez::main_t, sbox::app* app, id::device dev_id, const std::shared_ptr<sbox::device_service>& sbox_service, const std::filesystem::path& plugfile_path, std::string_view plugin_id) -> instance {
	const auto module = acquire_module(ez::main, app, plugfile_path);
	// Anything that goes wrong from here has to let go of the module, after the plugin has been taken down.
	auto module_guard = vst3::module_guard{app, plugfile_path};
	const auto& factory = module->getFactory();
	const auto info = find_class(factory, plugin_id);
	if (!info) {
		throw std::runtime_error(std::format("The VST3 module has no plugin with the ID '{}'.", plugin_id));
	}
	auto data = std::make_shared<device_service_data>();
	data->app          = app;
	data->dev_id       = dev_id;
	data->sbox_service = sbox_service;
	data->atomic_flags = &sbox_service->atomic_flags;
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
	propose_bus_arrangements(ez::main, data->component, data->processor, get_audio_config(*app).channel_count);
	auto out = instance{};
	out.buses = retrieve_bus_info(ez::main, data->component);
	activate_buses(ez::main, data->component, out.buses);
	out.name     = info->name();
	out.params   = retrieve_params(ez::main, data->controller);
	out.midi_map = retrieve_midi_mapping(ez::main, data->controller, out.buses);
	data->to_controller.reset(out.params.size());
	out.data     = std::move(data);
	teardown_guard.armed = false;
	module_guard.disarm();
	return out;
}

static
// Takes down a plugin which has been made but isn't part of a device, and lets go of its use of the module.
auto teardown_instance(ez::main_t, sbox::app* app, device_service_data* data) -> void {
	teardown(ez::main, data);
	release_module(ez::main, app, data->module_path);
}

static
// `has_gui` is what the scanner found out (see op::device_create), or nothing if there was no scan. Only a yes is taken
// as it is.
auto create_device(ez::main_t, sbox::app* app, id::device dev_id, const std::filesystem::path& plugfile_path, std::string_view plugin_id, std::optional<bool> has_gui) -> void {
	// The generic part of the device is made first: the plugin can log while it's being created, and it goes there.
	auto dev  = sbox::device{};
	auto inst = make_instance(ez::main, app, dev_id, dev.service, plugfile_path, plugin_id);
	auto& data = inst.data;
	struct instance_guard { sbox::app* app; device_service_data* data; bool armed = true; ~instance_guard() { if (armed) { teardown_instance(ez::main, app, data); } } } instance_guard{app, data.get()};
	if (inst.buses.audio_inputs.size() > MAX_AUDIO_PORTS || inst.buses.audio_outputs.size() > MAX_AUDIO_PORTS) {
		throw std::runtime_error("The plugin has too many audio ports.");
	}
	// It has a GUI if it makes an editor view which can go in this platform's windows. If the scanner found that it
	// does, it isn't found out again: making a view can be slow (some plugins load their skins, or set up OpenGL, in
	// createView), and it would be done for every device, again whenever its sandbox is restarted. (If the plugin has
	// lost its GUI since the scan, the editor fails to open, which is reported.) If the scanner found that it doesn't,
	// or there was no scan, the view is made to find out, and let go of straight away: the scanner makes the view in
	// different circumstances (its own process, no component handler), which some plugins mind, and a plugin may have
	// gained a GUI since. Few plugins have no GUI, so this is rarely done. (The view is made again when the editor is
	// opened.)
	if (!has_gui || !*has_gui) {
		const auto view = Steinberg::owned(data->controller->createView(sv::ViewType::kEditor));
		has_gui = view && view->isPlatformTypeSupported(scuff::os::get_vst3_platform_type()) == Steinberg::kResultTrue;
	}
	if (*has_gui) {
		dev.flags.value |= scuff::device_flags::has_gui;
	}
	dev.id           = dev_id;
	dev.type         = plugin_type::vst3;
	dev.service->shm = make_shm_device(ez::main, app->options.sbox_shmid, dev_id, get_audio_config(*app));
	publish_audio_port_counts(ez::main, dev.service->shm, inst.buses.audio_inputs.size(), inst.buses.audio_outputs.size());
	auto vst3_dev          = vst3::device{};
	vst3_dev.id            = dev_id;
	vst3_dev.name          = inst.name;
	vst3_dev.params        = inst.params;
	vst3_dev.service.buses = inst.buses;
	vst3_dev.service.audio = make_audio(ez::main, dev.service->shm, inst.buses);
	vst3_dev.midi_map      = inst.midi_map;
	vst3_dev.service.data  = data;
	dev.name = vst3_dev.name;
	dev      = init_local_params(ez::main, std::move(dev), vst3_dev.params);
	app->model.update_publish(ez::main, [&dev, &vst3_dev](model&& m) {
		m.devices      = m.devices.insert(dev);
		m.vst3_devices = m.vst3_devices.insert(vst3_dev);
		return m;
	});
	// The device owns the plugin and its use of the module now. (They're let go of in vst3::destroy.)
	instance_guard.armed = false;
	// The client takes over the shared memory when it hears that the device was created (see make_shm_device.)
	if (app->mode == sbox::mode::sandbox) {
		dev.service->shm.seg.remove_when_done = false;
	}
	// A VST3 plugin doesn't ask about its track: it's told, and the client only says something when there's a change,
	// so it's told what there is now (nothing, usually.)
	track_info_changed(ez::main, app, dev_id);
}

// Reloading //////////////////////////////////////////////////////////////////////////////////////////////////////
//
// A plugin can ask to be unloaded completely and loaded again (restartComponent(kReloadComponent).) The device stays as
// it is (its ID, connections and shared memory), but its plugin is made again, from the same module, and given the
// state which the old one had. The editor, if it's open, has to be closed first (see op::reload.)

[[nodiscard]] static
// Whether the plugin asked to be reloaded (see do_restart.) The request is taken.
auto take_reload_request(ez::main_t, const sbox::app& app, id::device dev_id) -> bool {
	const auto vst3_dev = find(ez::main, app, dev_id);
	return vst3_dev && std::exchange(vst3_dev->service.data->reload_requested, false);
}

static
// Throws if the plugin can't be made again (or the old one can't save the state which the new one would be given), in
// which case the device keeps the old one, and carries on as it was.
auto reload(ez::main_t, sbox::app* app, id::device dev_id) -> void {
	const auto m          = app->model.read(ez::main);
	const auto dev        = m.devices.at(dev_id);
	const auto old        = m.vst3_devices.at(dev_id);
	const auto was_active = is_active(ez::main, old);
	// Also if an earlier deactivation timed out, which left the plugin activated (and the flag which says so set, which
	// is shared with the new plugin.) The old plugin must be inactive before it's terminated (see destroy), and the new
	// one mustn't start out looking activated.
	if (was_active || is_flag_set(*old.service.data->atomic_flags, device_atomic_flags::plugin_activated)) {
		deactivate(ez::main, app, dev_id);
	}
	// Until the new plugin has taken its place, anything which goes wrong leaves the old one, activated again if it was.
	struct old_plugin_guard {
		sbox::app* app; id::device dev_id; double sr; scuff::render_mode mode; bool reactivate; bool armed = true;
		~old_plugin_guard() {
			if (!armed || !reactivate) { return; }
			try {
				if (!activate(ez::main, app, dev_id, sr, mode)) {
					app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::format("Failed to activate device {}", dev_id.value)});
				}
			}
			catch (const std::exception& err) {
				app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::format("Failed to activate device {}: {}", dev_id.value, err.what())});
			}
		}
	} old_plugin_guard{app, dev_id, dev.sample_rate, old.service.data->render_mode, was_active};
	const auto state = save(ez::main, app, dev_id);
	if (!state) {
		// A plugin made again without its state would have lost whatever the user had done with it.
		throw std::runtime_error(std::format("Device '{}' asked to be reloaded, but it couldn't save its state, which the new plugin would have been given. It was left as it was.", *dev.name));
	}
	auto inst = make_instance(ez::main, app, dev_id, dev.service, old.service.data->module_path, old.service.data->class_id.toString());
	struct instance_guard { sbox::app* app; device_service_data* data; bool armed = true; ~instance_guard() { if (armed) { teardown_instance(ez::main, app, data); } } } instance_guard{app, inst.data.get()};
	if (load_state(ez::main, *inst.data, *state) != load_result::loaded) {
		app->msgs_out.lock()->push_back(scuff::msg::out::report_warning{std::format("Device '{}' was reloaded, but it wouldn't take back the state it had.", *dev.name)});
	}
	inst.data->render_mode = old.service.data->render_mode;
	// The changes which were made while the device was inactive haven't reached the old processor yet (see
	// pending_for_processor), so they aren't in the state. The new plugin is given them: the controller now, and the
	// processor when it's activated.
	inst.data->pending_for_processor = old.service.data->pending_for_processor;
	for (const auto& [id, value] : inst.data->pending_for_processor) {
		inst.data->controller->setParamNormalized(id, value);
	}
	const auto audio = make_audio(ez::main, dev.service->shm, inst.buses);
	keep_state_of_audio(ez::main, *old.service.audio, audio.get());
	sbox::device new_dev;
	app->model.update_publish(ez::main, [dev_id, &inst, &audio, &new_dev](model&& m) {
		auto v          = m.vst3_devices.at(dev_id);
		v.params        = inst.params;
		v.midi_map      = inst.midi_map;
		v.service.data  = inst.data;
		v.service.buses = inst.buses;
		v.service.audio = audio;
		new_dev         = init_local_params(ez::main, sbox::device{m.devices.at(dev_id)}, inst.params);
		m.vst3_devices  = m.vst3_devices.insert(v);
		m.devices       = m.devices.insert(new_dev);
		return m;
	});
	// The device has the new plugin now.
	instance_guard.armed   = false;
	old_plugin_guard.armed = false;
	// The old controller is ignored from now on, even if the old plugin isn't taken down straight away (see below): its
	// edits would go to a processor which is no longer processed, and to the client as if they were the device's.
	if (old.service.data->handler) {
		old.service.data->handler->detach();
	}
	publish_audio_port_counts(ez::main, dev.service->shm, inst.buses.audio_inputs.size(), inst.buses.audio_outputs.size());
	// The audio thread may still have the old plugin. When it's done with the cycle it's in, it never will again. (It
	// isn't processing: it was deactivated, or was never active.) If it seems to be stuck, the old plugin is taken down
	// when it gets going again, and the device carries on with the new one in the meantime.
	if (wait_for_audio_cycle(ez::main, app)) {
		teardown_instance(ez::main, app, old.service.data.get());
	}
	else {
		defer_until_audio_cycle(ez::main, app, [app, data = old.service.data] { teardown_instance(ez::main, app, data.get()); });
		app->msgs_out.lock()->push_back(scuff::msg::out::report_warning{std::format("The audio thread seems to be stuck. The old plugin of device '{}', which was reloaded, will be let go of when it gets going again.", *dev.name)});
	}
	// The new plugin may not be quite the same as the old one.
	if (inst.buses.audio_inputs.size() > MAX_AUDIO_PORTS || inst.buses.audio_outputs.size() > MAX_AUDIO_PORTS) {
		app->msgs_out.lock()->push_back(scuff::msg::out::report_warning{std::format("Device '{}' has more than {} audio ports. Only the first {} are used.", *dev.name, MAX_AUDIO_PORTS, MAX_AUDIO_PORTS)});
	}
	app->msgs_out.lock()->push_back(scuff::msg::out::device_flags{dev_id.value, new_dev.flags.value});
	app->msgs_out.lock()->push_back(scuff::msg::out::device_param_info{dev_id.value, op::make_client_param_info(new_dev)});
	app->msgs_out.lock()->push_back(scuff::msg::out::device_port_info{dev_id.value, make_device_port_info(ez::main, *app, dev_id)});
	track_info_changed(ez::main, app, dev_id);
	if (was_active) {
		if (activate(ez::main, app, dev_id, dev.sample_rate, inst.data->render_mode)) {
			set_flags(&dev.service->atomic_flags, device_atomic_flags::schedule_latency_report);
		}
		else {
			app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::format("Failed to activate device {}", dev_id.value)});
		}
	}
}

// The editor ////////////////////////////////////////////////////////////////////////////////////////////////////
//
// The editor is opened in three steps (see gui::show): the view is made, given the window's scale, and asked its size
// (create_gui), the host makes the window that size, and the view is put in it (setup_editor_window.)

static
// Gives the editor the scale to draw itself at (see os::get_editor_scale), if it wants it.
auto set_content_scale(Steinberg::IPlugView* view, double scale) -> void {
	if (auto support = Steinberg::U::cast<Steinberg::IPlugViewContentScaleSupport>(view)) {
		if (support->setContentScaleFactor(Steinberg::IPlugViewContentScaleSupport::ScaleFactor(scale)) != Steinberg::kResultTrue) {
			// It works out its scale itself.
			fu::debug_log("INFO: IPlugViewContentScaleSupport::setContentScaleFactor didn't take the scale");
		}
	}
}

[[nodiscard]] static
// `scale` is the scale of the window which the editor will go in. It's given to the editor before it's asked its size,
// which depends on it.
auto create_gui(ez::main_t, sbox::app* app, const sbox::device& dev, std::optional<double> scale) -> sbox::create_gui_result {
	const auto vst3_dev = app->model.read(ez::main).vst3_devices.at(dev.id);
	auto& data          = *vst3_dev.service.data;
	if (data.view) {
		fu::log("ERROR: The VST3 editor is already open.");
		return {};
	}
	auto view = Steinberg::owned(data.controller->createView(sv::ViewType::kEditor));
	if (!view) {
		fu::log("ERROR: IEditController::createView failed");
		return {};
	}
	if (view->isPlatformTypeSupported(scuff::os::get_vst3_platform_type()) != Steinberg::kResultTrue) {
		fu::log("ERROR: The VST3 editor can't go in this platform's windows.");
		return {};
	}
	// The frame is set before anything else, so that the editor can ask to be resized as soon as it likes.
	auto frame = Steinberg::owned(new plug_frame(&data, view));
	if (view->setFrame(frame) != Steinberg::kResultOk) {
		// Some plugins don't say so. (It doesn't matter: the editor just can't ask to be resized.)
		fu::debug_log("WARNING: IPlugView::setFrame failed");
	}
	if (scale) {
		set_content_scale(view, *scale);
	}
	Steinberg::ViewRect rect;
	uint32_t width = 800, height = 600;
	if (view->getSize(&rect) == Steinberg::kResultOk && rect.getWidth() > 0 && rect.getHeight() > 0) {
		width  = uint32_t(rect.getWidth());
		height = uint32_t(rect.getHeight());
	}
	data.view  = view;
	data.frame = frame;
	sbox::create_gui_result result;
	result.success   = true;
	result.resizable = view->canResize() == Steinberg::kResultTrue;
	result.width     = width;
	result.height    = height;
	return result;
}

[[nodiscard]] static
auto setup_editor_window(ez::main_t, sbox::app* app, const sbox::device& dev) -> bool {
	const auto vst3_dev = app->model.read(ez::main).vst3_devices.at(dev.id);
	const auto& data    = *vst3_dev.service.data;
	if (!data.view || !dev.ui.window) {
		return false;
	}
	if (data.view->attached(os::get_vst3_parent(dev.ui.window), scuff::os::get_vst3_platform_type()) != Steinberg::kResultOk) {
		fu::log("ERROR: IPlugView::attached failed");
		return false;
	}
	return true;
}

static
// Closes the editor: it's taken out of the window, and let go of. (The window itself is destroyed afterwards.)
auto shutdown_editor_window(ez::main_t, sbox::app* app, const sbox::device& dev) -> void {
	const auto vst3_dev = app->model.read(ez::main).vst3_devices.find(dev.id);
	if (!vst3_dev) {
		return;
	}
	auto& data = *vst3_dev->service.data;
	if (data.view) {
		// removed() is only for a view which was attached, but a plugin has to put up with it either way. (If attached
		// failed, the view is let go of without it.)
		data.view->removed();
		data.view->setFrame(nullptr);
		data.view = nullptr;
	}
	if (data.frame) {
		data.frame->detach();
		data.frame = nullptr;
	}
}

static
// The user resized the window (or the window was resized because the editor asked for it.) An editor which can be
// resized can say what size it would rather be (checkSizeConstraint), and the window is made that size.
auto on_native_window_resize(ez::main_t, sbox::app* app, const sbox::device& dev, edwin::size window_size) -> void {
	const auto vst3_dev = app->model.read(ez::main).vst3_devices.at(dev.id);
	const auto& view    = vst3_dev.service.data->view;
	if (!view || window_size.width <= 0 || window_size.height <= 0) {
		return;
	}
	auto rect = Steinberg::ViewRect{0, 0, window_size.width, window_size.height};
	if (view->canResize() == Steinberg::kResultTrue && view->checkSizeConstraint(&rect) == Steinberg::kResultTrue) {
		if (rect.getWidth() <= 0 || rect.getHeight() <= 0) {
			return;
		}
		if (rect.getWidth() != window_size.width || rect.getHeight() != window_size.height) {
			dev.service->scheduled_window_resize = window_size_u32{uint32_t(rect.getWidth()), uint32_t(rect.getHeight())};
		}
	}
	Steinberg::ViewRect current;
	if (view->getSize(&current) == Steinberg::kResultOk && current.getWidth() == rect.getWidth() && current.getHeight() == rect.getHeight()) {
		return;
	}
	view->onSize(&rect);
}

static
// The window's scale changed (it moved to a monitor with a different one, say.) The editor is told, and the window is
// made whatever size the editor is now. (An editor which changes its size asks for it (resizeView), but one which
// doesn't has to be put back to its size: on Windows, the window has just been scaled.)
auto on_scale_changed(ez::main_t, sbox::app* app, const sbox::device& dev, double scale) -> void {
	const auto vst3_dev = app->model.read(ez::main).vst3_devices.at(dev.id);
	const auto view     = vst3_dev.service.data->view;
	if (!view) {
		return;
	}
	set_content_scale(view, scale);
	Steinberg::ViewRect rect;
	if (view->getSize(&rect) == Steinberg::kResultOk && rect.getWidth() > 0 && rect.getHeight() > 0) {
		dev.service->scheduled_window_resize = window_size_u32{uint32_t(rect.getWidth()), uint32_t(rect.getHeight())};
	}
}

// VST3 has no reset. The audio thread gives the plugin a note off for every note the host knows it's holding.
static
auto panic(ez::main_t, sbox::app* app, id::device dev_id) -> void {
	// An inactive plugin isn't playing anything (and has no notes when it's activated again, see activate.)
	if (!is_active(ez::main, *app, dev_id)) {
		return;
	}
	const auto dev = app->model.read(ez::main).devices.at(dev_id);
	set_flags(&dev.service->atomic_flags, device_atomic_flags::schedule_panic);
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
