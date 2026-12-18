#define DOCTEST_CONFIG_IMPLEMENT
#include "common-os.hpp"
#include "common-visit.hpp"
#include "cmdline.hpp"
#include "doctest.h"
#include "msg-proc.hpp"
#include <chrono>
#include <cmrc/cmrc.hpp>
#include <filesystem>
#include <fulog.hpp>
#include <iostream>
#include <optional>
#include <string_view>
#include <tga.h>

CMRC_DECLARE(scuff::sbox);

namespace fs = std::filesystem;

namespace scuff::sbox::main {

static sbox::app* app_ = nullptr;

static
// Everything is taken down in the right order: the editors, then the audio thread, then the plugins.
auto shut_down(sbox::app* app) -> void {
	gui::close_all_editors(ez::main, app);
	gui::destroy_closed_windows(ez::main, app);
	stop_audio(ez::main, app);
	op::destroy_all_devices(ez::main, app);
	edwin::process_messages();
}

static
auto check_heartbeat(sbox::app* app) -> void {
	if (!scuff::os::is_alive(app->client_process)) {
		// Nobody to report it to.
		fu::log("ERROR: The client process has gone");
		app->schedule_terminate = true;
		return;
	}
	const auto now = std::chrono::steady_clock::now();
	if (const auto heartbeat = app->shm_sbox.data->client_heartbeat.load(std::memory_order_acquire); heartbeat != app->last_heartbeat_value) {
		app->last_heartbeat_value = heartbeat;
		app->last_heartbeat       = now;
	}
	const auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(now - app->last_heartbeat).count();
	if (diff > HEARTBEAT_TIMEOUT_MS) {
		fu::log("ERROR: Heartbeat timeout");
		fu::debug_log("msg out -> report_error");
		app->msgs_out.lock()->push_back(scuff::msg::out::report_error{"Heartbeat timeout"});
		app->schedule_terminate = true;
	}
}

static
auto do_scheduled_window_resizes(sbox::app* app) -> void {
	const auto m = app->model.read(ez::main);
	for (const auto& dev : m.devices) {
		if (dev.service->scheduled_window_resize && !dev.ui.window) {
			dev.service->scheduled_window_resize.reset();
		}
		if (dev.service->scheduled_window_resize) {
			edwin::size sz;
			sz.width  = static_cast<int>(dev.service->scheduled_window_resize->width);
			sz.height = static_cast<int>(dev.service->scheduled_window_resize->height);
			edwin::set(dev.ui.window, sz);
			dev.service->scheduled_window_resize.reset();
		}
	}
}

static
auto get_mode(const sbox::app& app) -> sbox::mode {
	if (app.options.test)                  { return sbox::mode::test; }
	if (!app.options.gui_file.empty()) { return sbox::mode::gui_test; }
	return sbox::mode::sandbox;
}

static
auto send_msgs_out(sbox::app* app) -> void {
	if (app->mode == sbox::mode::sandbox) {
		{
			const auto msgs_out = app->msgs_out.lock();
			for (const auto& msg : *msgs_out) {
				app->client_msg_sender.enqueue(msg);
			}
			msgs_out->clear();
		}
		// Sent now, rather than at the start of the next frame, so a reply doesn't wait a whole frame to go out.
		send_queued_msgs_to_client(ez::main, app);
	}
	else {
		const auto msgs_out = app->msgs_out.lock();
		msgs_out->clear();
	}
}

static
auto autosave(ez::main_t, sbox::app* app, const sbox::device& dev) -> void {
	const auto now = std::chrono::steady_clock::now();
	if (now < dev.service->next_save) {
		return;
	}
	dev.service->next_save = now + dev.autosave_interval;
	const auto dirty_marker    = dev.service->dirty_marker.load();
	const auto autosave_marker = dev.service->autosave_marker.load();
	if (dirty_marker <= autosave_marker) {
		return;
	}
	std::optional<std::vector<std::byte>> state;
	try {
		state = op::save(ez::main, app, dev.id);
	}
	catch (const std::exception& err) {
		app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::format("Autosave of device {} failed: {}", dev.id.value, err.what())});
		return;
	}
	if (state) {
		dev.service->autosave_marker = dirty_marker;
		// If it fails again later, that's reported again.
		dev.service->autosave_failure_reported = false;
		fu::debug_log("msg out -> device_autosave");
		app->msgs_out.lock()->push_back(scuff::msg::out::device_autosave{dev.id.value, std::move(*state)});
		return;
	}
	// The plugin couldn't save. It's tried again at the next interval, since the state is still dirty. It is only
	// reported once, so a plugin which can never save doesn't fill the log.
	if (!dev.service->autosave_failure_reported) {
		dev.service->autosave_failure_reported = true;
		app->msgs_out.lock()->push_back(scuff::msg::out::report_warning{std::format("Device {} failed to save its state for an autosave.", dev.id.value)});
	}
}

