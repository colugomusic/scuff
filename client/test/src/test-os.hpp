#pragma once

// The tests' platform-specific parts. Each platform's are in its test-os-*.cpp file.

namespace test::os {

// Whether the test plugin can leave a lingering child process behind (see plugin_os::start_lingering_child.)
[[nodiscard]] auto can_start_lingering_child() -> bool;

} // test::os
