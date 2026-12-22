#include "common-constants.hpp"
#include "common-os.hpp"
#include "common-os-dso.hpp"
#include "common-util.hpp"
#include <flux.hpp>
#include <crtdbg.h>
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <optional>
#include <stdexcept>
#include <format>
#include <Windows.h>
#include <Psapi.h>
#include <ShlObj.h>
#include <shellapi.h>
#include <TlHelp32.h>


namespace scuff::os::dso {

auto find_fn(void* lib, const dso::fn_name& fn_name) -> void* {
	return GetProcAddress(reinterpret_cast<HMODULE>(lib), fn_name.value.c_str());
}

auto open_lib(const dso::path& path) -> void* {
	// The wide version, so that paths which aren't in the ANSI code page work.
	return LoadLibraryW(path.value.c_str());
}

auto release_lib(void* lib) -> void {
	FreeLibrary(reinterpret_cast<HMODULE>(lib));
}

} // scuff::os::dso

namespace scuff::os {

[[nodiscard]] static
auto get_known_folder(KNOWNFOLDERID id) -> std::optional<std::filesystem::path> {
	PWSTR path = nullptr;
	if (SHGetKnownFolderPath(id, 0, nullptr, &path) == S_OK) {
		std::filesystem::path p{path};
		CoTaskMemFree(path);
		return p;
	}
	CoTaskMemFree(path);
	return std::nullopt;
}

auto could_be_a_vst2_file(const std::filesystem::path& path) -> bool {
	return path.extension() == ".dll";
}

auto disable_crash_dialogs() -> void {
	// The system's own dialogs: Windows Error Reporting when the process crashes, and the ones which say that a DLL
	// couldn't be loaded. This is inherited by any child processes.
	SetErrorMode(SetErrorMode(0) | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
	// The CRT's: abort() doesn't show "abort() has been called", or hand the crash over to Windows Error Reporting.
	_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
	// And in debug builds, failed assertions and other CRT reports go to stderr instead of a message box.
	// (These do nothing in release builds.)
	_CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
	_CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
	_CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
}

auto get_process_id() -> int {
	return int(GetCurrentProcessId());
}

// Windows shared memory goes away with the last handle to it, so there's nothing to list (or clean up.)
auto get_shared_memory_names() -> std::vector<std::string> {
	return {};
}

auto set_env(const char* name, const char* value) -> void {
	// An empty value removes the variable.
	_putenv_s(name, value ? value : "");
}

auto get_parent_process_id() -> std::optional<int> {
	const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE) {
		return std::nullopt;
	}
	const auto self = GetCurrentProcessId();
	auto parent     = std::optional<int>{};
	PROCESSENTRY32W entry{};
	entry.dwSize = sizeof(entry);
	for (auto ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
		if (entry.th32ProcessID == self) {
			parent = int(entry.th32ParentProcessID);
			break;
		}
	}
	CloseHandle(snapshot);
	return parent;
}

auto get_clap_window_api() -> const char* {
	return CLAP_WINDOW_API_WIN32;
}

auto get_window_id(void* native_handle) -> window_id {
	return {reinterpret_cast<uintptr_t>(native_handle), 0};
}

auto get_vst3_platform_type() -> const char* {
	return "HWND";
}

auto get_env_search_paths(char path_delimiter) -> std::vector<std::filesystem::path> {
	// The wide version, because the narrow one is in the ANSI code page, and a directory whose name isn't would be lost.
	std::vector<std::filesystem::path> paths;
	wchar_t* p = nullptr;
	size_t len = 0;
	if (_wdupenv_s(&p, &len, L"CLAP_PATH") == 0 && p != nullptr) {
		try {
			for (const auto entry : util::split_list(std::wstring_view{p}, static_cast<wchar_t>(path_delimiter))) {
				paths.emplace_back(std::wstring{entry});
			}
		}
		catch (...) {
			free(p);
			throw;
		}
		free(p);
	}
	return paths;
}

auto get_system_search_paths(plugin_type type) -> std::vector<std::filesystem::path> {
	std::vector<std::filesystem::path> paths;
	// The user's (%LOCALAPPDATA%\Programs\Common) first, then everyone's (Program Files\Common Files.)
	const auto add = [&paths](std::string_view folder) {
		if (auto p = get_known_folder(FOLDERID_UserProgramFiles)) {
			paths.push_back(*p / "Common" / folder);
		}
		if (auto p = get_known_folder(FOLDERID_ProgramFilesCommon)) {
			paths.push_back(*p / folder);
		}
	};
	switch (type) {
		case plugin_type::clap: {
			add("CLAP");
			auto env_paths = get_env_search_paths(';');
			paths.insert(paths.end(), env_paths.begin(), env_paths.end());
			break;
		}
		case plugin_type::vst3: {
			add("VST3");
			break;
		}
		default: {
			break;
		}
	}
	return paths;
}

auto is_clap_file(const std::filesystem::path& path) -> bool {
	// (Whether it's a directory can't always be found out, e.g. without permission. Then it's taken to be a file, and
	// loading it says whether it's a plugin.)
	std::error_code ec;
	return
		scuff::util::has_extension_case_insensitive(path, CLAP_EXT) &&
		!std::filesystem::is_directory(path, ec);
}

auto is_vst3_file(const std::filesystem::path& path) -> bool {
	return scuff::util::has_extension_case_insensitive(path, VST3_EXT);
}

auto instance_lock::release() -> void {
	if (handle_ == INVALID) {
		return;
	}
	CloseHandle(reinterpret_cast<HANDLE>(handle_));
	handle_ = INVALID;
	if (!path_.empty()) {
		// If somebody else has just opened it to see whether it's locked, this fails, and they remove it instead.
		DeleteFileW(path_.c_str());
	}
}

auto acquire_instance_lock(const std::filesystem::path& path) -> instance_lock {
	// Nobody else can open the file while it's open here (no sharing), and Windows closes it when the process ends,
	// however it ends. The handle isn't inherited by the child processes (the sandboxes.)
	const auto handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		throw std::runtime_error(std::format("Couldn't create the lock file '{}' (error {})", path.string(), GetLastError()));
	}
	return instance_lock{reinterpret_cast<intptr_t>(handle), path};
}

