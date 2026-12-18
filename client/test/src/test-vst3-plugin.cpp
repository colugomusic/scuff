// Tests of the VST3 test plugin itself (test-vst3-plugin.cpp), hosting it directly with the VST3 SDK's hosting helpers.
// scuff can't host VST3 plugins yet, so these make sure the plugin does what its comments say before any scuff test
// relies on it. (The SDK's validator, which runs as a test of its own, checks it against the VST3 rules.)

#include "doctest.h"
#include "pluginterfaces/base/funknownimpl.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include "public.sdk/source/vst/hosting/processdata.h"
#include "public.sdk/source/vst/utility/stringconvert.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

namespace param {
constexpr ParamID gain = 0, stall_ms = 1, violations = 2, track = 3, ports = 4, channels = 5, extra_params = 6,
	instances = 7, note_inputs = 8, voices = 9, connected = 10, ui_value = 11;
} // param

constexpr int32 BLOCK = 64;

auto bundle_path() -> std::string {
	return (std::filesystem::path{TEST_VST3_PLUGIN_DIR} / "scuff-test.vst3").string();
}

auto module() -> VST3::Hosting::Module::Ptr {
	static const auto mod = [] {
		std::string error;
		auto m = VST3::Hosting::Module::create(bundle_path(), error);
		REQUIRE_MESSAGE(static_cast<bool>(m), error);
		return m;
	}();
	return mod;
}

auto find_class(const std::string& name) -> VST3::Hosting::ClassInfo {
	for (const auto& info : module()->getFactory().classInfos()) {
		if (info.name() == name) { return info; }
	}
	FAIL("no class called " << name);
	return {};
}

// Records what the controller asks of the host.
struct component_handler : public IComponentHandler {
	int32 restart_flags = 0;
	tresult PLUGIN_API beginEdit(ParamID) override { return kResultOk; }
	tresult PLUGIN_API performEdit(ParamID, ParamValue) override { return kResultOk; }
	tresult PLUGIN_API endEdit(ParamID) override { return kResultOk; }
	tresult PLUGIN_API restartComponent(int32 flags) override { restart_flags |= flags; return kResultOk; }
	tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override {
		QUERY_INTERFACE(iid, obj, FUnknown::iid, IComponentHandler)
		QUERY_INTERFACE(iid, obj, IComponentHandler::iid, IComponentHandler)
		*obj = nullptr;
		return kNoInterface;
	}
	uint32 PLUGIN_API addRef() override { return 1; }
	uint32 PLUGIN_API release() override { return 1; }
};

// One instance of one of the plugins: its processor and controller, initialized and connected, the way a host
// would make them.
struct instance {
	IPtr<HostApplication> host = owned(new HostApplication);
	component_handler handler;
	IPtr<IComponent> component;
	IPtr<IAudioProcessor> processor;
	IPtr<IEditController> controller;
	HostProcessData data;
	ParameterChanges input_params{64};
	ParameterChanges output_params{64};
	EventList input_events{64};
	EventList output_events{64};
	ProcessSetup setup{kRealtime, kSample32, BLOCK, 48000.0};
	bool active = false;

