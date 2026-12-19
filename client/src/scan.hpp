#pragma once

#include "common-os-child-proc.hpp"
#include "common-plugin-type.hpp"
#include "common-util.hpp"
#include "data.hpp"
#include "ui.hpp"
#include <boost/process/v1/async_pipe.hpp>
#include <boost/process/v1/io.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <deque>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <set>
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
// Listing the plugin files doesn't run any plugin code, but it walks the search paths, and one of them can be on a mount
// which never answers. Normally the listing takes well under a second, so this is only there so that it can't hang the
// scan for ever.
static constexpr auto LISTING_TIMEOUT       = std::chrono::minutes{5};
// How long the pipes of a scanner which has exited are given to reach the end. Something the plugin started (a helper
// process) can inherit them and keep them open for ever, and the scan would never finish.
static constexpr auto PIPE_GRACE_PERIOD     = std::chrono::seconds{2};

// One run of the scanner executable, either listing the plugin files or scanning one of them. Everything it uses
// (its pipes most of all) is let go as soon as it has finished, so a scan of many files doesn't run out of them.
struct scan_proc {
	explicit scan_proc(basio::io_context& context) : out_pipe{context}, err_pipe{context} {}
	std::vector<std::string> args;
	std::filesystem::path path; // The plugin file which is being scanned. Empty if this is the listing.
	std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
	basio::streambuf out_buffer;
	basio::streambuf err_buffer;
	bp::v1::async_pipe out_pipe;
	bp::v1::async_pipe err_pipe;
	bp::v1::child proc;
	int open_pipes = 2;     // The pipes which haven't reached the end yet. (Each has a read waiting on it until then.)
	bool timed_out = false;
	std::optional<std::chrono::steady_clock::time_point> exited_at; // When the poll first saw that the process had exited.
	bool pipes_closed = false;
};

// Stops reading the pipes. The reads which are waiting on them finish (with operation_aborted), so open_pipes reaches 0.
static
auto close_pipes(scan_proc* proc) -> void {
	if (proc->pipes_closed) {
		return;
	}
	proc->pipes_closed = true;
	bsys::error_code ec;
	proc->out_pipe.close(ec);
	proc->err_pipe.close(ec);
}

struct scanner {
	basio::io_context context;
	std::filesystem::path exe_path;
	std::list<std::unique_ptr<scan_proc>> procs;
	scan_flags flags;
	std::deque<std::filesystem::path> pending_files; // Plugin files we know about and haven't scanned yet.
	scan_proc* listing   = nullptr;          // The process which is listing the plugin files (while it's running.)
	bool listing_started = false;
	bool listing_ok      = false;            // The listing ran to the end, so every plugin file there is was reported.
	std::set<std::filesystem::path> seen_plugfiles;  // The plugin files which were reported in this scan.
	std::set<id::plugin> seen_plugins;       // The plugins which were reported in this scan.
	// Plugins which were skipped because a newer version of them (by ID) was already known, keyed by the ID of the one
	// which was known. If that one turns out to have gone (it isn't reported by this scan), the best of these replaces it.
	std::map<id::plugin, scuff::plugin> skipped_duplicates;
	std::vector<std::filesystem::path> additional_search_paths;
	// The plugin files in the order the scanner listed them, which is their order of priority (see better_than.)
	std::map<std::filesystem::path, size_t> plugfile_priority;
};

using respond_fn = auto(*)(scan_::scanner* scanner, const scan_proc& proc, const nlohmann::json& j) -> void;

static auto start_reading(scan_::scanner* scanner, scan_proc* proc, bp::v1::async_pipe* pipe, basio::streambuf* buffer, respond_fn respond) -> void;
static auto stderr_respond(scan_::scanner*, const scan_proc& proc, const nlohmann::json& j) -> void;
static auto stdout_respond(scan_::scanner* scanner, const scan_proc& proc, const nlohmann::json& j) -> void;

// Throws if the process couldn't be started.
static
auto start_scanner_process(scan_::scanner* scanner, std::vector<std::string> args, std::filesystem::path path) -> scan_proc* {
	auto proc  = std::make_unique<scan_proc>(scanner->context);
	proc->args = std::move(args);
	proc->path = std::move(path);
	proc->proc = os::start_child_process(scanner->exe_path, proc->args, bp::v1::std_out > proc->out_pipe, bp::v1::std_err > proc->err_pipe, scanner->context);
	const auto ptr = proc.get();
	scanner->procs.push_back(std::move(proc));
	start_reading(scanner, ptr, &ptr->err_pipe, &ptr->err_buffer, stderr_respond);
	start_reading(scanner, ptr, &ptr->out_pipe, &ptr->out_buffer, stdout_respond);
	return ptr;
}

