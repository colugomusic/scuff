#pragma once

// std::jthread and std::stop_token aren't available everywhere (Apple's libc++ doesn't have them yet.)
// These aliases are what the rest of the code uses. It doesn't add anything to namespace std, which isn't allowed.

#if defined(__apple_build_version__)
#include "third-party/jthread.hpp"
namespace scuff {
using jthread     = nonstd::jthread;
using stop_source = nonstd::stop_source;
using stop_token  = nonstd::stop_token;
}
#else
#include <stop_token>
#include <thread>
namespace scuff {
using jthread     = std::jthread;
using stop_source = std::stop_source;
using stop_token  = std::stop_token;
}
#endif
