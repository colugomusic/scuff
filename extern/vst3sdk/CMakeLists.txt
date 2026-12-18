# The parts of the Steinberg VST 3 SDK which scuff uses, as an installable CMake package.
#
# The SDK's own CMake project has no install rules, so it can't be used with find_package. This project fetches the SDK
# sources and builds the libraries itself (with the same source lists as the SDK's cmake/modules/SMTG_VST3_SDK.cmake),
# then installs them, with their headers, as the package 'vst3sdk':
#
#   find_package(vst3sdk REQUIRED CONFIG)
#
#   vst3sdk::pluginterfaces  The VST 3 interfaces.
#   vst3sdk::base            The SDK's base library.
#   vst3sdk::sdk_common      Shared by hosts and plug-ins (string conversion, .vstpreset files, ...).
#   vst3sdk::sdk_hosting     For hosts: module loading (bundle layout, ModuleEntry/InitDll/bundleEntry), the host
#                            classes (IHostApplication, IMessage, IAttributeList), parameter changes, event lists,
#                            process data, connection proxies, memory streams.
#   vst3sdk::sdk             For plug-ins: AudioEffect, EditController, the plug-in factory, ...
#   vst3sdk::plugin_entry    For plug-ins: the platform's module entry points (ModuleEntry/ModuleExit, InitDll/ExitDll or
#                            bundleEntry/bundleExit, and GetPluginFactory's module glue.) Its source is compiled into
#                            the plug-in which links to it, because a static library's exported entry points would be
#                            dropped by the linker.
#   vst3sdk::validator       The SDK's command line plug-in validator (if VST3SDK_BUILD_VALIDATOR is ON.)
#
# It's installed by dip (see scuff's .dip/registry.yml, which refers to this directory with a 'path' key.) dip copies
# this directory once, so after changing it, run dip with --reacquire vst3sdk.
#
# The VST 3 SDK is MIT licensed since version 3.8 (VSTGUI and the mda examples, which aren't used here, are BSD-like.)
cmake_minimum_required(VERSION 3.30)
project(vst3sdk VERSION 3.8.1 LANGUAGES C CXX)
if (APPLE)
	enable_language(OBJCXX)
endif()

set(VST3SDK_GIT_REPOSITORY "https://github.com/steinbergmedia/vst3sdk.git" CACHE STRING "Where the VST 3 SDK is fetched from.")
set(VST3SDK_GIT_TAG        "v3.8.1_build_84"                               CACHE STRING "Which version of the VST 3 SDK is fetched.")
option(VST3SDK_BUILD_VALIDATOR "Build and install the SDK's plug-in validator" ON)

# Only the sources are wanted, not the SDK's own CMake project: SOURCE_SUBDIR names a directory with no CMakeLists.txt
# in it, so FetchContent_MakeAvailable doesn't add it. (Set FETCHCONTENT_SOURCE_DIR_VST3SDK_SRC to use an SDK which is
# already on disk.)
include(FetchContent)
FetchContent_Declare(vst3sdk_src
	GIT_REPOSITORY "${VST3SDK_GIT_REPOSITORY}"
	GIT_TAG        "${VST3SDK_GIT_TAG}"
	GIT_SHALLOW    TRUE
	GIT_SUBMODULES base pluginterfaces public.sdk
	GIT_PROGRESS   TRUE
	SOURCE_SUBDIR  "there-is-no-cmake-project-here"
)
FetchContent_MakeAvailable(vst3sdk_src)
set(SDK "${vst3sdk_src_SOURCE_DIR}")
foreach (dir base pluginterfaces public.sdk)
	if (NOT EXISTS "${SDK}/${dir}/README.md")
		message(FATAL_ERROR "The VST 3 SDK at '${SDK}' has no '${dir}' (its git submodules weren't fetched.)")
	endif()
endforeach()

include(GNUInstallDirs)
set(VST3SDK_INCLUDE_DIR "${CMAKE_INSTALL_INCLUDEDIR}/vst3sdk")
set(VST3SDK_SHARE_DIR   "${CMAKE_INSTALL_DATADIR}/vst3sdk")
set(VST3SDK_CMAKE_DIR   "${CMAKE_INSTALL_LIBDIR}/cmake/vst3sdk")

