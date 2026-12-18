#pragma once

// The VST3 test plugin's platform-specific parts. Each platform's are in its test-plugin-os-*-vst3.cpp file.

#include "pluginterfaces/gui/iplugview.h"
#include <functional>
#include <memory>

namespace plugin_os {

// The type of window which an editor goes in on this platform (kPlatformTypeX11EmbedWindowID, kPlatformTypeHWND or
// kPlatformTypeNSView.)
auto vst3_platform_type() -> Steinberg::FIDString;

// What an attached editor uses to have something called back on the main thread every so often. On Linux, the host's
// run loop (Linux::IRunLoop, from the editor's frame): a 10ms timer, each tick of which writes to a pipe, and the host
// says when the pipe is readable. Callbacks stop when this is destroyed.
class editor_run_loop {
public:
	virtual ~editor_run_loop() = default;
};

// Nothing where there's no such thing (anywhere but Linux, or if the host doesn't give the editor a run loop.)
// `on_tick` is called for each tick of the timer, and `on_read` each time the pipe was readable.
auto open_editor_run_loop(Steinberg::IPlugFrame* frame, std::function<void()> on_tick, std::function<void()> on_read) -> std::unique_ptr<editor_run_loop>;

} // plugin_os
