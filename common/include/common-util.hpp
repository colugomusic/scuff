#pragma once

#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <flux.hpp>
#include <vector>

namespace scuff {
namespace util {

[[nodiscard]] static
auto to_upper(std::string_view s) -> std::string {
	// toupper wants an unsigned char (or EOF.) Passing it a char which is negative is undefined.
	const auto fn = [](char c) { return static_cast<char>(std::toupper(static_cast<unsigned char>(c))); };
	return flux::ref(s).map(fn).to<std::string>();
}

// Paths cross process boundaries (command lines, JSON, messages) as UTF-8. On Windows, std::filesystem::path's
// conversions to and from std::string use the ANSI code page instead (and throw for characters which aren't in it),
// so these are used for every path which goes to or comes from another process.
[[nodiscard]] static
auto path_from_utf8(std::string_view s) -> std::filesystem::path {
	return std::filesystem::path{std::u8string_view{reinterpret_cast<const char8_t*>(s.data()), s.size()}};
}

[[nodiscard]] static
auto path_to_utf8(const std::filesystem::path& p) -> std::string {
	const auto s = p.u8string();
	return std::string{reinterpret_cast<const char*>(s.data()), s.size()};
}

[[nodiscard]] static
auto has_extension_case_insensitive(const std::filesystem::path& path, std::string_view ext) -> bool {
	return to_upper(path_to_utf8(path.extension())) == to_upper(ext);
}

// Splits a list (e.g. of paths, like the CLAP_PATH environment variable) at each delimiter. Empty entries ("a;;b", or
// a delimiter at the end) are left out. An empty path would otherwise mean the current directory.
template <typename Char> [[nodiscard]] static
auto split_list(std::basic_string_view<Char> list, Char delimiter) -> std::vector<std::basic_string_view<Char>> {
	std::vector<std::basic_string_view<Char>> out;
	while (!list.empty()) {
		const auto pos   = list.find(delimiter);
		const auto entry = list.substr(0, pos);
		if (!entry.empty()) {
			out.push_back(entry);
		}
		if (pos == std::basic_string_view<Char>::npos) {
			break;
		}
		list.remove_prefix(pos + 1);
	}
	return out;
}

} // util
} // scuff
