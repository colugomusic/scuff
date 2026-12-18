#include "common-os.hpp"
#include "main.hpp"
#include "os.hpp"
#include "os-posix.hpp"
#include <edwin-ext.hpp>

namespace scuff::sbox::os {

auto make_clap_window_ref(edwin::window* wnd) -> clap_window_t {
	clap_window_t ref;
	ref.api = scuff::os::get_clap_window_api();
	ref.x11 = edwin::get_xwindow(*wnd);
	return ref;
}

auto edwin_destroys_windows_closed_by_user() -> bool {
	return true;
}

auto has_posix_fd_support() -> bool {
	return true;
}

auto poll_fds(const std::vector<clap::device_service_data::fd_registration>& fds) -> std::vector<clap::device_service_data::fd_registration> {
	return posix::poll_fds(fds);
}

} // scuff::sbox::os

// The entry point. Command line arguments are already UTF-8 here.
auto main(int argc, char* argv[]) -> int {
	return scuff::sbox::main::go(argc, argv);
}