[[nodiscard]] static
auto make_exe_args_for_plugin_listing(const std::vector<std::filesystem::path>& additional_search_paths) -> std::vector<std::string> {
	if (additional_search_paths.empty()) {
		return {};
	}
	std::string list;
	for (const auto& path : additional_search_paths) {
		if (!list.empty()) { list += ';'; }
		// Command line arguments are UTF-8 (see os::start_child_process.)
		list += util::path_to_utf8(path);
	}
	return {"--search-paths", list};
}

[[nodiscard]] static
auto make_exe_args_for_scanning_plugin(const std::filesystem::path& path) -> std::vector<std::string> {
	std::vector<std::string> args;
	args.push_back("--file");
	// Command line arguments are UTF-8 (see os::start_child_process.)
	args.push_back(util::path_to_utf8(path));
	return args;
}

// Paths come from the scanner as UTF-8.
[[nodiscard]] static
auto json_path(const nlohmann::json& j) -> std::filesystem::path {
	return util::path_from_utf8(j.at("path").get<std::string>());
}

[[nodiscard]] static
auto is_listing(const scan_proc& proc) -> bool {
	return proc.path.empty();
}

[[nodiscard]] static
// A scan of a file only reports on that file. Anything it says about another one came from the plugin, which mustn't
// be able to stand in for other plugins (e.g. to be the copy of a plugin which is used, see better_than.)
auto is_about_own_file(const scan_proc& proc, const nlohmann::json& j) -> bool {
	return is_listing(proc) || !j.contains("path") || json_path(j) == proc.path;
}

static
auto read_broken_plugfile(scan_::scanner* scanner, const nlohmann::json& j) -> void {
	const std::string plugfile_type = j.at("plugfile-type");
	const auto path                 = json_path(j);
	const std::string error         = j.at("error");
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
	scanner->seen_plugfiles.insert(path);
	ui::on_plugfile_broken(ez::nort, pf.id);
}

[[nodiscard]] static
auto find_plugfile_from_path(const model& m, const std::filesystem::path& path) -> id::plugfile {
	for (const auto& pf : m.plugfiles) {
		if (*pf.path == path) {
			return pf.id;
		}
	}
	return id::plugfile{};
}

static
auto read_broken_plugin(scan_::scanner* scanner, const nlohmann::json& j) -> void {
	const std::string plugfile_type = j.at("plugfile-type");
	const auto path                 = json_path(j);
	const std::string error         = j.at("error");
	const auto type = scuff::plugin_type_from_string(plugfile_type);
	if (type == scuff::plugin_type::clap || type == scuff::plugin_type::vst3) {
		const std::string name    = j.at("name");
		const std::string id      = j.at("id");
		const std::string url     = j.at("url");
		const std::string vendor  = j.at("vendor");
		const std::string version = j.at("version");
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
		scanner->seen_plugins.insert(plugin.id);
		ui::on_plugin_broken(ez::nort, plugin.id);
	}
}

static
auto mark_plugfile_broken(const std::filesystem::path& path, const std::string& error) -> void {
	transact([&path, &error](model&& m, effects&) {
		const auto id = find_plugfile_from_path(m, path);
		m.plugfiles = m.plugfiles.update_if_exists(id, [&error](plugfile pf) { pf.error = error; return pf; });
		return m;
	});
	ui::scan_error(ez::nort, std::format("Scanning '{}': {}", util::path_to_utf8(path), error));
	if (const auto id = find_plugfile_from_path(DATA_->model.read(ez::nort), path)) {
		ui::on_plugfile_broken(ez::nort, id);
	}
}

static
auto start_scanning_plugfile(scan_::scanner* scanner, const std::filesystem::path& path) -> void {
	try {
		const auto proc = start_scanner_process(scanner, make_exe_args_for_scanning_plugin(path), path);
		proc->deadline  = std::chrono::steady_clock::now() + SCAN_TIMEOUT;
	}
	catch (const std::exception& err) {
		// Only this file goes without a scan. The rest of them get theirs.
		mark_plugfile_broken(path, std::format("The scanner couldn't be started: {}", err.what()));
	}
}

