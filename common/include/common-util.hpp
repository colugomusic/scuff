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

[[nodiscard]] static
auto has_extension_case_insensitive(const std::filesystem::path& path, std::string_view ext) -> bool {
	return to_upper(path.extension().string()) == to_upper(ext);
}

} // util
} // scuff
