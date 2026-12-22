#define DOCTEST_CONFIG_IMPLEMENT
#include "common-os.hpp"
#include "common-visit.hpp"
#include "cmdline.hpp"
#include "doctest.h"
#include "main.hpp"
#include "msg-proc.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmrc/cmrc.hpp>
#include <filesystem>
#include <fulog.hpp>
#include <iostream>
#include <memory>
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
	stop_audio(ez::main, app);
	run_deferred_work(ez::main, app, true);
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

// The longest the time between autosaves gets while they're failing, unless the device's own interval is longer.
static constexpr auto MAX_AUTOSAVE_BACKOFF = std::chrono::minutes{5};
// While they're failing, the time between autosaves is never less than this. (Doubling an interval of zero, which
// means every frame, would leave it at zero.)
static constexpr auto MIN_AUTOSAVE_BACKOFF = std::chrono::seconds{1};

static
// An autosave failed (the plugin couldn't save its state, or saving it threw.) It's tried again while the state is still
// dirty, but each failure doubles the time until the next try (up to MAX_AUTOSAVE_BACKOFF), so a plugin which can never
// save isn't made to try (and maybe serialize a huge state) at every interval. Back to the device's own interval when
// one succeeds, or the client sets the interval. The failure is only reported the first time, so the log isn't filled
// with it either.
auto autosave_failed(ez::main_t, sbox::app* app, const sbox::device& dev, std::chrono::steady_clock::time_point now, scuff::msg::out::msg report) -> void {
	using duration       = std::chrono::steady_clock::duration;
	const auto previous  = dev.service->autosave_backoff > duration::zero() ? dev.service->autosave_backoff : dev.autosave_interval;
	const auto max       = std::max<duration>(MAX_AUTOSAVE_BACKOFF, dev.autosave_interval);
	const auto doubled   = std::max<duration>(previous, MIN_AUTOSAVE_BACKOFF) * 2;
	dev.service->autosave_backoff = std::min<duration>(doubled, max);
	dev.service->next_save        = now + dev.service->autosave_backoff;
	if (!dev.service->autosave_failure_reported) {
		dev.service->autosave_failure_reported = true;
		app->msgs_out.lock()->push_back(std::move(report));
	}
}

static
auto autosave(ez::main_t, sbox::app* app, const sbox::device& dev) -> void {
	const auto now = std::chrono::steady_clock::now();
	if (now < dev.service->next_save) {
		return;
	}
	const auto backing_off = dev.service->autosave_backoff > std::chrono::steady_clock::duration::zero();
	dev.service->next_save = now + (backing_off ? dev.service->autosave_backoff : dev.autosave_interval);
	const auto dirty_marker    = dev.service->dirty_marker.load();
	const auto autosave_marker = dev.service->autosave_marker.load();
	if (dirty_marker == autosave_marker) {
		return;
	}
	std::optional<std::vector<std::byte>> state;
	try {
		state = op::save(ez::main, app, dev.id);
	}
	catch (const std::exception& err) {
		autosave_failed(ez::main, app, dev, now, scuff::msg::out::report_error{std::format("Autosave of device {} failed: {}", dev.id.value, err.what())});
		return;
	}
	if (state) {
		dev.service->autosave_marker = dirty_marker;
		// If it fails again later, that's reported again, and it's back to the device's own interval.
		dev.service->autosave_failure_reported = false;
		dev.service->autosave_backoff          = {};
		// A plugin which says it has changed when it hasn't (some say kParamValuesChanged whenever their GUI redraws)
		// would otherwise have its whole state sent to the client at every interval.
		const auto hash = hash_state(*state);
		if (dev.service->client_state_hash == hash) {
			return;
		}
		dev.service->client_state_hash = hash;
		fu::debug_log("msg out -> device_autosave");
		app->msgs_out.lock()->push_back(scuff::msg::out::device_autosave{dev.id.value, std::move(*state)});
		return;
	}
	autosave_failed(ez::main, app, dev, now, scuff::msg::out::report_warning{std::format("Device {} failed to save its state for an autosave.", dev.id.value)});
}