[[nodiscard]] static
auto has_error(const std::filesystem::path& path) -> bool {
	const auto m  = DATA_->model.read(ez::nort);
	const auto id = find_plugfile_from_path(m, path);
	const auto pf = m.plugfiles.find(id);
	return pf && !pf->error->empty();
}

// A process which has exited, and whose pipes have both reached the end, has finished.
static
auto on_finished(scan_::scanner* scanner, scan_proc* proc) -> void {
	const auto exit_code = proc->proc.exit_code();
	if (proc == scanner->listing) {
		scanner->listing    = nullptr;
		scanner->listing_ok = exit_code == 0 && !proc->timed_out;
		if (proc->timed_out) {
			// The files which were listed before it stopped are still scanned. Nothing is marked as missing, since the
			// listing didn't get to the end.
			ui::scan_error(ez::nort, "Timed out while listing the plugin files.");
		}
		else if (exit_code != 0) {
			ui::scan_error(ez::nort, std::format("The plugin file listing stopped unexpectedly (exit code {}.)", exit_code));
		}
		return;
	}
	if (proc->timed_out) {
		mark_plugfile_broken(proc->path, "Timed out while scanning the plugin file.");
		return;
	}
	// If the scanner reported what was wrong with the file then it already has an error. If it has no error, but
	// the scanner didn't exit cleanly, then the plugin crashed it (or it was killed.)
	if (exit_code != 0 && !has_error(proc->path)) {
		mark_plugfile_broken(proc->path, std::format("The plugin crashed the scanner (exit code {}.)", exit_code));
	}
}

// Starts scans of waiting files, up to the limit, and deals with the scans which have finished or taken too long.
static
auto update_scans(scan_::scanner* scanner) -> void {
	const auto now = std::chrono::steady_clock::now();
	auto running_file_scans = size_t{0};
	for (auto pos = scanner->procs.begin(); pos != scanner->procs.end();) {
		auto& proc = **pos;
		const auto running = proc.proc.running();
		if (running && now > proc.deadline && !proc.timed_out) {
			proc.timed_out = true;
			proc.proc.terminate();
			// Something the plugin started could still have the pipes open, so we don't wait for them to finish.
			close_pipes(&proc);
		}
		if (!running && proc.open_pipes > 0) {
			if (!proc.exited_at) {
				proc.exited_at = now;
			}
			else if (now > *proc.exited_at + PIPE_GRACE_PERIOD) {
				// The scanner has gone, but something it started still has its pipes open.
				close_pipes(&proc);
			}
		}
		if (!running && proc.open_pipes == 0) {
			on_finished(scanner, &proc);
			pos = scanner->procs.erase(pos);
			continue;
		}
		if (!proc.path.empty()) {
			running_file_scans++;
		}
		++pos;
	}
	while (!scanner->pending_files.empty() && running_file_scans < MAX_CONCURRENT_SCANS) {
		const auto path = scanner->pending_files.front();
		scanner->pending_files.pop_front();
		start_scanning_plugfile(scanner, path);
		running_file_scans++;
	}
}

[[nodiscard]] static
auto is_finished(scan_::scanner& scanner) -> bool {
	return scanner.listing_started && scanner.pending_files.empty() && scanner.procs.empty();
}

[[nodiscard]] static auto retry_failed_devices(effects& fx, model&& m, const scuff::plugin& plugin, scuff::scan_flags flags) -> model;

