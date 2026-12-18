#pragma once

#include "data.hpp"
#include "common-util.hpp"
#include <public.sdk/source/vst/hosting/module.h>
#include <filesystem>
#include <stdexcept>
#include <string>

// Loading VST3 modules (R5). The SDK's VST3::Hosting::Module loads the library and calls its entry function when it's
// made (InitDll on Windows, ModuleEntry on Linux, bundleEntry on macOS), and calls the exit function and unloads the
// library when it's destroyed. A module is loaded once, however many devices use it, and is let go of when the last of
// them has gone. (CLAP's are kept loaded for ever, see clap::acquire_entry: a VST3 module has to be given its exit call.)
//
// The count is kept by the app, on the main thread, rather than by the devices holding the module's shared_ptr,
// because the devices live in the model, whose copies are also read by the audio thread: the last copy could be let
// go of there, which would unload the library on the audio thread.

namespace scuff::sbox::vst3 {

// The module at the path (a .vst3 bundle, or on Windows possibly a single .vst3 file), loaded if it isn't already, with
// one more device counted as using it. Throws if it can't be loaded. Every successful call must be matched by a call to
// release_module, once everything made from the module (components, controllers, views) has been let go of.
[[nodiscard]] inline
auto acquire_module(ez::main_t, sbox::app* app, const std::filesystem::path& path) -> VST3::Hosting::Module::Ptr {
	auto& ref = app->vst3_modules[path];
	if (!ref.module) {
		std::string error;
		// The SDK takes the path as UTF-8, on every platform.
		ref.module = VST3::Hosting::Module::create(scuff::util::path_to_utf8(path), error);
		if (!ref.module) {
			app->vst3_modules.erase(path);
			throw std::runtime_error(error.empty() ? "The VST3 module couldn't be loaded." : error);
		}
	}
	ref.refs++;
	return ref.module;
}

// One fewer device using the module. When there are none left it's unloaded (its exit function is called.)
inline
auto release_module(ez::main_t, sbox::app* app, const std::filesystem::path& path) -> void {
	const auto pos = app->vst3_modules.find(path);
	if (pos == app->vst3_modules.end()) {
		return;
	}
	if (--pos->second.refs > 0) {
		return;
	}
	// Moved out of the map before it's destroyed, so that if the plugin's exit function does something which comes back
	// here, the map is already as it should be.
	auto module = std::move(pos->second.module);
	app->vst3_modules.erase(pos);
	module.reset();
}

// Lets go of the module when it goes out of scope, unless it's disarmed. For the steps of making a device, any of which
// can fail: once the device has been made, it's the device's to let go of.
struct module_guard {
	sbox::app* app;
	std::filesystem::path path;
	bool armed = true;
	module_guard(sbox::app* app, std::filesystem::path path) : app{app}, path{std::move(path)} {}
	module_guard(const module_guard&)            = delete;
	module_guard& operator=(const module_guard&) = delete;
	~module_guard() { if (armed) { release_module(ez::main, app, path); } }
	auto disarm() -> void { armed = false; }
};

} // scuff::sbox::vst3
