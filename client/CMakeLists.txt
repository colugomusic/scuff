cmake_minimum_required(VERSION 3.30)
include(../common/macos-arch.cmake)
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
add_library(scuff-client STATIC)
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
	add_library(scuff-test-clap-plugin MODULE
		test/plugin/test-clap-plugin.cpp
		test/plugin/test-plugin-os.hpp
		$<$<BOOL:${WIN32}>:test/plugin/test-plugin-os-win.cpp>
		$<$<NOT:$<BOOL:${WIN32}>>:test/plugin/test-plugin-os-posix.cpp>
	)
	target_link_libraries(scuff-test-clap-plugin PRIVATE clap)
	target_compile_features(scuff-test-clap-plugin PRIVATE cxx_std_23)
	set_target_properties(scuff-test-clap-plugin PROPERTIES
		PREFIX ""
		OUTPUT_NAME "scuff-test"
		SUFFIX ".clap"
		LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/test-plugins"
	)
	# The VST3 counterpart (see test-vst3-plugin.cpp), built as a VST3 bundle: scuff-test.vst3/Contents/<arch>/...
	# It goes in a directory of its own, so the CLAP tests' scans of TEST_PLUGIN_DIR don't find it.
	find_package(vst3sdk 3.8 REQUIRED CONFIG)
	set(scuff-test-vst3-dir    "${CMAKE_CURRENT_BINARY_DIR}/test-plugins-vst3")
	set(scuff-test-vst3-bundle "${scuff-test-vst3-dir}/scuff-test.vst3")
	add_library(scuff-test-vst3-plugin MODULE
		test/plugin/test-vst3-plugin.cpp
		test/plugin/test-plugin-os.hpp
		test/plugin/test-plugin-os-vst3.hpp
		$<$<BOOL:${WIN32}>:test/plugin/test-plugin-os-win.cpp>
		$<$<NOT:$<BOOL:${WIN32}>>:test/plugin/test-plugin-os-posix.cpp>
		$<$<BOOL:${WIN32}>:test/plugin/test-plugin-os-win-vst3.cpp>
		$<$<PLATFORM_ID:Darwin>:test/plugin/test-plugin-os-mac-vst3.cpp>
		$<$<PLATFORM_ID:Linux>:test/plugin/test-plugin-os-lin-vst3.cpp>
	)
	target_link_libraries(scuff-test-vst3-plugin PRIVATE vst3sdk::sdk vst3sdk::plugin_entry)
	target_compile_features(scuff-test-vst3-plugin PRIVATE cxx_std_23)
	# Only the module's entry points are exported (they're marked SMTG_EXPORT_SYMBOL.)
	set_target_properties(scuff-test-vst3-plugin PROPERTIES
		PREFIX ""
		OUTPUT_NAME "scuff-test"
		CXX_VISIBILITY_PRESET hidden
		VISIBILITY_INLINES_HIDDEN ON
	)
	# The bundle's layout is fixed, so the binary has to go exactly where it's put. ("$<0:>" is an empty generator
	# expression: with one in the path, a multi-config generator, like Visual Studio's, doesn't add a folder for the
	# configuration (Debug/, Release/...) at the end of it.)
	if (APPLE)
		set_target_properties(scuff-test-vst3-plugin PROPERTIES
			BUNDLE TRUE
			BUNDLE_EXTENSION "vst3"
			LIBRARY_OUTPUT_DIRECTORY "${scuff-test-vst3-dir}$<0:>"
		)
	else()
		# The architecture folder names are the ones in the VST3 documentation (Plugin Format.)
		if (WIN32)
			if (CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|arm64|aarch64")
				set(scuff-test-vst3-arch "arm64-win")
			else()
				set(scuff-test-vst3-arch "x86_64-win")
			endif()
			set(scuff-test-vst3-suffix ".vst3")
		else()
			set(scuff-test-vst3-arch "${CMAKE_SYSTEM_PROCESSOR}-linux")
			set(scuff-test-vst3-suffix ".so")
		endif()
		set_target_properties(scuff-test-vst3-plugin PROPERTIES
			SUFFIX "${scuff-test-vst3-suffix}"
			LIBRARY_OUTPUT_DIRECTORY "${scuff-test-vst3-bundle}/Contents/${scuff-test-vst3-arch}$<0:>"
		)
	endif()
	if (TARGET vst3sdk::validator)
		# The SDK's validator checks the plugin against the VST3 rules (and exercises it in ways the scuff tests don't.)
		add_test(NAME scuff-test-vst3-plugin-validator COMMAND $<TARGET_FILE:vst3sdk::validator> "${scuff-test-vst3-bundle}")
	endif()
	list (APPEND scuff-client-test-src
		test/src/main.cpp
		test/src/test-clap-concurrency.cpp
		test/src/test-clap-lifecycle.cpp
		test/src/test-clap-regressions.cpp
		test/src/test-clap-robustness.cpp
		test/src/test-clap-features.cpp
		test/src/test-clap-notes.cpp
		test/src/test-clap-rescan.cpp
		test/src/test-signaling.cpp
		test/src/test-vst3-devices.cpp
		test/src/test-vst3-features.cpp
		test/src/test-vst3-gui.cpp
		test/src/test-vst3-notes.cpp
		test/src/test-vst3-plugin.cpp
		test/src/test-vst3-scan.cpp
		test/src/test-utils.hpp
		test/src/test-os.hpp
		$<$<BOOL:${WIN32}>:test/src/test-os-win.cpp>
		$<$<NOT:$<BOOL:${WIN32}>>:test/src/test-os-posix.cpp>
	)
	add_executable(scuff-client-test ${scuff-client-test-src})
	add_executable(scuff::client::test ALIAS scuff-client-test)
	add_dependencies(scuff-client-test scuff::sbox)
	add_dependencies(scuff-client-test scuff::scan)
	add_dependencies(scuff-client-test scuff-test-clap-plugin)
	add_dependencies(scuff-client-test scuff-test-vst3-plugin)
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
		vst3sdk::sdk_hosting
		scuff::common::sources
	)
	if (UNIX AND NOT APPLE)
		# The GUI tests set the X server's resources (where the desktop's scale comes from), and look at windows.
		find_package(X11 REQUIRED)
		target_link_libraries(scuff-client-test X11::X11)
	endif()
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
		TEST_VST3_PLUGIN_DIR="${scuff-test-vst3-dir}"
		$<$<CXX_COMPILER_ID:MSVC>:DOCTEST_CONFIG_USE_STD_HEADERS>
		$<$<CXX_COMPILER_ID:MSVC>:_CRT_SECURE_NO_WARNINGS>
	)
endif()
