#pragma once

#include "data.hpp"
#include <memory>
#include <optional>
#include <vector>

namespace scuff::sbox::os {

[[nodiscard]] auto make_clap_window_ref(edwin::window* wnd) -> clap_window_t;
// The window, as a VST3 editor view is given it (IPlugView::attached): an X11 window ID, an HWND or an NSView*.
[[nodiscard]] auto get_vst3_parent(edwin::window* wnd) -> void*;
// What a platform adds to a VST3 editor's frame: interfaces which the frame doesn't implement itself. (On Linux, where
// there's no event loop which every program in the process shares, the editor's run loop (Linux::IRunLoop), whose timers
// and file descriptors the main loop calls back. Nothing on the other platforms.)
class vst3_frame_ext {
public:
	virtual ~vst3_frame_ext() = default;
	// As FUnknown::queryInterface, for what the frame doesn't have itself.
	virtual auto query_interface(const Steinberg::TUID iid, void** obj) -> Steinberg::tresult = 0;
	// The editor is being closed. Everything it registered is unregistered (a plugin which forgets to would otherwise be
	// called after its editor was gone), and a call after this is ignored.
	virtual auto detach() -> void = 0;
};
// Nothing where the platform adds nothing. `frame` is the frame (it's what queryInterface on the extension's interfaces
// gives back for anything they don't have themselves.)
[[nodiscard]] auto make_vst3_frame_ext(sbox::device_service* service, Steinberg::FUnknown* frame) -> std::unique_ptr<vst3_frame_ext>;
// How much bigger a plugin's editor should draw itself in the window (what it's given in CLAP's set_scale and VST3's
// IPlugViewContentScaleSupport): the window's scale (edwin::get_scale.) Nothing where sizes are logical and the platform
// scales the editor itself (macOS), which is where plugins aren't to be given a scale.
[[nodiscard]] auto get_editor_scale(const edwin::window& wnd) -> std::optional<double>;
// Stops this process from looking like an application of its own, separate from the host: on macOS it would otherwise have
// a Dock icon and a menu bar. It can still show windows. Call it before edwin::app_beg. Does nothing on the other
// platforms, where only windows show up (and a window with an owner has no taskbar button.)
auto hide_from_dock() -> void;
// Whether plugins are offered posix-fd-support (CLAP_EXT_POSIX_FD_SUPPORT, and VST3 IRunLoop event handlers on Linux.) Only where there are POSIX file descriptors.
[[nodiscard]] auto has_posix_fd_support() -> bool;
// The registered file descriptors which are ready, each with what it's ready for (only what it's registered for.)
// Doesn't wait. Returns nothing where there is no posix-fd-support.
[[nodiscard]] auto poll_fds(const std::vector<sbox::fd_watch>& fds) -> std::vector<sbox::fd_watch>;

} // scuff::sbox::os