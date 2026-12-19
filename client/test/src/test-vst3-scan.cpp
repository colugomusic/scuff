// Tests of scanning for VST3 plugins: what the scanner finds out about them, and which copy of a plugin is used when
// the same one is installed in more than one place. The VST3 test plugin (client/test/plugin/test-vst3-plugin.cpp) is
// found through the scan's additional search paths, because VST3 has no environment variable like CLAP_PATH.

#include "test-utils.hpp"
#include <format>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

static constexpr auto VST3_GAIN  = "5C0FF0017E5700000000000000000001";
static constexpr auto VST3_STALL = "5C0FF0017E5700000000000000000003";
static constexpr auto VST3_SYNTH = "5C0FF0017E5700000000000000000005";

[[nodiscard]]
auto test_bundle() -> fs::path {
	return fs::path{TEST_VST3_PLUGIN_DIR} / "scuff-test.vst3";
}

struct scan_result {
	std::vector<std::string> warnings;
	std::vector<std::string> errors;
	std::vector<fs::path> plugfiles; // The plugin files which were found.
};

// Scans, with these as the additional search paths, and waits for it to finish.
auto scan(const std::vector<fs::path>& additional_search_paths) -> scan_result {
	bool complete = false;
	scan_result result;
	auto ui = test::make_general_ui();
	ui.on_scan_complete    = [&complete](bool) { complete = true; };
	ui.on_scan_warning     = [&result](std::string_view w) { result.warnings.emplace_back(w); };
	ui.on_scan_error       = [&result](std::string_view e) { result.errors.emplace_back(e); };
	ui.on_plugfile_scanned = [&result](scuff::id::plugfile pf) { result.plugfiles.push_back(scuff::get_path(pf)); };
	REQUIRE_NOTHROW(scuff::scan(test::scan_exe_path(), {}, additional_search_paths));
	const auto deadline = test::clock::now() + std::chrono::seconds(60);
	while (!complete && test::clock::now() < deadline) {
		scuff::ui_update(ui);
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	REQUIRE(complete);
	return result;
}

// A folder of its own for a test, which is removed afterwards.
struct temp_dir {
	fs::path path;
	temp_dir() {
		path = fs::temp_directory_path() / std::format("scuff-test-vst3-{}-{}", scuff::os::get_process_id(), counter()++);
		fs::remove_all(path);
		fs::create_directories(path);
	}
	~temp_dir() { std::error_code ec; fs::remove_all(path, ec); }
	static auto counter() -> int& { static int n = 0; return n; }
};

// A copy of the VST3 test plugin, in a folder of its own.
auto install_copy(const fs::path& dir) -> fs::path {
	fs::create_directories(dir);
	const auto dest = dir / "scuff-test.vst3";
	fs::copy(test_bundle(), dest, fs::copy_options::recursive);
	return dest;
}

[[nodiscard]]
auto path_of(scuff::id::plugin plugin) -> fs::path {
	return scuff::get_path(scuff::get_plugfile(plugin));
}

TEST_CASE("vst3 scan: the test plugins are found, with what the scanner found out about them") {
	scan({TEST_VST3_PLUGIN_DIR});
	const auto gain  = scuff::find(scuff::ext::id::plugin{VST3_GAIN});
	const auto stall = scuff::find(scuff::ext::id::plugin{VST3_STALL});
	const auto synth = scuff::find(scuff::ext::id::plugin{VST3_SYNTH});
	REQUIRE(bool(gain));
	REQUIRE(bool(stall));
	REQUIRE(bool(synth));
	CHECK(scuff::get_error(gain).empty());
	CHECK(static_cast<int>(scuff::get_type(gain)) == static_cast<int>(scuff::plugin_type::vst3));
	CHECK(scuff::get_name(gain) == "Scuff Test Gain");
	CHECK(scuff::get_vendor(gain) == "scuff");
	CHECK(scuff::get_version(gain) == "1.0.0");
	CHECK(path_of(gain) == test_bundle());
	CHECK(scuff::get_features(gain) == std::vector<std::string>{"Fx"});
	CHECK(scuff::get_category(gain) == "Fx");
	CHECK(scuff::get_subcategory(gain) == "");
	CHECK(scuff::has_rack_features(gain));
	CHECK_FALSE(scuff::has_instrument_features(gain));
	CHECK_FALSE(scuff::has_gui(gain));
	CHECK(scuff::get_features(synth) == std::vector<std::string>{"Instrument", "Synth"});
	CHECK(scuff::get_category(synth) == "Instrument");
	CHECK(scuff::get_subcategory(synth) == "Synth");
	CHECK(scuff::has_instrument_features(synth));
	CHECK_FALSE(scuff::has_rack_features(synth));
	CHECK(scuff::has_gui(synth));
	// The CLAP test plugin is still found alongside them.
	CHECK(bool(scuff::find(scuff::ext::id::plugin{test::GAIN_PLUGIN})));
}

TEST_CASE("vst3 scan: the bundle is one plugin file, which isn't looked inside, however it's reached") {
	temp_dir tmp;
	const auto bundle = install_copy(tmp.path / "real");
	// A link to the folder, and a link back up the tree, which would go round for ever if it was followed every time.
	// (On Windows, making a link needs Developer Mode or administrator rights. Without them only the bundle is checked.)
	std::error_code ec;
	fs::create_directory_symlink(tmp.path / "real", tmp.path / "link", ec);
	if (!ec) { fs::create_directory_symlink(tmp.path, tmp.path / "real" / "loop", ec); }
	if (ec) { MESSAGE("Symbolic links couldn't be made, so they aren't tested: " << ec.message()); }
	const auto result = scan({tmp.path});
	std::vector<fs::path> found;
	for (const auto& path : result.plugfiles) {
		if (path.string().starts_with(tmp.path.string())) {
			found.push_back(path);
		}
	}
	// The same bundle, through the link or not, is only listed once (and so it's not a duplicate of itself.)
	REQUIRE(found.size() == 1);
	CHECK(fs::equivalent(found[0], bundle));
	CHECK(result.warnings.empty());
	CHECK(result.errors.empty());
	const auto gain = scuff::find(scuff::ext::id::plugin{VST3_GAIN});
	REQUIRE(bool(gain));
	CHECK(scuff::get_error(gain).empty());
}

TEST_CASE("vst3 scan: when the same plugin is installed twice, the copy in the first search path is the one used") {
	temp_dir tmp;
	const auto first  = install_copy(tmp.path / "first");
	const auto second = install_copy(tmp.path / "second");
	const auto warnings = scan({tmp.path / "first", tmp.path / "second"}).warnings;
	const auto gain = scuff::find(scuff::ext::id::plugin{VST3_GAIN});
	REQUIRE(bool(gain));
	CHECK(path_of(gain) == first);
	CHECK(std::ranges::any_of(warnings, [](const std::string& w) { return w.find(VST3_GAIN) != std::string::npos; }));
	SUBCASE("and the other way round, the other copy, which keeps the plugin's ID") {
		scan({tmp.path / "second", tmp.path / "first"});
		CHECK(scuff::find(scuff::ext::id::plugin{VST3_GAIN}) == gain);
		CHECK(path_of(gain) == second);
		CHECK(scuff::get_error(gain).empty());
	}
	SUBCASE("and if the first one goes, the second one takes its place") {
		fs::remove_all(tmp.path / "first");
		scan({tmp.path / "first", tmp.path / "second"});
		CHECK(scuff::find(scuff::ext::id::plugin{VST3_GAIN}) == gain);
		CHECK(path_of(gain) == second);
		CHECK(scuff::get_error(gain).empty());
	}
}

} // namespace