// Plugin files which weren't found, and plugins which weren't in their files, are gone (or can't be loaded any more.)
// They are kept, so that their IDs stay valid, but they are marked as broken.
static
auto mark_missing_as_broken(scan_::scanner* scanner) -> void {
	static constexpr auto FILE_GONE   = "The plugin file was not found by the last scan.";
	static constexpr auto PLUGIN_GONE = "The plugin was not found by the last scan.";
	std::vector<id::plugfile> broken_plugfiles;
	std::vector<id::plugin> broken_plugins;
	std::vector<id::plugin> replaced_plugins;
	transact([scanner, &broken_plugfiles, &broken_plugins, &replaced_plugins](model&& m, effects& fx) {
		broken_plugfiles.clear();
		broken_plugins.clear();
		replaced_plugins.clear();
		// A plugin which was skipped in favour of a newer version, which has since gone, takes its place.
		for (const auto& [existing_id, candidate] : scanner->skipped_duplicates) {
			if (scanner->seen_plugins.contains(existing_id) || !m.plugins.find(existing_id)) {
				continue;
			}
			auto replacement = candidate;
			replacement.id   = existing_id;
			m.plugins = m.plugins.insert(replacement);
			m = retry_failed_devices(fx, std::move(m), replacement, scanner->flags);
			replaced_plugins.push_back(existing_id);
		}
		const auto plugfiles = m.plugfiles;
		for (auto pf : plugfiles) {
			if (!scanner->seen_plugfiles.contains(*pf.path) && pf.error->empty()) {
				pf.error  = FILE_GONE;
				m.plugfiles = m.plugfiles.insert(pf);
				broken_plugfiles.push_back(pf.id);
			}
		}
		const auto plugins = m.plugins;
		for (auto plugin : plugins) {
			const auto replaced = std::ranges::find(replaced_plugins, plugin.id) != replaced_plugins.end();
			if (!replaced && !scanner->seen_plugins.contains(plugin.id) && plugin.error->empty()) {
				plugin.error = PLUGIN_GONE;
				m.plugins = m.plugins.insert(plugin);
				broken_plugins.push_back(plugin.id);
			}
		}
		return m;
	});
	for (const auto id : replaced_plugins) {
		scanner->seen_plugins.insert(id);
		ui::on_plugin_scanned(ez::nort, id);
	}
	for (const auto id : broken_plugfiles) { ui::on_plugfile_broken(ez::nort, id); }
	for (const auto id : broken_plugins)   { ui::on_plugin_broken(ez::nort, id); }
}