static
auto autosave(ez::main_t, sbox::app* app) -> void {
	const auto m = app->model.read(ez::main);
	for (const auto& dev : m.devices) {
		// Saving a plugin's state can take a while, and many can be due in the same frame.
		signal_main_thread_alive(ez::main, app);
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
		// The client can see that this loop is still going round (see SANDBOX_HEARTBEAT_TIMEOUT_MS.)
		signal_main_thread_alive(ez::main, app);
		frame_step(app, "Processing client messages", [app] { process_client_messages(ez::main, app); });
		frame_step(app, "Resizing windows",           [app] { do_scheduled_window_resizes(app); });
		frame_step(app, "Processing window messages", [] { edwin::process_messages(); });
		frame_step(app, "Checking the heartbeat",     [app] { check_heartbeat(app); });
		frame_step(app, "Updating devices",           [app] { op::update(ez::main, app); });
		frame_step(app, "Deferred work",              [app] { run_deferred_work(ez::main, app, false); });
		frame_step(app, "Autosave",                   [app] { autosave(ez::main, app); });
		frame_step(app, "Garbage collection",         [app] { collect_garbage(app); });
		frame_step(app, "Sending messages",           [app] { send_msgs_out(app); });
		if (app->schedule_terminate) {
			edwin::app_end();
		}
	};
	os::hide_from_dock();
	fu::debug_log("INFO: Entering message loop...");
	edwin::app_beg({frame}, {std::chrono::milliseconds{SBOX_FRAME_INTERVAL_MS}});
	fu::debug_log("INFO: Cleanly exiting...");
	shut_down(app);
	return EXIT_SUCCESS;
}

static
// For the modes which run without a client (GUI tests and the sandbox's own tests.) There's no sandbox shared memory then,
// but each device still has shared memory of its own, whose ID starts with the sandbox's (see make_shm_device), and
// which goes in the client's folder where shared memory is emulated (Windows: see get_shared_dir.) The process makes up
// both, as if it were a client of its own:
// - the IDs start with "scuff+<pid>", like a client's, so that processes can run side by side, and so that if one is
//   killed before it can remove its shared memory, the next client to start removes it, the way it removes what a
//   crashed client left (see cleanup_dead_shm and cleanup_shm_emulation_folders in client.cpp.)
// - the emulation folder is made here, because the client which would have made it isn't there.
// Anything which is already there with one of these IDs was left by a dead process which had this one's ID, so it's
// removed.
auto use_own_shm_ids(sbox::app* app, int pid, std::string_view mode) -> void {
	app->options.client_pid = std::to_string(pid);
	app->options.sbox_shmid = std::format("scuff+{}+{}", pid, mode);
	std::filesystem::create_directories(shm::get_shm_emulation_process_dir(fu::detail::os::get_data_home_dir(), app->options.client_pid));
	shm::remove(shm::make_device_id(app->options.sbox_shmid, id::device{1}));
}

