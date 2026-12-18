#include "test-plugin-os.hpp"

namespace plugin_os {

// Not supported on Windows.
auto start_lingering_child() -> void {}

} // plugin_os
