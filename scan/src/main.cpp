#include "common-clap.hpp"
#include "common-constants.hpp"
#include "common-os.hpp"
#include "common-os-dso.hpp"
#include "common-plugin-type.hpp"
#include "common-util.hpp"
#include "main.hpp"
#include <boost/program_options.hpp>
#include <clap/factory/plugin-factory.h>
#include <clap/string-sizes.h>
#include <clap/version.h>
#include <iostream>
#include <fstream>
#include <format>
#include <string>
#include <nlohmann/json.hpp>
#include <pluginterfaces/base/funknownimpl.h>
#include <pluginterfaces/gui/iplugview.h>
#include <pluginterfaces/vst/ivstaudioprocessor.h>
#include <pluginterfaces/vst/ivstcomponent.h>
#include <pluginterfaces/vst/ivsteditcontroller.h>
#include <pluginterfaces/vst/ivstmessage.h>
#include <public.sdk/source/vst/hosting/hostclasses.h>
#include <public.sdk/source/vst/hosting/module.h>
#include <optional>
#include <set>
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
// Where to look for plugins of the type, in order of priority: the system's places (see os::get_system_search_paths),
// then the additional ones. A path which is there more than once keeps its first place.
auto get_plugfile_search_paths(scuff::plugin_type type, const options& opts) -> std::vector<std::filesystem::path> {
	auto paths = scuff::os::get_system_search_paths(type);
	paths.insert(paths.end(), opts.additional_search_paths.begin(), opts.additional_search_paths.end());
	std::vector<std::filesystem::path> out;
	for (const auto& path : paths) {
		if (std::ranges::find(out, path) == out.end()) {
			out.push_back(path);
		}
	}
	return out;
}

[[nodiscard]] static
auto to_plugfile(const std::filesystem::path& path) -> std::optional<plugfile> {
	if (scuff::os::is_clap_file(path)) { return plugfile{scuff::plugin_type::clap, path}; }
	if (scuff::os::is_vst3_file(path)) { return plugfile{scuff::plugin_type::vst3, path}; }
	return std::nullopt;
}

[[nodiscard]] static
// Where the path really is, so that the same place reached by two routes (a symbolic link, or overlapping search paths)
// is only counted once. The path itself if that can't be worked out.
auto real_path(const std::filesystem::path& path) -> std::filesystem::path {
	std::error_code ec;
	auto canonical = std::filesystem::canonical(path, ec);
	return ec ? path : canonical;
}

// The plugin files of the type in the search path, and the folders below it, in a fixed order (the order of their
// paths.) Symbolic links to folders are followed, because the VST3 documentation says plugins can be installed with
// them. A folder which has already been searched (seen through another link, or in an earlier search path) isn't
// searched again, which also stops a link which points back up the tree from going round for ever.
[[nodiscard]] static
auto find_plugfiles(scuff::plugin_type type, const std::filesystem::path& search_path, std::set<std::filesystem::path>* searched_dirs) -> std::vector<plugfile> {
	std::vector<plugfile> plugfiles;
	if (!searched_dirs->insert(real_path(search_path)).second) {
		return plugfiles;
	}
	// A directory which can't be read is skipped, it doesn't stop the rest of the search.
	static constexpr auto opts = std::filesystem::directory_options::skip_permission_denied | std::filesystem::directory_options::follow_directory_symlink;
	std::error_code ec;
	auto pos = std::filesystem::recursive_directory_iterator(search_path, opts, ec);
	for (; !ec && pos != std::filesystem::recursive_directory_iterator{}; pos.increment(ec)) {
		try {
			std::error_code dir_ec;
			const auto is_dir = pos->is_directory(dir_ec);
			if (const auto pf = to_plugfile(pos->path())) {
				// A plugin which is a folder (a bundle) isn't looked inside: on Windows, a VST3 bundle has a file with the
				// same extension in it, the plugin's binary, which isn't another plugin.
				if (is_dir) {
					pos.disable_recursion_pending();
				}
				if (pf->type == type) {
					plugfiles.push_back(*pf);
				}
				continue;
			}
			if (is_dir && !searched_dirs->insert(real_path(pos->path())).second) {
				pos.disable_recursion_pending();
			}
		} catch (...) {}
	}
	std::ranges::sort(plugfiles, [](const plugfile& a, const plugfile& b) { return a.path < b.path; });
	return plugfiles;
}