find_package(Threads REQUIRED)

# The SDK's headers insist on one of these. (The SDK's own CMake defines them the same way.)
set(vst3sdk_config_definitions "$<IF:$<CONFIG:Debug>,DEVELOPMENT=1,RELEASE=1>")

# The SDK's sources aren't ours to fix, so their warnings are turned off.
function(vst3sdk_quiet name)
	target_compile_options(${name} PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/w /utf-8,-w>)
endfunction()

function(vst3sdk_add_library name)
	add_library(${name} STATIC ${ARGN})
	add_library(vst3sdk::${name} ALIAS ${name})
	target_include_directories(${name} PUBLIC
		$<BUILD_INTERFACE:${SDK}>
		$<INSTALL_INTERFACE:${VST3SDK_INCLUDE_DIR}>
	)
	target_compile_features(${name} PUBLIC cxx_std_17)
	target_compile_definitions(${name} PUBLIC ${vst3sdk_config_definitions})
	# Plug-ins are shared libraries, and they link these.
	set_target_properties(${name} PROPERTIES POSITION_INDEPENDENT_CODE ON EXPORT_NAME ${name} OUTPUT_NAME vst3sdk-${name})
	vst3sdk_quiet(${name})
endfunction()

# pluginterfaces ###############################################################
vst3sdk_add_library(pluginterfaces
	${SDK}/pluginterfaces/base/conststringtable.cpp
	${SDK}/pluginterfaces/base/coreiids.cpp
	${SDK}/pluginterfaces/base/funknown.cpp
	${SDK}/pluginterfaces/base/ustring.cpp
)
include(CheckSourceCompiles)
check_source_compiles(CXX "#include <stdatomic.h>\nint main () { atomic_int_least32_t value = 0; atomic_fetch_add (&value, 1); return 0; }" VST3SDK_HAVE_STDATOMIC_H)
if (VST3SDK_HAVE_STDATOMIC_H)
	target_compile_definitions(pluginterfaces PRIVATE SMTG_USE_STDATOMIC_H=1)
endif()

# base #########################################################################
vst3sdk_add_library(base
	${SDK}/base/source/baseiids.cpp
	${SDK}/base/source/fbuffer.cpp
	${SDK}/base/source/fdebug.cpp
	${SDK}/base/source/fdynlib.cpp
	${SDK}/base/source/fobject.cpp
	${SDK}/base/source/fstreamer.cpp
	${SDK}/base/source/fstring.cpp
	${SDK}/base/source/timer.cpp
	${SDK}/base/source/updatehandler.cpp
	${SDK}/base/thread/source/fcondition.cpp
	${SDK}/base/thread/source/flock.cpp
)
target_link_libraries(base PUBLIC pluginterfaces Threads::Threads ${CMAKE_DL_LIBS})
if (APPLE)
	target_link_libraries(base PUBLIC "-framework CoreFoundation")
endif()

# sdk_common ###################################################################
vst3sdk_add_library(sdk_common
	${SDK}/public.sdk/source/common/commoniids.cpp
	${SDK}/public.sdk/source/common/commonstringconvert.cpp
	${SDK}/public.sdk/source/common/memorystream.cpp
	${SDK}/public.sdk/source/common/openurl.cpp
	${SDK}/public.sdk/source/common/readfile.cpp
	${SDK}/public.sdk/source/vst/utility/stringconvert.cpp
	${SDK}/public.sdk/source/vst/vstinitiids.cpp
	${SDK}/public.sdk/source/vst/vstpresetfile.cpp
)
if (WIN32)
	target_sources(sdk_common PRIVATE
		${SDK}/public.sdk/source/common/systemclipboard_win32.cpp
		${SDK}/public.sdk/source/common/threadchecker_win32.cpp
	)
