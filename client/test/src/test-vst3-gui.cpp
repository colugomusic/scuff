// Tests of VST3 editors (IPlugView). The VST3 test synth has an editor which draws nothing, and reports what the host
// did with it in its parameters (see test-vst3-plugin.cpp.) The other test plugins have none.

#include "test-utils.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <string_view>
#include <thread>
#if defined(__linux__)
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#endif

namespace {

using test::make_vst3_device;

static constexpr auto PARAM_VIOLATIONS   = scuff::idx::param{2};
static constexpr auto PARAM_EDITOR       = scuff::idx::param{12};
static constexpr auto PARAM_EDITOR_TICKS = scuff::idx::param{13};
static constexpr auto PARAM_EDITOR_READS = scuff::idx::param{14};
static constexpr auto PARAM_EDITOR_WIDTH = scuff::idx::param{15};
static constexpr auto PARAM_EDITOR_SCALE = scuff::idx::param{21};
static constexpr auto MAX_EDITOR_SCALE   = 16.0; // (Its value is reported as scale / 16.)

// A VST3 synth, and what the client has heard about its editor.
struct editor_rig {
	test::rig rig;
	scuff::id::sandbox sbox;
	scuff::managed_device dev;
	scuff::group_ui ui = test::make_group_ui();
	std::optional<bool> visible;
	int64_t native_handle = 0;
	explicit editor_rig(void* parent_window = nullptr)
		: rig{{}, parent_window}
		, sbox{rig.add_sandbox()}
		, dev{make_vst3_device(sbox, test::VST3_SYNTH_PLUGIN)}
	{
		ui.on_device_editor_visible_changed = [this](scuff::id::device id, bool v, int64_t handle) {
			if (id == dev.id()) { visible = v; native_handle = handle; }
		};
	}
	[[nodiscard]] auto value(scuff::idx::param param) const -> double { return scuff::get_value(dev.id(), param); }
	[[nodiscard]] auto attached() const -> bool { return value(PARAM_EDITOR) == 1.0; }
	[[nodiscard]] auto scale() const -> double { return value(PARAM_EDITOR_SCALE) * MAX_EDITOR_SCALE; }
	[[nodiscard]] auto visible_is(bool v) -> bool {
		return test::wait_until([&] { scuff::ui_update(rig.group.id(), ui); return visible == v; });
	}
	auto show() -> void {
		scuff::gui_show(dev.id());
		REQUIRE(visible_is(true));
		REQUIRE(test::wait_until([&] { return attached(); }));
	}
	// The editor is 300 wide, times the scale it was given (if it was given one.)
	[[nodiscard]] auto scaled_width() const -> double {
		const auto scale = this->scale();
		return scale > 0.0 ? double(std::lround(300.0 * scale)) : 300.0;
	}
};

#if defined(__linux__)
// The X resources of the X server which the tests run with (the root window's RESOURCE_MANAGER property, as xrdb sets
// it), which is where the sandbox gets the desktop's scale from (Xft.dpi.) They're put back as they were (none) at the
// end. The connection is kept open: an X server forgets everything when its last client disconnects.
struct x_resources {
	Display* display = connection();
	x_resources(std::string_view text) { set(text); }
	~x_resources() {
		if (display) {
			XDeleteProperty(display, DefaultRootWindow(display), XInternAtom(display, "RESOURCE_MANAGER", False));
			XSync(display, False);
		}
	}
	auto set(std::string_view text) -> void {
		REQUIRE(display);
		XChangeProperty(display, DefaultRootWindow(display), XInternAtom(display, "RESOURCE_MANAGER", False), XA_STRING, 8, PropModeReplace, reinterpret_cast<const unsigned char*>(text.data()), int(text.size()));
		XSync(display, False);
	}
	// The width of an X window, as the X server has it.
	[[nodiscard]] auto window_width(int64_t window) const -> int {
		Window root;
		int x, y;
		unsigned width = 0, height, border, depth;
		if (!XGetGeometry(display, Window(window), &root, &x, &y, &width, &height, &border, &depth)) {
			return 0;
		}
		return int(width);
	}
private:
	static auto connection() -> Display* {
		static const auto display = XOpenDisplay(nullptr);
		return display;
	}
};

// A connection to the X server, for playing the part of the host's window and of the window manager.
struct x_connection {
	Display* display = XOpenDisplay(nullptr);
	x_connection() { REQUIRE(display); }
	x_connection(const x_connection&) = delete;
	x_connection& operator=(const x_connection&) = delete;
	~x_connection() { if (display) { XCloseDisplay(display); } }
	[[nodiscard]] auto make_window() const -> Window {
		const auto window = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0, 100, 100, 0, 0, 0);
		XMapWindow(display, window);
		XSync(display, False);
		return window;
	}
	// (Only for top-level windows. There's no window manager to put them in frames. Asking about a window which doesn't
	// exist would be an X error, which ends the process.)
	[[nodiscard]] auto window_exists(Window window) const -> bool {
		Window root, parent;
		Window* children = nullptr;
		unsigned count = 0;
		REQUIRE(XQueryTree(display, DefaultRootWindow(display), &root, &parent, &children, &count));
		const auto found = std::find(children, children + count, window) != children + count;
		if (children) { XFree(children); }
		return found;
	}
	// The window which this one belongs to, or zero.
	[[nodiscard]] auto owner_of(Window window) const -> Window {
		Window owner = 0;
		return XGetTransientForHint(display, window, &owner) ? owner : 0;
	}
	// What the window manager does when the user clicks the close button.
	auto close(Window window) const -> void {
		XEvent event = {};
		event.xclient.type         = ClientMessage;
		event.xclient.window       = window;
		event.xclient.message_type = XInternAtom(display, "WM_PROTOCOLS", False);
		event.xclient.format       = 32;
		event.xclient.data.l[0]    = long(XInternAtom(display, "WM_DELETE_WINDOW", False));
		XSendEvent(display, window, False, NoEventMask, &event);
		XSync(display, False);
	}
};
#endif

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

