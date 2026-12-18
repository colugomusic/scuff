// The scanner's entry point on Linux and macOS.

#include "main.hpp"

// Command line arguments are already UTF-8 here.
auto main(int argc, const char* argv[]) -> int {
	return scanner::main(argc, argv);
}
