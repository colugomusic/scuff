#pragma once

#include "clap.hpp"
#include "common-shm.hpp"
#include "data.hpp"
#include <fulog.hpp>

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
		copy_data_from_output(ez::audio, app.audio_model->devices.at(conn.other_device).service->shm, conn.other_port_index, dev.service->shm, conn.this_port_index);
	}
}

static
auto transfer_input_events_from_main(ez::audio_t, const sbox::app& app, const sbox::device& dev) -> void {
	scuff::event event;
	auto& events_in = dev.service->shm.data->events_in;
	while (dev.service->input_events_from_main.try_dequeue(event)) {
		if (events_in.size() == events_in.max_size()) {
			fu::debug_log("ERROR: Dropping input events because the input event queue is full. This is a bug!");
			break;
		}
		dev.service->shm.data->events_in.push_back(event);
	}
}

static
auto do_processing(ez::audio_t, const sbox::app& app, const sbox::device& dev) -> void {
	transfer_input_events_from_main(ez::audio, app, dev);
	switch (dev.type) {
		case plugin_type::clap: {
			scuff::sbox::clap::process(ez::audio, app, dev);
			break;
		}
		case plugin_type::vst3: {
			// Not implemented yet.
			break;
		}
	}
	// The device has used what was in its input buffers. If they weren't cleared, then a buffer which nothing is writing
	// to any more (because the connection to it was removed) would play the last thing that was written to it forever.
	for (const auto buffer : shm::audio_in(dev.service->shm)) {
		std::fill(buffer.begin(), buffer.end(), 0.0f);
	}
	copy_data_from_connected_outputs(ez::audio, app, dev);
}

static
auto do_processing(ez::audio_t, sbox::app* app, uint64_t epoch) -> void {
	// The cycle starts (the counter goes odd) before the model is read, so anything which publishes a new
	// model and then sees an even counter knows that this cycle, and every later one, will see the new model.
	app->audio_cycle.fetch_add(1, std::memory_order_seq_cst);
	app->audio_model = app->model.read(ez::audio);
	for (const auto dev_id : app->audio_model->device_processing_order) {
		const auto dev = app->audio_model->devices.at(dev_id);
		do_processing(ez::audio, *app, dev);
	}
	app->audio_model = {};
	app->audio_cycle.fetch_add(1, std::memory_order_seq_cst);
	// Always report completion for the epoch, otherwise the client would wait for us until it times out.
	signaling::notify_sandbox_done(app->group_signaler, app->sandbox_signaler, epoch);
}

static
auto thread_proc(scuff::stop_token stop_token, ez::audio_t, sbox::app* app) -> void {
	try {
		fu::debug_log("INFO: Audio thread has started.");
		for (;;) {
			if (stop_token.stop_requested()) {
				fu::debug_log("INFO: Audio thread is stopping because it was requested to.");
				signaling::notify_sandbox_stopped(app->group_signaler, app->sandbox_signaler);
				return;
			}
			uint64_t epoch = 0;
			auto result = signaling::wait_for_work_begin(app->sandbox_signaler, stop_token, &epoch);
			if (result == signaling::sandbox_wait_result::signaled) {
				do_processing(ez::audio, app, epoch);
				continue;
			}
			if (result == signaling::sandbox_wait_result::stop_requested) {
				fu::debug_log("INFO: Audio thread is stopping because it was requested to.");
				signaling::notify_sandbox_stopped(app->group_signaler, app->sandbox_signaler);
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
	}
}

static
auto start_audio(ez::main_t, sbox::app* app) -> void {
	fu::debug_log("INFO: start_audio()");
	if (app->audio_thread.joinable()) {
		return;
	}
	app->audio_thread = scuff::jthread{thread_proc, ez::audio, app};
	scuff::os::set_realtime_priority(&app->audio_thread);
}

static
auto stop_audio(ez::main_t, sbox::app* app) -> void {
	fu::debug_log("INFO: stop_audio()");
	if (app->audio_thread.joinable()) {
		app->audio_thread.request_stop();
		signaling::unblock_self(app->sandbox_signaler);
		app->audio_thread.join();
	}
}

} // scuff::sbox