static
auto autosave(ez::main_t, sbox::app* app) -> void {
	const auto m = app->model.read(ez::main);
	for (const auto& dev : m.devices) {
		autosave(ez::main, app, dev);
	}
}

// One step of a frame of the main loop. An exception must not escape the frame: on Linux it would leave the message
// loop without a clean shutdown (plugins not deactivated or destroyed), and on Windows the frame is called from a timer
// callback, where the system would swallow it and skip the rest of the frame. So each step is guarded on its own, and
// the rest of the frame (sending messages to the client most of all) still happens.
template <typename Fn>
auto frame_step(sbox::app* app, const char* what, Fn&& fn) noexcept -> void {
	const auto report = [app, what](std::string_view error) {
		try {
			fu::log(std::format("ERROR: {} failed: {}", what, error), std::source_location::current());
			app->msgs_out.lock()->push_back(scuff::msg::out::report_error{std::format("{} failed: {}", what, error)});
		}
		catch (...) {}
	};
	try                               { fn(); }
	catch (const std::exception& err) { report(err.what()); }
	catch (...)                       { report("Unknown error"); }
}

// Old versions of the model are only let go of when this is called. (Erased devices, with their shared memory, are
// only freed then.) The audio thread doesn't hold on to a version past the end of a cycle.
static
auto collect_garbage(sbox::app* app) -> void {
	app->model.gc(ez::nort);
}

auto sandbox(sbox::app* app) -> int {
	fu::log(std::format("INFO: client PID: {}", app->options.client_pid));
	fu::log(std::format("INFO: group: {}", app->options.group_shmid));
	fu::log(std::format("INFO: sandbox: {}", app->options.sbox_shmid));
	app->shm_group              = shm::open_group(app->options.group_shmid);
	app->shm_sbox               = shm::open_sandbox(app->options.sbox_shmid);
	app->group_signaler.local   = &app->shm_group.signaling;
	app->group_signaler.shm     = &app->shm_group.data->signaling;
	app->sandbox_signaler.local = &app->shm_sbox.signaling;
	app->sandbox_signaler.shm   = &app->shm_sbox.data->signaling;
	app->main_thread_id         = std::this_thread::get_id();
	app->last_heartbeat         = std::chrono::steady_clock::now();
	try {
		app->client_process = scuff::os::watch_parent_process(std::stoi(app->options.client_pid));
	}
	catch (const std::exception& err) {
		throw std::runtime_error(std::format("Bad client PID '{}': {}", app->options.client_pid, err.what()));
	}
	auto frame = [app]{
		frame_step(app, "Processing client messages", [app] { process_client_messages(ez::main, app); });
		frame_step(app, "Destroying closed windows",  [app] { gui::destroy_closed_windows(ez::main, app); });
		frame_step(app, "Resizing windows",           [app] { do_scheduled_window_resizes(app); });
		frame_step(app, "Processing window messages", [] { edwin::process_messages(); });
		frame_step(app, "Checking the heartbeat",     [app] { check_heartbeat(app); });
		frame_step(app, "Updating devices",           [app] { clap::update(ez::main, app); });
		frame_step(app, "Autosave",                   [app] { autosave(ez::main, app); });
		frame_step(app, "Garbage collection",         [app] { collect_garbage(app); });
		frame_step(app, "Sending messages",           [app] { send_msgs_out(app); });
		if (app->schedule_terminate) {
			edwin::app_end();
		}
	};
	fu::debug_log("INFO: Entering message loop...");
	edwin::app_beg({frame}, {std::chrono::milliseconds{SBOX_FRAME_INTERVAL_MS}});
	fu::debug_log("INFO: Cleanly exiting...");
	shut_down(app);
	return EXIT_SUCCESS;
}

static
auto gui_test(sbox::app* app) -> int {
	fu::log(std::format("INFO: gui_file: {}", scuff::util::path_to_utf8(app->options.gui_file)));
	app->main_thread_id = std::this_thread::get_id();
	auto on_window_closed = [app]{
		app->schedule_terminate = true;
	};
	op::device_create(ez::main, app, plugin_type::clap, id::device{1}, app->options.gui_file, app->options.gui_id);
	gui::show(ez::main, app, id::device{1}, {on_window_closed});
	auto frame = [app]{
		frame_step(app, "Destroying closed windows",  [app] { gui::destroy_closed_windows(ez::main, app); });
		frame_step(app, "Resizing windows",           [app] { do_scheduled_window_resizes(app); });
		frame_step(app, "Processing window messages", [] { edwin::process_messages(); });
		frame_step(app, "Updating devices",           [app] { clap::update(ez::main, app); });
		frame_step(app, "Garbage collection",         [app] { collect_garbage(app); });
		frame_step(app, "Sending messages",           [app] { send_msgs_out(app); });
		if (app->schedule_terminate) {
			edwin::app_end();
		}
	};
	edwin::app_beg({frame}, {std::chrono::milliseconds{50}});
	shut_down(app);
	return EXIT_SUCCESS;
}

