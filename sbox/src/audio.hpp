#pragma once

#include "common-shm.hpp"
#include "data.hpp"
#include "device.hpp"
#include "op.hpp"
#include <fulog.hpp>
#include <array>
#include <chrono>
#include <cstdlib>
#include <format>
#include <thread>

namespace scuff::sbox {

static
auto copy_data_from_output(ez::audio_t, const shm::device& dest, size_t dest_port_index, const shm::device& source, size_t src_port_index) -> void {
	// Ports are checked when a connection is made but devices can change their ports at any time.
	const auto out_view = shm::audio_out(source);
	const auto in_view  = shm::audio_in(dest);
	if (src_port_index >= out_view.size() || dest_port_index >= in_view.size()) {
		return;
	}
	const auto output_buffer = out_view[src_port_index];
	const auto input_buffer  = in_view[dest_port_index];
	std::copy_n(output_buffer.begin(), std::min(output_buffer.size(), input_buffer.size()), input_buffer.begin());
}

static
auto copy_data_from_connected_outputs(ez::audio_t, const sbox::app& app, const sbox::device& dev) -> void {
	for (const auto& conn : dev.output_conns) {
		// The other device should be in the same model, but a missing one mustn't stop this device's other connections.
		if (const auto other = app.audio_model->devices.find(conn.other_device)) {
			copy_data_from_output(ez::audio, other->service->shm, conn.other_port_index, dev.service->shm, conn.this_port_index);
		}
	}
}

static
// The events which arrived by message were sent before the ones which the client wrote to the shared memory for this
// cycle, so they go first. They're late, so they happen at the start of the cycle. (The events are sorted by time
// before the plugin sees them, and the sort keeps events with the same time in order.)
auto transfer_input_events_from_main(ez::audio_t, const sbox::app& app, const sbox::device& dev) -> void {
	auto& from_main = dev.service->input_events_from_main;
	if (!from_main.peek()) {
		return;
	}
	auto& events_in = dev.service->shm.data->events_in;
	bc::static_vector<scuff::event, EVENT_PORT_SIZE> direct;
	events_in.read_into(&direct);
	events_in.clear();
	scuff::event event;
	while (events_in.size() + direct.size() < events_in.max_size() && from_main.try_dequeue(event)) {
		std::visit([](auto& e) { e.header.time = 0; }, event);
		std::ignore = events_in.push_back(event);
	}
	for (const auto& e : direct) {
		std::ignore = events_in.push_back(e);
	}
}

static
auto do_processing(ez::audio_t, const sbox::app& app, const sbox::device& dev) -> void {
	transfer_input_events_from_main(ez::audio, app, dev);
	op::process(ez::audio, app, dev);
	// The device has used what was in its input buffers. If they weren't cleared, then a buffer which nothing is writing
	// to any more (because the connection to it was removed) would play the last thing that was written to it forever.
	for (const auto buffer : shm::audio_in(dev.service->shm)) {
		std::fill(buffer.begin(), buffer.end(), 0.0f);
	}
	copy_data_from_connected_outputs(ez::audio, app, dev);
}

// Reported through the device's message queue, which doesn't allocate. Only the first error of each device is
// reported, because a device which throws once will probably throw on every cycle.
static
auto report_device_processing_error(ez::audio_t, const sbox::app& app, const sbox::device& dev, const char* what) -> void {
	if (dev.service->audio_error_reported.exchange(true)) {
		return;
	}
	std::array<char, 256> text;
	const auto end = std::format_to_n(text.data(), text.size() - 1, "Device '{}' failed while processing, so its output is silent: {}", dev.id.value, what).out;
	*end = '\0';
	sbox::log(ez::safe, &app, dev.service.get(), log_severity::error, text.data());
}

// Whatever goes wrong with one device is that device's problem. The others in the sandbox carry on.
static
auto do_processing_guarded(ez::audio_t, const sbox::app& app, const sbox::device& dev) -> void {
	try                               { do_processing(ez::audio, app, dev); return; }
	catch (const std::exception& err) { report_device_processing_error(ez::audio, app, dev, err.what()); }
	catch (...)                       { report_device_processing_error(ez::audio, app, dev, "unknown error"); }
	// Whatever it was in the middle of, it doesn't get to play (or replay) any of it.
	try {
		zero_outputs(ez::audio, dev.service->shm);
		for (const auto buffer : shm::audio_in(dev.service->shm)) {
			std::fill(buffer.begin(), buffer.end(), 0.0f);
		}
		dev.service->shm.data->events_in.clear();
	}
	catch (...) {}
}

static
auto do_processing(ez::audio_t, sbox::app* app, uint64_t epoch) -> void {
	// The cycle starts (the counter goes odd) before the model is read, so anything which publishes a new
	// model and then sees an even counter knows that this cycle, and every later one, will see the new model.
	// The cycle ends (the counter goes even) even if something throws, otherwise the main thread would think the
	// audio thread was stuck in the cycle.
	struct cycle_guard {
		sbox::app* app;
		explicit cycle_guard(sbox::app* app) : app{app} { app->audio_cycle.fetch_add(1, std::memory_order_seq_cst); }
		~cycle_guard() { app->audio_model = {}; app->audio_cycle.fetch_add(1, std::memory_order_seq_cst); }
	};
	{
		const auto guard = cycle_guard{app};
		app->audio_epoch.store(epoch, std::memory_order_relaxed);
		app->audio_model = app->model.read(ez::audio);
		for (const auto dev_id : app->audio_model->device_processing_order) {
			// (A pointer into the model is fine: app->audio_model keeps this version alive until the cycle ends.)
			if (const auto dev = app->audio_model->devices.find(dev_id)) {
				do_processing_guarded(ez::audio, *app, *dev);
			}
		}
	}
	// Always report completion for the epoch, otherwise the client would wait for us until it times out.
	signaling::notify_sandbox_done(app->group_signaler, app->sandbox_signaler, epoch);
}

static
// The main thread may have asked for inactive devices to stop processing.
auto do_requested_stop_processing(ez::audio_t, sbox::app* app) -> void {
	const auto requests = app->stop_processing_requests.load(std::memory_order_acquire);
	if (app->stop_processing_done.load(std::memory_order_acquire) == requests) {
		return;
	}
	op::stop_processing_inactive(ez::audio, *app);
	app->stop_processing_done.store(requests, std::memory_order_release);
}

static
auto on_audio_thread_stopping(ez::audio_t, sbox::app* app) -> void {
	// stop_processing has to be called on the audio thread, so this is the last chance to do it.
	op::stop_processing_all(ez::audio, *app);
	app->audio_thread_id = std::thread::id{};
	signaling::notify_sandbox_stopped(app->group_signaler, app->sandbox_signaler);
}

static
auto thread_proc(scuff::stop_token stop_token, ez::audio_t, sbox::app* app) -> void {
	struct finished_guard {
		sbox::app* app;
		~finished_guard() { app->audio_thread_finished.store(true, std::memory_order_release); }
	} const finished{app};
	app->audio_thread_id = std::this_thread::get_id();
	try {
		fu::debug_log("INFO: Audio thread has started.");
		for (;;) {
			if (stop_token.stop_requested()) {
				fu::debug_log("INFO: Audio thread is stopping because it was requested to.");
				on_audio_thread_stopping(ez::audio, app);
				return;
			}
			uint64_t epoch = 0;
			const auto interrupted = [app] {
				return app->stop_processing_done.load(std::memory_order_acquire) != app->stop_processing_requests.load(std::memory_order_acquire);
			};
			auto result = signaling::wait_for_work_begin(app->sandbox_signaler, stop_token, &epoch, interrupted);
			if (result == signaling::sandbox_wait_result::signaled) {
				do_processing(ez::audio, app, epoch);
				// The wake-up which asked for this might have been taken by the cycle.
				do_requested_stop_processing(ez::audio, app);
				continue;
			}
			if (result == signaling::sandbox_wait_result::interrupted) {
				do_requested_stop_processing(ez::audio, app);
				continue;
			}
			if (result == signaling::sandbox_wait_result::stop_requested) {
				fu::debug_log("INFO: Audio thread is stopping because it was requested to.");
				on_audio_thread_stopping(ez::audio, app);
				return;
			}
			throw std::runtime_error("Unexpected sandbox_wait_result");
		}
	}
	catch (const std::exception& err) {
		fu::log(std::format("ERROR: Audio thread is stopping because there was a fatal error: {}", err.what()));
		fu::debug_log("msg out -> report_error");
		app->msgs_out.lock()->push_back(msg::out::report_error{err.what()});
		app->schedule_terminate = true;
		// Don't leave the client waiting for a cycle which is never going to be processed.
		try { on_audio_thread_stopping(ez::audio, app); } catch (...) {}
	}
}

// How long one audio buffer lasts: the group's vector size (in the group's shared memory) at the sample rate which the
// sandbox was activated with. Zero if it can't be worked out.
[[nodiscard]] static
auto get_audio_period(const sbox::app& app, double sr) -> std::chrono::nanoseconds {
	const auto config = get_audio_config(app);
	if (!(sr > 0.0) || config.vector_size <= 0) {
		return {};
	}
	return std::chrono::nanoseconds{static_cast<int64_t>(1e9 * config.vector_size / sr)};
}

// Starts the audio thread (if it isn't running yet), and gives it a realtime priority which suits the sample rate
// it's being activated with. (A sandbox which is activated again at a different rate gets the new period.)
static
auto start_audio(ez::main_t, sbox::app* app, double sr) -> void {
	fu::debug_log("INFO: start_audio()");
	if (!app->audio_thread.joinable()) {
		app->audio_thread_finished = false;
		app->audio_thread = scuff::jthread{thread_proc, ez::audio, app};
	}
	if (!scuff::os::set_realtime_priority(&app->audio_thread, get_audio_period(*app, sr))) {
		fu::log("WARNING: Couldn't give the audio thread a realtime priority.");
	}
}

// Stops the audio thread, waiting for at most AUDIO_STOP_TIMEOUT_MS. If it doesn't stop in time, a plugin is stuck in
// its process function (or the thread is stuck some other way.) The thread can't be stopped from outside, and this
// thread can't carry on as if it had stopped (the plugins it's using would be destroyed under it), so the process
// exits, without running any destructors. The client sees the process stop, and reports a crash.
static
auto stop_audio(ez::main_t, sbox::app* app) -> void {
	fu::debug_log("INFO: stop_audio()");
	if (!app->audio_thread.joinable()) {
		return;
	}
	app->audio_thread.request_stop();
	signaling::unblock_self(app->sandbox_signaler);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{AUDIO_STOP_TIMEOUT_MS};
	while (!app->audio_thread_finished.load(std::memory_order_acquire)) {
		if (std::chrono::steady_clock::now() > deadline) {
			fu::log(std::format("ERROR: The audio thread didn't stop within {} ms (a plugin is probably stuck in its process function.) Exiting.", AUDIO_STOP_TIMEOUT_MS));
			std::_Exit(EXIT_FAILURE);
		}
		std::this_thread::sleep_for(std::chrono::milliseconds{1});
	}
	app->audio_thread.join();
}

} // scuff::sbox