	explicit instance(const std::string& name) {
		const auto info = find_class(name);
		component = module()->getFactory().createInstance<IComponent>(info.ID());
		REQUIRE(static_cast<bool>(component));
		REQUIRE(component->initialize(host) == kResultOk);
		processor = U::cast<IAudioProcessor>(component);
		REQUIRE(static_cast<bool>(processor));
		TUID controller_cid;
		REQUIRE(component->getControllerClassId(controller_cid) == kResultOk);
		controller = module()->getFactory().createInstance<IEditController>(VST3::UID::fromTUID(controller_cid));
		REQUIRE(static_cast<bool>(controller));
		REQUIRE(controller->initialize(host) == kResultOk);
		REQUIRE(controller->setComponentHandler(&handler) == kResultOk);
		auto a = U::cast<IConnectionPoint>(component);
		auto b = U::cast<IConnectionPoint>(controller);
		REQUIRE(static_cast<bool>(a));
		REQUIRE(static_cast<bool>(b));
		REQUIRE(a->connect(b) == kResultOk);
		REQUIRE(b->connect(a) == kResultOk);
		REQUIRE(processor->setupProcessing(setup) == kResultOk);
	}
	~instance() {
		if (active) { stop(); }
		U::cast<IConnectionPoint>(component)->disconnect(U::cast<IConnectionPoint>(controller));
		U::cast<IConnectionPoint>(controller)->disconnect(U::cast<IConnectionPoint>(component));
		controller->terminate();
		component->terminate();
	}
	auto start() -> void {
		REQUIRE(component->setActive(true) == kResultOk);
		REQUIRE(processor->setProcessing(true) == kResultOk);
		data.prepare(*component, BLOCK, kSample32);
		data.numSamples             = BLOCK;
		data.inputParameterChanges  = &input_params;
		data.outputParameterChanges = &output_params;
		data.inputEvents            = &input_events;
		data.outputEvents           = &output_events;
		active = true;
	}
	auto stop() -> void {
		processor->setProcessing(false);
		component->setActive(false);
		data.unprepare();
		active = false;
	}
	// process() mustn't be called on the thread which made the plugin.
	auto process() -> void {
		output_params.clearQueue();
		output_events.clear();
		std::thread{[this] { REQUIRE(processor->process(data) == kResultOk); }}.join();
		input_params.clearQueue();
		input_events.clear();
	}
	auto set_param(ParamID id, ParamValue value) -> void {
		int32 index = 0;
		input_params.addParameterData(id, index)->addPoint(0, value, index);
	}
	auto fill_input(float value) -> void {
		for (int32 bus = 0; bus < data.numInputs; bus++) {
			for (int32 c = 0; c < data.inputs[bus].numChannels; c++) {
				std::fill_n(data.inputs[bus].channelBuffers32[c], BLOCK, value);
			}
		}
	}
	auto output(int32 bus = 0, int32 channel = 0) const -> float {
		return data.outputs[bus].channelBuffers32[channel][BLOCK - 1];
	}
	auto plain(ParamID id) const -> double {
		return controller->normalizedParamToPlain(id, controller->getParamNormalized(id));
	}
	auto violations() const -> int {
		return int(std::lround(controller->getParamNormalized(param::violations) * 1e9));
	}
	auto bus_count(MediaType type, BusDirection dir) const -> int32 {
		return component->getBusCount(type, dir);
	}
};

auto save(IComponent* c) -> std::vector<char> {
	auto stream = owned(new MemoryStream);
	REQUIRE(c->getState(stream) == kResultOk);
	return {stream->getData(), stream->getData() + stream->getSize()};
}
auto stream_of(std::vector<char>& bytes) -> IPtr<MemoryStream> {
	return owned(new MemoryStream(bytes.data(), TSize(bytes.size())));
}

} // namespace

TEST_CASE("vst3 test plugin: the factory has the three plugins, each with its own controller") {
	auto count = 0;
	for (const auto& info : module()->getFactory().classInfos()) {
		if (info.category() == kVstAudioEffectClass) { count++; }
	}
	CHECK(count == 3);
	CHECK(find_class("Scuff Test Gain").subCategoriesString() == "Fx");
	CHECK(find_class("Scuff Test Stall").subCategoriesString() == "Fx");
	CHECK(find_class("Scuff Test Synth").subCategoriesString() == "Instrument|Synth");
}

TEST_CASE("vst3 test plugin: the processor and controller find each other through the host's connection") {
	instance gain{"Scuff Test Gain"};
	CHECK(gain.plain(param::connected) == 1.0);
	CHECK(gain.plain(param::instances) >= 1.0);
	CHECK(gain.violations() == 0);
}