static
auto run_tests(sbox::app* app, int pid) -> int {
	app->options.sbox_shmid = "scuff-sbox-test+" + std::to_string(pid);
	doctest::Context ctx;
	return ctx.run();
}

auto make_window_icon() -> sbox::icon {
	const auto fs = cmrc::scuff::sbox::get_filesystem();
	const auto clap_icon_256_tga = fs.open("res/clap-icon-256.tga");
	const auto bytes = std::span<const std::byte>{reinterpret_cast<const std::byte*>(clap_icon_256_tga.begin()), clap_icon_256_tga.size()};
	auto rofile  = tga::ReadOnlyMemoryFileInterface{bytes};
	auto decoder = tga::Decoder(&rofile);
	auto header  = tga::Header{};
	if (!decoder.readHeader(header)) {
		return {};
	}
	auto image = tga::Image{};
	image.bytesPerPixel = header.bytesPerPixel();
	image.rowstride     = header.width * image.bytesPerPixel;
	auto buffer = std::vector<uint8_t>(image.rowstride * header.height);
	image.pixels = buffer.data();
	if (!decoder.readImage(header, image)) {
		return {};
	}
	decoder.postProcessImage(header, image);
	sbox::icon icon;
	icon.size = edwin::size{header.width, header.height};
	for (auto y = 0; y < header.height; ++y) {
		for (auto x = 0; x < header.width; ++x) {
			// The image doesn't have to have 4 bytes per pixel. If it has no alpha channel then it's opaque.
			const auto bpp   = image.bytesPerPixel;
			const auto index = (y * header.width + x) * bpp;
			const auto r = static_cast<std::byte>(image.pixels[index + 0]);
			const auto g = static_cast<std::byte>(bpp >= 3 ? image.pixels[index + 1] : image.pixels[index + 0]);
			const auto b = static_cast<std::byte>(bpp >= 3 ? image.pixels[index + 2] : image.pixels[index + 0]);
			const auto a = static_cast<std::byte>(bpp >= 4 ? image.pixels[index + 3] : 255);
			icon.pixels.push_back(edwin::rgba{r, g, b, a});
		}
	}
	return icon;
}

auto go(int argc, char** argv) -> int {
	scuff::os::disable_crash_dialogs();
	const auto pid = scuff::os::get_process_id();
	sbox::app app;
	app_ = &app;
	fu::set_application_name("scuff-sbox");
	fu::delete_old_files(std::chrono::hours{48});
	try {
		fu::log("INFO: scuff-sbox started");
		app.options     = cmdline::get_options(app, argc, argv);
		app.mode        = get_mode(app);
		app.window_icon = make_window_icon();
		if (app.mode == sbox::mode::sandbox)  { return sandbox(&app); }
		if (app.mode == sbox::mode::gui_test) { return gui_test(&app); }
		if (app.mode == sbox::mode::test)     { return run_tests(&app, pid); }
	}
	catch (const std::exception& err) {
		fu::log(std::format("ERROR: {}", err.what()));
	}
	catch (...) {
		fu::log("ERROR: Unknown error");
	}
	return EXIT_FAILURE;
}

namespace {

// Make devices, which are connected to each other in the ways described by the edges, and return the order they would be processed in.
auto order_of(std::vector<int> ids, std::vector<std::pair<int, int>> edges) -> std::vector<int> {
	immer::table<sbox::device> devices;
	for (const auto id : ids) {
		sbox::device dev;
		dev.id = id::device{id};
		for (const auto& [from, to] : edges) {
			if (from == id) {
				dev.output_conns = dev.output_conns.push_back(sbox::port_conn{id::device{to}, 0, 0});
			}
		}
		devices = devices.insert(dev);
	}
	std::vector<int> out;
	for (const auto dev_id : op::make_device_processing_order(devices)) {
		out.push_back(static_cast<int>(dev_id.value));
	}
	return out;
}

[[nodiscard]] auto position(const std::vector<int>& order, int id) -> size_t { return std::distance(order.begin(), std::find(order.begin(), order.end(), id)); }

} // namespace

TEST_CASE("processing order: devices which feed other devices come first") {
	// A chain, made in the opposite order to the order it's connected in.
	CHECK(order_of({1, 2, 3, 4}, {{4, 3}, {3, 2}, {2, 1}}) == std::vector<int>{4, 3, 2, 1});
	CHECK(order_of({1, 2, 3, 4}, {{1, 2}, {2, 3}, {3, 4}}) == std::vector<int>{1, 2, 3, 4});
	// Devices which aren't connected to anything are still processed, in a stable order.
	CHECK(order_of({3, 1, 2}, {}) == std::vector<int>{1, 2, 3});
	CHECK(order_of({}, {}).empty());
}

