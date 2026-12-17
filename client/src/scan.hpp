#pragma once

#include "common-os-child-proc.hpp"
#include "common-plugin-type.hpp"
#include "data.hpp"
#include "ui.hpp"
#include <boost/process/v1/async_pipe.hpp>
#include <boost/process/v1/io.hpp>
#include <cctype>
#include <chrono>
#include <deque>
#include <format>
#include <nlohmann/json.hpp>
#pragma warning(push, 0)
#include <immer/vector_transient.hpp>
#pragma warning(pop)

namespace bp   = boost::process;
namespace bsys = boost::system;

namespace scuff {
namespace scan_ {

// Scanning a plugin file runs the plugin's code, which can do anything, including never coming back.
// So a scan of one file is limited in how long it can take, and only a few of them are done at once.
static constexpr auto MAX_CONCURRENT_SCANS  = 4;
static constexpr auto SCAN_TIMEOUT          = std::chrono::seconds{60};

struct running_scan {
	size_t proc_index;
	std::string path;
	std::chrono::steady_clock::time_point deadline;
};

struct scanner {
	basio::io_context context;
	std::string exe_path;
	std::deque<basio::streambuf> buffers;
	std::deque<bp::v1::async_pipe> pipes;
	std::deque<bp::v1::child> procs;
	scan_flags flags;
	std::deque<std::string> pending_files;   // Plugin files we know about and haven't scanned yet.
	std::vector<running_scan> running_scans;
	std::optional<size_t> listing_proc;      // The process which is listing the plugin files.
	bool listing_failed = false;             // The listing process couldn't be started, so there is nothing to wait for.
};

struct reader {
	basio::streambuf* buffer;
	bp::v1::async_pipe* pipe;
};

struct scanner_process {
	reader stderr_reader;
	reader stdout_reader;
};

using respond_fn = auto(*)(scan_::scanner* scanner, const nlohmann::json& j) -> void;

static auto read_stderr_lines(scan_::scanner* scanner, const std::vector<std::string>& args, scan_::reader reader, const bsys::error_code& ec, size_t bytes_transferred) -> void;
static auto read_stdout_lines(scan_::scanner* scanner, const std::vector<std::string>& args, scan_::reader reader, const bsys::error_code& ec, size_t bytes_transferred) -> void;

[[nodiscard]] static
auto add_buffer(scan_::scanner* scanner) -> basio::streambuf* {
	scanner->buffers.emplace_back();
	return &scanner->buffers.back();
}

[[nodiscard]] static
auto add_pipe(scan_::scanner* scanner) -> bp::v1::async_pipe* {
	scanner->pipes.push_back(bp::v1::async_pipe{scanner->context});
	return &scanner->pipes.back();
}

static
auto start_scanner_process(scan_::scanner* scanner, const std::vector<std::string>& args, bp::v1::async_pipe* pipe_out, bp::v1::async_pipe* pipe_err) -> void {
	scanner->procs.emplace_back(os::start_child_process(scanner->exe_path, args, bp::v1::std_out > *pipe_out, bp::v1::std_err > *pipe_err, scanner->context));
}

[[nodiscard]] static
auto start_scanner_process(scan_::scanner* scanner, const std::vector<std::string>& args) -> scanner_process {
	scanner_process proc;
	proc.stderr_reader.buffer = add_buffer(scanner);
	proc.stdout_reader.buffer = add_buffer(scanner);
	proc.stderr_reader.pipe   = add_pipe(scanner);
	proc.stdout_reader.pipe   = add_pipe(scanner);
	start_scanner_process(scanner, args, proc.stdout_reader.pipe, proc.stderr_reader.pipe);
	return proc;
}

[[nodiscard]] static
auto make_exe_args_for_plugin_listing() -> std::vector<std::string> {
	return {};
}

[[nodiscard]] static
auto make_exe_args_for_scanning_plugin(const std::string& path) -> std::vector<std::string> {
	std::vector<std::string> args;
	args.push_back("--file");
	args.push_back(path);
	return args;
}

template <typename ReadFn> static
auto async_read_lines(scan_::scanner* scanner, const std::vector<std::string>& args, scan_::reader reader, ReadFn&& read_fn) -> void {
	auto wrapper_fn = [scanner, args, reader, read_fn = std::forward<ReadFn>(read_fn)](const bsys::error_code& ec, size_t bytes_transferred) {
		read_fn(scanner, args, reader, ec, bytes_transferred);
	};
	basio::async_read_until(*reader.pipe, *reader.buffer, '\n', wrapper_fn);
}

static
auto read_broken_plugfile(const nlohmann::json& j) -> void {
	const std::string plugfile_type = j["plugfile-type"];
	const std::string path          = j["path"];
	const std::string error         = j["error"];
	scuff::plugfile pf;
	pf.path  = path;
	pf.error = error;
	pf.type  = scuff::plugin_type_from_string(plugfile_type);
	// A file which is scanned again is the same file. It keeps its ID.
	const auto candidate_id = id::plugfile{id_gen_++};
	transact([&pf, candidate_id](model&& m, effects&){
		pf.id = candidate_id;
		for (const auto& existing : m.plugfiles) {
			if (existing.path == pf.path) { pf.id = existing.id; break; }
		}
		m.plugfiles = m.plugfiles.insert(pf);
		return m;
	});
	ui::on_plugfile_broken(ez::nort, pf.id);
}

[[nodiscard]] static
auto find_plugfile_from_path(const model& m, std::string_view path) -> id::plugfile {
	for (const auto& pf : m.plugfiles) {
		if (pf.path == path) {
			return pf.id;
		}
	}
	return id::plugfile{};
}

static
auto read_broken_plugin(const nlohmann::json& j) -> void {
	const std::string plugfile_type = j["plugfile-type"];
	const std::string path          = j["path"];
	const std::string error         = j["error"];
	const auto type = scuff::plugin_type_from_string(plugfile_type);
	if (type == scuff::plugin_type::clap) {
		const std::string name    = j["name"];
		const std::string id      = j["id"];
		const std::string url     = j["url"];
		const std::string vendor  = j["vendor"];
		const std::string version = j["version"];
		const std::string path    = j["path"];
		scuff::plugin plugin;
		plugin.id       = id::plugin{id_gen_++};
		plugin.ext_id   = ext::id::plugin{id};
		plugin.name     = name;
		plugin.type     = type;
		plugin.vendor   = vendor;
		plugin.version  = version;
		plugin.error    = error;
		transact([&plugin, &path](model&& m, effects&){
			plugin.plugfile = find_plugfile_from_path(m, path);
			// If the plugin was found before, it's the same plugin. It keeps its ID.
			for (const auto& existing : m.plugins) {
				if (existing.ext_id == plugin.ext_id && existing.plugfile == plugin.plugfile) { plugin.id = existing.id; break; }
			}
			m.plugins = m.plugins.insert(plugin);
			return m;
		});
		ui::on_plugin_broken(ez::nort, plugin.id);
	}
}

static
auto start_scanning_plugfile(scan_::scanner* scanner, const std::string& path) -> void {
	const auto exe_args = make_exe_args_for_scanning_plugin(path);
	const auto proc     = start_scanner_process(scanner, exe_args);
	scanner->running_scans.push_back({scanner->procs.size() - 1, path, std::chrono::steady_clock::now() + SCAN_TIMEOUT});
	async_read_lines(scanner, exe_args, proc.stderr_reader, read_stderr_lines);
	async_read_lines(scanner, exe_args, proc.stdout_reader, read_stdout_lines);
}

static
auto scan_timed_out(const std::string& path) -> void {
	const auto error = std::string{"Timed out while scanning the plugin file."};
	transact([&path, &error](model&& m, effects&) {
		const auto id = find_plugfile_from_path(m, path);
		m.plugfiles = m.plugfiles.update_if_exists(id, [&error](plugfile pf) { pf.error = error; return pf; });
		return m;
	});
	ui::scan_error(ez::nort, std::format("Scanning '{}': {}", path, error));
	if (const auto id = find_plugfile_from_path(DATA_->model.read(ez::nort), path)) {
		ui::on_plugfile_broken(ez::nort, id);
	}
}

// Starts scans of waiting files, up to the limit, and deals with the scans which have finished or taken too long.
static
auto update_scans(scan_::scanner* scanner) -> void {
	const auto now = std::chrono::steady_clock::now();
	for (auto pos = scanner->running_scans.begin(); pos != scanner->running_scans.end();) {
		auto& proc = scanner->procs[pos->proc_index];
		if (!proc.running()) {
			pos = scanner->running_scans.erase(pos);
		}
		else if (now > pos->deadline) {
			proc.terminate();
			scan_timed_out(pos->path);
			pos = scanner->running_scans.erase(pos);
		}
		else {
			++pos;
		}
	}
	while (!scanner->pending_files.empty() && scanner->running_scans.size() < MAX_CONCURRENT_SCANS) {
		const auto path = scanner->pending_files.front();
		scanner->pending_files.pop_front();
		start_scanning_plugfile(scanner, path);
	}
}

[[nodiscard]] static
auto is_finished(scan_::scanner& scanner) -> bool {
	if (!scanner.pending_files.empty() || !scanner.running_scans.empty()) {
		return false;
	}
	if (scanner.listing_failed) {
		return true;
	}
	if (!scanner.listing_proc) {
		return false;
	}
	return !scanner.procs[*scanner.listing_proc].running();
}

static
auto read_plugfile(scan_::scanner* scanner, const nlohmann::json& j) -> void {
	const std::string plugfile_type = j["plugfile-type"];
	const std::string path          = j["path"];
	plugfile pf;
	pf.path = path;
	pf.type = scuff::plugin_type_from_string(plugfile_type);
	const auto candidate_id = id::plugfile{id_gen_++};
	transact([&pf, candidate_id](model&& m, effects&){
		pf.id = candidate_id;
		for (const auto& existing : m.plugfiles) {
			// A file which is scanned again is the same file. It keeps its ID, and it starts again with no error.
			if (existing.path == pf.path) { pf.id = existing.id; break; }
		}
		m.plugfiles = m.plugfiles.insert(pf);
		return m;
	});
	ui::on_plugfile_scanned(ez::nort, pf.id);
	scanner->pending_files.push_back(path);
}

[[nodiscard]] static
auto to_immer(const std::vector<std::string>& strings) -> immer::vector<std::string> {
	auto t = immer::vector_transient<std::string>{};
	for (const auto& str : strings) {
		t.push_back(str);
	}
	return t.persistent();
}

// Compares versions the way people expect: "1.10" is newer than "1.9".
// Runs of digits are compared as numbers and everything else as text.
[[nodiscard]] static
auto compare_versions(std::string_view lhs, std::string_view rhs) -> int {
	size_t i = 0, j = 0;
	while (i < lhs.size() && j < rhs.size()) {
		const auto l_digit = std::isdigit(static_cast<unsigned char>(lhs[i])) != 0;
		const auto r_digit = std::isdigit(static_cast<unsigned char>(rhs[j])) != 0;
		if (l_digit && r_digit) {
			auto li = i, rj = j;
			while (li < lhs.size() && std::isdigit(static_cast<unsigned char>(lhs[li]))) { li++; }
			while (rj < rhs.size() && std::isdigit(static_cast<unsigned char>(rhs[rj]))) { rj++; }
			auto l_num = lhs.substr(i, li - i);
			auto r_num = rhs.substr(j, rj - j);
			while (l_num.size() > 1 && l_num.front() == '0') { l_num.remove_prefix(1); }
			while (r_num.size() > 1 && r_num.front() == '0') { r_num.remove_prefix(1); }
			if (l_num.size() != r_num.size()) { return l_num.size() < r_num.size() ? -1 : 1; }
			if (const auto c = l_num.compare(r_num); c != 0) { return c < 0 ? -1 : 1; }
			i = li;
			j = rj;
			continue;
		}
		if (lhs[i] != rhs[j]) {
			return lhs[i] < rhs[j] ? -1 : 1;
		}
		i++;
		j++;
	}
	if (i < lhs.size()) { return 1; }
	if (j < rhs.size()) { return -1; }
	return 0;
}

// Devices which were created before their plugin was known are given another go now that it's known.
static
auto retry_failed_devices(effects& fx, model&& m, const scuff::plugin& plugin, scuff::scan_flags flags) -> model {
	if (!(flags.value & scuff::scan_flags::retry_failed_devices)) {
		return std::move(m);
	}
	const auto plugfile = m.plugfiles.at(plugin.plugfile);
	const auto devices  = m.devices;
	for (auto dev : devices) {
		if (dev.plugin || dev.plugin_ext_id != plugin.ext_id || dev.type != plugin.type) {
			continue;
		}
		const auto sbox = m.sandboxes.find(dev.sbox);
		if (!sbox) {
			continue;
		}
		const auto fn = [group = sbox->group, cb = dev.creation_callback](scuff::create_device_result result) {
			if (cb) {
				cb(result);
			}
			ui::on_device_late_create(ez::nort, group, result);
		};
		dev.plugin            = plugin.id;
		dev.error             = {};
		dev.creation_callback = {};
		m.devices = m.devices.insert(dev);
		fx.add([service = sbox->service, dev_id = dev.id, type = dev.type, path = std::string{*plugfile.path}, ext_id = plugin.ext_id, fn] {
			const auto on_fail  = [fn, dev_id] { fn(std::unexpected{create_device_error{dev_id, request_error::sandbox_not_running}}); };
			const auto callback = service->return_buffers.device_create_results.put({fn, on_fail});
			service->enqueue(msg::in::device_create{dev_id.value, type, path, ext_id.value, callback});
		});
	}
	return std::move(m);
}

static
auto read_plugin(scan_::scanner* scanner, const nlohmann::json& j) -> void {
	const std::string plugfile_type = j["plugfile-type"];
	const std::string path          = j["path"];
	const auto type = scuff::plugin_type_from_string(plugfile_type);
	switch (type) {
		case scuff::plugin_type::clap: {
			const std::string name                  = j["name"];
			const std::string id                    = j["id"];
			const std::string url                   = j["url"];
			const std::string vendor                = j["vendor"];
			const std::string version               = j["version"];
			const std::string path                  = j["path"];
			const std::vector<std::string> features = j["features"];
			const bool has_gui                      = j["has-gui"];
			const bool has_params                   = j["has-params"];
			scuff::plugin plugin;
			plugin.ext_id        = ext::id::plugin{id};
			plugin.name          = name;
			plugin.type          = type;
			plugin.vendor        = vendor;
			plugin.version       = version;
			plugin.clap_features = to_immer(features);
			plugin.has_gui       = has_gui;
			bool duplicate  = false;
			const auto candidate_id = id::plugin{id_gen_++};
			transact([&](model&& m, effects& fx) {
				plugin.plugfile = find_plugfile_from_path(m, path);
				plugin.id       = candidate_id;
				duplicate       = false;
				for (const auto& existing : m.plugins) {
					if (existing.ext_id != plugin.ext_id || existing.type != plugin.type) {
						continue;
					}
					if (existing.plugfile != plugin.plugfile) {
						// The same plugin in a different file. The newer version wins.
						// (And if they're the same, the one which was here first wins.)
						if (compare_versions(version, *existing.version) <= 0) {
							duplicate = true;
							return m;
						}
					}
					// Update the plugin that's already there instead of making a second one, so its ID stays the same.
					plugin.id = existing.id;
					break;
				}
				m.plugins = m.plugins.insert(plugin);
				return retry_failed_devices(fx, std::move(m), plugin, scanner->flags);
			});
			if (duplicate) {
				ui::scan_warning(ez::nort, std::format("The scanner found multiple plugins with the same id: '{}'", id));
				return;
			}
			ui::on_plugin_scanned(ez::nort, plugin.id);
			return;
		}
		case scuff::plugin_type::vst3: {
			// Not implemented
			return;
		}
	}
}

static
auto stderr_respond(scan_::scanner*, const nlohmann::json& j) -> void {
	const std::string type = j["type"];
	if (type == "broken-plugfile") { read_broken_plugfile(j); return; }
	if (type == "broken-plugin")   { read_broken_plugin(j); return; }
}

static
auto stdout_respond(scan_::scanner* scanner, const nlohmann::json& j) -> void {
	const std::string type = j["type"];
	if (type == "plugfile") { read_plugfile(scanner, j); return; }
	if (type == "plugin")   { read_plugin(scanner, j); return; }
}

static
auto join(const std::vector<std::string>& strings) -> std::string {
	if (strings.empty()) {
		return {};
	}
	return std::accumulate(
		std::next(strings.begin()),
		strings.end(),
		strings[0],
		[](const std::string& a, const std::string& b) { return a + " " + b; });
}

static
auto report_exception(const std::vector<std::string>& args, const std::exception& err) -> void {
	ui::scan_error(ez::nort, std::format("{} (args: {})", err.what(), join(args)));
}

auto read_lines(scan_::scanner* scanner, const std::vector<std::string>& args, scan_::reader reader, const bsys::error_code& ec, size_t bytes_transferred, respond_fn respond) -> void {
	if (ec) {
		return;
	}
	auto is   = std::istream{reader.buffer};
	auto line = std::string{};
	std::getline(is, line);
	if (!line.empty()) {
		try                               { respond(scanner, nlohmann::json::parse(line)); }
		catch (const std::exception& err) { report_exception(args, err); }
	}
	// continue reading
	basio::async_read_until(*reader.pipe, *reader.buffer, '\n', [scanner, args, reader, respond](const bsys::error_code& ec, size_t bytes_transferred) {
		read_lines(scanner, args, reader, ec, bytes_transferred, respond);
	});
}

static
auto read_stderr_lines(scan_::scanner* scanner, const std::vector<std::string>& args, scan_::reader reader, const bsys::error_code& ec, size_t bytes_transferred) -> void {
	read_lines(scanner, args, reader, ec, bytes_transferred, stderr_respond);
}

static
auto read_stdout_lines(scan_::scanner* scanner, const std::vector<std::string>& args, scan_::reader reader, const bsys::error_code& ec, size_t bytes_transferred) -> void {
	read_lines(scanner, args, reader, ec, bytes_transferred, stdout_respond);
}

static
auto scan_system_for_installed_plugins(scan_::scanner* scanner) -> void {
	if (!(std::filesystem::exists(scanner->exe_path) && std::filesystem::is_regular_file(scanner->exe_path))) {
		ui::scan_error(ez::nort, std::format("Scanner executable not found: {}", scanner->exe_path));
		scanner->listing_failed = true;
		return;
	}
	const auto exe_args = make_exe_args_for_plugin_listing();
	try {
		const auto proc       = start_scanner_process(scanner, exe_args);
		scanner->listing_proc = scanner->procs.size() - 1;
		async_read_lines(scanner, exe_args, proc.stderr_reader, read_stderr_lines);
		async_read_lines(scanner, exe_args, proc.stdout_reader, read_stdout_lines);
	}
	catch (const std::exception& err) {
		ui::scan_error(ez::nort, std::format("Failed to start the scanner: {}", err.what()));
		scanner->listing_failed = true;
	}
}

static
auto thread(scuff::stop_token token, std::string scan_exe_path, scan_flags flags) -> void {
	struct scope_exit_t { ~scope_exit_t() { DATA_->scanning = false; } } scope_exit;
	scan_::scanner scanner;
	scanner.exe_path = scan_exe_path;
	scanner.flags    = flags;
	ui::scan_started(ez::nort);
	try {
		basio::post(scanner.context, [&scanner] { scan_system_for_installed_plugins(&scanner); });
		while (!token.stop_requested()) {
			// The context runs out of things to do whenever it's waiting for a plugin to be scanned, so
			// it's restarted each time. This is also how scans are started, and how the ones taking too long are caught.
			scanner.context.restart();
			scanner.context.run_for(std::chrono::milliseconds{25});
			update_scans(&scanner);
			if (is_finished(scanner)) {
				// Take in what's left in the pipes.
				scanner.context.restart();
				scanner.context.run_for(std::chrono::milliseconds{100});
				scanner.context.restart();
				scanner.context.poll();
				// What was left in the pipes may have been more plugin files to scan.
				if (is_finished(scanner)) {
					break;
				}
			}
		}
		for (auto& proc : scanner.procs) {
			if (proc.running()) { proc.terminate(); }
		}
	}
	catch (const std::exception& err) {
		std::cerr << "Error in scan thread: " << err.what() << std::endl;
	}
	catch (...) {
		std::cerr << "Unknown error in scan thread" << std::endl;
	}
	ui::scan_complete(ez::nort);
}

static
auto start(std::string_view scan_exe_path, scan_flags flags) -> void {
	DATA_->scanning    = true;
	DATA_->scan_thread = scuff::jthread{scan_::thread, std::string{scan_exe_path}, flags};
}

static
auto stop_if_it_is_already_running() -> void {
	if (DATA_->scan_thread.joinable()) {
		DATA_->scan_thread.request_stop();
		DATA_->scan_thread.join();
	}
}

} // scan_
} // scuff