static
auto read_plugfile(scan_::scanner* scanner, const nlohmann::json& j) -> void {
	const std::string plugfile_type = j.at("plugfile-type");
	const auto path                 = json_path(j);
	// A file is only scanned once in a scan, however many times it's reported. (The listing doesn't report a file twice,
	// but nothing it says is trusted.)
	if (scanner->seen_plugfiles.contains(path)) {
		return;
	}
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
	scanner->seen_plugfiles.insert(path);
	scanner->plugfile_priority.try_emplace(path, scanner->plugfile_priority.size());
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

// Devices of the plugin which its sandbox doesn't have are given another go now that the plugin is known to work:
// - devices which were created before the plugin was known. Whoever asked for them was told plugin_not_found at the
//   time.
// - devices whose creation failed (e.g. they were created from a copy of the plugin which was broken then.) Whoever
//   asked for them was told so at the time. These are only retried in a sandbox which is running: a sandbox which has
//   stopped makes them again when it's restarted.
// A creation (or a failure) is reported through on_device_late_create. Whatever the host has set on such a device
// since, the state it last loaded into it, and the connections which were waiting for it, are given to it when it's
// created.
static
auto retry_failed_devices(effects& fx, model&& m, const scuff::plugin& plugin, scuff::scan_flags flags) -> model {
	if (!(flags.value & scuff::scan_flags::retry_failed_devices)) {
		return std::move(m);
	}
	// (A plugin is only ever read from a file which is known, but what the scanner says isn't trusted.)
	const auto found = m.plugfiles.find(plugin.plugfile);
	if (!found) {
		return std::move(m);
	}
	const auto plugfile = *found;
	const auto devices  = m.devices;
	for (auto dev : devices) {
		if (dev.plugin_ext_id != plugin.ext_id || dev.type != plugin.type) {
			continue;
		}
		// (A duplicate which is waiting for its source's state is created when the state arrives, see duplicate_async.)
		if (impl::exists_remotely(dev) || (dev.flags.value & client_device_flags::awaiting_source_state)) {
			continue;
		}
		const auto sbox = m.sandboxes.find(dev.sbox);
		if (!sbox) {
			continue;
		}
		const auto launched = sbox->flags.value & sandbox_flags::launched;
		if (dev.plugin && !launched) {
			continue;
		}
		dev.plugin = plugin.id;
		dev.error  = {};
		if (!launched) {
			// The sandbox has stopped, so there's nobody to send it to. Now that the device has a plugin, it's created
			// when the sandbox is restarted (see restart, which only creates devices which have one.)
			m.devices = m.devices.insert(dev);
			continue;
		}
		dev.flags.value |= client_device_flags::create_sent;
		m.devices = m.devices.insert(dev);
		// Each device is marked before its connections are collected, so a connection between two of these devices is
		// sent once, with the second of them (after both device_creates.)
		const auto conns = impl::connections_to_make(m, dev.id);
		const auto fn    = [group = sbox->group](scuff::create_device_result result) {
			ui::on_device_late_create(ez::nort, group, result);
		};
		fx.add([service = sbox->service, dev, path = *plugfile.path, has_gui = plugin.has_gui, conns, fn] {
			impl::send_device_create(*service, dev.id, dev.type, path, dev.plugin_ext_id, has_gui, *dev.last_saved_state, fn, [dev_id = dev.id](request_error reason) { ui::late_create_state_load_failed(ez::nort, dev_id, reason); });
			impl::send_device_settings(*service, dev);
			impl::send_connections(*service, conns);
		});
	}
	return std::move(m);
}

[[nodiscard]] static
auto get_priority(const scan_::scanner& scanner, const std::filesystem::path& path) -> size_t {
	const auto pos = scanner.plugfile_priority.find(path);
	return pos == scanner.plugfile_priority.end() ? std::numeric_limits<size_t>::max() : pos->second;
}

// Of two working copies of the same plugin, in different files, whether the candidate is the one to use.
// - CLAP: the newer version. (If they're the same, the one which was there first.)
// - VST3: the one in the file which comes first in the search paths' order of priority, as the VST3 documentation says.
//   The scanner lists the files in that order. (A file which wasn't listed by this scan comes last: if it's still
//   there after all, and comes first, then it replaces the candidate again when its own scan reports it.)
[[nodiscard]] static
auto better_than(const scan_::scanner& scanner, const model& m, const scuff::plugin& candidate, const std::filesystem::path& candidate_path, const scuff::plugin& existing) -> bool {
	switch (candidate.type) {
		case plugin_type::vst3: {
			const auto existing_file = m.plugfiles.find(existing.plugfile);
			const auto existing_priority = existing_file ? get_priority(scanner, *existing_file->path) : std::numeric_limits<size_t>::max();
			return get_priority(scanner, candidate_path) < existing_priority;
		}
		default: {
			return compare_versions(*candidate.version, *existing.version) > 0;
		}
	}
}

static
auto read_plugin(scan_::scanner* scanner, const nlohmann::json& j) -> void {
	const std::string plugfile_type = j.at("plugfile-type");
	const auto type = scuff::plugin_type_from_string(plugfile_type);
	if (type != scuff::plugin_type::clap && type != scuff::plugin_type::vst3) {
		return;
	}
	// Every format gives the same fields. (For VST3, the ID is the class ID, and the features are its subcategories.)
	const std::string name                  = j.at("name");
	const std::string id                    = j.at("id");
	const std::string vendor                = j.at("vendor");
	const std::string version               = j.at("version");
	const auto path                         = json_path(j);
	const std::vector<std::string> features = j.at("features");
	const bool has_gui                      = j.at("has-gui");
	scuff::plugin plugin;
	plugin.ext_id   = ext::id::plugin{id};
	plugin.name     = name;
	plugin.type     = type;
	plugin.vendor   = vendor;
	plugin.version  = version;
	plugin.features = to_immer(features);
	plugin.has_gui  = has_gui;
	bool duplicate  = false;
	// It took the place of a copy in another file which this scan had already reported. (The scanner reports files
	// concurrently, so the copy which wins can come in after the one which loses.)
	bool displaced_duplicate = false;
	id::plugin duplicate_of;
	const auto candidate_id = id::plugin{id_gen_++};
	transact([&](model&& m, effects& fx) {
		plugin.plugfile = find_plugfile_from_path(m, path);
		plugin.id       = candidate_id;
		duplicate       = false;
		displaced_duplicate = false;
		// Every copy is looked at before anything is decided, so that the order they're in doesn't matter.
		std::optional<scuff::plugin> same_file; // This plugin's entry for this file, from an earlier scan.
		std::optional<scuff::plugin> displaced; // A working copy in another file which this one is better than.
		for (const auto& existing : m.plugins) {
			if (existing.ext_id != plugin.ext_id || existing.type != plugin.type) {
				continue;
			}
			if (existing.plugfile == plugin.plugfile) {
				same_file = existing;
				continue;
			}
			if (!existing.error->empty()) {
				// The same plugin in a different file, which is broken. A working one wins, whatever the
				// versions. (They are both kept, and find() prefers the working one.)
				continue;
			}
			// The same plugin in a different file. Only one of them is used (see better_than.)
			// Known corner case, deliberately not handled: if this file's copy was broken in an earlier scan and works now,
			// but loses to the other copy, its old broken entry is left as it is, with its old error. It's still listed by
			// get_broken_plugins, although the file now loads. Nothing else is affected (find() prefers the working
			// copy), and it only happens to a plugin which is installed twice and was broken in one place.
			if (!better_than(*scanner, m, plugin, path, existing)) {
				duplicate    = true;
				duplicate_of = existing.id;
				return m;
			}
			if (!displaced) {
				displaced = existing;
			}
		}
		// The entry which is updated instead of making another one, so its ID stays the same. A working copy which
		// this one displaces comes first: it's the one devices and the host know the plugin by. (An entry this file
		// has from when it was broken is left as it was. find() prefers the working one.)
		if (displaced) {
			plugin.id           = displaced->id;
			displaced_duplicate = scanner->seen_plugins.contains(displaced->id);
		}
		else if (same_file) {
			plugin.id = same_file->id;
		}
		m.plugins = m.plugins.insert(plugin);
		return retry_failed_devices(fx, std::move(m), plugin, scanner->flags);
	});
	if (duplicate) {
		// Kept in case the one which won has gone (see the end of the scan.) The best of them, if there are several.
		const auto pos = scanner->skipped_duplicates.find(duplicate_of);
		if (pos == scanner->skipped_duplicates.end() || better_than(*scanner, DATA_->model.read(ez::nort), plugin, path, pos->second)) {
			scanner->skipped_duplicates.insert_or_assign(duplicate_of, plugin);
		}
		ui::scan_warning(ez::nort, std::format("The scanner found multiple plugins with the same id: '{}'", id));
		return;
	}
	if (displaced_duplicate) {
		ui::scan_warning(ez::nort, std::format("The scanner found multiple plugins with the same id: '{}'", id));
	}
	scanner->seen_plugins.insert(plugin.id);
	ui::on_plugin_scanned(ez::nort, plugin.id);
}

static
auto stderr_respond(scan_::scanner* scanner, const scan_proc&, const nlohmann::json& j) -> void {
	const std::string type = j.at("type");
	if (type == "broken-plugfile") { read_broken_plugfile(scanner, j); return; }
	if (type == "broken-plugin")   { read_broken_plugin(scanner, j); return; }
	if (type == "error")           { ui::scan_error(ez::nort, std::format("The scanner failed: {}", j.at("error").get<std::string>())); return; }
	if (type == "warning")         { ui::scan_warning(ez::nort, j.at("warning").get<std::string>()); return; }
}

static
auto stdout_respond(scan_::scanner* scanner, const scan_proc& proc, const nlohmann::json& j) -> void {
	const std::string type = j.at("type");
	// Only the listing reports plugin files. A scan of a file runs the plugin's code, which could otherwise have files
	// scanned which aren't plugins, or have its own file scanned again every time it's scanned (for ever.)
	if (type == "plugfile") { if (is_listing(proc)) { read_plugfile(scanner, j); } return; }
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

static
auto respond_to_line(scan_::scanner* scanner, const scan_proc& proc, const std::string& line, respond_fn respond) -> void {
	// Lines without the prefix weren't written by the scanner (a plugin printed them.) The scanner redirects the output
	// of plugin calls, but it can't stop a plugin's own threads from printing. The scanner starts each of its lines on
	// a new line, but a plugin which writes to the stream without going through stdio could still get something in
	// just before one, so the prefix is looked for anywhere in the line.
	// A plugin can also print the prefix itself, and so report plugins or files which aren't there. Nothing read here is
	// trusted any more than the plugin is: each report is checked like any other input, a scan of a file can only report
	// on that file (see is_about_own_file and stdout_respond), and paths are only ever scanned or loaded in processes of
	// their own.
	const auto prefix = std::string_view{SCAN_OUTPUT_PREFIX};
	auto text = std::string_view{line};
	if (text.ends_with('\r')) {
		text.remove_suffix(1);
	}
	const auto pos = text.find(prefix);
	if (pos == std::string_view::npos) {
		return;
	}
	text.remove_prefix(pos + prefix.size());
	// nlohmann::json throws (rather than anything worse) for a missing key when it's asked for with at().
	try {
		const auto j = nlohmann::json::parse(text);
		if (is_about_own_file(proc, j)) {
			respond(scanner, proc, j);
		}
	}
	catch (const std::exception& err) {
		report_exception(proc.args, err);
	}
}

static
auto start_reading(scan_::scanner* scanner, scan_proc* proc, bp::v1::async_pipe* pipe, basio::streambuf* buffer, respond_fn respond) -> void {
	// The process isn't let go until both of its pipes have finished, so it's still there when this is called.
	basio::async_read_until(*pipe, *buffer, '\n', [scanner, proc, pipe, buffer, respond](const bsys::error_code& ec, size_t) {
		auto is   = std::istream{buffer};
		auto line = std::string{};
		if (ec) {
			// The end of the output (or the pipe was closed.) There may be a last line without a newline.
			if (ec != basio::error::operation_aborted) {
				std::getline(is, line);
				respond_to_line(scanner, *proc, line, respond);
			}
			proc->open_pipes--;
			return;
		}
		std::getline(is, line);
		respond_to_line(scanner, *proc, line, respond);
		start_reading(scanner, proc, pipe, buffer, respond);
	});
}

static
auto scan_system_for_installed_plugins(scan_::scanner* scanner) -> void {
	scanner->listing_started = true;
	const auto& exe_path = scanner->exe_path;
	if (!(std::filesystem::exists(exe_path) && std::filesystem::is_regular_file(exe_path))) {
		ui::scan_error(ez::nort, std::format("Scanner executable not found: {}", util::path_to_utf8(exe_path)));
		return;
	}
	try {
		scanner->listing = start_scanner_process(scanner, make_exe_args_for_plugin_listing(scanner->additional_search_paths), {});
		scanner->listing->deadline = std::chrono::steady_clock::now() + LISTING_TIMEOUT;
	}
	catch (const std::exception& err) {
		ui::scan_error(ez::nort, std::format("Failed to start the scanner: {}", err.what()));
	}
}

static
auto thread(scuff::stop_token token, std::filesystem::path scan_exe_path, scan_flags flags, std::vector<std::filesystem::path> additional_search_paths) -> void {
	struct scope_exit_t { ~scope_exit_t() { DATA_->scanning = false; } } scope_exit;
	scan_::scanner scanner;
	scanner.exe_path                = scan_exe_path;
	scanner.flags                   = flags;
	scanner.additional_search_paths = std::move(additional_search_paths);
	ui::scan_started(ez::nort);
	auto completed = false;
	try {
		basio::post(scanner.context, [&scanner] { scan_system_for_installed_plugins(&scanner); });
		while (!token.stop_requested()) {
			// The context runs out of things to do whenever it's waiting for a plugin to be scanned, so
			// it's restarted each time. This is also how scans are started, and how the ones taking too long are caught.
			scanner.context.restart();
			scanner.context.run_for(std::chrono::milliseconds{25});
			update_scans(&scanner);
			if (is_finished(scanner)) {
				if (scanner.listing_ok) {
					mark_missing_as_broken(&scanner);
				}
				completed = scanner.listing_ok;
				break;
			}
		}
		for (auto& proc : scanner.procs) {
			if (proc->proc.running()) { proc->proc.terminate(); }
		}
	}
	catch (const std::exception& err) {
		completed = false;
		ui::scan_error(ez::nort, std::format("Error in scan thread: {}", err.what()));
	}
	catch (...) {
		completed = false;
		ui::scan_error(ez::nort, "Unknown error in scan thread");
	}
	// Before the host hears that it's complete, so that is_scanning() says so in on_scan_complete. (A scan started from
	// there joins this thread first, so the scope exit above can't undo the new scan's flag.)
	DATA_->scanning = false;
	ui::scan_complete(ez::nort, completed);
}

// The caller has to hold DATA_->scan_mutex.
static
auto start(const std::filesystem::path& scan_exe_path, scan_flags flags, const std::vector<std::filesystem::path>& additional_search_paths) -> void {
	DATA_->scanning    = true;
	DATA_->scan_thread = scuff::jthread{scan_::thread, scan_exe_path, flags, additional_search_paths};
}

// The caller has to hold DATA_->scan_mutex.
static
auto stop_if_it_is_already_running() -> void {
	if (DATA_->scan_thread.joinable()) {
		DATA_->scan_thread.request_stop();
		DATA_->scan_thread.join();
	}
}

} // scan_
} // scuff
