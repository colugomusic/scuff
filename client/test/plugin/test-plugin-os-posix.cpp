#include "test-plugin-os.hpp"
#include <unistd.h>

namespace plugin_os {

auto start_lingering_child() -> void {
	// A child made by fork has everything the parent had open.
	if (fork() == 0) {
		sleep(20);
		_exit(0);
	}
}

} // plugin_os
