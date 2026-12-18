// Tests of VST3 editors (IPlugView). The VST3 test synth has an editor which draws nothing, and reports what the host
// did with it in its parameters (see test-vst3-plugin.cpp.) The other test plugins have none.

#include "test-utils.hpp"
#include <chrono>
#include <optional>
#include <thread>

namespace {

using test::make_vst3_device;

static constexpr auto PARAM_VIOLATIONS   = scuff::idx::param{2};
static constexpr auto PARAM_EDITOR       = scuff::idx::param{12};
static constexpr auto PARAM_EDITOR_TICKS = scuff::idx::param{13};
static constexpr auto PARAM_EDITOR_READS = scuff::idx::param{14};
static constexpr auto PARAM_EDITOR_WIDTH = scuff::idx::param{15};

// A VST3 synth, and what the client has heard about its editor.
struct editor_rig {
	test::rig rig;
	scuff::id::sandbox sbox;
	scuff::managed_device dev;
	scuff::group_ui ui = test::make_group_ui();
	std::optional<bool> visible;
	int64_t native_handle = 0;
	editor_rig()
		: sbox{rig.add_sandbox()}
		, dev{make_vst3_device(sbox, test::VST3_SYNTH_PLUGIN)}
	{
		ui.on_device_editor_visible_changed = [this](scuff::id::device id, bool v, int64_t handle) {
			if (id == dev.id()) { visible = v; native_handle = handle; }
		};
	}
	[[nodiscard]] auto value(scuff::idx::param param) const -> double { return scuff::get_value(dev.id(), param); }
	[[nodiscard]] auto attached() const -> bool { return value(PARAM_EDITOR) == 1.0; }
	[[nodiscard]] auto visible_is(bool v) -> bool {
		return test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return visible == v; });
	}
	auto show() -> void {
		scuff::gui_show(dev.id());
		REQUIRE(visible_is(true));
		REQUIRE(test::wait_until([&] { return attached(); }));
	}
};

} // namespace

TEST_CASE("vst3 gui: a device has a GUI if its plugin has an editor") {
	test::rig rig;
	const auto sbox  = rig.add_sandbox();
	const auto synth = scuff::managed_device{make_vst3_device(sbox, test::VST3_SYNTH_PLUGIN)};
	const auto gain  = scuff::managed_device{make_vst3_device(sbox, test::VST3_GAIN_PLUGIN)};
	CHECK(scuff::has_gui(synth.id()));
	CHECK_FALSE(scuff::has_gui(gain.id()));
	// Finding out made an editor, which was let go of without being attached to anything.
	CHECK(scuff::get_value(synth.id(), PARAM_EDITOR) == 0.0);
	CHECK(scuff::get_value(synth.id(), PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("vst3 gui: the editor opens in a window, and closes") {
	editor_rig r;
	r.show();
	CHECK(r.native_handle != 0);
	CHECK(r.value(PARAM_EDITOR_WIDTH) == 300.0);
	SUBCASE("when the host closes it") {
		scuff::gui_hide(r.dev.id());
		CHECK(r.visible_is(false));
		CHECK(test::wait_until([&] { return !r.attached(); }));
	}
	SUBCASE("and it can be opened again") {
		scuff::gui_hide(r.dev.id());
		REQUIRE(r.visible_is(false));
		REQUIRE(test::wait_until([&] { return !r.attached(); }));
		r.show();
		scuff::gui_hide(r.dev.id());
		CHECK(r.visible_is(false));
	}
	SUBCASE("showing it when it's already showing does nothing") {
		scuff::gui_show(r.dev.id());
		std::this_thread::sleep_for(std::chrono::milliseconds{200});
		CHECK(r.attached());
	}
	CHECK(r.value(PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("vst3 gui: the editor can ask for a new size") {
	editor_rig r;
	r.show();
	// The host has to give it the size it asked for (onSize), in the same call.
	scuff::push_event(r.dev.id(), test::make_param_event(r.dev.id(), PARAM_EDITOR_WIDTH.value, 500.0).event);
	CHECK(test::wait_until([&] { return r.value(PARAM_EDITOR_WIDTH) == 500.0; }));
	// Then the window is resized to fit, which tells it nothing new. It's still 500 wide.
	std::this_thread::sleep_for(std::chrono::milliseconds{200});
	CHECK(r.value(PARAM_EDITOR_WIDTH) == 500.0);
	CHECK(r.value(PARAM_VIOLATIONS) == 0.0);
}

#if defined(__linux__)
TEST_CASE("vst3 gui: on Linux, the editor's timer and file descriptor are called back on the main thread") {
	editor_rig r;
	r.show();
	// (The counts are reported as count / 1e9.)
	CHECK(test::wait_until([&] { return r.value(PARAM_EDITOR_TICKS) > 0.0 && r.value(PARAM_EDITOR_READS) > 0.0; }));
	// The editor unregisters them when it's removed from its window, and they're called back no more.
	scuff::gui_hide(r.dev.id());
	REQUIRE(test::wait_until([&] { return !r.attached(); }));
	const auto ticks = r.value(PARAM_EDITOR_TICKS);
	std::this_thread::sleep_for(std::chrono::milliseconds{200});
	CHECK(r.value(PARAM_EDITOR_TICKS) == ticks);
	// (A callback after it was removed would be a violation.)
	CHECK(r.value(PARAM_VIOLATIONS) == 0.0);
}
#endif

TEST_CASE("vst3 gui: a device can be destroyed while its editor is open") {
	editor_rig r;
	r.show();
	const auto sbox = r.sbox;
	r.dev = {};
	// (The client doesn't hear that the editor closed: it ignores messages about a device which has gone.) The sandbox
	// is still fine.
	const auto other = scuff::managed_device{make_vst3_device(sbox, test::VST3_SYNTH_PLUGIN)};
	CHECK(scuff::is_running(sbox));
	CHECK(scuff::get_value(other.id(), PARAM_VIOLATIONS) == 0.0);
}
