#pragma once

namespace scuff::sbox::main {

// Runs the sandbox (or its tests.) The platform's entry point, in its os-*.cpp file, calls this with the command line
// arguments, as UTF-8.
auto go(int argc, char** argv) -> int;

} // scuff::sbox::main