// Every plugin file there is, the most important first: each type's search paths in order of priority (see
// get_plugfile_search_paths.) The client relies on the order, because when there are two copies of the same VST3 plugin,
// the first one found is the one to use. A file which is found twice (through a link) is only listed the first time.
[[nodiscard]] static
auto find_all_plugfiles(const options& opts) -> std::vector<plugfile> {
	std::vector<plugfile> out;
	std::set<std::filesystem::path> seen_files;
	for (const auto type : {scuff::plugin_type::clap, scuff::plugin_type::vst3}) {
		std::set<std::filesystem::path> searched_dirs;
		for (const auto& search_path : get_plugfile_search_paths(type, opts)) {
			for (const auto& pf : find_plugfiles(type, search_path, &searched_dirs)) {
				if (seen_files.insert(real_path(pf.path)).second) {
					out.push_back(pf);
				}
			}
		}
	}
	return out;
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

// What the client is told about a plugin, whatever its format.
struct plugin_desc {
	std::string name;
	std::string id;
	std::string url;
	std::string vendor;
	std::string version;
	std::vector<std::string> features; // CLAP's features, or VST3's subcategories (e.g. "Fx", "Delay".)
};

[[nodiscard]] static
auto to_plugin_desc(const clap_plugin_descriptor& desc) -> plugin_desc {
	return {str(desc.name), str(desc.id), str(desc.url), str(desc.vendor), str(desc.version), get_features(desc)};
}

static
auto add(nlohmann::json* j, const plugin_desc& desc) -> void {
	(*j)["name"]     = desc.name;
	(*j)["id"]       = desc.id;
	(*j)["url"]      = desc.url;
	(*j)["vendor"]   = desc.vendor;
	(*j)["version"]  = desc.version;
	(*j)["features"] = desc.features;
}

// One line of output for the client.
// A plugin's own threads can print to the same stream at any time (only the scanner's calls into the plugin are
// redirected.) So the line starts with a newline of its own, in case a plugin has left a line unfinished (otherwise
// ours would be stuck on the end of it, and the client wouldn't recognise it), and the whole thing is written in one
// go, so that nothing a plugin prints can end up in the middle of it.
// Bytes which aren't UTF-8 (a plugin's name in some other encoding, say) are replaced, so that writing a line can't fail.
// Anything which has to survive the trip exactly (a path, a plugin's ID) is checked before it gets here.
static
auto write(FILE* stream, const nlohmann::json& j) -> void {
	const auto text = j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
	const auto line = std::string{"\n"} + scuff::SCAN_OUTPUT_PREFIX + text + "\n";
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
auto report_broken_plugin(const plugfile& pf, const plugin_desc& desc, std::string_view err) -> void {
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
auto report_warning(std::string_view warning) -> void {
	nlohmann::json j;
	j["type"]    = "warning";
	j["warning"] = warning;
	write(stderr, j);
}

static
auto report_plugin(const plugfile& pf, const plugin_desc& desc, bool has_gui) -> void {
	// The client gives the ID back to the sandbox to find the plugin with, so it has to arrive as it is.
	if (!scuff::util::is_valid_utf8(desc.id)) {
		report_broken_plugin(pf, desc, "The plugin's ID isn't valid UTF-8.");
		return;
	}
	nlohmann::json j;
	j["type"]    = "plugin";
	j["has-gui"] = has_gui;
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
	report_plugfile(pf);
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
	// A plugin made for a version of CLAP which isn't compatible doesn't agree with us about what the structs look like.
	// Only the version and the ID (the first two fields, which have always been) are read, so that the host can tell
	// which plugin it is. Nothing else in the descriptor is.
	if (!clap_version_is_compatible(desc->clap_version)) {
		auto id_only = plugin_desc{};
		if (desc->id && has_null_within_allowed_size(desc->id, CLAP_NAME_SIZE)) {
			id_only.id = desc->id;
		}
		report_broken_plugin(pf, id_only, std::format("The plugin was made for CLAP {}.{}.{}, which isn't compatible.", desc->clap_version.major, desc->clap_version.minor, desc->clap_version.revision));
		return;
	}
	if (!desc->id || !has_null_within_allowed_size(desc->id, CLAP_NAME_SIZE)) {
		// Without an ID the plugin can't be created, or found again.
		report_broken_plugin(pf, to_plugin_desc(*desc), "The plugin's descriptor has no ID.");
		return;
	}
	const auto device = stream_redirector::invoke(factory, &clap_plugin_factory_t::create_plugin, &factory, &host, desc->id);
	if (!device) {
		report_broken_plugin(pf, to_plugin_desc(*desc), "clap_plugin_factory.create_plugin failed");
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
		report_broken_plugin(pf, to_plugin_desc(*desc), "clap_plugin.init failed");
		return;
	}
	if (!stream_redirector::invoke(*device, &clap_plugin_t::activate, device, 48000, 32, 4096)) {
		report_broken_plugin(pf, to_plugin_desc(*desc), "clap_plugin.activate failed");
		return;
	}
	guard.activated = true;
	// (Whether it has parameters isn't reported: a device says so itself when it's created, see device_flags.)
	const auto has_gui = stream_redirector::call([device] { return scuff::has_gui(*device); });
	report_plugin(pf, to_plugin_desc(*desc), has_gui);
}	

static
auto scan_clap_plugfile_full(const plugfile& pf) -> void {
	// Loading the library runs the plugin's static initializers, which can print things too.
	const auto entry = stream_redirector::call([&pf] { return scuff::os::dso::find_fn<clap_plugin_entry_t>({pf.path}, {scuff::CLAP_SYMBOL_ENTRY}); });
	if (!entry) {
		report_broken_plugfile(pf, "Couldn't resolve clap_entry");
		return;
	}
	// The entry is plain data, which is in the library as soon as it's loaded, so it can be looked at before init.
	if (!clap_version_is_compatible(entry->clap_version)) {
		report_broken_plugfile(pf, std::format("The plugin file was made for CLAP {}.{}.{}, which isn't compatible.", entry->clap_version.major, entry->clap_version.minor, entry->clap_version.revision));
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

// VST3 ///////////////////////////////////////////////////////////////////////////////////////////////////////////

[[nodiscard]] static
auto split_subcategories(const std::string& str) -> std::vector<std::string> {
	std::vector<std::string> out;
	for (const auto part : scuff::util::split_list(std::string_view{str}, '|')) {
		if (!part.empty()) {
			out.emplace_back(part);
		}
	}
	return out;
}

[[nodiscard]] static
auto to_plugin_desc(const VST3::Hosting::FactoryInfo& factory_info, const VST3::Hosting::ClassInfo& info) -> plugin_desc {
	plugin_desc desc;
	desc.name     = info.name();
	desc.id       = info.ID().toString();
	desc.url      = factory_info.url();
	desc.vendor   = info.vendor().empty() ? factory_info.vendor() : info.vendor();
	desc.version  = info.version();
	desc.features = split_subcategories(info.subCategoriesString());
	return desc;
}

// A VST3 plugin is a processor (the component) and an edit controller, which can be one object or two. The scanner makes
// both, the way the sandbox will, and connects them, so that a plugin which can't be made is found out now.
static
auto scan_vst3_plugin(const plugfile& pf, const VST3::Hosting::PluginFactory& factory, Steinberg::FUnknown* host, const VST3::Hosting::ClassInfo& info) -> void {
	using namespace Steinberg;
	using namespace Steinberg::Vst;
	const auto desc = to_plugin_desc(factory.info(), info);
	const auto component = stream_redirector::call([&] { return factory.createInstance<IComponent>(info.ID()); });
	if (!component) {
		report_broken_plugin(pf, desc, "The plugin's component couldn't be created.");
		return;
	}
	// Whatever happens from here on, everything which was set up is taken down again, in the opposite order.
	struct guard {
		IPtr<IComponent> component;
		IPtr<IEditController> controller;
		IPtr<IConnectionPoint> component_cp, controller_cp;
		bool component_initialized = false, controller_initialized = false, separate_controller = false, active = false;
		~guard() {
			try {
				stream_redirector::call([this] {
					if (active)                                      { component->setActive(false); }
					if (component_cp && controller_cp)               { component_cp->disconnect(controller_cp); controller_cp->disconnect(component_cp); }
					if (separate_controller && controller_initialized) { controller->terminate(); }
					controller = nullptr;
					if (component_initialized)                       { component->terminate(); }
				});
			}
			catch (...) {}
		}
	} g{component};
	if (stream_redirector::call([&] { return component->initialize(host); }) != kResultOk) {
		report_broken_plugin(pf, desc, "IComponent::initialize failed");
		return;
	}
	g.component_initialized = true;
	// The controller is a class of its own, or the component is its own controller.
	TUID controller_cid;
	if (stream_redirector::call([&] { return component->getControllerClassId(controller_cid); }) == kResultOk) {
		g.controller          = stream_redirector::call([&] { return factory.createInstance<IEditController>(VST3::UID{controller_cid}); });
		g.separate_controller = g.controller != nullptr;
	}
	if (!g.controller) {
		g.controller = U::cast<IEditController>(component);
	}
	if (!g.controller) {
		report_broken_plugin(pf, desc, "The plugin's edit controller couldn't be created.");
		return;
	}
	if (g.separate_controller) {
		if (stream_redirector::call([&] { return g.controller->initialize(host); }) != kResultOk) {
			report_broken_plugin(pf, desc, "IEditController::initialize failed");
			return;
		}
		g.controller_initialized = true;
		g.component_cp  = U::cast<IConnectionPoint>(component);
		g.controller_cp = U::cast<IConnectionPoint>(g.controller);
		if (g.component_cp && g.controller_cp) {
			stream_redirector::call([&] { g.component_cp->connect(g.controller_cp); g.controller_cp->connect(g.component_cp); });
		}
	}
	// scuff only processes 32-bit audio.
	const auto processor = U::cast<IAudioProcessor>(component);
	if (!processor) {
		report_broken_plugin(pf, desc, "The plugin has no audio processor.");
		return;
	}
	if (stream_redirector::call([&] { return processor->canProcessSampleSize(kSample32); }) != kResultTrue) {
		report_broken_plugin(pf, desc, "The plugin can't process 32-bit audio.");
		return;
	}
	auto setup = ProcessSetup{kRealtime, kSample32, 4096, 48000.0};
	if (stream_redirector::call([&] { return processor->setupProcessing(setup); }) != kResultOk) {
		report_broken_plugin(pf, desc, "IAudioProcessor::setupProcessing failed");
		return;
	}
	if (stream_redirector::call([&] { return component->setActive(true); }) != kResultOk) {
		report_broken_plugin(pf, desc, "IComponent::setActive failed");
		return;
	}
	g.active = true;
	// It has a GUI if it makes an editor view which can go in this platform's windows. (The view is only made to find
	// out, and let go of straight away.)
	const auto has_gui = stream_redirector::call([&] {
		const auto view = owned(g.controller->createView(ViewType::kEditor));
		return view && view->isPlatformTypeSupported(scuff::os::get_vst3_platform_type()) == kResultTrue;
	});
	report_plugin(pf, desc, has_gui);
}

static
auto scan_vst3_plugfile_full(const plugfile& pf) -> void {
	using namespace Steinberg;
	// Loading the module calls its entry function (ModuleEntry, InitDll or bundleEntry), which can print things too.
	std::string error;
	const auto module = stream_redirector::call([&] { return VST3::Hosting::Module::create(scuff::util::path_to_utf8(pf.path), error); });
	if (!module) {
		report_broken_plugfile(pf, error.empty() ? "The VST3 module couldn't be loaded." : error);
		return;
	}
	const auto& factory = module->getFactory();
	const auto host     = owned(new Vst::HostApplication);
	stream_redirector::call([&] { factory.setHostContext(host); });
	const auto infos = stream_redirector::call([&] { return factory.classInfos(); });
	for (const auto& info : infos) {
		// Only the processors are plugins. (The controllers, and any other classes in the module, aren't.)
		if (info.category() != kVstAudioEffectClass) {
			continue;
		}
		scan_vst3_plugin(pf, factory, host, info);
	}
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

[[nodiscard]] static
// Whether the path can be given to the client, and back to a scanner or a sandbox, as it is. Paths go between processes
// as UTF-8, and a file's name doesn't have to be (on Linux it can be any bytes.)
auto is_representable(const std::filesystem::path& path) -> bool {
	try                           { return scuff::util::is_valid_utf8(scuff::util::path_to_utf8(path)); }
	catch (const std::exception&) { return false; }
}

[[nodiscard]] static
// The path for a message, as well as it can be given (write() replaces what isn't UTF-8.)
auto describe(const std::filesystem::path& path) -> std::string {
	try                           { return scuff::util::path_to_utf8(path); }
	catch (const std::exception&) { return "(a path which can't be converted)"; }
}

static
auto scan_system_for_plugfiles(const options& opts) -> int {
	try {
		// One file which can't be reported mustn't keep the rest from being listed.
		for (const auto& pf : find_all_plugfiles(opts)) {
			if (!is_representable(pf.path)) {
				report_warning(std::format("Skipped a plugin file whose path isn't valid UTF-8: {}", describe(pf.path)));
				continue;
			}
			try {
				scan_plugfile_safe(pf);
			}
			catch (const std::exception& err) {
				report_warning(std::format("Skipped a plugin file which couldn't be reported ({}): {}", err.what(), describe(pf.path)));
			}
		}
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
