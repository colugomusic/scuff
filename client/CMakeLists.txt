cmake_minimum_required(VERSION 3.30)
project(scuff-client)
include(../common/util.cmake)
option (SCUFF_BUILD_CLIENT_TESTS "Build the client tests" OFF)
find_package(Boost 1.86.0 REQUIRED COMPONENTS filesystem headers process program_options CONFIG)
find_package(clap REQUIRED CONFIG)
find_package(ez REQUIRED CONFIG)
find_package(fulog REQUIRED CONFIG)
find_package(Immer REQUIRED CONFIG)
find_package(nlohmann_json REQUIRED CONFIG)
find_package(readerwriterqueue REQUIRED CONFIG)
add_subdirectory_if_target_doesnt_already_exist(common scuff::common::sources)
add_subdirectory_if_target_doesnt_already_exist(sbox   scuff::sbox)
add_subdirectory_if_target_doesnt_already_exist(scan   scuff::scan)
set(sbox_target_file $<TARGET_FILE:scuff::sbox>)	
set(scan_target_file $<TARGET_FILE:scuff::scan>)
source_group(common REGULAR_EXPRESSION [[scuff/common/]])
# Library ######################################################################
add_library(scuff-client STATIC ${scuff-client-src})
add_library(scuff::client ALIAS scuff-client)
target_sources(scuff-client PUBLIC
	FILE_SET HEADERS
	BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/include
	FILES
		${CMAKE_CURRENT_SOURCE_DIR}/include/scuff/client.hpp
		${CMAKE_CURRENT_SOURCE_DIR}/include/scuff/device-state.hpp
		${CMAKE_CURRENT_SOURCE_DIR}/include/scuff/managed.hpp
)
target_sources(scuff-client PRIVATE
	src/client.cpp
	src/data.hpp
	src/scan.hpp
	src/ui.hpp
	src/ui-types.hpp
)
target_include_directories(scuff-client PRIVATE
	include/scuff
	../extern/subprocess
	${CMAKE_CURRENT_LIST_DIR}/..
	${CMAKE_CURRENT_LIST_DIR}/../common
)
target_link_libraries(scuff-client INTERFACE
	scuff::common::headers
)
target_link_libraries(scuff-client PRIVATE
	$<BUILD_INTERFACE:
		Boost::filesystem
		Boost::headers
		Boost::process
		clap
		ez::ez
		fulog::fulog
		immer
		nlohmann_json::nlohmann_json
		readerwriterqueue::readerwriterqueue
		scuff::common::sources
	>
)
target_compile_features(scuff-client PUBLIC
	cxx_std_23
)
target_compile_options(scuff-client PRIVATE
	$<$<CXX_COMPILER_ID:MSVC>:/W3 /WX /bigobj>
)
# The client library provides boost::interprocess::ipcdetail::get_shared_dir(), which this tells Boost.Interprocess to
# call. It's PUBLIC because it changes inline Boost code: a host which also uses Boost.Interprocess has to be built with
# it too, or the two would have different definitions of the same functions. (The host gets the library's shared
# directory, and mustn't provide a get_shared_dir() of its own.)
target_compile_definitions(scuff-client PUBLIC
	BOOST_INTERPROCESS_SHARED_DIR_FUNC
)
set_target_properties(scuff-client PROPERTIES EXPORT_NAME client)
# Install ######################################################################
include(CMakePackageConfigHelpers)
install(TARGETS scuff-client EXPORT scuff-client-targets FILE_SET HEADERS DESTINATION include/scuff)
install(EXPORT scuff-client-targets FILE scuff-client-targets.cmake NAMESPACE scuff:: DESTINATION lib/cmake/scuff-client)
configure_package_config_file(
	"${CMAKE_CURRENT_LIST_DIR}/cmake/scuff-client-config.cmake.in"
	"${CMAKE_CURRENT_BINARY_DIR}/scuff-client-config.cmake"
	INSTALL_DESTINATION lib/cmake/scuff-client
)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/scuff-client-config.cmake" DESTINATION lib/cmake/scuff-client)
# Tests ########################################################################
if (SCUFF_BUILD_CLIENT_TESTS)
	# A small CLAP plugin the tests can rely on being installed.
	add_library(scuff-test-plugin MODULE
		test/plugin/test-plugin.cpp
		test/plugin/test-plugin-os.hpp
		$<$<BOOL:${WIN32}>:test/plugin/test-plugin-os-win.cpp>
		$<$<NOT:$<BOOL:${WIN32}>>:test/plugin/test-plugin-os-posix.cpp>
	)
	target_link_libraries(scuff-test-plugin PRIVATE clap)
	target_compile_features(scuff-test-plugin PRIVATE cxx_std_23)
	set_target_properties(scuff-test-plugin PROPERTIES
		PREFIX ""
		OUTPUT_NAME "scuff-test"
		SUFFIX ".clap"
		LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-plugins"
	)
	list (APPEND scuff-client-test-src
		test/src/main.cpp
		test/src/test-concurrency.cpp
		test/src/test-lifecycle.cpp
		test/src/test-regressions.cpp
		test/src/test-robustness.cpp
		test/src/test-features.cpp
		test/src/test-notes.cpp
		test/src/test-rescan.cpp
		test/src/test-signaling.cpp
		test/src/test-utils.hpp
		test/src/test-os.hpp
		$<$<BOOL:${WIN32}>:test/src/test-os-win.cpp>
		$<$<NOT:$<BOOL:${WIN32}>>:test/src/test-os-posix.cpp>
	)
	add_executable(scuff-client-test ${scuff-client-test-src})
	add_executable(scuff::client::test ALIAS scuff-client-test)
	add_dependencies(scuff-client-test scuff::sbox)
	add_dependencies(scuff-client-test scuff::scan)
	add_dependencies(scuff-client-test scuff-test-plugin)
	target_include_directories(scuff-client-test PRIVATE
		${CMAKE_CURRENT_LIST_DIR}/..
	)
	# The tests of the low-level pieces include the common headers, which have dependencies of their own.
	find_package(CsLibGuarded REQUIRED CONFIG)
	target_include_directories(scuff-client-test PRIVATE
		${CMAKE_CURRENT_LIST_DIR}/../common/include
	)
	target_link_libraries(scuff-client-test
		Boost::program_options
		Boost::filesystem
		clap
		CsLibGuarded::CsLibGuarded
		scuff::client
		scuff::common::sources
	)
	if (APPLE)
	target_link_libraries(scuff-client-test "-framework Foundation" "-framework CoreData")
	endif()
	target_compile_options(scuff-client-test PRIVATE
		$<$<CXX_COMPILER_ID:MSVC>:/W3 /WX>
	)
	set_target_properties(scuff-client-test PROPERTIES
		CXX_STANDARD 23
		EXPORT_NAME client
	)
	# The sandbox needs a display to start, even though no window ever shows. On a headless Linux machine
	# that means a virtual one (xvfb-run, from the xvfb package.)
	find_program(SCUFF_XVFB_RUN xvfb-run)
	if (SCUFF_XVFB_RUN AND UNIX AND NOT APPLE)
		set(scuff-test-launcher ${SCUFF_XVFB_RUN} -a)
	endif()
	add_test(NAME scuff-client-test COMMAND ${scuff-test-launcher} $<TARGET_FILE:scuff-client-test>)
	target_compile_definitions(scuff-client-test PRIVATE
		SBOX_EXE_PATH="${sbox_target_file}"
		SCAN_EXE_PATH="${scan_target_file}"
		TEST_PLUGIN_DIR="${CMAKE_CURRENT_BINARY_DIR}/test-plugins"
		$<$<CXX_COMPILER_ID:MSVC>:DOCTEST_CONFIG_USE_STD_HEADERS>
		$<$<CXX_COMPILER_ID:MSVC>:_CRT_SECURE_NO_WARNINGS>
	)
endif()
