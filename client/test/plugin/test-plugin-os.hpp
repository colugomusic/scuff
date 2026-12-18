#pragma once

// The test plugin's platform-specific parts. Each platform's are in its test-plugin-os-*.cpp file.

namespace plugin_os {

// Starts a process which lingers for a while (20 seconds), holding on to whatever it inherited from the plugin's process
// (e.g. the scanner's output pipes.) Does nothing where it isn't supported (see test::os::can_start_lingering_child.)
auto start_lingering_child() -> void;

} // plugin_os
