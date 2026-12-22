#pragma once

#include "common-util.hpp"
#include "data.hpp"
#include <boost/program_options.hpp>

namespace po = boost::program_options;

namespace scuff::sbox::cmdline {

static
auto get_options(const sbox::app& app, int argc, char** argv) -> sbox::options {
	sbox::options options;
	po::options_description desc("Allowed options");
	std::string gui_file;
	desc.add_options()
		("group",         po::value<std::string>(&options.group_shmid),"Group shared memory ID")
		("sandbox",       po::value<std::string>(&options.sbox_shmid), "Sandbox shared memory ID")
		("gui-file",      po::value<std::string>(&gui_file), "Path to plugfile to open for GUI testing")
		("gui-id",        po::value<std::string>(&options.gui_id)->default_value("ANY"), "ID of the plugin to open for GUI testing. If not set, the first plugin in the file will be used")
		("pid",           po::value<std::string>(&options.client_pid), "Client process ID")
		("test",          po::bool_switch(&options.test), "Run tests")
		("owner-window",  po::value<std::uint64_t>(&options.owner_window.window), "Window which editor windows belong to (HWND, X11 window ID or macOS window number)")
		("owner-process", po::value<std::uint64_t>(&options.owner_window.process), "ID of the process which the owner window belongs to (only used on macOS)")
		;
	po::variables_map vm;
	po::store(po::parse_command_line(argc, argv, desc), vm);
	po::notify(vm);
	// Command line arguments are UTF-8 (see os::get_utf8_command_line on Windows.)
	options.gui_file = scuff::util::path_from_utf8(gui_file);
	return options;
}

} // scuff::sbox::cmdline