elseif (APPLE)
	target_sources(sdk_common PRIVATE
		${SDK}/public.sdk/source/common/systemclipboard_mac.mm
		${SDK}/public.sdk/source/common/threadchecker_mac.mm
	)
	target_link_libraries(sdk_common PUBLIC "-framework Foundation" "-framework AppKit")
else()
	target_sources(sdk_common PRIVATE
		${SDK}/public.sdk/source/common/systemclipboard_linux.cpp
		${SDK}/public.sdk/source/common/threadchecker_linux.cpp
	)
endif()
target_link_libraries(sdk_common PUBLIC base pluginterfaces)

# sdk (for plug-ins) ###########################################################
vst3sdk_add_library(sdk
	${SDK}/public.sdk/source/common/pluginview.cpp
	${SDK}/public.sdk/source/main/moduleinit.cpp
	${SDK}/public.sdk/source/main/pluginfactory.cpp
	${SDK}/public.sdk/source/vst/utility/dataexchange.cpp
	${SDK}/public.sdk/source/vst/utility/systemtime.cpp
	${SDK}/public.sdk/source/vst/utility/testing.cpp
	${SDK}/public.sdk/source/vst/utility/vst2persistence.cpp
	${SDK}/public.sdk/source/vst/vstaudioeffect.cpp
	${SDK}/public.sdk/source/vst/vstbus.cpp
	${SDK}/public.sdk/source/vst/vstcomponent.cpp
	${SDK}/public.sdk/source/vst/vstcomponentbase.cpp
	${SDK}/public.sdk/source/vst/vsteditcontroller.cpp
	${SDK}/public.sdk/source/vst/vstnoteexpressiontypes.cpp
	${SDK}/public.sdk/source/vst/vstparameters.cpp
	${SDK}/public.sdk/source/vst/vstrepresentation.cpp
)
target_link_libraries(sdk PUBLIC sdk_common)

# plugin_entry (for plug-ins) ##################################################
if (WIN32)
	set(vst3sdk_entry_source public.sdk/source/main/dllmain.cpp)
elseif (APPLE)
	set(vst3sdk_entry_source public.sdk/source/main/macmain.cpp)
else()
	set(vst3sdk_entry_source public.sdk/source/main/linuxmain.cpp)
endif()
add_library(plugin_entry INTERFACE)
add_library(vst3sdk::plugin_entry ALIAS plugin_entry)
target_sources(plugin_entry INTERFACE
	$<BUILD_INTERFACE:${SDK}/${vst3sdk_entry_source}>
	$<INSTALL_INTERFACE:${VST3SDK_SHARE_DIR}/${vst3sdk_entry_source}>
)
target_link_libraries(plugin_entry INTERFACE sdk)
set_target_properties(plugin_entry PROPERTIES EXPORT_NAME plugin_entry)

# sdk_hosting (for hosts) ######################################################
vst3sdk_add_library(sdk_hosting
	${SDK}/public.sdk/source/vst/hosting/connectionproxy.cpp
	${SDK}/public.sdk/source/vst/hosting/eventlist.cpp
	${SDK}/public.sdk/source/vst/hosting/hostclasses.cpp
	${SDK}/public.sdk/source/vst/hosting/module.cpp
	${SDK}/public.sdk/source/vst/hosting/parameterchanges.cpp
	${SDK}/public.sdk/source/vst/hosting/pluginterfacesupport.cpp
	${SDK}/public.sdk/source/vst/hosting/plugprovider.cpp
	${SDK}/public.sdk/source/vst/hosting/processdata.cpp
	${SDK}/public.sdk/source/vst/moduleinfo/moduleinfoparser.cpp
)
if (WIN32)
	target_sources(sdk_hosting PRIVATE ${SDK}/public.sdk/source/vst/hosting/module_win32.cpp)
	target_link_libraries(sdk_hosting PUBLIC Shell32 Ole32)
