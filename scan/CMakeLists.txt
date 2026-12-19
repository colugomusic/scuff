cmake_minimum_required(VERSION 3.30)
include(../common/macos-arch.cmake)
project(scuff-scan)
include(../common/util.cmake)
find_package(Boost REQUIRED COMPONENTS headers program_options CONFIG)
find_package(nlohmann_json REQUIRED CONFIG)
find_package(vst3sdk 3.8 REQUIRED CONFIG)
add_subdirectory_if_target_doesnt_already_exist(common scuff::common::sources)
add_executable(scuff-scan WIN32)
add_executable(scuff::scan ALIAS scuff-scan)
target_sources(scuff-scan PRIVATE
	src/main.cpp
	src/main.hpp
	$<$<BOOL:${WIN32}>:src/os-win.cpp>
	$<$<NOT:$<BOOL:${WIN32}>>:src/os-posix.cpp>
)
set_target_properties(scuff-scan PROPERTIES CXX_STANDARD 23)
set_target_properties(scuff-scan PROPERTIES EXPORT_NAME scan)
target_link_libraries(scuff-scan PRIVATE
	Boost::headers
	Boost::program_options
	nlohmann_json::nlohmann_json
	vst3sdk::sdk_hosting
	scuff::common::headers
	scuff::common::sources
)
if (APPLE)
	target_link_libraries(scuff-scan PRIVATE "-framework Foundation" "-framework CoreFoundation")
endif()
# The VST3 SDK's fplatform.h changes MSVC's warning settings for everything which includes it (it turns C4244 off, and
# C4189 up to level 3), unless this is defined. Our warnings are ours to decide.
target_compile_definitions(scuff-scan PRIVATE SMTG_DISABLE_DEFAULT_DIAGNOSTICS)
target_compile_options(scuff-scan PRIVATE
	$<$<CXX_COMPILER_ID:MSVC>:/W3 /WX>
)
source_group(common REGULAR_EXPRESSION [[scuff/common/]])
include(CMakePackageConfigHelpers)
install(TARGETS scuff-scan EXPORT scuff-scan-targets DESTINATION bin)
install(EXPORT scuff-scan-targets FILE scuff-scan-targets.cmake NAMESPACE scuff:: DESTINATION lib/cmake/scuff-scan)
configure_package_config_file(
    "${CMAKE_CURRENT_LIST_DIR}/cmake/scuff-scan-config.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/scuff-scan-config.cmake"
    INSTALL_DESTINATION lib/cmake/scuff-scan
)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/scuff-scan-config.cmake" DESTINATION lib/cmake/scuff-scan)