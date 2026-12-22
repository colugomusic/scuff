cmake_minimum_required(VERSION 3.30)
include(../common/macos-arch.cmake)
project(scuff-sbox)
include(../common/util.cmake)
find_package(Boost REQUIRED COMPONENTS headers program_options CONFIG)
find_package(edwin REQUIRED CONFIG)
find_package(ez REQUIRED CONFIG)
find_package(fulog REQUIRED CONFIG)
find_package(Immer REQUIRED CONFIG)
find_package(readerwriterqueue REQUIRED CONFIG)
find_package(tga REQUIRED CONFIG)
find_package(vst3sdk 3.8 REQUIRED CONFIG)
add_subdirectory_if_target_doesnt_already_exist(common scuff::common::sources)
add_executable(scuff-sbox WIN32)
add_executable(scuff::sbox ALIAS scuff-sbox)
target_sources(scuff-sbox PRIVATE
	src/audio.hpp
	src/clap.hpp
	src/clap-data.hpp
	src/cmdline.hpp
	src/data.hpp
	src/device.hpp
	src/device-data.hpp
	src/gui.hpp
	src/main.cpp
	src/main.hpp
	src/msg-proc.hpp
	src/note-routing.hpp
	src/op.hpp
	src/options.hpp
	src/os.hpp
	src/transport.hpp
	src/vst3.hpp
	src/vst3-data.hpp
	src/vst3-module.hpp
	src/window-size.hpp
	$<$<BOOL:${APPLE}>:src/os-mac.mm>
	$<$<BOOL:${LINUX}>:src/os-lin.cpp>
	$<$<NOT:$<BOOL:${WIN32}>>:src/os-posix.hpp>
	$<$<BOOL:${WIN32}>:src/os-win.cpp>
)
list (APPEND scuff-sbox-res
	res/clap-icon-256.tga
)
include(../extern/CMakeRC.cmake)
cmrc_add_resource_library(scuff-sbox-resources ALIAS scuff::sbox::rc NAMESPACE scuff::sbox ${scuff-sbox-res})
target_include_directories(scuff-sbox PRIVATE ${CMAKE_CURRENT_LIST_DIR}/..)
target_link_libraries(scuff-sbox PRIVATE
	Boost::headers
	Boost::program_options
	edwin::edwin
	ez::ez
	fulog::fulog
	immer
	readerwriterqueue::readerwriterqueue
	scuff::common::headers
	scuff::common::sources
	scuff::sbox::rc
	tga::tga-lib
	vst3sdk::sdk_hosting
)
target_compile_options(scuff-sbox PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/W3 /WX /bigobj>)
set_target_properties(scuff-sbox-resources PROPERTIES CXX_STANDARD 23)
set_target_properties(scuff-sbox PROPERTIES CXX_STANDARD 23 EXPORT_NAME sbox)
target_compile_definitions(scuff-sbox PRIVATE
	SMTG_DISABLE_DEFAULT_DIAGNOSTICS # (See the note in scan/CMakeLists.txt.)
	BOOST_INTERPROCESS_SHARED_DIR_FUNC 
	# The tests are left out of the builds which are shipped.
	$<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:DOCTEST_CONFIG_DISABLE>
)
source_group(common REGULAR_EXPRESSION [[scuff/common/]])
# The sandbox's own tests are built into it (except in release builds), and are run by passing it --test.
option(SCUFF_BUILD_SBOX_TESTS "Add the sandbox's tests to CTest" ON)
get_property(scuff-is-multi-config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if (SCUFF_BUILD_SBOX_TESTS AND (scuff-is-multi-config OR NOT CMAKE_BUILD_TYPE MATCHES "^(Release|RelWithDebInfo|MinSizeRel)$"))
	enable_testing()
	# The sandbox may need a display to start. On a headless Linux machine that means a virtual one (xvfb-run.)
	find_program(SCUFF_XVFB_RUN xvfb-run)
	if (SCUFF_XVFB_RUN AND UNIX AND NOT APPLE)
		set(scuff-sbox-test-launcher ${SCUFF_XVFB_RUN} -a)
	endif()
	if (scuff-is-multi-config)
		set(scuff-sbox-test-configs CONFIGURATIONS Debug)
	endif()
	add_test(NAME scuff-sbox-test ${scuff-sbox-test-configs} COMMAND ${scuff-sbox-test-launcher} $<TARGET_FILE:scuff-sbox> --test)
endif()
include(CMakePackageConfigHelpers)
install(TARGETS scuff-sbox EXPORT scuff-sbox-targets DESTINATION bin)
install(EXPORT scuff-sbox-targets FILE scuff-sbox-targets.cmake NAMESPACE scuff:: DESTINATION lib/cmake/scuff-sbox)
configure_package_config_file(
    "${CMAKE_CURRENT_LIST_DIR}/cmake/scuff-sbox-config.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/scuff-sbox-config.cmake"
    INSTALL_DESTINATION lib/cmake/scuff-sbox
)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/scuff-sbox-config.cmake" DESTINATION lib/cmake/scuff-sbox)
