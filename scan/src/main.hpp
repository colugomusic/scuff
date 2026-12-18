#pragma once

namespace scanner {

// Runs the scanner. The platform's entry point, in its os-*.cpp file, calls this with the command line arguments, as
// UTF-8.
auto main(int argc, const char* argv[]) -> int;

} // scanner