TEST_CASE("vst3 test plugin: gain multiplies its input") {
	instance gain{"Scuff Test Gain"};
	gain.start();
	gain.fill_input(0.25f);
	gain.process();
	CHECK(gain.output() == doctest::Approx(0.25));
	gain.set_param(param::gain, 1.0); // Plain 2.
	gain.fill_input(0.25f);
	gain.process();
	CHECK(gain.output() == doctest::Approx(0.5));
	CHECK(gain.output(0, 1) == doctest::Approx(0.5));
	gain.stop();
	CHECK(gain.violations() == 0);
}

TEST_CASE("vst3 test plugin: a nonsensical stall_ms is set to zero, and the host is told") {
	instance stall{"Scuff Test Stall"};
	stall.start();
	stall.set_param(param::stall_ms, 0.9); // 90000 ms.
	stall.process();
	REQUIRE(stall.output_params.getParameterCount() == 1);
	const auto queue = stall.output_params.getParameterData(0);
	CHECK(queue->getParameterId() == param::stall_ms);
	int32 offset     = 0;
	ParamValue value = 1.0;
	REQUIRE(queue->getPoint(0, offset, value) == kResultOk);
	CHECK(value == 0.0);
	stall.stop();
	CHECK(stall.violations() == 0);
}

TEST_CASE("vst3 test plugin: sysex comes back out reversed") {
	instance gain{"Scuff Test Gain"};
	gain.start();
	uint8 bytes[] = {0xF0, 1, 2, 3, 0xF7};
	Event e{};
	e.type       = Event::kDataEvent;
	e.data.type  = DataEvent::kMidiSysEx;
	e.data.size  = sizeof(bytes);
	e.data.bytes = bytes;
	gain.input_events.addEvent(e);
	gain.process();
	REQUIRE(gain.output_events.getEventCount() == 1);
	Event out{};
	REQUIRE(gain.output_events.getEvent(0, out) == kResultOk);
	REQUIRE(int(out.type) == int(Event::kDataEvent));
	REQUIRE(out.data.size == sizeof(bytes));
	CHECK(std::vector<uint8>(out.data.bytes, out.data.bytes + out.data.size) == std::vector<uint8>{0xF7, 3, 2, 1, 0xF0});
	gain.stop();
	CHECK(gain.violations() == 0);
}

TEST_CASE("vst3 test plugin: the synth holds the notes it's given, and maps CC 7 to gain") {
	instance synth{"Scuff Test Synth"};
	CHECK(synth.bus_count(kAudio, kInput) == 0);
	CHECK(synth.bus_count(kAudio, kOutput) == 1);
	synth.start();
	Event on{};
	on.type             = Event::kNoteOnEvent;
	on.noteOn.channel   = 0;
	on.noteOn.pitch     = 60;
	on.noteOn.velocity  = 0.5f;
	on.noteOn.noteId    = -1;
	synth.input_events.addEvent(on);
	synth.process();
	CHECK(synth.output() == doctest::Approx(0.5));
	CHECK(synth.plain(param::voices) == doctest::Approx(1.0));
	Event off{};
	off.type          = Event::kNoteOffEvent;
	off.noteOff.pitch = 60;
	off.noteOff.noteId = -1;
	synth.input_events.addEvent(off);
	synth.process();
	CHECK(synth.output() == 0.0f);
	synth.stop();
	auto mapping = U::cast<IMidiMapping>(synth.controller);
	REQUIRE(static_cast<bool>(mapping));
	ParamID id = 999;
	CHECK(mapping->getMidiControllerAssignment(0, 3, kCtrlVolume, id) == kResultTrue);
	CHECK(id == param::gain);
	CHECK(mapping->getMidiControllerAssignment(0, 3, kCtrlPan, id) == kResultFalse);
	CHECK(synth.violations() == 0);
}

