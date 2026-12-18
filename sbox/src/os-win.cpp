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

auto get_vst3_parent(edwin::window* wnd) -> void* {
	return edwin::get_hwnd(*wnd);
}

auto get_vst3_platform_type() -> Steinberg::FIDString {
	return Steinberg::kPlatformTypeHWND;
}

auto make_vst3_frame_ext(sbox::device_service*, Steinberg::FUnknown*) -> std::unique_ptr<vst3_frame_ext> {
	return nullptr;
}

// The process is per-monitor DPI-aware (see WinMain), so the window's sizes are in physical pixels, and the editor has to
// draw itself at the DPI of the window's monitor.
auto get_editor_scale(const edwin::window& wnd) -> std::optional<double> {
	return edwin::get_scale(wnd).value;
}

auto edwin_destroys_windows_closed_by_user() -> bool {
	return true;
}

// Windows has no POSIX file descriptors to offer.
auto has_posix_fd_support() -> bool {
	return false;
}

auto poll_fds(const std::vector<sbox::fd_watch>&) -> std::vector<sbox::fd_watch> {
	return {};
}

} // scuff::sbox::os

// The entry point. The narrow command line which Windows gives a program is in the ANSI code page. The arguments are
// UTF-8, so they're taken from the wide command line instead.
//
// The process is per-monitor DPI-aware, so that Windows doesn't scale editors (making them blurry.) Each editor is told
// the scale of its window's monitor instead, and told again when the window moves to a monitor with a different one.
// This is done before anything else, because it can't be changed once there's a window.
int CALLBACK WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	std::vector<std::string> args;
	try                               { args = scuff::os::get_utf8_command_line(); }
	catch (const std::exception& err) { fu::log(std::format("ERROR: {}", err.what())); return EXIT_FAILURE; }
	std::vector<char*> argv;
	for (auto& arg : args) {
		argv.push_back(arg.data());
	}
	return scuff::sbox::main::go(static_cast<int>(argv.size()), argv.data());
}
