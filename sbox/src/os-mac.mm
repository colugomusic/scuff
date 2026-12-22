#include "common-os.hpp"
#include "edwin-ext.hpp"
#include "main.hpp"
#include "os.hpp"
#include "os-posix.hpp"
namespace scuff::sbox::os {

auto make_clap_window_ref(edwin::window* wnd) -> clap_window_t {
    clap_window_t ref;
    ref.api   = scuff::os::get_clap_window_api();
    ref.cocoa = edwin::get_nsview(*wnd);
    return ref;
}

auto get_vst3_parent(edwin::window* wnd) -> void* {
    return edwin::get_nsview(*wnd);
}

auto make_vst3_frame_ext(sbox::device_service*, Steinberg::FUnknown*) -> std::unique_ptr<vst3_frame_ext> {
    return nullptr;
}

// Sizes are in points, which macOS scales itself. (A CLAP plugin mustn't be given a scale for a cocoa window.)
auto get_editor_scale(const edwin::window&) -> std::optional<double> {
	return std::nullopt;
}

// (Edwin makes the process a regular application, with a Dock icon, only if it has no activation policy which allows
// windows yet.)
auto hide_from_dock() -> void {
	[[NSApplication sharedApplication] setActivationPolicy: NSApplicationActivationPolicyAccessory];
}

auto has_posix_fd_support() -> bool {
	return true;
}

auto poll_fds(const std::vector<sbox::fd_watch>& fds) -> std::vector<sbox::fd_watch> {
	return posix::poll_fds(fds);
}

} // scuff::sbox::os

// The entry point. Command line arguments are already UTF-8 here.
auto main(int argc, char* argv[]) -> int {
	return scuff::sbox::main::go(argc, argv);
}
