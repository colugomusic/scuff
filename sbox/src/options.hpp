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
	edwin::native_handle parent_window;
};

} // scuff::sbox
