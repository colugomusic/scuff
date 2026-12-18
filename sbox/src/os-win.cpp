#include "common-os.hpp"
#include "main.hpp"
#include "os.hpp"
#include <fulog.hpp>
#include <cstdlib>
#include <format>
#include <string>
#include <vector>
#include <edwin-ext.hpp>
#include <Windows.h>

namespace scuff::sbox::os {

auto make_clap_window_ref(edwin::window* wnd) -> clap_window_t {
	clap_window_t ref;
	ref.api   = scuff::os::get_clap_window_api();
	ref.win32 = edwin::get_hwnd(*wnd);
	return ref;
}

auto edwin_destroys_windows_closed_by_user() -> bool {
	return true;
}

// Windows has no POSIX file descriptors to offer.
auto has_posix_fd_support() -> bool {
	return false;
}

auto poll_fds(const std::vector<clap::device_service_data::fd_registration>&) -> std::vector<clap::device_service_data::fd_registration> {
	return {};
}

} // scuff::sbox::os

// The entry point. The narrow command line which Windows gives a program is in the ANSI code page. The arguments are
// UTF-8, so they're taken from the wide command line instead.
int CALLBACK WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
	std::vector<std::string> args;
	try                               { args = scuff::os::get_utf8_command_line(); }
	catch (const std::exception& err) { fu::log(std::format("ERROR: {}", err.what())); return EXIT_FAILURE; }
	std::vector<char*> argv;
	for (auto& arg : args) {
		argv.push_back(arg.data());
	}
	return scuff::sbox::main::go(static_cast<int>(argv.size()), argv.data());
}