elseif (APPLE)
	target_sources(sdk_hosting PRIVATE ${SDK}/public.sdk/source/vst/hosting/module_mac.mm)
	set_source_files_properties(${SDK}/public.sdk/source/vst/hosting/module_mac.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
	target_link_libraries(sdk_hosting PUBLIC "-framework CoreFoundation" "-framework Foundation")
else()
	target_sources(sdk_hosting PRIVATE ${SDK}/public.sdk/source/vst/hosting/module_linux.cpp)
endif()
target_link_libraries(sdk_hosting PUBLIC sdk_common)

# validator ####################################################################
set(vst3sdk_exported_targets pluginterfaces base sdk_common sdk plugin_entry sdk_hosting)
if (VST3SDK_BUILD_VALIDATOR)
	file(GLOB vst3sdk_validator_sources CONFIGURE_DEPENDS
		${SDK}/public.sdk/samples/vst-hosting/validator/source/*.cpp
		${SDK}/public.sdk/source/vst/hosting/test/*.cpp
		${SDK}/public.sdk/source/vst/testsuite/*.cpp
		${SDK}/public.sdk/source/vst/testsuite/*/*.cpp
	)
	add_executable(validator
		${vst3sdk_validator_sources}
		${SDK}/public.sdk/source/main/moduleinit.cpp
		${SDK}/public.sdk/source/vst/utility/testing.cpp
	)
	add_executable(vst3sdk::validator ALIAS validator)
	target_link_libraries(validator PRIVATE sdk_hosting)
	target_compile_features(validator PRIVATE cxx_std_17)
	vst3sdk_quiet(validator)
	if (APPLE)
		target_link_libraries(validator PRIVATE "-framework Cocoa")
	endif()
	# The installed one is called vst3-validator, so it doesn't clash with anything else in the prefix's bin directory.
	set_target_properties(validator PROPERTIES OUTPUT_NAME vst3-validator EXPORT_NAME validator)
	list(APPEND vst3sdk_exported_targets validator)
endif()

# Install ######################################################################
install(TARGETS ${vst3sdk_exported_targets} EXPORT vst3sdk-targets
	ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
	LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
	RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(EXPORT vst3sdk-targets NAMESPACE vst3sdk:: DESTINATION ${VST3SDK_CMAKE_DIR})
foreach (dir base pluginterfaces public.sdk/source)
	install(DIRECTORY ${SDK}/${dir}/ DESTINATION ${VST3SDK_INCLUDE_DIR}/${dir}
		FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
		PATTERN "test" EXCLUDE
	)
endforeach()
# Some headers include the SDK's JSON parser sources.
install(DIRECTORY ${SDK}/public.sdk/source/vst/moduleinfo/ DESTINATION ${VST3SDK_INCLUDE_DIR}/public.sdk/source/vst/moduleinfo
	FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp" PATTERN "*.cpp"
)
install(FILES ${SDK}/${vst3sdk_entry_source} DESTINATION ${VST3SDK_SHARE_DIR}/public.sdk/source/main)
foreach (part . base pluginterfaces public.sdk)
	if (part STREQUAL ".")
		install(FILES ${SDK}/LICENSE.txt DESTINATION ${VST3SDK_SHARE_DIR}/licenses/vst3sdk)
	else()
		install(FILES ${SDK}/${part}/LICENSE.txt DESTINATION ${VST3SDK_SHARE_DIR}/licenses/${part})
	endif()
endforeach()
include(CMakePackageConfigHelpers)
configure_package_config_file(
	"${CMAKE_CURRENT_LIST_DIR}/vst3sdk-config.cmake.in"
	"${CMAKE_CURRENT_BINARY_DIR}/vst3sdk-config.cmake"
	INSTALL_DESTINATION ${VST3SDK_CMAKE_DIR}
)
write_basic_package_version_file(
	"${CMAKE_CURRENT_BINARY_DIR}/vst3sdk-config-version.cmake"
	COMPATIBILITY SameMinorVersion
)
install(FILES
	"${CMAKE_CURRENT_BINARY_DIR}/vst3sdk-config.cmake"
	"${CMAKE_CURRENT_BINARY_DIR}/vst3sdk-config-version.cmake"
	DESTINATION ${VST3SDK_CMAKE_DIR}
)