static
auto gui_test(sbox::app* app, int pid) -> int {
	fu::log(std::format("INFO: gui_file: {}", scuff::util::path_to_utf8(app->options.gui_file)));
	app->main_thread_id = std::this_thread::get_id();
	use_own_shm_ids(app, pid, "gui-test");
	auto on_window_closed = [app]{
		app->schedule_terminate = true;
	};
	// The kind of plugin it is goes by the file's extension.
	auto extension = scuff::util::path_to_utf8(app->options.gui_file.extension());
	std::ranges::transform(extension, extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	const auto type = extension == ".vst3" ? plugin_type::vst3 : plugin_type::clap;
	op::device_create(ez::main, app, type, id::device{1}, app->options.gui_file, app->options.gui_id);
	gui::show(ez::main, app, id::device{1}, {on_window_closed});
	auto frame = [app]{
		frame_step(app, "Resizing windows",           [app] { do_scheduled_window_resizes(app); });
		frame_step(app, "Processing window messages", [] { edwin::process_messages(); });
		frame_step(app, "Updating devices",           [app] { op::update(ez::main, app); });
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
#if defined(DOCTEST_CONFIG_DISABLE)
	// Doctest would report success without having run anything.
	std::cerr << "This build of scuff-sbox doesn't have the tests in it.\n";
	return EXIT_FAILURE;
#else
	use_own_shm_ids(app, pid, "test");
	doctest::Context ctx;
	return ctx.run();
#endif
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
		if (app.mode == sbox::mode::gui_test) { return gui_test(&app, pid); }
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

namespace {

namespace nr = note_routing;

[[nodiscard]] auto make_note(events::type type, int16_t port, int16_t channel, int16_t key, double velocity) -> events::note {
	events::note e{};
	e.header.event_type = type;
	e.header.time       = 7;
	e.note_id           = 3;
	e.port_index        = port;
	e.channel           = channel;
	e.key               = key;
	e.velocity          = velocity;
	return e;
}

[[nodiscard]] auto make_midi(uint16_t port, uint8_t b0, uint8_t b1, uint8_t b2) -> events::midi {
	events::midi e{};
	e.header.event_type = events::type::midi;
	e.header.time       = 7;
	e.port_index        = port;
	e.data[0] = b0; e.data[1] = b1; e.data[2] = b2;
	return e;
}

[[nodiscard]] auto route(std::vector<uint32_t> ports, const scuff::event& e) -> std::optional<scuff::event> {
	return nr::route({ports.data(), ports.size()}, e);
}

} // namespace

TEST_CASE("note routing: events go to ports which exist, as they are, if the port supports them") {
	const auto note = make_note(events::type::note_on, 1, 2, 60, 0.5);
	const auto out  = route({note_dialects::midi, note_dialects::clap}, note);
	REQUIRE(out);
	REQUIRE(std::holds_alternative<events::note>(*out));
	CHECK(std::get<events::note>(*out).key == 60);
	CHECK(std::get<events::note>(*out).note_id == 3);
	// No port 2, and no ports at all.
	CHECK(!route({note_dialects::clap, note_dialects::clap}, make_note(events::type::note_on, 2, 0, 60, 1.0)));
	CHECK(!route({}, note));
	CHECK(!route({}, make_midi(0, 0x90, 60, 100)));
	// A port which supports nothing gets nothing.
	CHECK(!route({0}, make_note(events::type::note_on, 0, 0, 60, 1.0)));
	CHECK(!route({0}, make_midi(0, 0x90, 60, 100)));
	// Events which aren't about notes aren't routed.
	events::param_value pv{};
	pv.header.event_type = events::type::param_value;
	pv.port_index        = 99;
	CHECK(route({}, pv));
	CHECK(!nr::is_note_event(pv));
}

TEST_CASE("note routing: wildcards") {
	// Anything but a note on can be for every port, if one of them supports note events.
	CHECK(route({note_dialects::clap}, make_note(events::type::note_off, -1, -1, -1, 0.0)));
	CHECK(route({note_dialects::clap}, make_note(events::type::note_choke, -1, 0, 60, 0.0)));
	CHECK(!route({note_dialects::clap}, make_note(events::type::note_on, -1, 0, 60, 1.0)));
	CHECK(!route({note_dialects::midi}, make_note(events::type::note_off, -1, 0, 60, 0.0)));
	// MIDI can't say "any key" or "any channel", so a wildcard note can't be MIDI.
	CHECK(!route({note_dialects::midi}, make_note(events::type::note_off, 0, -1, 60, 0.0)));
	CHECK(!route({note_dialects::midi}, make_note(events::type::note_off, 0, 0, -1, 0.0)));
	CHECK(!route({note_dialects::midi}, make_note(events::type::note_on, 0, 16, 60, 1.0)));
	CHECK(!route({note_dialects::midi}, make_note(events::type::note_on, 0, 0, 128, 1.0)));
}

TEST_CASE("note routing: note events to a MIDI port") {
	for (const auto dialect : {uint32_t{note_dialects::midi}, uint32_t{note_dialects::midi_mpe}}) {
		const auto on = route({dialect}, make_note(events::type::note_on, 0, 3, 60, 1.0));
		REQUIRE(on);
		REQUIRE(std::holds_alternative<events::midi>(*on));
		const auto& m = std::get<events::midi>(*on);
		CHECK(m.header.event_type == events::type::midi);
		CHECK(m.header.time == 7);
		CHECK(m.data[0] == 0x93);
		CHECK(m.data[1] == 60);
		CHECK(m.data[2] == 127);
	}
	// A note on with no velocity would be a note off, so it's as quiet as MIDI goes instead. Nonsense is quiet too.
	CHECK(std::get<events::midi>(*route({note_dialects::midi}, make_note(events::type::note_on, 0, 0, 60, 0.0))).data[2] == 1);
	CHECK(std::get<events::midi>(*route({note_dialects::midi}, make_note(events::type::note_on, 0, 0, 60, std::nan("")))).data[2] == 1);
	CHECK(std::get<events::midi>(*route({note_dialects::midi}, make_note(events::type::note_on, 0, 0, 60, 5.0))).data[2] == 127);
	const auto off = std::get<events::midi>(*route({note_dialects::midi}, make_note(events::type::note_off, 0, 1, 61, 0.5)));
	CHECK(off.data[0] == 0x81);
	CHECK(off.data[1] == 61);
	CHECK(off.data[2] == 64);
	const auto choke = std::get<events::midi>(*route({note_dialects::midi}, make_note(events::type::note_choke, 0, 1, 61, 0.5)));
	CHECK(choke.data[0] == 0x81);
	CHECK(choke.data[2] == 0);
	// Note expressions and note ends can't be.
	events::note_expression ne{};
	ne.header.event_type = events::type::note_expression;
	CHECK(!route({note_dialects::midi}, ne));
	CHECK(route({note_dialects::clap}, ne));
	CHECK(!route({note_dialects::clap}, make_note(events::type::note_end, 0, 0, 60, 0.0)));
}

TEST_CASE("note routing: note events to a MIDI 2.0 port") {
	const auto on = route({note_dialects::midi2}, make_note(events::type::note_on, 0, 2, 60, 1.0));
	REQUIRE(on);
	const auto& m = std::get<events::midi2>(*on);
	CHECK(m.header.event_type == events::type::midi2);
	CHECK(m.data[0] == ((0x4u << 28) | (0x92u << 16) | (60u << 8)));
	CHECK(m.data[1] == (0xFFFFu << 16));
	// MIDI 1.0 goes in a wrapper.
	const auto wrapped = route({note_dialects::midi2}, make_midi(0, 0xB1, 7, 100));
	REQUIRE(wrapped);
	CHECK(std::get<events::midi2>(*wrapped).data[0] == ((0x2u << 28) | (0xB1u << 16) | (7u << 8) | 100u));
	// Except for system messages, which can't be.
	CHECK(!route({note_dialects::midi2}, make_midi(0, 0xF8, 0, 0)));
}

TEST_CASE("note routing: MIDI to a port which only supports note events") {
	const auto on = route({note_dialects::clap}, make_midi(0, 0x92, 60, 127));
	REQUIRE(on);
	const auto& n = std::get<events::note>(*on);
	CHECK(n.header.event_type == events::type::note_on);
	CHECK(n.header.time == 7);
	CHECK(n.note_id == -1);
	CHECK(n.channel == 2);
	CHECK(n.key == 60);
	CHECK(n.velocity == doctest::Approx(1.0));
	const auto zero = std::get<events::note>(*route({note_dialects::clap}, make_midi(0, 0x92, 60, 0)));
	CHECK(zero.header.event_type == events::type::note_off);
	const auto off = std::get<events::note>(*route({note_dialects::clap}, make_midi(0, 0x82, 60, 127)));
	CHECK(off.header.event_type == events::type::note_off);
	CHECK(off.velocity == doctest::Approx(1.0));
	const auto pressure = route({note_dialects::clap}, make_midi(0, 0xA2, 60, 127));
	REQUIRE(pressure);
	CHECK(std::get<events::note_expression>(*pressure).id == events::note_expression_id::pressure);
	CHECK(std::get<events::note_expression>(*pressure).value == doctest::Approx(1.0));
	// Controllers, sysex and the like can't be.
	CHECK(!route({note_dialects::clap}, make_midi(0, 0xB0, 1, 1)));
	events::midi_sysex sysex{};
	sysex.header.event_type = events::type::midi_sysex;
	CHECK(!route({note_dialects::clap}, sysex));
	CHECK(route({note_dialects::midi}, sysex));
	CHECK(route({note_dialects::midi_mpe}, sysex));
}

TEST_CASE("note routing: MIDI 2.0 to a port which doesn't support it") {
	events::midi2 wrapped{};
	wrapped.header.event_type = events::type::midi2;
	wrapped.data[0]           = (0x2u << 28) | (0x90u << 16) | (60u << 8) | 127u;
	const auto midi = route({note_dialects::midi}, wrapped);
	REQUIRE(midi);
	CHECK(std::get<events::midi>(*midi).data[0] == 0x90);
	CHECK(std::get<events::midi>(*midi).data[2] == 127);
	// And on to note events, if that's what the port wants.
	CHECK(std::holds_alternative<events::note>(*route({note_dialects::clap}, wrapped)));
	// A MIDI 2.0 channel voice message goes to a port which only takes note events as a note event, at its full
	// resolution, and to one which takes MIDI 1.0 as that, at MIDI 1.0's.
	const auto native = [](uint32_t status, uint32_t index, uint32_t value) {
		events::midi2 e{};
		e.header.event_type = events::type::midi2;
		e.header.time       = 7;
		e.data[0]           = (0x4u << 28) | (status << 16) | (index << 8);
		e.data[1]           = value;
		return e;
	};
	CHECK(route({note_dialects::midi2}, native(0x90, 60, 0xFFFFu << 16)));
	const auto note = route({note_dialects::clap}, native(0x93, 60, 0x8000u << 16));
	REQUIRE(note);
	const auto& n = std::get<events::note>(*note);
	CHECK(n.header.event_type == events::type::note_on);
	CHECK(n.header.time == 7);
	CHECK(n.channel == 3);
	CHECK(n.key == 60);
	CHECK(n.velocity == doctest::Approx(double(0x8000) / 65535.0));
	// (A MIDI 2.0 note on with no velocity is still a note on.)
	CHECK(std::get<events::note>(*route({note_dialects::clap}, native(0x90, 60, 0))).header.event_type == events::type::note_on);
	CHECK(std::get<events::note>(*route({note_dialects::clap}, native(0x80, 60, 0))).header.event_type == events::type::note_off);
	CHECK(std::get<events::note_expression>(*route({note_dialects::clap}, native(0xA0, 60, 0xFFFFFFFFu))).value == doctest::Approx(1.0));
	// A port which takes note events and MIDI 1.0 gets the notes as note events, and the rest as MIDI 1.0.
	CHECK(std::holds_alternative<events::note>(*route({note_dialects::clap | note_dialects::midi}, native(0x90, 60, 0xFFFFu << 16))));
	CHECK(std::holds_alternative<events::midi>(*route({note_dialects::clap | note_dialects::midi}, native(0xB0, 7, 0x80000000u))));
	// Something which isn't a note can't go to a port which only takes note events.
	CHECK(!route({note_dialects::clap}, native(0xB0, 7, 0x80000000u)));
	const auto midi1 = [&](uint32_t status, uint32_t index, uint32_t value) -> std::optional<events::midi> {
		const auto routed = route({note_dialects::midi}, native(status, index, value));
		if (!routed) { return std::nullopt; }
		return std::get<events::midi>(*routed);
	};
	const auto on = midi1(0x91, 60, 0xFFFFu << 16);
	REQUIRE(on);
	CHECK(on->header.time == 7);
	CHECK(on->data[0] == 0x91);
	CHECK(on->data[1] == 60);
	CHECK(on->data[2] == 127);
	CHECK(midi1(0x90, 60, 0)->data[2] == 1);              // A MIDI 1.0 note on with no velocity would be a note off.
	CHECK(midi1(0x80, 60, 0x8000u << 16)->data[2] == 64);
	CHECK(midi1(0xA0, 60, 0xFFFFFFFFu)->data[2] == 127);
	const auto cc = midi1(0xB2, 7, 0x80000000u);
	CHECK(cc->data[0] == 0xB2);
	CHECK(cc->data[1] == 7);
	CHECK(cc->data[2] == 64);
	CHECK(midi1(0xC0, 0, 5u << 24)->data[1] == 5);        // The program.
	CHECK(midi1(0xD0, 0, 0xFFFFFFFFu)->data[1] == 127);
	const auto bend = midi1(0xE0, 0, 0x80000000u);        // The middle.
	CHECK(bend->data[1] == 0x00);
	CHECK(bend->data[2] == 0x40);
	// Registered and assignable controllers, and per-note messages, have no MIDI 1.0 equivalent in one message.
	CHECK(!midi1(0x20, 0, 0));
	CHECK(!midi1(0x60, 60, 0));
	// Nor does a MIDI 2.0 message of another type (a utility message, say.)
	events::midi2 utility{};
	utility.header.event_type = events::type::midi2;
	CHECK(!route({note_dialects::midi}, utility));
	CHECK(!route({note_dialects::clap}, utility));
}

TEST_CASE("note routing: channels and keys which a plugin couldn't make sense of") {
	// Note events whose channel or key isn't one CLAP allows (0..15, 0..127, or -1 for any) are dropped.
	CHECK(!route({note_dialects::clap}, make_note(events::type::note_on, 0, 16, 60, 1.0)));
	CHECK(!route({note_dialects::clap}, make_note(events::type::note_on, 0, 0, 128, 1.0)));
	CHECK(!route({note_dialects::clap}, make_note(events::type::note_off, 0, -2, 60, 0.0)));
	CHECK(!route({note_dialects::clap}, make_note(events::type::note_off, 0, 0, 300, 0.0)));
	// A note on has to say exactly which note it is.
	CHECK(!route({note_dialects::clap}, make_note(events::type::note_on, 0, -1, 60, 1.0)));
	CHECK(!route({note_dialects::clap}, make_note(events::type::note_on, 0, 0, -1, 1.0)));
	CHECK(route({note_dialects::clap}, make_note(events::type::note_on, 0, 15, 127, 1.0)));
	// The others can be for any channel or key.
	CHECK(route({note_dialects::clap}, make_note(events::type::note_off, 0, -1, -1, 0.0)));
	// The same goes for note expressions, whose value has to be a number too.
	events::note_expression ne{};
	ne.header.event_type = events::type::note_expression;
	ne.id                = events::note_expression_id::pressure;
	ne.port_index        = 0;
	ne.channel           = -1;
	ne.key               = -1;
	ne.value             = 0.5;
	CHECK(route({note_dialects::clap}, ne));
	ne.key = 128;
	CHECK(!route({note_dialects::clap}, ne));
	ne.key     = 60;
	ne.channel = 16;
	CHECK(!route({note_dialects::clap}, ne));
	ne.channel = 0;
	ne.value   = std::nan("");
	CHECK(!route({note_dialects::clap}, ne));
}

TEST_CASE("is_valid_utf8") {
	using scuff::util::is_valid_utf8;
	CHECK(is_valid_utf8(""));
	CHECK(is_valid_utf8("plain"));
	CHECK(is_valid_utf8("caf\xC3\xA9"));               // é
	CHECK(is_valid_utf8("\xE2\x82\xAC"));              // €
	CHECK(is_valid_utf8("\xF0\x9F\x8E\xB5"));          // A four-byte character.
	CHECK(!is_valid_utf8("b\xFF.clap"));                // A byte which is never UTF-8.
	CHECK(!is_valid_utf8("caf\xE9"));                  // Latin-1.
	CHECK(!is_valid_utf8("\xC3"));                     // Cut short.
	CHECK(!is_valid_utf8("\x80"));                     // A continuation byte on its own.
	CHECK(!is_valid_utf8("\xC0\xAF"));                 // Overlong.
	CHECK(!is_valid_utf8("\xE0\x80\xAF"));             // Overlong.
	CHECK(!is_valid_utf8("\xED\xA0\x80"));             // A surrogate.
	CHECK(!is_valid_utf8("\xF4\x90\x80\x80"));         // Past U+10FFFF.
}

TEST_CASE("vst3 notes: the index of the notes the host knows of, by ID") {
	using vst3::note_index;
	using vst3::active_note;
	using vst3::FIRST_HOST_NOTE_ID;
	auto index = std::make_unique<note_index>();
	const auto note = [](int32_t id) { return active_note{0, 0, 60, id, -1}; };
	index->add(note(FIRST_HOST_NOTE_ID));
	index->add(note(FIRST_HOST_NOTE_ID + 1));
	REQUIRE(index->find(FIRST_HOST_NOTE_ID));
	CHECK(index->find(FIRST_HOST_NOTE_ID)->note_id == FIRST_HOST_NOTE_ID);
	CHECK(!index->find(FIRST_HOST_NOTE_ID + 2));
	CHECK(!index->find(0)); // An empty slot isn't a note.
	CHECK(index->complete());
	// A note which is forgotten is taken out.
	index->remove(FIRST_HOST_NOTE_ID);
	CHECK(!index->find(FIRST_HOST_NOTE_ID));
	// Its slot is free for a note thousands of IDs later.
	index->add(note(FIRST_HOST_NOTE_ID + int32_t(note_index::SLOTS)));
	CHECK(index->complete());
	// But a note which wants the slot of one which is still known of takes it, and the index can't be relied on any more.
	index->add(note(FIRST_HOST_NOTE_ID + 1 + int32_t(note_index::SLOTS)));
	CHECK(!index->complete());
	CHECK(!index->find(FIRST_HOST_NOTE_ID + 1));
	index->clear();
	CHECK(index->complete());
	CHECK(!index->find(FIRST_HOST_NOTE_ID + 1 + int32_t(note_index::SLOTS)));
}

TEST_CASE("vst3 parameters: a stepped parameter's normalized value is the step VST3 makes of it") {
	scuff::param_info stepped{};
	stepped.step_count = 3;
	// Each step has an equal share of 0..1 (ToDiscrete in the VST3 SDK.)
	CHECK(vst3::from_normalized(stepped, 0.0) == 0.0);
	CHECK(vst3::from_normalized(stepped, 0.24) == 0.0);
	CHECK(vst3::from_normalized(stepped, 0.25) == 1.0);
	CHECK(vst3::from_normalized(stepped, 0.5) == 2.0);
	CHECK(vst3::from_normalized(stepped, 0.99) == 3.0);
	CHECK(vst3::from_normalized(stepped, 1.0) == 3.0);
	// Nonsense is the first step.
	CHECK(vst3::from_normalized(stepped, std::nan("")) == 0.0);
	// A step goes to the plugin as step / step_count, and comes back as the same step.
	for (uint32_t steps : {1u, 2u, 3u, 7u, 1000u}) {
		stepped.step_count = steps;
		for (uint32_t step = 0; step <= steps; step++) {
			CHECK(vst3::from_normalized(stepped, vst3::to_normalized(stepped, double(step))) == double(step));
		}
	}
	scuff::param_info continuous{};
	CHECK(vst3::from_normalized(continuous, 0.3) == doctest::Approx(0.3));
}

// This needs a specific commercial plugin to be installed in a specific place. It does nothing if it isn't there.
// (Don't look for the plugin in a doctest::skip decorator. Those are evaluated before main, whenever the sandbox starts,
// not just when the tests are run, and nothing could catch an exception.)
TEST_CASE("com.FabFilter.preset-discovery.Saturn.2") {
	const auto plugfile_path = std::filesystem::path{"C:\\Program Files\\Common Files\\CLAP\\FabFilter Saturn 2.clap"};
	std::error_code ec;
	if (!std::filesystem::exists(plugfile_path, ec)) {
		MESSAGE("The plugin isn't installed, so this wasn't tested.");
		return;
	}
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

// The program's entry point (main, or WinMain on Windows) is in the os-*.cpp file for each platform. It calls
// scuff::sbox::main::go.

