#include "common-clap.hpp"
#include "common-constants.hpp"
#include "common-os-dso.hpp"
#include "common-plugin-type.hpp"
#include "common-util.hpp"
#include "main.hpp"
#include <boost/program_options.hpp>
#include <clap/factory/plugin-factory.h>
#include <clap/string-sizes.h>
#include <flux.hpp>
#include <iostream>
#include <fstream>
#include <format>
#include <string>
#include <nlohmann/json.hpp>
#include <optional>
#include <vector>

namespace po = boost::program_options;

namespace scanner {

template <typename ClassType, typename T, typename... Args>
concept IsMemberFn = requires(ClassType obj, T t, Args... args) {
	(obj.*t)(args...);
};

struct stream_redirector {
	stream_redirector(FILE* stream) : stream{stream}, old{scuff::os::redirect_stream(stream)} {}
	~stream_redirector() { scuff::os::restore_stream(stream, old); }
	template <typename ClassType, typename Fn, typename... Args>
	requires IsMemberFn<ClassType, Fn, Args...>
	static
	auto invoke(ClassType&& obj, Fn&& fn, Args&&... args) -> decltype(auto) {
		stream_redirector redirect_stdout{stdout};
		stream_redirector redirect_stderr{stderr};
		return (obj.*fn)(args...);
	}
	// Anything the plugin prints while fn runs doesn't end up in the scanner's output, which the client parses.
	template <typename Fn>
	static
	auto call(Fn&& fn) -> decltype(auto) {
		stream_redirector redirect_stdout{stdout};
		stream_redirector redirect_stderr{stderr};
		return fn();
	}
private:
	FILE* stream;
	int old;
};

struct plugfile {
	scuff::plugin_type type;
	std::filesystem::path path;
};

struct options {
	std::vector<std::filesystem::path> additional_search_paths;
	std::filesystem::path file_to_scan;
};

[[nodiscard]] static
auto make_path_list(std::string_view str) -> std::vector<std::filesystem::path> {
	std::vector<std::filesystem::path> paths;
	for (const auto entry : scuff::util::split_list(str, ';')) {
		paths.push_back(scuff::util::path_from_utf8(entry));
	}
	return paths;
}

[[nodiscard]] static
auto parse_options(int argc, const char* argv[]) -> options {
	auto options = scanner::options{};
	try {
		std::string search_paths;
		std::string file_to_scan;
		po::options_description desc("Allowed options");
		desc.add_options()
			("file",         po::value<std::string>(&file_to_scan), "Plugin file to scan")
			("search-paths", po::value<std::string>(&search_paths),         "List of additional search paths, separated by ';'")
			;
		po::variables_map vm;
		po::store(po::parse_command_line(argc, argv, desc), vm);
		po::notify(vm);
		// Command line arguments are UTF-8 (see os::start_child_process.)
		options.file_to_scan            = scuff::util::path_from_utf8(file_to_scan);
		options.additional_search_paths = make_path_list(search_paths);
	}
	catch (const std::exception& err) {
		// Carrying on would quietly do something else (e.g. list every plugin on the system, instead of scanning the
		// file which was asked for.) Reported in the same form as any other failure of the scanner.
		throw std::runtime_error(std::format("Bad command line: {}", err.what()));
	}
	return options;
}

[[nodiscard]] static
auto get_plugfile_search_paths(const options& opts) -> std::vector<std::filesystem::path> {
	auto system_search_paths     = scuff::os::get_system_search_paths();
	auto additional_search_paths = opts.additional_search_paths;
	auto paths =
		flux::chain(flux::ref(system_search_paths), flux::ref(additional_search_paths))
			.to<std::vector<std::filesystem::path>>();
	flux::sort(paths, std::less{});
	return flux::ref(paths)
		.dedup()
		.to<std::vector<std::filesystem::path>>();
}

[[nodiscard]] static
auto to_plugfile(const std::filesystem::path& path) -> std::optional<plugfile> {
	if (scuff::os::is_clap_file(path)) { return plugfile{scuff::plugin_type::clap, path}; }
	if (scuff::os::is_vst3_file(path)) { return plugfile{scuff::plugin_type::vst3, path}; }
	return std::nullopt;
}

[[nodiscard]] static
auto find_plugfiles(const std::filesystem::path& search_path) -> std::vector<plugfile> {
	std::vector<plugfile> plugfiles;
	// A directory which can't be read is skipped, it doesn't stop the rest of the search.
	std::error_code ec;
	auto pos = std::filesystem::recursive_directory_iterator(search_path, std::filesystem::directory_options::skip_permission_denied, ec);
	for (; !ec && pos != std::filesystem::recursive_directory_iterator{}; pos.increment(ec)) {
		try {
			if (const auto pf = to_plugfile(pos->path())) {
				plugfiles.push_back(*pf);
			}
		} catch (...) {}
	}
	return plugfiles;
}

static
auto add(nlohmann::json* j, const plugfile& pf) -> void {
	(*j)["plugfile-type"] = scuff::to_string(pf.type);
	(*j)["path"]          = pf.path;
}

[[nodiscard]] static
auto has_null_within_allowed_size(const char* str, size_t sz) -> bool {
	for (size_t i = 0; i < sz; ++i) {
		if (str[i] == 0) {
			return true;
		}
	}
	return false;
}

[[nodiscard]] static
auto get_features(const clap_plugin_descriptor& desc) -> std::vector<std::string> {
	std::vector<std::string> out;
	auto f = desc.features;
	if (!f) {
		return out;
	}
	while (*f) {
		if (!has_null_within_allowed_size(*f, CLAP_NAME_SIZE)) {
			break;
		}
		out.push_back(*f);
		f++;
	}
	return out;
}

[[nodiscard]] static
// Every string in a descriptor is allowed to be null.
auto str(const char* s) -> std::string {
	return s ? std::string{s} : std::string{};
}

static
auto add(nlohmann::json* j, const clap_plugin_descriptor& desc) -> void {
	(*j)["name"]     = str(desc.name);
	(*j)["id"]       = str(desc.id);
	(*j)["url"]      = str(desc.url);
	(*j)["vendor"]   = str(desc.vendor);
	(*j)["version"]  = str(desc.version);
	(*j)["features"] = get_features(desc);
}

// One line of output for the client.
// A plugin's own threads can print to the same stream at any time (only the scanner's calls into the plugin are
// redirected.) So the line starts with a newline of its own, in case a plugin has left a line unfinished (otherwise
// ours would be stuck on the end of it, and the client wouldn't recognise it), and the whole thing is written in one
// go, so that nothing a plugin prints can end up in the middle of it.
static
auto write(FILE* stream, const nlohmann::json& j) -> void {
	const auto line = std::string{"\n"} + scuff::SCAN_OUTPUT_PREFIX + j.dump() + "\n";
	std::fflush(stream);
	std::fwrite(line.data(), 1, line.size(), stream);
	std::fflush(stream);
}

static
auto report_broken_plugfile(const plugfile& pf, std::string_view err) -> void {
	nlohmann::json j;
	j["type"]  = "broken-plugfile";
	j["error"] = err;
	add(&j, pf);
	write(stderr, j);
}

static
auto report_broken_plugin(const plugfile& pf, const clap_plugin_descriptor& desc, std::string_view err) -> void {
	nlohmann::json j;
	j["type"]  = "broken-plugin";
	j["error"] = err;
	add(&j, desc);
	add(&j, pf);
	write(stderr, j);
}

static
auto report_plugfile(const plugfile& pf) -> void {
	nlohmann::json j;
	j["type"] = "plugfile";
	add(&j, pf);
	write(stdout, j);
}

static
auto report_plugin(const plugfile& pf, const clap_plugin_descriptor& desc, bool has_gui, bool has_params) -> void {
	nlohmann::json j;
	j["type"]       = "plugin";
	j["has-gui"]    = has_gui;
	j["has-params"] = has_params;
	add(&j, desc);
	add(&j, pf);
	write(stdout, j);
}

static
// Listing the plugin files does not load them. Loading runs the plugin's code, and anything which goes wrong there
// (a crash, or a hang, or a plugin which prints to stdout and breaks the protocol) would take down the listing of
// every file after it. Each file is loaded in a process of its own by the full scan.
auto scan_clap_plugfile_safe(const plugfile& pf) -> void {
	report_plugfile(pf);
}

static
auto scan_vst3_plugfile_safe(const plugfile& pf) -> void {
	// Not implemented
}

static auto clap_host_get_extension(const clap_host* host, const char* id) -> const void* { return nullptr; }
static auto clap_host_request_callback(const clap_host* host) -> void {}
static auto clap_host_request_process(const clap_host* host) -> void {}
static auto clap_host_request_restart(const clap_host* host) -> void {}

static
auto scan_clap_plugin(const plugfile& pf, const clap_plugin_factory_t& factory, uint32_t index) -> void {
	const auto desc = stream_redirector::invoke(factory, &clap_plugin_factory_t::get_plugin_descriptor, &factory, index);
	if (!desc) {
		return;
	}
	clap_host host = {0};
	host.clap_version     = CLAP_VERSION_INIT;
	host.get_extension    = clap_host_get_extension;
	host.name             = "scuff-scanner";
	host.request_callback = clap_host_request_callback;
	host.request_process  = clap_host_request_process;
	host.request_restart  = clap_host_request_restart;
	host.url              = "https://github.com/colugomusic/scuff";
	host.vendor           = "Moron Enterprises";
	host.version          = "0.0.0";
	if (!desc->id || !has_null_within_allowed_size(desc->id, CLAP_NAME_SIZE)) {
		// Without an ID the plugin can't be created, or found again.
		report_broken_plugin(pf, *desc, "The plugin's descriptor has no ID.");
		return;
	}
	const auto device = stream_redirector::invoke(factory, &clap_plugin_factory_t::create_plugin, &factory, &host, desc->id);
	if (!device) {
		report_broken_plugin(pf, *desc, "clap_plugin_factory.create_plugin failed");
		return;
	}
	// Whatever happens from here on (e.g. something throws), the plugin is deactivated if it was activated, and then
	// destroyed. (Some plugins do important things in destroy, like giving back a licence seat or removing temp files.)
	struct plugin_guard {
		const clap_plugin_t* device;
		bool activated = false;
		~plugin_guard() {
			try {
				if (activated) { stream_redirector::invoke(*device, &clap_plugin_t::deactivate, device); }
				stream_redirector::invoke(*device, &clap_plugin_t::destroy, device);
			}
			catch (...) {}
		}
	} guard{device};
	if (!stream_redirector::invoke(*device, &clap_plugin_t::init, device)) {
		report_broken_plugin(pf, *desc, "clap_plugin.init failed");
		return;
	}
	if (!stream_redirector::invoke(*device, &clap_plugin_t::activate, device, 48000, 32, 4096)) {
		report_broken_plugin(pf, *desc, "clap_plugin.activate failed");
		return;
	}
	guard.activated = true;
	const auto has_gui    = stream_redirector::call([device] { return scuff::has_gui(*device); });
	const auto has_params = stream_redirector::call([device] { return scuff::has_params(*device); });
	report_plugin(pf, *desc, has_gui, has_params);
}	

static
auto scan_clap_plugfile_full(const plugfile& pf) -> void {
	// Loading the library runs the plugin's static initializers, which can print things too.
	const auto entry = stream_redirector::call([&pf] { return scuff::os::dso::find_fn<clap_plugin_entry_t>({pf.path}, {scuff::CLAP_SYMBOL_ENTRY}); });
	if (!entry) {
		report_broken_plugfile(pf, "Couldn't resolve clap_entry");
		return;
	}
	// UTF-8, like the path which the sandbox gives it.
	if (!stream_redirector::invoke(*entry, &clap_plugin_entry_t::init, scuff::util::path_to_utf8(pf.path).c_str())) {
		report_broken_plugfile(pf, "clap_plugin_entry.init failed");
		return;
	}
	const auto factory = reinterpret_cast<const clap_plugin_factory_t*>(
		stream_redirector::invoke(*entry, &clap_plugin_entry_t::get_factory, CLAP_PLUGIN_FACTORY_ID));
	if (!factory) {
		report_broken_plugfile(pf, "clap_plugin_entry.get_factory failed");
		stream_redirector::invoke(*entry, &clap_plugin_entry_t::deinit);
		return;
	}
	// deinit is called whatever happens from here on (e.g. one of the plugins throws), once init has succeeded.
	struct deinit_guard {
		const clap_plugin_entry_t* entry;
		~deinit_guard() { try { stream_redirector::invoke(*entry, &clap_plugin_entry_t::deinit); } catch (...) {} }
	} deinit{entry};
	const auto plugin_count = stream_redirector::invoke(*factory, &clap_plugin_factory::get_plugin_count, factory);
	for (uint32_t i = 0; i < plugin_count; i++) {
		scan_clap_plugin(pf, *factory, i);
	}
}

static
auto scan_vst3_plugfile_full(const plugfile& pf) -> void {
	// Not implemented
}

static
auto scan_plugfile_full(const options& opts) -> int {
	if (const auto pf = to_plugfile(opts.file_to_scan)) {
		try {
			switch (pf->type) {
				case scuff::plugin_type::clap: { scan_clap_plugfile_full(*pf); break; }
				case scuff::plugin_type::vst3: { scan_vst3_plugfile_full(*pf); break; }
				default:                       { break; }
			}
			return 0;
		}
		catch (const std::exception& err) { report_broken_plugfile(*pf, err.what()); return 1; }
		catch (...)                       { report_broken_plugfile(*pf, "Unknown error"); return 1; }
	}
	report_broken_plugfile({scuff::plugin_type::unknown, opts.file_to_scan}, "This doesn't look like a real plugin file.");
	return 1;
}

static
auto scan_plugfile_safe(const plugfile& pf) -> void {
	switch (pf.type) {
		case scuff::plugin_type::clap: { scan_clap_plugfile_safe(pf); break; }
		case scuff::plugin_type::vst3: { scan_vst3_plugfile_safe(pf); break; }
		default:                       { break; }
	}
}

static
auto scan_system_for_plugfiles(const options& opts) -> int {
	try {
		flux::from(get_plugfile_search_paths(opts))
			.map(find_plugfiles)
			.flatten()
			.for_each(scan_plugfile_safe);
		return 0;
	}
	catch (const std::exception& e) {
		nlohmann::json j;
		j["type"]  = "error";
		j["error"] = e.what();
		write(stderr, j);
		return 1;
	}
}

auto main(int argc, const char* argv[]) -> int {
	scuff::os::disable_crash_dialogs();
	auto options = scanner::options{};
	try {
		options = scanner::parse_options(argc, argv);
	}
	catch (const std::exception& err) {
		nlohmann::json j;
		j["type"]  = "error";
		j["error"] = err.what();
		write(stderr, j);
		return 1;
	}
	if (!options.file_to_scan.empty()) { return scanner::scan_plugfile_full(options); }
	else                               { return scanner::scan_system_for_plugfiles(options); }
}

} // scanner

// The program's entry point (main, or WinMain on Windows) is in the os-*.cpp file for each platform. It calls
// scanner::main.
