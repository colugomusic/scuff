# Every scuff binary is a universal (fat) binary on macOS, so that it runs natively on both Apple silicon and Intel Macs.
# (The dependencies have to be built universal too.) Included before project(), so that the compiler checks use it too.
set(CMAKE_OSX_ARCHITECTURES arm64;x86_64)
