#pragma once

#include "common-types.hpp"
#include <edwin.hpp>
#include <filesystem>
#include <string>

namespace scuff::sbox {

struct options {
	std::string group_shmid;
	std::string sbox_shmid;
	std::filesystem::path gui_file;
	std::string gui_id;
	std::string client_pid;
	bool test = false;
	edwin::owner owner_window; // The host's window, which the editors' windows belong to. None if the host didn't give one.
};

} // scuff::sbox
