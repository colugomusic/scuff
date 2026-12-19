#pragma once

#include "clap.hpp"
#include "vst3.hpp"
#include "data.hpp"
#include "os.hpp"

namespace scuff::sbox::gui {

[[nodiscard]] static
auto create_gui(ez::main_t, sbox::app* app, const sbox::device& dev, std::optional<double> scale) -> sbox::create_gui_result {
	switch (dev.type) {
		case plugin_type::clap: { return clap::create_gui(ez::main, app, dev, scale); }
		case plugin_type::vst3: { return vst3::create_gui(ez::main, app, dev, scale); }
		default:                { assert (false); return {}; }
	}
}

[[nodiscard]] static
auto setup_editor_window(ez::main_t, sbox::app* app, const sbox::device& dev) -> bool {
	switch (dev.type) {
		case plugin_type::clap: { return clap::setup_editor_window(ez::main, app, dev); }
		case plugin_type::vst3: { return vst3::setup_editor_window(ez::main, app, dev); }
		default:                { assert (false); return false; }
	}
}

static
// Destroys the plugin's GUI (it must have been created.)
auto destroy_plugin_gui(ez::main_t, sbox::app* app, const sbox::device& dev) -> void {
	switch (dev.type) {
		case plugin_type::clap: { clap::shutdown_editor_window(ez::main, app, dev); break; }
		case plugin_type::vst3: { vst3::shutdown_editor_window(ez::main, app, dev); break; }
		default: break;
	}
}

enum class close_reason {
	// The host asked for it, or the device is going away. The window is destroyed here.
	host,
	// The user closed the window. Edwin destroys the window itself, after telling us about it, on some platforms.
	user,
};

static
// Closes the editor of the device, if it has one open: the plugin's GUI is destroyed, then its window.
// A device has a window exactly when the plugin's GUI has been created, so this is everything there is to undo.
// The client is told that the editor is no longer visible, unless `tell_client` is false (an editor which it was never
// told was visible.)
auto close_editor(ez::main_t, sbox::app* app, id::device dev_id, close_reason reason, bool tell_client = true) -> void {
	const auto m   = app->model.read(ez::main);
	const auto dev = m.devices.find(dev_id);
	if (!dev || !dev->ui.window) {
		return;
	}
	const auto window        = dev->ui.window;
	const auto native_handle = (int64_t)(edwin::get_native_handle(*window).value);
	destroy_plugin_gui(ez::main, app, *dev);
	// Forget about the window before it's destroyed, so nothing can refer to it afterwards.
	app->model.update(ez::main, [dev_id](model&& m){
		m.devices = m.devices.update_if_exists(dev_id, [](sbox::device dev) {
			dev.ui.window = nullptr;
			return dev;
		});
		return m;
	});
	if (reason == close_reason::host) {
		edwin::destroy(window);
	}
	else {
		// Where edwin destroys the window itself (as soon as we return), there's nothing to do. Where it doesn't, the
		// window is destroyed on the next frame, not in the middle of the platform's handling of the close.
		if (!os::edwin_destroys_windows_closed_by_user()) {
			app->windows_to_destroy.push_back(window);
		}
	}
	if (!tell_client) {
		return;
	}
	fu::debug_log("msg out -> device_editor_visible_changed");
	app->msgs_out.lock()->push_back(scuff::msg::out::device_editor_visible_changed{dev_id.value, false, native_handle});
}

static
auto hide(ez::main_t, sbox::app* app, id::device dev_id) -> void {
	close_editor(ez::main, app, dev_id, close_reason::host);
}

static
auto close_all_editors(ez::main_t, sbox::app* app) -> void {
	const auto devices = app->model.read(ez::main).devices;
	for (const auto& dev : devices) {
		close_editor(ez::main, app, dev.id, close_reason::host);
	}
}

static
auto destroy_closed_windows(ez::main_t, sbox::app* app) -> void {
	for (const auto window : std::exchange(app->windows_to_destroy, {})) {
		edwin::destroy(window);
	}
}

static
auto on_native_window_resize_impl(sbox::app* app, const sbox::device& dev, edwin::size window_size) -> void {
	switch (dev.type) {
		case plugin_type::clap: { clap::on_native_window_resize(ez::main, app, dev, window_size); break; }
		case plugin_type::vst3: { vst3::on_native_window_resize(ez::main, app, dev, window_size); break; }
		default:                { assert (false); break; }
	}
}

static
auto on_scale_changed_impl(sbox::app* app, const sbox::device& dev, double scale) -> void {
	switch (dev.type) {
		case plugin_type::clap: { clap::on_scale_changed(ez::main, app, dev, scale); break; }
		case plugin_type::vst3: { vst3::on_scale_changed(ez::main, app, dev, scale); break; }
		default:                { assert (false); break; }
	}
}

static
// The window is made first, but not shown: the plugin's GUI depends on the window's scale (see os::get_editor_scale),
// which isn't known until there's a window. Then the GUI is made, the window is made the size the GUI wants to be, the
// GUI is put in it, and it's shown.
auto show(ez::main_t, sbox::app* app, scuff::id::device dev_id, edwin::fn::on_window_closed on_closed) -> void {
	// A failure is reported to the client too. Otherwise all the host would see is that the editor never appears.
	const auto fail = [app](std::string message) {
		fu::log(std::format("ERROR: {}", message));
		app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::move(message)});
	};
	const auto devices   = app->model.read(ez::main).devices;
	auto device          = devices.at({dev_id});
	const auto has_gui   = device.flags.value & device_flags::has_gui;
	if (!has_gui) {
		fu::log(std::format("WARNING: Device '{}' does not have a GUI", dev_id.value));
		return;
	}
	if (device.ui.window) {
		// It's already showing. (The plugin's GUI can only be created once, until it's destroyed.)
		edwin::set(device.ui.window, edwin::visible{true});
		return;
	}
	edwin::window_config cfg;
	cfg.on_closed.fn = [app, dev_id, on_closed]{
		close_editor(ez::main, app, dev_id, close_reason::user);
		on_closed.fn();
	};
	auto on_resize = [app, dev_id](edwin::size size) {
		if (const auto device = app->model.read(ez::main).devices.find(dev_id); device && device->ui.window) {
			on_native_window_resize_impl(app, *device, size);
		}
	};
	cfg.on_resized.fn  = on_resize;
	cfg.on_resizing.fn = on_resize;
	cfg.on_scale_changed.fn = [app, dev_id](edwin::scale) {
		const auto device = app->model.read(ez::main).devices.find(dev_id);
		if (!device || !device->ui.window) {
			return;
		}
		if (const auto scale = os::get_editor_scale(*device->ui.window)) {
			on_scale_changed_impl(app, *device, *scale);
		}
	};
	cfg.parent      = app->options.parent_window;
	cfg.icon.size   = app->window_icon.size;
	cfg.icon.pixels = app->window_icon.pixels;
	cfg.title       = {device.name->c_str()};
	cfg.visible     = edwin::hide;
	// Any size will do until the GUI says what it wants, but it has to be one (X11 can't make a window with no size.)
	cfg.size        = {100, 100};
	const auto wnd = edwin::create(cfg);
	if (!wnd) {
		fail(std::format("Failed to create a window for device '{}'", dev_id.value));
		return;
	}
	const auto result = create_gui(ez::main, app, device, os::get_editor_scale(*wnd));
	if (!result.success) {
		fail(std::format("Failed to create the GUI of device '{}'", dev_id.value));
		edwin::destroy(wnd);
		return;
	}
	// (The size is set before the window can be resized, so that on Linux it's the size which a window which can't be
	// resized is kept at.)
	edwin::set(wnd, edwin::size{static_cast<int>(result.width), static_cast<int>(result.height)});
	edwin::set(wnd, edwin::resizable{result.resizable});
	device.ui.window    = wnd;
	device.ui.on_closed = on_closed;
	app->model.update(ez::main, [dev_id, wnd, on_closed](model&& m){
		m.devices = m.devices.update_if_exists(dev_id, [wnd, on_closed](sbox::device dev) {
			dev.ui.window    = wnd;
			dev.ui.on_closed = on_closed;
			return dev;
		});
		return m;
	});
	if (!setup_editor_window(ez::main, app, device)) {
		fail(std::format("Failed to set up the editor window of device '{}'", dev_id.value));
		// (The client was never told that it was visible.)
		close_editor(ez::main, app, dev_id, close_reason::host, false);
		return;
	}
	edwin::set(wnd, edwin::show);
	fu::debug_log("msg out -> device_editor_visible_changed");
	app->msgs_out.lock()->push_back(scuff::msg::out::device_editor_visible_changed{device.id.value, true, (int64_t)(edwin::get_native_handle(*wnd).value)});
}

} // scuff::sbox::gui
