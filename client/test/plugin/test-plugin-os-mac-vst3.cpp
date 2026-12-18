#include "test-plugin-os-vst3.hpp"

namespace plugin_os {

auto vst3_platform_type() -> Steinberg::FIDString {
	return Steinberg::kPlatformTypeNSView;
}

// The platform's own event loop calls an editor back. There's nothing for the host to do.
auto open_editor_run_loop(Steinberg::IPlugFrame*, std::function<void()>, std::function<void()>) -> std::unique_ptr<editor_run_loop> {
	return nullptr;
}

} // plugin_os