TEST_CASE("vst3 test plugin: changing ports or channels asks the host to restart it") {
	instance gain{"Scuff Test Gain"};
	gain.start();
	gain.controller->setParamNormalized(param::ports, gain.controller->plainParamToNormalized(param::ports, 3));
	CHECK((gain.handler.restart_flags & kIoChanged) != 0);
	CHECK(gain.bus_count(kAudio, kOutput) == 1); // Not while it's active.
	gain.stop();
	CHECK(gain.bus_count(kAudio, kInput) == 3);
	CHECK(gain.bus_count(kAudio, kOutput) == 3);
	gain.handler.restart_flags = 0;
	gain.controller->setParamNormalized(param::channels, gain.controller->plainParamToNormalized(param::channels, 5));
	CHECK((gain.handler.restart_flags & kIoChanged) != 0);
	BusInfo info{};
	REQUIRE(gain.component->getBusInfo(kAudio, kOutput, 2, info) == kResultOk);
	CHECK(info.channelCount == 5);
	CHECK(int(info.busType) == int(kAux));
	gain.controller->setParamNormalized(param::note_inputs, 0.0);
	CHECK(gain.bus_count(kEvent, kInput) == 0);
	gain.start();
	gain.process();
	gain.stop();
	CHECK(gain.violations() == 0);
}

TEST_CASE("vst3 test plugin: changing extra_params changes the parameter list") {
	instance gain{"Scuff Test Gain"};
	const auto fixed = gain.controller->getParameterCount();
	gain.controller->setParamNormalized(param::extra_params, gain.controller->plainParamToNormalized(param::extra_params, 4));
	CHECK((gain.handler.restart_flags & kParamTitlesChanged) != 0);
	CHECK(gain.controller->getParameterCount() == fixed + 4);
	ParameterInfo info{};
	REQUIRE(gain.controller->getParameterInfo(fixed + 3, info) == kResultOk);
	CHECK(info.id == 103);
	CHECK(gain.plain(103) == doctest::Approx(3.0));
	gain.controller->setParamNormalized(param::extra_params, 0.0);
	CHECK(gain.controller->getParameterCount() == fixed);
}

TEST_CASE("vst3 test plugin: the processor's and the controller's states are saved and loaded separately") {
	std::vector<char> component_state;
	std::vector<char> controller_state;
	{
		instance a{"Scuff Test Gain"};
		a.start();
		a.set_param(param::gain, 0.75); // Plain 1.5.
		a.process();
		a.stop();
		a.controller->setParamNormalized(param::ui_value, 0.25);
		component_state  = save(a.component);
		auto stream      = owned(new MemoryStream);
		REQUIRE(a.controller->getState(stream) == kResultOk);
		controller_state = {stream->getData(), stream->getData() + stream->getSize()};
	}
	instance b{"Scuff Test Gain"};
	REQUIRE(b.component->setState(stream_of(component_state)) == kResultOk);
	REQUIRE(b.controller->setComponentState(stream_of(component_state)) == kResultOk);
	REQUIRE(b.controller->setState(stream_of(controller_state)) == kResultOk);
	CHECK(b.plain(param::gain) == doctest::Approx(1.5));
	CHECK(b.plain(param::ui_value) == doctest::Approx(0.25));
	b.start();
	b.fill_input(1.0f);
	b.process();
	CHECK(b.output() == doctest::Approx(1.5));
	b.stop();
	// A state which starts with "FAIL" can't be loaded.
	std::vector<char> bad{'F', 'A', 'I', 'L', 'x'};
	CHECK(b.component->setState(stream_of(bad)) != kResultOk);
	CHECK(b.violations() == 0);
}

TEST_CASE("vst3 test plugin: breaking the rules is counted") {
	instance gain{"Scuff Test Gain"};
	gain.start();
	gain.processor->setupProcessing(gain.setup); // While active.
	CHECK(gain.violations() == 1);
	REQUIRE(gain.processor->process(gain.data) == kResultOk); // On the main thread.
	CHECK(gain.violations() == 2);
	gain.stop();
}