// The sandbox takes the scanner's word for it that a plugin has a GUI, but not that it hasn't: the scanner makes the
// editor in different circumstances, and the plugin may have gained one since.
TEST_CASE("vst3 gui: a device has a GUI even if the scanner didn't find one") {
	test::ensure_vst3_scanned();
	test::set_env("SCUFF_TEST_PLUGIN_NO_EDITOR", "1");
	test::scan_vst3();
	test::set_env("SCUFF_TEST_PLUGIN_NO_EDITOR", nullptr);
	const auto plugin = scuff::find(scuff::ext::id::plugin{test::VST3_SYNTH_PLUGIN});
	REQUIRE(bool(plugin));
	CHECK_FALSE(scuff::has_gui(plugin));
	{
		test::rig rig;
		const auto sbox  = rig.add_sandbox();
		const auto synth = scuff::managed_device{make_vst3_device(sbox, test::VST3_SYNTH_PLUGIN)};
		CHECK(scuff::has_gui(synth.id()));
		CHECK(scuff::get_value(synth.id(), PARAM_VIOLATIONS) == 0.0);
	}
	// The other tests expect the scanner to have found it.
	test::scan_vst3();
	CHECK(scuff::has_gui(scuff::find(scuff::ext::id::plugin{test::VST3_SYNTH_PLUGIN})));
}

TEST_CASE("vst3 gui: the editor opens in a window, and closes") {
	editor_rig r;
	r.show();
	CHECK(r.native_handle != 0);
	CHECK(r.value(PARAM_EDITOR_WIDTH) == r.scaled_width());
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

#if defined(__linux__)
TEST_CASE("vst3 gui: the user can close the editor's window, and it can be opened again") {
	const x_connection x;
	editor_rig r;
	for (auto i = 0; i < 2; i++) {
		r.show();
		const auto window = Window(r.native_handle);
		REQUIRE(x.window_exists(window));
		x.close(window);
		CHECK(r.visible_is(false));
		CHECK(test::wait_until([&] { return !r.attached(); }));
		// It's not just hidden.
		CHECK(test::wait_until([&] { return !x.window_exists(window); }));
	}
	CHECK(r.value(PARAM_VIOLATIONS) == 0.0);
}

TEST_CASE("vst3 gui: the editor's window belongs to the group's parent window") {
	const x_connection x;
	SUBCASE("if it has one") {
		const auto parent = x.make_window();
		editor_rig r{reinterpret_cast<void*>(parent)};
		r.show();
		CHECK(x.owner_of(Window(r.native_handle)) == parent);
		// The editor survives its owner.
		XDestroyWindow(x.display, parent);
		XSync(x.display, False);
		CHECK(test::wait_until([&] { return x.owner_of(Window(r.native_handle)) == 0; }));
		CHECK(r.attached());
		CHECK(x.window_exists(Window(r.native_handle)));
	}
	SUBCASE("and to nothing if it hasn't") {
		editor_rig r;
		r.show();
		CHECK(x.owner_of(Window(r.native_handle)) == 0);
	}
}
#endif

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

TEST_CASE("vst3 gui: the editor is given the window's scale before it's asked its size") {
	editor_rig r;
	r.show();
#if defined(__APPLE__)
	// Not on macOS, where sizes are in points, which macOS scales itself.
	CHECK(r.scale() == 0.0);
#else
	CHECK(r.scale() > 0.0);
#endif
	// It sized itself for the scale before the host asked it its size. (A host which asked first would have made the
	// window the wrong size, and the editor counts attaching it without asking again as a violation.)
	CHECK(r.value(PARAM_EDITOR_WIDTH) == r.scaled_width());
	CHECK(r.value(PARAM_VIOLATIONS) == 0.0);
}

#if defined(__linux__)
TEST_CASE("vst3 gui: on Linux, the editor is given the desktop's scale (Xft.dpi), and told when it changes") {
	x_resources resources{"Xcursor.size:\t24\nXft.dpi:\t192\n"};
	editor_rig r;
	r.show();
	CHECK(r.scale() == 2.0);
	// The window was made the size the editor wanted to be at that scale.
	CHECK(r.value(PARAM_EDITOR_WIDTH) == 600.0);
	CHECK(test::wait_until([&] { return resources.window_width(r.native_handle) == 600; }));
	resources.set("Xcursor.size:\t24\nXft.dpi:\t144\n");
	CHECK(test::wait_until([&] { return r.scale() == 1.5; }));
	// It asked for its new size, and the window was made that size.
	CHECK(test::wait_until([&] { return r.value(PARAM_EDITOR_WIDTH) == 450.0; }));
	CHECK(test::wait_until([&] { return resources.window_width(r.native_handle) == 450; }));
	std::this_thread::sleep_for(std::chrono::milliseconds{200});
	CHECK(r.value(PARAM_EDITOR_WIDTH) == 450.0);
	CHECK(resources.window_width(r.native_handle) == 450);
	CHECK(r.value(PARAM_VIOLATIONS) == 0.0);
}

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
