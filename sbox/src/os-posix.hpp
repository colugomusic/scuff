#pragma once

// What the POSIX platforms (Linux and macOS) have in common. Included by their os-*.cpp files only.

#include "os.hpp"
#include <algorithm>
#include <poll.h>
#include <vector>

namespace scuff::sbox::os::posix {

[[nodiscard]] inline
auto poll_fds(const std::vector<sbox::fd_watch>& fds) -> std::vector<sbox::fd_watch> {
	std::vector<sbox::fd_watch> ready;
	if (fds.empty()) {
		return ready;
	}
	std::vector<pollfd> pfds;
	pfds.reserve(fds.size());
	for (const auto& r : fds) {
		short events = 0;
		if (r.flags & sbox::fd_flags::read)  { events |= POLLIN; }
		if (r.flags & sbox::fd_flags::write) { events |= POLLOUT; }
		pfds.push_back({r.fd, events, 0});
	}
	if (::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 0) <= 0) {
		return ready;
	}
	for (size_t i = 0; i < pfds.size(); i++) {
		const auto revents = pfds[i].revents;
		if (revents == 0) {
			continue;
		}
		uint32_t flags = 0;
		if (revents & POLLIN)                         { flags |= sbox::fd_flags::read; }
		if (revents & POLLOUT)                        { flags |= sbox::fd_flags::write; }
		if (revents & (POLLERR | POLLHUP | POLLNVAL)) { flags |= sbox::fd_flags::error; }
		flags &= fds[i].flags;
		if (flags) {
			ready.push_back({fds[i].fd, flags});
		}
	}
	return ready;
}

} // scuff::sbox::os::posix