auto get_lock_state(const std::filesystem::path& path) -> lock_state {
	const auto handle = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		const auto error = GetLastError();
		if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
			return lock_state::no_lock;
		}
		// ERROR_SHARING_VIOLATION means somebody has it open. Anything else is assumed to mean the same.
		return lock_state::held;
	}
	CloseHandle(handle);
	return lock_state::free;
}

auto parent_process::release() -> void {
	if (handle != -1) {
		CloseHandle(reinterpret_cast<HANDLE>(handle));
		handle = -1;
	}
}

auto watch_parent_process(int pid) -> parent_process {
	parent_process out;
	out.pid = pid;
	// A handle keeps the process object around after the process has ended, so its ID can't be given to another
	// process while this is held, and the handle can be asked whether the process has ended.
	if (const auto handle = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid))) {
		out.handle    = reinterpret_cast<intptr_t>(handle);
		out.is_parent = true;
	}
	return out;
}

auto is_alive(const parent_process& process) -> bool {
	if (process.handle != -1) {
		return WaitForSingleObject(reinterpret_cast<HANDLE>(process.handle), 0) == WAIT_TIMEOUT;
	}
	return process_is_running(process.pid);
}

auto process_is_running(int pid) -> bool {
	const auto handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
	if (!handle) {
		// Either there's no such process, or it's not ours to ask about. The second isn't a reason to say it's gone,
		// but the callers of this only ever look at processes of the same kind as ourselves.
		return GetLastError() == ERROR_ACCESS_DENIED;
	}
	// Not GetExitCodeProcess: a process which exited with code 259 (STILL_ACTIVE) would look like it was still running.
	const auto running = WaitForSingleObject(handle, 0) == WAIT_TIMEOUT;
	CloseHandle(handle);
	return running;
}

auto kill_child_processes_named(std::string_view name) -> void {
	const auto exe_name = std::wstring(name.begin(), name.end()) + L".exe";
	const auto self     = GetCurrentProcessId();
	const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE) {
		return;
	}
	PROCESSENTRY32W entry{};
	entry.dwSize = sizeof(entry);
	for (auto ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
		if (entry.th32ParentProcessID != self || _wcsicmp(entry.szExeFile, exe_name.c_str()) != 0) {
			continue;
		}
		if (const auto process = OpenProcess(PROCESS_TERMINATE, FALSE, entry.th32ProcessID)) {
			TerminateProcess(process, 1);
			CloseHandle(process);
		}
	}
	CloseHandle(snapshot);
}

// The stream's file descriptor is pointed at NUL (the FILE itself is left alone, so if anything goes wrong it still
// works.) Returns a copy of the original descriptor, for restore_stream, or -1 if nothing was redirected.
auto redirect_stream(FILE* stream) -> int {
	fflush(stream);
	const auto old = _dup(_fileno(stream));
	if (old == -1) {
		return -1;
	}
	int null_fd = -1;
	if (_sopen_s(&null_fd, "NUL", _O_WRONLY, _SH_DENYNO, _S_IWRITE) != 0) {
		null_fd = -1;
	}
	if (null_fd == -1 || _dup2(null_fd, _fileno(stream)) == -1) {
		if (null_fd != -1) { _close(null_fd); }
		_close(old);
		return -1;
	}
	_close(null_fd);
	return old;
}

auto restore_stream(FILE* stream, int old) -> void {
	if (old != -1) {
		fflush(stream);
		// The stream's descriptor goes back to what it was.
		_dup2(old, _fileno(stream));
		_close(old);
	}
}

auto get_utf8_command_line() -> std::vector<std::string> {
	int argc = 0;
	const auto wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
	if (!wargv) {
		throw std::runtime_error(std::format("CommandLineToArgvW failed (error {})", GetLastError()));
	}
	std::vector<std::string> args;
	try {
		for (int i = 0; i < argc; i++) {
			args.push_back(util::path_to_utf8(std::filesystem::path{wargv[i]}));
		}
	}
	catch (...) {
		LocalFree(wargv);
		throw;
	}
	LocalFree(wargv);
	return args;
}

auto set_realtime_priority(scuff::jthread* thread, std::chrono::nanoseconds) -> bool {
	// (Thread priorities have no use for the period.)
	// Only the thread. Changing the priority class of the whole process (which is what SetPriorityClass does, and it
	// wants a process handle, not a thread handle) would starve everything else on the machine.
	const auto handle = thread->native_handle();
	return SetThreadPriority(handle, THREAD_PRIORITY_TIME_CRITICAL) != 0;
}

} // scuff::os