TEST_CASE("processing order: fan out and fan in") {
	// 5 feeds 1 and 2. 1 and 2 feed 3. 3 feeds 4.
	const auto order = order_of({1, 2, 3, 4, 5}, {{5, 1}, {5, 2}, {1, 3}, {2, 3}, {3, 4}});
	REQUIRE(order.size() == 5);
	CHECK(position(order, 5) < position(order, 1));
	CHECK(position(order, 5) < position(order, 2));
	CHECK(position(order, 1) < position(order, 3));
	CHECK(position(order, 2) < position(order, 3));
	CHECK(position(order, 3) < position(order, 4));
}

TEST_CASE("processing order: longer chains than one insertion pass can sort") {
	// This one is wrong if devices are only inserted once, in whatever order they happen to come.
	const auto order = order_of({10, 20, 30, 40, 50, 60}, {{60, 10}, {10, 50}, {50, 20}, {20, 40}, {40, 30}});
	CHECK(order == std::vector<int>{60, 10, 50, 20, 40, 30});
}

TEST_CASE("processing order: loops are broken in a stable way") {
	const auto loop = order_of({1, 2, 3}, {{1, 2}, {2, 3}, {3, 1}});
	REQUIRE(loop.size() == 3);
	CHECK(loop == order_of({3, 2, 1}, {{3, 1}, {2, 3}, {1, 2}}));
	// A device connected to itself, and to a device which doesn't exist, doesn't upset anything.
	CHECK(order_of({1, 2}, {{1, 1}, {1, 99}, {1, 2}}) == std::vector<int>{1, 2});
	// The same connection made twice is one connection.
	CHECK(order_of({1, 2}, {{1, 2}, {1, 2}}) == std::vector<int>{1, 2});
	// A loop with something going into it, and something coming out.
	const auto mixed = order_of({1, 2, 3, 4, 5}, {{1, 2}, {2, 3}, {3, 2}, {3, 4}, {5, 1}});
	REQUIRE(mixed.size() == 5);
	CHECK(position(mixed, 5) < position(mixed, 1));
	CHECK(position(mixed, 1) < position(mixed, 2));
	CHECK(position(mixed, 3) < position(mixed, 4));
}

TEST_CASE("processing order: a loop is broken at a device which is part of it, not at one downstream of it") {
	// 5 and 6 are a loop, and the loop feeds 1. 1 has the lowest id, but it isn't part of the loop, so it mustn't be run
	// before the devices which feed it.
	const auto order = order_of({1, 5, 6}, {{5, 6}, {6, 5}, {6, 1}});
	CHECK(order == std::vector<int>{5, 6, 1});
}

// This needs a specific commercial plugin to be installed in a specific place. It's skipped if it isn't there.
static const auto SATURN_PATH = std::filesystem::path{"C:\\Program Files\\Common Files\\CLAP\\FabFilter Saturn 2.clap"};

TEST_CASE("com.FabFilter.preset-discovery.Saturn.2" * doctest::skip(!std::filesystem::exists(SATURN_PATH))) {
	const auto plugfile_path = SATURN_PATH;
	op::device_create(ez::main, app_, plugin_type::clap, id::device{1}, plugfile_path, "com.FabFilter.preset-discovery.Saturn.2");
}

} // scuff::sbox::main

namespace boost::interprocess::ipcdetail {

auto get_shared_dir(std::string& shared_dir) -> void  {
	const auto pid = scuff::sbox::main::app_->options.client_pid;
	shared_dir = scuff::shm::get_shm_emulation_process_dir(fu::detail::os::get_data_home_dir(), pid).string();
} 

auto get_shared_dir(std::wstring& shared_dir) -> void {
	const auto pid = scuff::sbox::main::app_->options.client_pid;
	shared_dir = scuff::shm::get_shm_emulation_process_dir(fu::detail::os::get_data_home_dir(), pid).wstring();
} 

} // namespace boost::interprocess::ipcdetail

#if defined(_WIN32)
int CALLBACK WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
	// The narrow command line which Windows gives a program is in the ANSI code page. The arguments are UTF-8.
	std::vector<std::string> args;
	try                               { args = scuff::os::get_utf8_command_line(); }
	catch (const std::exception& err) { fu::log(std::format("ERROR: {}", err.what())); return EXIT_FAILURE; }
	std::vector<char*> argv;
	for (auto& arg : args) {
		argv.push_back(arg.data());
	}
	return scuff::sbox::main::go(static_cast<int>(argv.size()), argv.data());
}
#else
auto main(int argc, char* argv[]) -> int {
	return scuff::sbox::main::go(argc, argv);
}
#endif
