#pragma once

#include "data.hpp"
#include <vector>

namespace scuff::sbox::os {

[[nodiscard]] auto make_clap_window_ref(edwin::window* wnd) -> clap_window_t;
// Whether edwin destroys a window itself when the user closes it. (It doesn't on macOS, where it leaves the window
// object alone, so we have to destroy it.)
[[nodiscard]] auto edwin_destroys_windows_closed_by_user() -> bool;
// Whether plugins are offered posix-fd-support (CLAP_EXT_POSIX_FD_SUPPORT.) Only where there are POSIX file descriptors.
[[nodiscard]] auto has_posix_fd_support() -> bool;
// The registered file descriptors which are ready, each with what it's ready for (only what it's registered for.)
// Doesn't wait. Returns nothing where there is no posix-fd-support.
[[nodiscard]] auto poll_fds(const std::vector<clap::device_service_data::fd_registration>& fds) -> std::vector<clap::device_service_data::fd_registration>;

} // scuff::sbox::os