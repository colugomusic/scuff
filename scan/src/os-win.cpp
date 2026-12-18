// The scanner's entry point on Windows.

#include "common-os.hpp"
#include "main.hpp"
#include <cstdlib>
#include <string>
#include <vector>
#include <Windows.h>

// The arguments (plugin file paths) are UTF-8, but the narrow command line which Windows gives a program is in the
// ANSI code page. So the wide one is converted instead.
static auto main_with_utf8_args() -> int {
	std::vector<std::string> args;
	try             { args = scuff::os::get_utf8_command_line(); }
	catch (...)     { return EXIT_FAILURE; }
	std::vector<const char*> argv;
	for (const auto& arg : args) {
		argv.push_back(arg.c_str());
	}
	return scanner::main(static_cast<int>(argv.size()), argv.data());
}

#if !SCUFF_SCAN_CONSOLE
int CALLBACK WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
	return main_with_utf8_args();
}
#else
auto main(int, const char*[]) -> int {
	return main_with_utf8_args();
}
#endif
