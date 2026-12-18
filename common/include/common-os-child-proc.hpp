#pragma once

#include <filesystem>
#include <string>
#include <vector>

#if defined(_WIN32)

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <boost/process.hpp>
#include <boost/process/v1/async.hpp>
#include <boost/process/v1/child.hpp>
#include <boost/process/v1/windows.hpp>
#include "common-util.hpp"

namespace bp = boost::process;

namespace scuff::os {

// The arguments are UTF-8. They're passed on as UTF-16, so that the command line isn't converted to the ANSI code page
// (which would garble any path which isn't in it.)
template<typename... BoostArgs> [[nodiscard]] static
auto start_child_process(const std::filesystem::path& exe, const std::vector<std::string>& args, BoostArgs&&... boost_args) -> bp::v1::child {
	std::vector<std::wstring> wargs;
	wargs.reserve(args.size());
	for (const auto& arg : args) {
		wargs.push_back(util::path_from_utf8(arg).native());
	}
	return bp::v1::child{bp::v1::exe = exe.native(), bp::v1::args = wargs, bp::v1::windows::hide, std::forward<BoostArgs>(boost_args)...};
}

} // scuff::os

#elif defined(__APPLE__)

#include <unistd.h>
#include <boost/process.hpp>
#include <boost/process/v1/child.hpp>

namespace bp = boost::process;

namespace scuff::os {

template<typename... BoostArgs> [[nodiscard]] static
auto start_child_process(const std::filesystem::path& exe, const std::vector<std::string>& args, BoostArgs&&... boost_args) -> bp::v1::child {
	return bp::v1::child{exe.native(), args, std::forward<BoostArgs>(boost_args)...};
}

} // scuff::os

#elif defined(__linux__)

#include <unistd.h>
#include <boost/process.hpp>
#include <boost/process/v1/child.hpp>

namespace bp = boost::process;

namespace scuff::os {

template<typename... BoostArgs> [[nodiscard]] static
auto start_child_process(const std::filesystem::path& exe, const std::vector<std::string>& args, BoostArgs&&... boost_args) -> bp::v1::child {
	return bp::v1::child{exe.native(), args, std::forward<BoostArgs>(boost_args)...};
}

} // scuff::os

#endif
