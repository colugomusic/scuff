#include "client.hpp"
#include "common-os.hpp"
#include "common-signaling.hpp"
#include "common-types.hpp"
#include "common-visit.hpp"
#include "managed.hpp"
#include "scan.hpp"
#include <charconv>
#include <clap/plugin-features.h>
#include <cmath>
#include <format>
#include <optional>
#include <fulog.hpp>
#include <mutex>
#include <tuple>
#include <readerwriterqueue.h>
#include <source_location>
#include <string>
#include <variant>

#define SCUFF_EXCEPTION_WRAPPER \
	catch (const std::exception& err) { throw scuff::runtime_error(std::source_location::current().function_name(), err.what()); } \
	catch (...)                       { throw scuff::runtime_error(std::source_location::current().function_name(), "Unknown error"); }

namespace bip = boost::interprocess;
namespace fs  = std::filesystem;

namespace scuff::impl {

using poll_t = ez::nort_t;
static constexpr auto poll = poll_t{};

[[nodiscard]] static
auto make_sbox_exe_args(std::string_view pid, std::string_view group_id, std::string_view sandbox_id, const os::window_id& parent_window) -> std::vector<std::string> {
	std::vector<std::string> args;
	args.push_back("--pid");
	args.push_back(std::string{pid});
	args.push_back("--group");
	args.push_back(std::string{group_id});
	args.push_back("--sandbox");
	args.push_back(std::string{sandbox_id});
	args.push_back("--owner-window");
	args.push_back(std::to_string(parent_window.window));
	args.push_back("--owner-process");
	args.push_back(std::to_string(parent_window.process));
	return args;
}

[[nodiscard]] static
auto confirmed_active(const sandbox& sbox) -> bool {
	return sbox.flags.value & sandbox_flags::confirmed_active;
}

[[nodiscard]] static
auto launched(const sandbox& sbox) -> bool {
	return sbox.flags.value & sandbox_flags::launched;
}

[[nodiscard]] static
auto is_processing(const sandbox& sbox) -> bool {
	return launched(sbox) && confirmed_active(sbox) && sbox.service->is_alive();
}

[[nodiscard]] static
// The client may only touch a device's shared buffers while its sandbox's audio thread isn't using them, i.e.
// when the sandbox is processing and has finished the last cycle it was given. (A sandbox which is late is still
// in that cycle.)
auto can_write_to_sandbox(ez::audio_t, const sandbox& sbox) -> bool {
	if (!is_processing(sbox)) {
		return false;
	}
	const auto sbox_signaler = signaling::clientside_sandbox{&sbox.service->shm.signaling, &sbox.service->shm.data->signaling};
	return signaling::is_idle(sbox_signaler);
}

[[nodiscard]] static
// True if the sandbox was given this cycle and has finished it. Only then can the client read what it left in its
// devices' shared buffers. (Until it is signaled again, which only the audio thread does, it doesn't touch them.)
auto took_part(ez::audio_t, const sandbox& sbox, uint64_t epoch) -> bool {
	if (epoch == 0 || !is_processing(sbox)) {
		return false;
	}
	const auto sbox_signaler = signaling::clientside_sandbox{&sbox.service->shm.signaling, &sbox.service->shm.data->signaling};
	return sbox_signaler.shm->work_epoch.load(std::memory_order_acquire) == epoch && signaling::is_done(sbox_signaler, epoch);
}

// What happened in a cycle.
struct cycle_result {
	uint64_t epoch = 0;    // Zero if no sandbox was signaled.
	bool complete  = true; // False if a sandbox which should have taken part didn't finish in time (or at all.)
};

[[nodiscard]] static
// The sandbox of a device, if the device is in the group. The audio thread of a group only touches its own devices.
// (Another group's sandboxes may be signaled by another thread, and their epochs are counted separately, so neither
// can_write_to_sandbox nor took_part would mean anything for them.)
auto find_sandbox_in_group(const scuff::model& m, const scuff::group& group, const scuff::device& dev) -> const scuff::sandbox* {
	const auto sbox = m.sandboxes.find(dev.sbox);
	if (!sbox || sbox->group != group.id) {
		return nullptr;
	}
	return sbox;
}

// An input port with a connection takes its audio from the connection, whether the connection is processed by the
// sandbox (both devices in it) or by us (devices in different sandboxes.)
[[nodiscard]] static
auto is_connected_input(ez::audio_t, const scuff::group& group, const scuff::sandbox& sbox, id::device dev_id, size_t port) -> bool {
	const auto is_it = [dev_id, port](const connection& conn) { return conn.in_dev_id == dev_id && conn.in_port == port; };
	return std::ranges::any_of(sbox.conns, is_it) || std::ranges::any_of(group.cross_sbox_conns, is_it);
}

static
auto write_audio_input(ez::audio_t, const scuff::model& m, const scuff::group& group, const scuff::audio_input& input) -> void {
	if (const auto dev = m.devices.find(input.dev_id)) {
		const auto sbox = find_sandbox_in_group(m, group, *dev);
		if (!sbox || !can_write_to_sandbox(ez::audio, *sbox)) {
			return;
		}
		if (is_connected_input(ez::audio, group, *sbox, dev->id, input.port_index)) {
			return;
		}
		if (has_remote(*dev) && dev->service->shm.data) {
			const auto audio_in = shm::audio_in(dev->service->shm);
			if (input.port_index < audio_in.size() && input.write_to) {
				input.write_to(audio_in[input.port_index].data());
			}
		}
	}
}

static
auto write_audio_inputs(ez::audio_t, const scuff::model& m, const scuff::group& group, const scuff::audio_inputs& inputs) -> void {
	for (const auto& input : inputs) {
		write_audio_input(ez::audio, m, group, input);
	}
}

// Where an input event for a device can go, right now.
enum class event_route {
	drop,     // The remote device doesn't exist (yet), or it isn't in this group.
	direct,   // Straight into the device's shared memory.
	backlog,  // The sandbox is running audio but can't take it yet. Kept by the audio thread (see event_backlog.)
	deferred, // The sandbox isn't running audio. Sent by the poll thread, which gets it to the sandbox another way.
};

// The devices which have an event waiting in the backlog. A newer event for one of them has to wait behind it.
struct backlogged_devices {
	static constexpr size_t MAX = 64;
	bc::static_vector<id::device, MAX> ids;
	bool overflowed = false; // Too many to keep track of, so every device counts.
	[[nodiscard]] auto contains(id::device id) const -> bool {
		return overflowed || std::find(ids.begin(), ids.end(), id) != ids.end();
	}
	auto add(id::device id) -> void {
		if (contains(id)) { return; }
		if (ids.size() == ids.capacity()) { overflowed = true; return; }
		ids.push_back(id);
	}
};

[[nodiscard]] static
auto get_event_route(ez::audio_t, const scuff::model& m, const scuff::group& group, const scuff::input_event& event, const backlogged_devices& backlogged) -> event_route {
	const auto dev = m.devices.find(event.device_id);
	if (!dev || !has_remote(*dev) || !dev->service->shm.data) {
		return event_route::drop;
	}
	const auto sbox = find_sandbox_in_group(m, group, *dev);
	if (!sbox) {
		return event_route::drop;
	}
	if (!is_processing(*sbox)) {
		return event_route::deferred;
	}
	// Events which were deferred (when the sandbox wasn't processing yet) go by message, and may still be on their way:
	// waiting for the poll thread, or sent but not yet read by the sandbox. Anything written straight to the shared memory
	// now could get to the plugin before them (a note-off before its note-on), so it waits in the backlog until they've
	// arrived. (The sandbox gives events which came by message to the plugin ahead of those in the shared memory.)
	const auto& gs = *group.service;
	if (gs.deferred_enqueued != gs.deferred_taken.load(std::memory_order_acquire) ||
	    sbox->service->msg_events_sent.load(std::memory_order_acquire) != sbox->service->shm.data->msg_events_received.load(std::memory_order_acquire))
	{
		return event_route::backlog;
	}
	// The sandbox only reads these events in lock-step with the audio, so only write them when that's what it's doing,
	// and only between cycles. Otherwise the sandbox could be reading (or emptying) the buffer at the same time.
	if (backlogged.contains(event.device_id) || !can_write_to_sandbox(ez::audio, *sbox) || dev->service->shm.data->events_in.full()) {
		return event_route::backlog;
	}
	return event_route::direct;
}

// Returns false if the event has to wait in the backlog.
static
auto write_input_event(ez::audio_t, const scuff::model& m, const scuff::group& group, const scuff::input_event& event, const backlogged_devices& backlogged) -> bool {
	switch (get_event_route(ez::audio, m, group, event, backlogged)) {
		case event_route::drop: {
			return true;
		}
		case event_route::direct: {
			std::ignore = m.devices.at(event.device_id).service->shm.data->events_in.push_back(event.event);
			return true;
		}
		case event_route::deferred: {
			// If the queue is full then the event is dropped, which can only happen if nothing is taking them.
			if (group.service->deferred_events.try_enqueue(event)) {
				group.service->deferred_enqueued++;
			}
			return true;
		}
		case event_route::backlog: {
			return false;
		}
	}
	return true;
}

static
auto write_input_events(ez::audio_t, const scuff::model& m, const scuff::group& group, const scuff::input_events& input_events) -> void {
	auto& backlog = group.service->event_backlog;
	backlogged_devices backlogged;
	// The events are written before the cycle starts, so they're in the next one.
	const auto epoch = group.service->signaler.local->epoch + 1;
	// A transport event is remembered (by the poll thread) once it has been dealt with, so that it can be given to the
	// device again if its sandbox is restarted: as it went, in the cycle it went in. One which is held back hasn't gone
	// yet (it goes later, at time 0), and one which the full backlog drops never goes. (One which is dropped because the
	// device has no sandbox process at the moment is remembered: it's what the device has to be given when it has one.)
	const auto remember_transport = [&group, epoch](const scuff::input_event& event) {
		if (const auto t = std::get_if<scuff::events::transport>(&event.event)) {
			std::ignore = group.service->sent_transports.try_enqueue(sent_transport{event.device_id, *t, epoch, t->header.time});
		}
	};
	// The events which were held back from earlier cycles go first, in order.
	size_t kept = 0;
	for (size_t i = 0; i < backlog.size(); i++) {
		if (write_input_event(ez::audio, m, group, backlog[i], backlogged)) {
			remember_transport(backlog[i]);
			continue;
		}
		backlogged.add(backlog[i].device_id);
		backlog[kept++] = backlog[i];
	}
	backlog.erase(backlog.begin() + kept, backlog.end());
	if (!input_events.count || !input_events.pop) {
		return;
	}
	bc::static_vector<scuff::input_event, EVENT_PORT_SIZE> event_buffer;
	// Clamp before resizing. The buffer has a fixed capacity.
	const auto events_to_pop = std::min(size_t(EVENT_PORT_SIZE), size_t(input_events.count()));
	event_buffer.resize(events_to_pop);
	const auto events_popped = input_events.pop(events_to_pop, event_buffer.data());
	event_buffer.resize(std::min(events_popped, events_to_pop));
	for (auto event : event_buffer) {
		if (!scuff::is_valid(event.event)) {
			// Dropped. The sandbox couldn't do anything with it, whichever way it went (see push_event.)
			continue;
		}
		if (write_input_event(ez::audio, m, group, event, backlogged)) {
			remember_transport(event);
			continue;
		}
		backlogged.add(event.device_id);
		if (backlog.size() >= group_service::EVENT_BACKLOG_SIZE) {
			// Dropped. This can only happen if the sandbox has been falling behind for a long time.
			continue;
		}
		// It will be given to the plugin in a later cycle than the one it was timed for, so it happens at the start of
		// that one. (Which also keeps it ahead of the newer events in that cycle. The sandbox sorts them by time.)
		std::visit([](auto& e) { e.header.time = 0; }, event.event);
		backlog.push_back(event);
	}
}

static
auto process_inputs(ez::audio_t, const scuff::model& m, const scuff::group& group, const scuff::audio_inputs& audio_inputs, const scuff::input_events& input_events) -> void {
	write_audio_inputs(ez::audio, m, group, audio_inputs);
	write_input_events(ez::audio, m, group, input_events);
}

static
auto read_audio_output(ez::audio_t, const scuff::model& m, const scuff::group& group, const audio_output& output, const float* zeros, uint64_t epoch) -> void {
	if (const auto dev = m.devices.find(output.dev_id)) {
		const auto sbox = find_sandbox_in_group(m, group, *dev);
		// A sandbox which wasn't part of this cycle (e.g. its group isn't active) has nothing to read, and one which
		// is still busy with an earlier cycle might be writing to its buffers right now.
		if (sbox && took_part(ez::audio, *sbox, epoch) && has_remote(*dev) && dev->service->shm.data) {
			const auto audio_out = shm::audio_out(dev->service->shm);
			if (output.port_index < audio_out.size()) {
				output.read_from(audio_out[output.port_index].data());
				return;
			}
		}
	}
	// There is nothing to read (the device is gone, or its sandbox is, or it has no such port) so the host gets silence.
	output.read_from(zeros);
}

static
auto read_audio_outputs(ez::audio_t, const scuff::model& m, const scuff::group& group, const audio_outputs& outputs, uint64_t epoch) -> void {
	for (const auto& output : outputs) {
		if (output.read_from) {
			read_audio_output(ez::audio, m, group, output, group.service->zeros.data(), epoch);
		}
	}
}

static
auto read_zeros(ez::audio_t, const scuff::group& group, const audio_outputs& outputs) -> void {
	// This buffer is allocated when the group is created. It's never written to.
	const auto& zeros = group.service->zeros;
	for (const auto& output : outputs) {
		if (output.read_from) {
			output.read_from(zeros.data());
		}
	}
}

static
// The events which the plugins output. These are read even when the cycle as a whole failed (a sandbox was late)
// from every sandbox which did finish it, so they aren't lost. Events which a sandbox outputs while the client
// isn't looking (e.g. it was late) stay where they are until it next finishes a cycle.
auto read_output_events(ez::audio_t, const scuff::model& m, const scuff::group& group, const output_events& output_events, uint64_t epoch) -> void {
	// The ones from the sandboxes' main threads, which came in messages.
	scuff::output_event main_event;
	while (group.service->main_output_events.try_dequeue(main_event)) {
		if (output_events.push) {
			output_events.push(main_event);
		}
	}
	for (const auto sbox_id : group.sandboxes) {
		const auto sbox = m.sandboxes.find(sbox_id);
		if (!sbox || !took_part(ez::audio, *sbox, epoch)) {
			continue;
		}
		for (const auto dev_id : sbox->devices) {
			const auto dev = m.devices.find(dev_id);
			if (dev && has_remote(*dev) && dev->service->shm.data) {
				auto& buffer = dev->service->shm.data->events_out;
				// The sandbox is not trusted. The buffer clamps its idea of how many events there are, and events which
				// make no sense (an unknown kind of event, or a sysex event which is too big) are skipped.
				if (output_events.push) {
					for (size_t i = 0; i < buffer.size(); i++) {
						if (const auto event = buffer.get(i)) {
							output_events.push({dev_id, *event});
						}
					}
				}
				buffer.clear();
			}
		}
	}
}

static
auto process_cross_sbox_connections(ez::audio_t, const scuff::model& m, const scuff::group& group, uint64_t epoch) -> void {
	for (const auto& conn : group.cross_sbox_conns) {
		const auto dev_out = m.devices.find(conn.out_dev_id);
		const auto dev_in  = m.devices.find(conn.in_dev_id);
		if (!dev_out || !dev_in || !has_remote(*dev_out) || !has_remote(*dev_in) || !dev_out->service->shm.data || !dev_in->service->shm.data) {
			continue;
		}
		// The output has to have been produced in this cycle, and the input mustn't be in use.
		const auto sbox_out = m.sandboxes.find(dev_out->sbox);
		const auto sbox_in  = m.sandboxes.find(dev_in->sbox);
		if (!sbox_out || !sbox_in || !took_part(ez::audio, *sbox_out, epoch) || !can_write_to_sandbox(ez::audio, *sbox_in)) {
			continue;
		}
		const auto audio_out = shm::audio_out(dev_out->service->shm);
		const auto audio_in  = shm::audio_in(dev_in->service->shm);
		if (conn.out_port < audio_out.size() && conn.in_port < audio_in.size()) {
			const auto out_buf = audio_out[conn.out_port];
			const auto in_buf  = audio_in[conn.in_port];
			std::copy_n(out_buf.begin(), std::min(out_buf.size(), in_buf.size()), in_buf.begin());
		}
	}
}

static
auto process_outputs(ez::audio_t, const scuff::model& m, const scuff::group& group, const scuff::audio_outputs& audio_outputs, const scuff::output_events& output_events, cycle_result cycle) -> void {
	if (cycle.complete) {
		read_audio_outputs(ez::audio, m, group, audio_outputs, cycle.epoch);
		process_cross_sbox_connections(ez::audio, m, group, cycle.epoch);
	}
	else {
		read_zeros(ez::audio, group, audio_outputs);
	}
	read_output_events(ez::audio, m, group, output_events, cycle.epoch);
}

[[nodiscard]] static
// How long the audio thread is willing to wait for the sandboxes to finish a cycle.
auto get_cycle_timeout(const scuff::group& group) -> std::chrono::milliseconds {
	using namespace std::chrono_literals;
	if (group.render_mode == scuff::render_mode::offline) {
		// Offline rendering can legitimately take longer than the vector duration.
		return OFFLINE_CYCLE_TIMEOUT_MS * 1ms;
	}
	const auto vector_ms = group.sample_rate > 0.0 ? (1000.0 * group.config.vector_size / group.sample_rate) : 0.0;
	return std::max(MIN_CYCLE_TIMEOUT_MS * 1ms, std::chrono::milliseconds{static_cast<int64_t>(vector_ms * CYCLE_TIMEOUT_VECTORS)});
}

static
// Gets the group's sandboxes started on a cycle, without waiting for them. (See finish_sandbox_processing.)
auto begin_sandbox_processing(ez::audio_t, const ez::immutable<model>& audio, const scuff::group& group) -> void {
	const auto epoch = signaling::begin_cycle(group.service->signaler);
	group.service->last_epoch.store(epoch, std::memory_order_relaxed);
	auto all_signaled = true;
	auto any_signaled = false;
	// Only signal the sandboxes that are actually processing. A sandbox which is still busy
	// with an earlier cycle is not signaled again, we skip it and report the cycle as missed.
	for (const auto sandbox_id : group.sandboxes) {
		const auto sandbox = audio->sandboxes.find(sandbox_id);
		if (!sandbox) {
			continue;
		}
		if (launched(*sandbox) && confirmed_active(*sandbox) && !is_processing(*sandbox)) {
			// It should be taking part but its process has died, and the poll thread hasn't found out yet.
			// Whatever it left in its buffers is old.
			all_signaled = false;
			continue;
		}
		if (!is_processing(*sandbox)) {
			continue;
		}
		const auto sbox_signaler = signaling::clientside_sandbox{&sandbox->service->shm.signaling, &sandbox->service->shm.data->signaling};
		if (!signaling::is_idle(sbox_signaler)) {
			all_signaled = false;
			continue;
		}
		signaling::work_begin(sbox_signaler, epoch);
		any_signaled = true;
	}
	group.service->pending_cycle = {epoch, all_signaled, any_signaled, std::chrono::steady_clock::now() + get_cycle_timeout(group)};
}

[[nodiscard]] static
// Waits for the sandboxes to finish the cycle which begin_sandbox_processing started.
// If any sandbox did not finish processing its vector in time, the cycle isn't complete and the audio output of the
// group must not be used.
auto finish_sandbox_processing(ez::audio_t, const ez::immutable<model>& audio, const scuff::group& group) -> cycle_result {
	const auto [epoch, all_signaled, any_signaled, deadline] = group.service->pending_cycle;
	if (!any_signaled) {
		return {0, all_signaled};
	}
	// A sandbox is part of this cycle if we gave it this epoch. It stops being part of the cycle if its process dies.
	auto all_done = [&audio, &group, epoch = epoch] {
		for (const auto sandbox_id : group.sandboxes) {
			const auto sandbox = audio->sandboxes.find(sandbox_id);
			if (!sandbox || !launched(*sandbox)) {
				continue;
			}
			const auto sbox_signaler = signaling::clientside_sandbox{&sandbox->service->shm.signaling, &sandbox->service->shm.data->signaling};
			if (sbox_signaler.shm->work_epoch.load(std::memory_order_acquire) != epoch) {
				continue;
			}
			if (!signaling::is_done(sbox_signaler, epoch) && sandbox->service->is_alive()) {
				return false;
			}
		}
		return true;
	};
	const auto result = signaling::wait_for_cycle_done(group.service->signaler, deadline, all_done);
	if (result != signaling::client_wait_result::done) {
		return {epoch, false};
	}
	return {epoch, all_signaled};
}

[[nodiscard]] static
// A message from a sandbox process only counts if the process is still the one the sandbox has. (The sandbox may have
// been restarted since the poll thread took its copy of the model. The old process may still be saying things.)
auto is_current(const model& m, const sandbox& sbox) -> bool {
	const auto current = m.sandboxes.find(sbox.id);
	return current && current->service == sbox.service;
}

[[nodiscard]] static
// The same, for a device in the sandbox.
auto is_current(const model& m, const sandbox& sbox, id::device dev_id) -> bool {
	const auto dev = m.devices.find(dev_id);
	return dev && dev->sbox == sbox.id && is_current(m, sbox);
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::confirm_activated& msg) -> void {
	transact([sbox, activation = msg.activation](model&& m, effects&) {
		// Only a confirmation of the activation the sandbox was most recently told about counts. One which arrives
		// late, after the sandbox has been told to deactivate (and maybe activate again), is out of date. The sandbox
		// is about to deactivate, or hasn't got to the latest activation yet, and mustn't be signaled in the meantime.
		if (!is_current(m, sbox)) {
			return m;
		}
		const auto id      = sbox.id;
		const auto current = m.sandboxes.find(id);
		if (!current || current->activation == 0 || current->activation != activation) {
			return m;
		}
		m.sandboxes = m.sandboxes.update_if_exists(id, [](sandbox sbox) {
			sbox.flags.value |= sandbox_flags::confirmed_active;
			return sbox;
		});
		return m;
	});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::device_autosave& msg) -> void {
	return_bytes callback;
	transact([&msg, &callback, &sbox](model&& m, effects&) {
		// The device may have been erased already, in which case this autosave is just dropped. A sandbox can only save
		// the devices which are in it.
		callback = {};
		if (!is_current(m, sbox, {msg.dev_id})) {
			return m;
		}
		m.devices = m.devices.update_if_exists({msg.dev_id}, [&msg, &callback](device dev) {
			dev.last_saved_state = msg.bytes;
			callback             = dev.autosave_callback;
			return dev;
		});
		return m;
	});
	if (callback) {
		// Callbacks are always called by ui_update, not by the poll thread.
		ui::enqueue(ez::nort, sbox, [callback, bytes = msg.bytes](const group_ui&){ callback(bytes); });
	}
}

static
// Gives the result of a device creation to whoever asked for it. If nobody is waiting for it any more (the request timed
// out, and they were told so), the device still exists, and its creation is reported through on_device_late_create.
auto return_create_result(poll_t, const sandbox& sbox, size_t callback, create_device_result result) -> void {
	if (call(sbox.service->return_buffers.device_create_results, callback, result)) {
		return;
	}
	ui::on_device_late_create(poll, sbox, std::move(result));
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::device_create_fail& msg) -> void {
	// The sandbox failed to create the remote device.
	auto still_wanted = false;
	transact([&msg, &sbox, &still_wanted](model&& m, effects&){
		still_wanted = is_current(m, sbox, {msg.dev_id});
		if (!still_wanted) {
			return m;
		}
		m.devices = m.devices.update_if_exists({msg.dev_id}, [](device dev) {
			dev.flags.value &= ~client_device_flags::create_sent;
			return dev;
		});
		return set_error(std::move(m), {msg.dev_id}, msg.error.empty() ? "Failed to create remote device." : msg.error);
	});
	const auto result = create_device_result{std::unexpect, create_device_error{{msg.dev_id}, request_error::failed}};
	if (!still_wanted) {
		call(sbox.service->return_buffers.device_create_results, msg.callback, result);
		return;
	}
	return_create_result(poll, sbox, msg.callback, result);
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::device_create_success& msg) -> void {
	// The sandbox succeeded in creating the remote device.
	// Open the device's shared memory before the model is touched. A device_service is never modified once it has
	// been published, so the audio thread never sees a half-opened segment. If this throws then nothing has changed.
	const auto device_shmid = shm::make_device_id(sbox.service->get_shmid(), {msg.dev_id});
	auto service = std::make_shared<device_service>();
	try {
		// The host's buffers are the size which the group's config says, and they are copied to and from these. A sandbox
		// which made them some other size (it isn't trusted) would have the host read and write past the end of them, so
		// the segment has to be big enough for the group's config, and the client only ever uses the group's config.
		const auto m     = DATA_->model.read(poll);
		const auto group = m.groups.find(sbox.group);
		if (!group) {
			throw std::runtime_error("The device's group is gone.");
		}
		service->shm = shm::open_device(device_shmid, true, group->config);
	}
	catch (const std::exception& err) {
		// The device can't be used. The sandbox did make it though, so it has to be told to get rid of it. (The shared
		// memory, if it was opened, is removed when `service` goes.)
		auto still_wanted = false;
		transact([&msg, &sbox, &err, &still_wanted](model&& m, effects&) {
			still_wanted = is_current(m, sbox, {msg.dev_id});
			if (!still_wanted) {
				return m;
			}
			m.devices = m.devices.update_if_exists({msg.dev_id}, [](device dev) {
				dev.flags.value &= ~client_device_flags::create_sent;
				return dev;
			});
			return set_error(std::move(m), {msg.dev_id}, std::format("The device's shared memory couldn't be used: {}", err.what()));
		});
		sbox.service->enqueue(msg::in::device_erase{msg.dev_id});
		ui::error(poll, sbox, std::format("Device {} couldn't be used: {}", msg.dev_id, err.what()));
		const auto result = create_device_result{std::unexpect, create_device_error{{msg.dev_id}, request_error::failed}};
		if (!still_wanted) {
			call(sbox.service->return_buffers.device_create_results, msg.callback, result);
			return;
		}
		return_create_result(poll, sbox, msg.callback, result);
		return;
	}
	auto still_wanted = false;
	transact([&msg, &service, &sbox, &still_wanted](model&& m, effects&){
		// If the device was erased in the meantime, the sandbox has been told to erase it too (the message is right
		// behind this one's request.) The shared memory goes away when we let go of it.
		still_wanted = is_current(m, sbox, {msg.dev_id});
		if (!still_wanted) {
			return m;
		}
		m.devices = m.devices.update_if_exists({msg.dev_id}, [&service](device dev) {
			dev.service      = service;
			dev.flags.value |= client_device_flags::has_remote;
			dev.flags.value &= ~client_device_flags::create_sent;
			dev.error        = {};
			return dev;
		});
		return m;
	});
	if (!still_wanted) {
		call(sbox.service->return_buffers.device_create_results, msg.callback, create_device_result{std::unexpect, create_device_error{{msg.dev_id}, request_error::failed}});
		return;
	}
	return_create_result(poll, sbox, msg.callback, create_device_result{id::device{msg.dev_id}});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::device_events& msg) -> void {
	const auto m = DATA_->model.read(poll);
	if (!is_current(m, sbox, {msg.dev_id})) {
		return;
	}
	const auto group = m.groups.find(sbox.group);
	if (!group) {
		return;
	}
	for (const auto& event : msg.events) {
		// If the host isn't taking them then they are dropped once the queue is full.
		std::ignore = group->service->main_output_events.try_enqueue(scuff::output_event{{msg.dev_id}, event});
	}
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::device_load_fail& msg) -> void {
	call(sbox.service->return_buffers.device_load_results, msg.callback, load_device_result{std::unexpect, request_error::failed});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::device_load_success& msg) -> void {
	call(sbox.service->return_buffers.device_load_results, msg.callback, load_device_result{});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::device_editor_visible_changed& msg) -> void {
	if (!is_current(DATA_->model.read(poll), sbox, {msg.dev_id})) {
		return;
	}
	ui::on_device_editor_visible_changed(poll, sbox, {msg.dev_id}, msg.visible, msg.native_handle);
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::device_flags& msg) -> void {
	transact([msg, &sbox](model&& m, effects& fx) {
		if (!is_current(m, sbox, {msg.dev_id})) {
			return m;
		}
		m.devices = m.devices.update_if_exists({msg.dev_id}, [msg](device dev) {
			// These are what the device has now, which isn't necessarily what it had before.
			dev.flags.value &= ~(client_device_flags::has_gui | client_device_flags::has_params);
			if (msg.flags & device_flags::has_gui)    { dev.flags.value |= client_device_flags::has_gui; }
			if (msg.flags & device_flags::has_params) { dev.flags.value |= client_device_flags::has_params; }
			return dev;
		});
		// Only for a device which is still there, in the process which said so.
		fx.add([&sbox, dev_id = id::device{msg.dev_id}] { ui::on_device_flags_changed(poll, sbox, dev_id); });
		return m;
	});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::device_param_clear& msg) -> void {
	if (!is_current(DATA_->model.read(poll), sbox, {msg.dev_id})) {
		return;
	}
	// (Only the flags there are: the sandbox isn't trusted.)
	const auto flags = msg.flags & (param_clear_all | param_clear_automations | param_clear_modulations);
	if (flags == 0) {
		return;
	}
	ui::on_device_param_cleared(poll, sbox, {msg.dev_id}, {msg.param_id}, flags);
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::device_latency& msg) -> void {
	transact([msg, &sbox](model&& m, effects& fx) {
		if (!is_current(m, sbox, {msg.dev_id})) {
			return m;
		}
		const auto dev = m.devices.find({msg.dev_id});
		// The sandbox reports it every time the device is activated, which is mostly the same as before.
		if (!dev || dev->latency == msg.latency) {
			return m;
		}
		m.devices = m.devices.update({msg.dev_id}, [msg](device dev) {
			dev.latency = msg.latency;
			return dev;
		});
		fx.add([&sbox, dev_id = id::device{msg.dev_id}] { ui::on_device_latency_changed(poll, sbox, dev_id); });
		return m;
	});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::device_port_info& msg) -> void {
	transact([msg, &sbox](model&& m, effects& fx) {
		if (!is_current(m, sbox, {msg.dev_id})) {
			return m;
		}
		m.devices = m.devices.update_if_exists({msg.dev_id}, [msg](device dev) {
			dev.port_info = msg.info;
			return dev;
		});
		fx.add([&sbox, dev_id = id::device{msg.dev_id}] { ui::on_device_ports_changed(poll, sbox, dev_id); });
		return m;
	});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::device_param_info& msg) -> void {
	transact([msg, &sbox](model&& m, effects& fx) {
		if (!is_current(m, sbox, {msg.dev_id})) {
			return m;
		}
		m.devices = m.devices.update_if_exists({msg.dev_id}, [msg](device dev) {
			dev.param_info = {};
			for (const auto& info : msg.info) {
				dev.param_info = dev.param_info.push_back(info);
			}
			return dev;
		});
		fx.add([&sbox, dev_id = id::device{msg.dev_id}] { ui::on_device_params_changed(poll, sbox, dev_id); });
		return m;
	});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::report_error& msg) -> void {
	ui::on_sbox_error(poll, sbox, {msg.text});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::report_info& msg) -> void {
	ui::on_sbox_info(poll, sbox, {msg.text});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::report_warning& msg) -> void {
	ui::on_sbox_warning(poll, sbox, {msg.text});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::return_param_value& msg) -> void {
	call(sbox.service->return_buffers.doubles, msg.callback, request_result<double>{msg.value});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::return_param_value_fail& msg) -> void {
	call(sbox.service->return_buffers.doubles, msg.callback, std::unexpected{request_error::failed});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::return_param_value_text& msg) -> void {
	call(sbox.service->return_buffers.strings, msg.callback, request_result<std::string_view>{msg.text});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::return_param_value_text_fail& msg) -> void {
	call(sbox.service->return_buffers.strings, msg.callback, std::unexpected{request_error::failed});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::return_requested_state& msg) -> void {
	call(sbox.service->return_buffers.states, msg.callback, request_result<scuff::bytes>{msg.bytes});
}

static
auto msg_from_sandbox_(poll_t, const sandbox& sbox, const msg::out::return_requested_state_fail& msg) -> void {
	call(sbox.service->return_buffers.states, msg.callback, request_result<scuff::bytes>{std::unexpect, request_error::failed});
}

static
auto msg_from_sandbox(poll_t, const sandbox& sbox, const msg::out::msg& msg) -> void {
	 const auto proc = [sbox](const auto& msg) -> void { msg_from_sandbox_(poll, sbox, msg); };
	 try                               { fast_visit(proc, msg); }
	 catch (const std::exception& err) { ui::error(poll, sbox, err.what()); }
	 catch (...)                       { ui::error(poll, sbox, "Unknown error while handling a message from a sandbox."); }
}

[[nodiscard]] static
auto get_device_shmids(const sandbox& sbox) -> std::vector<std::string> {
	std::vector<std::string> out;
	if (!sbox.service) {
		return out;
	}
	for (const auto dev_id : sbox.devices) {
		out.push_back(shm::make_device_id(sbox.service->get_shmid(), dev_id));
	}
	return out;
}

static
auto remove_shm(const std::vector<std::string>& shmids) -> void {
	for (const auto& shmid : shmids) {
		shm::remove(shmid);
	}
}

static
auto report_receive_errors(poll_t, const sandbox& sbox) -> void {
	for (const auto& error : sbox.service->take_receive_errors()) {
		ui::error(poll, sbox, std::format("Dropped a bad message from sandbox {}: {}", sbox.id.value, error));
	}
	for (const auto& error : sbox.service->take_send_errors()) {
		ui::error(poll, sbox, std::format("Couldn't send a message to sandbox {}: {}", sbox.id.value, error));
	}
}

// A sandbox process which is no longer wanted (its sandbox was erased or restarted) is asked to shut down cleanly, so
// that its plugins are deactivated and destroyed properly. The poll thread kills it if it doesn't do so in time.
static
auto retire(const std::shared_ptr<sandbox_service>& service, std::vector<std::string> device_shmids) -> void {
	if (!service) {
		return;
	}
	// Whoever was waiting for this process to answer, or asks it something from now on, is never going to get an answer.
	service->retire();
	auto lock = std::lock_guard{DATA_->stopping_mutex};
	DATA_->stopping.push_back({service, std::move(device_shmids), std::chrono::steady_clock::now() + std::chrono::milliseconds{SANDBOX_QUIT_TIMEOUT_MS}});
}

// Returns true when every process which was asked to stop has gone.
static
auto process_stopping_sandboxes(ez::nort_t) -> bool {
	auto lock = std::lock_guard{DATA_->stopping_mutex};
	const auto now = std::chrono::steady_clock::now();
	std::erase_if(DATA_->stopping, [now](stopping_sandbox& s) {
		auto& service = *s.service;
		try {
			// The quit message (and anything ahead of it) has to get there. What comes back is of no interest.
			service.send_msgs_to_sandbox();
			std::ignore = service.receive_msgs_from_sandbox();
		}
		catch (...) {
			service.terminate();
		}
		if (service.poll_alive() && now < s.deadline) {
			return false;
		}
		service.terminate();
		// It may have made shared memory for devices which we never opened. Nothing else is going to remove it.
		remove_shm(s.device_shmids);
		return true;
	});
	return DATA_->stopping.empty();
}

static
auto on_sandbox_stopped(poll_t, const sandbox& sbox) -> void {
	auto applied = false;
	std::vector<std::string> device_shmids;
	transact([&sbox, &applied, &device_shmids](model&& m, effects&) {
		// If the sandbox has been restarted, or erased, since the poll thread took its copy of the model, then the
		// process which has stopped isn't the sandbox's any more. Nothing has happened to the sandbox.
		applied = is_current(m, sbox);
		device_shmids.clear();
		if (!applied) {
			return m;
		}
		const auto current = m.sandboxes.find(sbox.id);
		// The shared memory which the process which stopped may have made. This is worked out here, from the process
		// which stopped, and not later from whatever the model says then. (The sandbox could have been restarted by then,
		// and the shared memory of the new process must be left alone.)
		auto stopped = *current;
		stopped.service = sbox.service;
		device_shmids = get_device_shmids(stopped);
		// Use the devices the sandbox has right now, not the ones it had when we last looked.
		for (const auto dev_id : current->devices) {
			m.devices = m.devices.update_if_exists(dev_id, [](device dev) {
				dev.editor_window_native_handle = nullptr;
				dev.flags.value &= ~(client_device_flags::has_remote | client_device_flags::create_sent);
				return dev;
			});
		}
		m.sandboxes = m.sandboxes.update_if_exists(sbox.id, [](sandbox sbox) {
			sbox.flags.value &= ~(sandbox_flags::launched | sandbox_flags::confirmed_active);
			sbox.activation   = 0;
			return sbox;
		});
		return m;
	});
	// Nobody is ever going to answer these.
	fail_pending(&sbox.service->return_buffers);
	if (!applied) {
		return;
	}
	// The sandbox may have created shared memory for devices which we never heard about, or heard about but
	// haven't opened yet. Nothing else is going to remove it. (Shared memory which we do have open stays usable
	// until we let go of it.)
	remove_shm(device_shmids);
	const auto m = DATA_->model.read(poll);
	if (const auto group = m.groups.find(sbox.group)) {
		// Wake the audio thread if it is waiting for this sandbox.
		signaling::unblock_self(group->service->signaler);
	}
	if (sbox.service->was_unresponsive()) {
		ui::on_sbox_crashed(poll, sbox, std::format("Sandbox process stopped responding for {} seconds, so it was terminated.", SANDBOX_HEARTBEAT_TIMEOUT_MS / 1000));
		return;
	}
	ui::on_sbox_crashed(poll, sbox, std::format("Sandbox process stopped unexpectedly (exit code {}.)", sbox.service->exit_code()));
}

static
auto process_sandbox_messages(poll_t, const sandbox& sbox) -> void {
	if (!sbox.service) {
		return;
	}
	if (!launched(sbox)) {
		// The sandbox has stopped and hasn't been restarted. Anything asked of it since then is never going to be answered.
		fail_pending(&sbox.service->return_buffers);
		return;
	}
	// The poll thread is the only one which asks the OS whether the process is still alive.
	if (!sbox.service->poll_alive()) {
		on_sandbox_stopped(poll, sbox);
		return;
	}
	if (!is_current(DATA_->model.read(poll), sbox)) {
		// It has been restarted (or erased) since we took our copy of the model. The old process is being retired.
		return;
	}
	const auto now = std::chrono::steady_clock::now();
	// A sandbox whose process is running, but whose main loop has stopped going round, is stuck (e.g. a plugin is
	// deadlocked.) It would never answer anything again, and the host would never hear that anything was wrong. It's
	// terminated, and when it's seen to have stopped (on a later poll), the host is told it crashed, and can restart it.
	if (sbox.service->sandbox_heartbeat_has_stopped(now)) {
		sbox.service->terminate_unresponsive();
		return;
	}
	// A sandbox which is alive but isn't answering doesn't keep anybody waiting forever.
	fail_expired(&sbox.service->return_buffers, now);
	try {
		sbox.service->send_msgs_to_sandbox();
		const auto& msgs = sbox.service->receive_msgs_from_sandbox();
		for (const auto& msg : msgs) {
			msg_from_sandbox(poll, sbox, msg);
		}
		report_receive_errors(poll, sbox);
	}
	catch (const std::exception& err) {
		// The message stream from the sandbox is corrupt or otherwise unusable. Don't trust the process any more.
		report_receive_errors(poll, sbox);
		ui::error(poll, sbox, std::format("Communication with sandbox failed: {}", err.what()));
		sbox.service->terminate();
	}
}

static
auto process_sandbox_messages(poll_t) -> void {
	const auto sandboxes = DATA_->model.read(poll).sandboxes;
	for (const auto& sbox : sandboxes) {
		// One sandbox going wrong mustn't stop the others from being looked after.
		try                               { process_sandbox_messages(poll, sbox); }
		catch (const std::exception& err) { ui::error(poll, sbox, std::format("Error while processing messages from sandbox {}: {}", sbox.id.value, err.what())); }
		catch (...)                       { ui::error(poll, sbox, std::format("Unknown error while processing messages from sandbox {}", sbox.id.value)); }
	}
}

static
auto update_saved_state_with_returned_bytes(ez::nort_t, id::device dev_id, const scuff::bytes& bytes) -> void {
	// A transaction like any other change, so that it happens in order with them (see transact.)
	transact([dev_id, &bytes](model&& m, effects&) {
		if (auto ptr = m.devices.find(dev_id)) {
			auto dev = *ptr;
			dev.last_saved_state = bytes;
			m.devices = m.devices.insert(dev);
		}
		return m;
	});
}

[[nodiscard]] static
// Why a request about the device can't be answered by its sandbox, when the sandbox doesn't have it and hasn't been asked
// to make it (see exists_remotely): the sandbox isn't running, or the device's plugin isn't known, or else its creation
// failed (or it's a duplicate which is still waiting for its source's state.)
auto not_in_sandbox_error(const model& m, const device& dev) -> request_error {
	const auto sbox = m.sandboxes.find(dev.sbox);
	if (!sbox || !sbox->service || !launched(*sbox) || !sbox->service->is_alive()) {
		return request_error::sandbox_not_running;
	}
	if (!dev.plugin) {
		return request_error::plugin_not_found;
	}
	return request_error::failed;
}

[[nodiscard]] static
// The state of a device which its sandbox doesn't have (see exists_remotely): the one it last saved, or was given by
// load (see keep_state_for_later), if there is one. A sandbox which isn't running has none of its devices, and it's
// reported as that (as it is for a request which was sent to it.)
auto local_state(const model& m, const device& dev) -> request_result<scuff::bytes> {
	const auto error = not_in_sandbox_error(m, dev);
	if (error != request_error::sandbox_not_running && !dev.last_saved_state->empty()) {
		return *dev.last_saved_state;
	}
	return std::unexpected{error};
}

static
auto save_async(ez::nort_t, const scuff::device& dev, return_state return_state_fn, bool return_to_ui) -> void {
	const auto m = DATA_->model.read(ez::nort);
	const auto sbox = m.sandboxes.at(dev.sbox);
	if (!exists_remotely(dev)) {
		const auto state = local_state(m, dev);
		if (return_to_ui) { ui::enqueue(ez::nort, sbox.group, [state, return_state_fn](const group_ui&){ return_state_fn(state); }); }
		else              { return_state_fn(state); }
		return;
	}
	auto wrapper_fn = [dev_id = dev.id, group = sbox.group, return_state_fn, return_to_ui](const request_result<scuff::bytes>& state){
		// If there's no new state, the one we have is kept.
		if (state) { update_saved_state_with_returned_bytes(ez::nort, dev_id, *state); }
		if (return_to_ui) {
			ui::enqueue(ez::nort, group, [state, return_state_fn](const group_ui&){ return_state_fn(state); });
		}
		else {
			return_state_fn(state);
		}
	};
	const auto deadline = sbox.service->request_deadline(state_request_timeout(2 * dev.last_saved_state->size()), request_speed::slow);
	sbox.service->enqueue(msg::in::device_request_state{dev.id.value, sbox.service->return_buffers.states.put(wrapper_fn, deadline)});
}

static
auto save_async(ez::nort_t, id::device dev_id, return_state fn, bool return_to_ui) -> void {
	const auto m = DATA_->model.read(ez::nort);
	save_async(ez::nort, m.devices.at(dev_id), fn, return_to_ui);
}

[[nodiscard]] static
auto is_running(const sandbox& sbox) -> bool {
	return sbox.service && launched(sbox) && sbox.service->is_alive();
}

[[nodiscard]] static
auto is_running(id::sandbox sbox) -> bool {
	return is_running(scuff::DATA_->model.read(ez::nort).sandboxes.at({sbox}));
}

// Send the events which the audio thread couldn't write directly to the devices.
static
auto send_deferred_events(poll_t) -> void {
	const auto m = DATA_->model.read(poll);
	for (const auto& group : m.groups) {
		scuff::input_event event;
		while (group.service->deferred_events.try_dequeue(event)) {
			// Counted as taken once it has been sent (and counted as sent), or dropped. See get_event_route.
			struct taken_guard {
				group_service* gs;
				~taken_guard() { gs->deferred_taken.fetch_add(1, std::memory_order_release); }
			} const taken{group.service.get()};
			const auto dev = m.devices.find(event.device_id);
			if (!dev || !has_remote(*dev)) {
				continue;
			}
			if (const auto sbox = m.sandboxes.find(dev->sbox); sbox && is_running(*sbox)) {
				sbox->service->enqueue(msg::in::event{event.device_id.value, event.event});
			}
		}
	}
}

// The transport events which the audio thread passed on are remembered for each device (see sent_transport.)
static
auto record_sent_transports(poll_t) -> void {
	const auto m = DATA_->model.read(poll);
	for (const auto& group : m.groups) {
		sent_transport t;
		while (group.service->sent_transports.try_dequeue(t)) {
			group.service->record_transport(t);
		}
	}
}

static
auto send_heartbeat(poll_t) -> void {
	const auto m = DATA_->model.read(poll);
	for (const auto& sbox : m.sandboxes) {
		if (is_running(sbox)) {
			sbox.service->shm.data->client_heartbeat.fetch_add(1, std::memory_order_release);
		}
	}
}

static
auto poll_thread(scuff::stop_token stop_token) -> void {
	auto now     = std::chrono::steady_clock::now();
	auto next_gc = now + std::chrono::milliseconds{GC_INTERVAL_MS};
	auto next_hb = now + std::chrono::milliseconds{HEARTBEAT_INTERVAL_MS};
	while (!stop_token.stop_requested()) {
		now = std::chrono::steady_clock::now();
		auto next_poll = now + std::chrono::milliseconds{POLL_INTERVAL_MS};
		// An exception which escaped this thread would terminate the host. Whatever goes wrong is reported, and the
		// thread keeps going.
		try {
			if (now > next_gc) {
				DATA_->model.gc(ez::nort);
				next_gc = now + std::chrono::milliseconds{GC_INTERVAL_MS};
			}
			if (now > next_hb) {
				send_heartbeat(poll);
				next_hb = now + std::chrono::milliseconds{HEARTBEAT_INTERVAL_MS};
			}
			send_deferred_events(poll);
			record_sent_transports(poll);
			process_sandbox_messages(poll);
			std::ignore = process_stopping_sandboxes(poll);
		}
		catch (const std::exception& err) {
			try { ui::error(poll, std::format("Error in poll thread: {}", err.what())); } catch (...) {}
		}
		catch (...) {
			try { ui::error(poll, "Unknown error in poll thread"); } catch (...) {}
		}
		std::this_thread::sleep_until(next_poll);
	}
}

[[nodiscard]] static
// Tell a sandbox to activate its plugins for the group.
auto queue_activation(model&& m, effects& fx, id::sandbox sbox_id, const scuff::group& group) -> model {
	const auto activation = ++activation_gen_;
	m.sandboxes = m.sandboxes.update_if_exists(sbox_id, [activation](sandbox sbox) {
		sbox.activation = activation;
		return sbox;
	});
	fx.add([service = m.sandboxes.at(sbox_id).service, sr = group.sample_rate, mode = group.render_mode, activation] {
		// The render mode first, so that the devices are activated in it. (The other way round, a VST3 device would be
		// activated in the sandbox's default mode, then deactivated and activated again to change it.)
		service->enqueue(scuff::msg::in::set_render_mode{mode});
		service->enqueue(scuff::msg::in::activate{sr, activation});
	});
	return std::move(m);
}

static
auto activate(ez::nort_t, id::group group_id, double sr) -> void {
	// The plugins would be activated at it (and timing worked out from it.)
	if (!std::isfinite(sr) || sr <= 0.0) {
		throw std::runtime_error(std::format("Invalid sample rate: {}. It has to be a positive number.", sr));
	}
	transact([group_id, sr](model&& m, effects& fx){
		auto group = m.groups.at(group_id);
		group.flags.value |= group_flags::is_active;
		group.sample_rate  = sr;
		m.groups           = m.groups.insert(group);
		for (const auto sbox_id : group.sandboxes) {
			m = queue_activation(std::move(m), fx, sbox_id, group);
		}
		return m;
	});
}

static
auto deactivate(ez::nort_t, id::group group_id) -> void {
	transact([group_id](model&& m, effects& fx){
		auto group = m.groups.at(group_id);
		group.flags.value &= ~group_flags::is_active;
		m.groups           = m.groups.insert(group);
		for (const auto sbox_id : group.sandboxes) {
			// The sandbox will stop its audio thread when it gets the message. The audio thread of
			// the client has to stop signaling it before then, which is why the sandbox stops being
			// 'confirmed active' in the same (published) model, ahead of the message being sent.
			// Any confirmation of an earlier activation which is still on its way no longer counts.
			m.sandboxes = m.sandboxes.update_if_exists(sbox_id, [](sandbox sbox) {
				sbox.flags.value &= ~sandbox_flags::confirmed_active;
				sbox.activation   = 0;
				return sbox;
			});
			fx.add([service = m.sandboxes.at(sbox_id).service] {
				service->enqueue(scuff::msg::in::deactivate{});
			});
		}
		return m;
	});
}

static
auto close_all_editors(ez::nort_t) -> void {
	const auto sandboxes = scuff::DATA_->model.read(ez::nort).sandboxes;
	for (const auto& sandbox : sandboxes) {
		if (is_running(sandbox)) {
			sandbox.service->enqueue(scuff::msg::in::close_all_editors{});
		}
	}
}

// Throws if the port doesn't exist on a device whose ports are known.
static
auto check_ports(const device& dev_out, size_t port_out, const device& dev_in, size_t port_in) -> void {
	if (port_out >= MAX_AUDIO_PORTS || port_in >= MAX_AUDIO_PORTS) {
		throw std::runtime_error("Invalid audio port.");
	}
	if (has_remote(dev_out) && port_out >= dev_out.port_info.audio_output_port_count) {
		throw std::runtime_error("Output port does not exist.");
	}
	if (has_remote(dev_in) && port_in >= dev_in.port_info.audio_input_port_count) {
		throw std::runtime_error("Input port does not exist.");
	}
}

[[nodiscard]] static
auto make_connection(id::device out_dev_id, size_t out_port, id::device in_dev_id, size_t in_port) -> connection {
	connection conn;
	conn.out_dev_id = out_dev_id;
	conn.out_port   = out_port;
	conn.in_dev_id  = in_dev_id;
	conn.in_port    = in_port;
	return conn;
}

[[nodiscard]] static
// True if anything is connected to the input port, whether from the same sandbox or a different one.
auto input_port_is_connected(const model& m, const device& dev_in, size_t port_in) -> bool {
	auto is_it = [&dev_in, port_in](const connection& conn) {
		return conn.in_dev_id == dev_in.id && conn.in_port == port_in;
	};
	const auto sbox = m.sandboxes.find(dev_in.sbox);
	if (!sbox) {
		return false;
	}
	if (std::ranges::any_of(sbox->conns, is_it)) {
		return true;
	}
	const auto group = m.groups.find(sbox->group);
	return group && std::ranges::any_of(group->cross_sbox_conns, is_it);
}

static
auto connect(ez::nort_t, id::device dev_out_id, size_t port_out, id::device dev_in_id, size_t port_in) -> void {
	transact([=](model&& m, effects& fx){
		const auto& dev_out = m.devices.at(dev_out_id);
		const auto& dev_in  = m.devices.at(dev_in_id);
		check_ports(dev_out, port_out, dev_in, port_in);
		// An input port can only have one connection. (Signals aren't summed, a second one would overwrite the first.)
		if (input_port_is_connected(m, dev_in, port_in)) {
			throw std::runtime_error(std::format("Input port {} of device {} is already connected.", port_in, dev_in_id.value));
		}
		const auto conn = make_connection(dev_out_id, port_out, dev_in_id, port_in);
		if (dev_out.sbox == dev_in.sbox) {
			// Devices are in the same sandbox. The sandbox does the work, but the connection is remembered here
			// in case the sandbox has to be restarted. If either device doesn't exist in the sandbox yet (its plugin
			// isn't known, or it's a duplicate waiting for its source's state), the sandbox is told about the
			// connection once both of them do (see connections_to_make.)
			m.sandboxes = m.sandboxes.update_if_exists(dev_out.sbox, [conn](sandbox sbox) {
				sbox.conns = sbox.conns.insert(conn);
				return sbox;
			});
			if (!exists_remotely(dev_out) || !exists_remotely(dev_in)) {
				return m;
			}
			fx.add([service = m.sandboxes.at(dev_out.sbox).service, dev_out_id, port_out, dev_in_id, port_in] {
				service->enqueue(scuff::msg::in::device_connect{dev_out_id.value, port_out, dev_in_id.value, port_in});
			});
			return m;
		}
		// Devices are in different sandboxes
		const auto& sbox_out    = m.sandboxes.at(dev_out.sbox);
		const auto& sbox_in     = m.sandboxes.at(dev_in.sbox);
		const auto group_out_id = sbox_out.group;
		const auto group_in_id  = sbox_in.group;
		if (group_out_id != group_in_id) {
			throw std::runtime_error("Cannot connect devices that exist in different sandbox groups.");
		}
		auto group = m.groups.at(group_out_id);
		group.cross_sbox_conns = group.cross_sbox_conns.insert(conn);
		m.groups = m.groups.insert(group);
		return m;
	});
}

[[nodiscard]] static
// If there is more than one plugin with the ID (in different files) then a working one is preferred over a broken one.
// With a type, only plugins of that type count.
auto find(const model& m, std::optional<plugin_type> type, ext::id::plugin plugin_id) -> id::plugin {
	id::plugin broken;
	for (const auto& plugin : m.plugins) {
		if (plugin.ext_id == plugin_id && (!type || plugin.type == *type)) {
			if (plugin.error->empty()) {
				return plugin.id;
			}
			broken = plugin.id;
		}
	}
	return broken;
}

[[nodiscard]] static
auto find(const model& m, ext::id::plugin plugin_id) -> id::plugin {
	return find(m, std::nullopt, plugin_id);
}

[[nodiscard]] static
auto find(ez::nort_t, ext::id::plugin plugin_id) -> id::plugin {
	return find(DATA_->model.read(ez::nort), plugin_id);
}

[[nodiscard]] static
// The plugin is taken by value: it's a copy which doesn't depend on `m` (which is moved and replaced on the way.)
// A device which already exists here is created with its last saved state, if it has one (see send_device_create): a
// duplicate is given its source's state that way, and a device which the host loaded a state into before its sandbox
// had it gets that state.
auto create_plugin_device_async(model&& m, effects& fx, id::device dev_id, const sandbox& sbox, scuff::plugin plugin, return_create_device_result return_fn) -> model {
	// The device may already exist without a remote counterpart (e.g. a duplicate which was waiting for its source's
	// state.) Anything the host has set on it in the meantime is kept.
	const auto existing = m.devices.find(dev_id);
	scuff::device dev   = existing ? *existing : scuff::device{};
	dev.id            = dev_id;
	dev.sbox          = {sbox.id};
	dev.plugin_ext_id = plugin.ext_id;
	dev.plugin        = plugin.id;
	dev.type          = plugin.type;
	if (!dev.service) {
		dev.service = std::make_shared<device_service>();
	}
	// Plugin is available so we need to send a message to the sandbox to create the remote device.
	const auto plugfile = m.plugfiles.at(plugin.plugfile);
	dev.flags.value |= client_device_flags::create_sent;
	m = scuff::add_device_to_sandbox(std::move(m), {sbox.id}, dev.id);
	m.devices = m.devices.insert(dev);
	// What the host set on the device before it existed in the sandbox (if it did), and the connections which were
	// waiting for it, go after the device_create.
	const auto conns = connections_to_make(m, dev.id);
	fx.add([service = sbox.service, dev, path = *plugfile.path, has_gui = plugin.has_gui, conns, return_fn] {
		send_device_create(*service, dev.id, dev.type, path, dev.plugin_ext_id, has_gui, *dev.last_saved_state, return_fn, [dev_id = dev.id](request_error reason) { ui::late_create_state_load_failed(ez::nort, dev_id, reason); });
		send_device_settings(*service, dev);
		send_connections(*service, conns);
	});
	return m;
}

[[nodiscard]] static
// A device whose plugin hasn't been found by a scan (yet.) It exists, in an unloaded state, and it's created if a later
// scan finds the plugin (with scan_flags::retry_failed_devices.) Whoever asked for it is told plugin_not_found straight
// away (see create_device_async), and a later creation is reported through on_device_late_create.
auto create_unknown_plugin_device(model&& m, id::device dev_id, const sandbox& sbox, plugin_type type, scuff::ext::id::plugin plugin_ext_id) -> model {
	scuff::device dev;
	dev.id                = dev_id;
	dev.sbox              = {sbox.id};
	dev.plugin_ext_id     = plugin_ext_id;
	dev.type              = type;
	dev.service           = std::make_shared<device_service>();
	dev.error             = "Plugin not found.";
	m = scuff::add_device_to_sandbox(std::move(m), {sbox.id}, dev.id);
	m.devices = m.devices.insert(dev);
	return m;
}

[[nodiscard]] static
// The return callback is called in the poll thread so this wrapper is to pass it back to the UI thread.
auto make_ui_callback(const sandbox& sbox, return_create_device_result return_fn) -> return_create_device_result {
	// Only the group's ID is captured. (A copy of the sandbox would keep its service alive, and this callback is kept
	// in that same service while it waits, so neither would ever be freed.)
	return [group = sbox.group, return_fn](create_device_result result) {
		ui::enqueue(ez::nort, group, [result, return_fn](const group_ui&){ return_fn(result); });
	};
}

[[nodiscard]] static
auto create_device_async(ez::nort_t, id::sandbox sbox_id, id::plugin plugin_id, return_create_device_result return_fn) -> id::device {
	assert (plugin_id);
	const auto dev_id = id::device{scuff::id_gen_++};
	transact([dev_id, sbox_id, plugin_id, return_fn](model&& m, effects& fx){
		const auto sbox = m.sandboxes.at(sbox_id);
		return create_plugin_device_async(std::move(m), fx, dev_id, sbox, m.plugins.at(plugin_id), make_ui_callback(sbox, return_fn));
	});
	return dev_id;
}

[[nodiscard]] static
auto create_device_async(ez::nort_t, id::sandbox sbox_id, plugin_type type, ext::id::plugin plugin_ext_id, return_create_device_result return_fn) -> id::device {
	const auto dev_id = id::device{scuff::id_gen_++};
	transact([dev_id, sbox_id, type, plugin_ext_id, return_fn](model&& m, effects& fx){
		const auto sbox      = m.sandboxes.at(sbox_id);
		const auto plugin_id = find(m, type, plugin_ext_id);
		const auto wrapper   = make_ui_callback(sbox, return_fn);
		if (!plugin_id) {
			// The device exists, unloaded, but the request has failed, as it does for the blocking version. (If a later
			// scan finds the plugin, the creation is reported through on_device_late_create.)
			fx.add([wrapper, dev_id] { wrapper(create_failure(dev_id, request_error::plugin_not_found)); });
			return create_unknown_plugin_device(std::move(m), dev_id, sbox, type, plugin_ext_id);
		}
		return create_plugin_device_async(std::move(m), fx, dev_id, sbox, m.plugins.at(plugin_id), wrapper);
	});
	return dev_id;
}

// The state shared between a thread that's waiting for a sandbox to reply and the callback that
// the poll thread will eventually call (or never call.) The callback owns a share of it so it's safe
// for the callback to outlive the waiting thread, which is what happens if the wait times out.
// How much longer than a request's deadline a blocking call waits for its answer. When the deadline passes, the poll
// thread fails the request (with request_error::timed_out) within a poll interval or so, so the answer always comes
// before this is up unless the poll thread itself is stuck.
static constexpr auto BLOCKING_WAIT_SLACK = std::chrono::seconds(5);

template <typename Result>
struct blocking_sandbox_operation {
	static constexpr auto ABORT_POLL = std::chrono::milliseconds(50);
	// Returns a callback which stores its argument as the result.
	template <typename Arg = Result> [[nodiscard]]
	auto make_fn() const -> std::function<void(Arg)> {
		return [state = state_](Arg arg) {
			auto lock = std::lock_guard{state->mutex};
			state->result.emplace(std::move(arg));
			state->cv.notify_all();
		};
	}
	// Waits for the result of a request. `request_deadline()` says when the request is failed if it hasn't been
	// answered: it's asked again as the wait goes on, because a request which is sent on from the answer to another
	// one (see duplicate) only gets its deadline then. Gives up a little after that (see BLOCKING_WAIT_SLACK), or as soon
	// as `aborted()` returns true.
	template <typename Aborted, typename Deadline>
	auto wait(Aborted aborted, Deadline request_deadline) -> std::optional<Result> {
		auto lock = std::unique_lock{state_->mutex};
		while (!state_->result) {
			const auto now      = std::chrono::steady_clock::now();
			const auto deadline = request_deadline() + BLOCKING_WAIT_SLACK;
			if (now >= deadline || aborted()) {
				return std::nullopt;
			}
			state_->cv.wait_for(lock, std::min<std::chrono::steady_clock::duration>(ABORT_POLL, deadline - now));
		}
		return std::move(state_->result);
	}
private:
	struct state {
		std::condition_variable cv;
		std::mutex mutex;
		std::optional<Result> result;
	};
	std::shared_ptr<state> state_ = std::make_shared<state>();
};

// The latest deadline of the requests which have been sent to the sandbox (see sandbox_service::request_deadline.) A
// blocking call waits until then for the answer to a request it has sent: it may be later than the request's own
// deadline, but the request is failed at that, so the wait is never longer than it needs to be.
[[nodiscard]] static
auto last_request_deadline(id::sandbox sbox_id) -> std::chrono::steady_clock::time_point {
	const auto m    = DATA_->model.read(ez::nort);
	const auto sbox = m.sandboxes.find(sbox_id);
	return sbox && sbox->service ? sbox->service->last_deadline() : std::chrono::steady_clock::now();
}

// A wait for a reply from a sandbox gives up as soon as the sandbox process is gone.
[[nodiscard]] static
auto is_gone(id::sandbox sbox_id) -> bool {
	if (!initialized_.load(std::memory_order_seq_cst)) {
		// The library is shutting down. Nobody is going to answer.
		return true;
	}
	const auto m = DATA_->model.read(ez::nort);
	const auto sbox = m.sandboxes.find(sbox_id);
	return !sbox || !sbox->service || !launched(*sbox) || !sbox->service->is_alive();
}

// A blocking call which got no answer in time. Either the sandbox has gone, or it took too long.
[[nodiscard]] static
auto no_answer_error(id::sandbox sbox_id) -> request_error {
	return is_gone(sbox_id) ? request_error::sandbox_not_running : request_error::timed_out;
}

[[nodiscard]] static
auto create_device(ez::nort_t, id::sandbox sbox_id, id::plugin plugin_id) -> create_device_result {
	assert (plugin_id);
	const auto dev_id = id::device{scuff::id_gen_++};
	blocking_sandbox_operation<create_device_result> bso;
	transact([dev_id, sbox_id, plugin_id, fn = bso.make_fn()](model&& m, effects& fx) {
		const auto sbox = m.sandboxes.at(sbox_id);
		return create_plugin_device_async(std::move(m), fx, dev_id, sbox, m.plugins.at(plugin_id), fn);
	});
	const auto result = bso.wait([sbox_id]{ return is_gone(sbox_id); }, [sbox_id]{ return last_request_deadline(sbox_id); });
	if (!result) {
		// The device exists whether or not the sandbox has made it yet, so the host has to be given its ID.
		return create_failure(dev_id, no_answer_error(sbox_id));
	}
	return *result;
}

[[nodiscard]] static
auto get_type(ez::nort_t, id::plugin id) -> plugin_type {
	return DATA_->model.read(ez::nort).plugins.at(id).type;
}

[[nodiscard]] static
// The plugin is looked up in the same transaction which creates the device, so a scan which finishes in between can't
// change the answer.
auto create_device(ez::nort_t, id::sandbox sbox_id, plugin_type type, ext::id::plugin plugin_ext_id) -> create_device_result {
	const auto dev_id = id::device{scuff::id_gen_++};
	blocking_sandbox_operation<create_device_result> bso;
	auto plugin_found = false;
	transact([dev_id, sbox_id, type, plugin_ext_id, &plugin_found, fn = bso.make_fn()](model&& m, effects& fx) {
		const auto sbox      = m.sandboxes.at(sbox_id);
		const auto plugin_id = find(m, type, plugin_ext_id);
		plugin_found = bool(plugin_id);
		if (!plugin_id) {
			return create_unknown_plugin_device(std::move(m), dev_id, sbox, type, plugin_ext_id);
		}
		return create_plugin_device_async(std::move(m), fx, dev_id, sbox, m.plugins.at(plugin_id), fn);
	});
	if (!plugin_found) {
		return create_failure(dev_id, request_error::plugin_not_found);
	}
	const auto result = bso.wait([sbox_id]{ return is_gone(sbox_id); }, [sbox_id]{ return last_request_deadline(sbox_id); });
	if (!result) {
		// The device exists whether or not the sandbox has made it yet, so the host has to be given its ID.
		return create_failure(dev_id, no_answer_error(sbox_id));
	}
	return *result;
}

static
auto device_disconnect(ez::nort_t, id::device dev_out_id, size_t port_out, id::device dev_in_id, size_t port_in) -> void {
	transact([=](model&& m, effects& fx){
		const auto& dev_out = m.devices.at({dev_out_id});
		const auto& dev_in  = m.devices.at({dev_in_id});
		if (dev_out.sbox == dev_in.sbox) {
			// Devices are in the same sandbox.
			const auto conn = make_connection(dev_out_id, port_out, dev_in_id, port_in);
			if (!m.sandboxes.at(dev_out.sbox).conns.count(conn)) {
				// There's no such connection (or there was, but it was forgotten when the sandbox was restarted.) The sandbox
				// doesn't have it either, and would only report an error.
				return m;
			}
			m.sandboxes = m.sandboxes.update_if_exists(dev_out.sbox, [conn](sandbox sbox) {
				sbox.conns = sbox.conns.erase(conn);
				return sbox;
			});
			if (!exists_remotely(dev_out) || !exists_remotely(dev_in)) {
				// The sandbox was never told about the connection (see connect.)
				return m;
			}
			fx.add([service = m.sandboxes.at(dev_out.sbox).service, dev_out_id, port_out, dev_in_id, port_in] {
				service->enqueue(scuff::msg::in::device_disconnect{dev_out_id.value, port_out, dev_in_id.value, port_in});
			});
			return m;
		}
		// Devices are in different sandboxes.
		const auto& sbox_out    = m.sandboxes.at(dev_out.sbox);
		const auto& sbox_in     = m.sandboxes.at(dev_in.sbox);
		const auto group_out_id = sbox_out.group;
		const auto group_in_id  = sbox_in.group;
		if (group_out_id != group_in_id) {
			throw std::runtime_error("Connected devices somehow exist in different sandbox groups?!");
		}
		auto group             = m.groups.at(group_out_id);
		group.cross_sbox_conns = group.cross_sbox_conns.erase(make_connection(dev_out_id, port_out, dev_in_id, port_in));
		m.groups = m.groups.insert(group);
		return m;
	});
}

// The source device is saved, then a new device is created in the destination sandbox and the saved state is loaded into it.
static
auto duplicate_async(ez::nort_t, id::device src_dev_id, id::sandbox dst_sbox_id, return_create_device_result return_fn, bool return_to_ui) -> id::device {
	const auto new_dev_id = id::device{scuff::id_gen_++};
	transact([=](model&& m, effects& fx) {
		const auto src_dev       = m.devices.at({src_dev_id});
		const auto src_sbox      = m.sandboxes.at(src_dev.sbox);
		const auto dst_sbox      = m.sandboxes.at({dst_sbox_id});
		const auto plugin_ext_id = src_dev.plugin_ext_id;
		const auto type          = src_dev.type;
		const auto plugin        = src_dev.plugin ? src_dev.plugin : find(m, type, plugin_ext_id);
		auto fn                  = return_to_ui ? make_ui_callback(dst_sbox, return_fn) : return_fn;
		if (!plugin || !m.plugins.find(plugin)) {
			// Plugin isn't known yet. The new device exists, unloaded, but the request has failed (as it does for
			// create_device_async.) If a later scan finds the plugin, the creation is reported through
			// on_device_late_create, and the device is created with the source's last saved state. (The source isn't
			// asked for a newer one.)
			fx.add([fn, new_dev_id] { if (fn) { fn(create_failure(new_dev_id, request_error::plugin_not_found)); } });
			m = create_unknown_plugin_device(std::move(m), new_dev_id, dst_sbox, type, plugin_ext_id);
			m.devices = m.devices.update_if_exists(new_dev_id, [state = src_dev.last_saved_state](device dev) {
				dev.last_saved_state = state;
				return dev;
			});
			return m;
		}
		if (!has_remote(src_dev)) {
			// Plugin is known but the source device doesn't exist remotely (yet, or at the moment: e.g. its sandbox
			// crashed and is being restarted), so it can't be asked for its state. The last state it saved is what it
			// would be restored with, so the new device gets that.
			// (It's created with it, see create_plugin_device_async. If the destination sandbox has to be restarted before the
			// new device has been saved, it's what it's given then too.)
			scuff::device dev;
			dev.id               = new_dev_id;
			dev.service          = std::make_shared<device_service>();
			dev.last_saved_state = *src_dev.last_saved_state;
			m.devices = m.devices.insert(dev);
			return create_plugin_device_async(std::move(m), fx, new_dev_id, dst_sbox, m.plugins.at(plugin), fn);
		}
		// We're going to send a message to the source sandbox to save the source device.
		// When the saved state is returned, create the new device with it.
		fx.add([=, src_service = src_sbox.service, src_state_size = src_dev.last_saved_state->size()] {
			const auto on_saved = [=](const request_result<scuff::bytes>& saved) mutable {
				if (!saved) {
					// The device is left as one which couldn't be created, and says why.
					transact([new_dev_id, error = saved.error()](model&& m, effects&) {
						m.devices = m.devices.update_if_exists(new_dev_id, [](device dev) {
							dev.flags.value &= ~client_device_flags::awaiting_source_state;
							return dev;
						});
						return set_error(std::move(m), new_dev_id, std::format("The device couldn't be duplicated, because the source device's state couldn't be had: {}", to_string(error)));
					});
					fn(create_failure(new_dev_id, saved.error()));
					return;
				}
				const auto& src_state = *saved;
				auto not_created = std::optional<request_error>{};
				// This is not running inside a transaction so it's fine to start one.
				transact([=, &not_created](model&& m, effects& fx) {
					// The new device may have been erased while the state was on its way, or the destination sandbox
					// may have gone. Then there is nothing to create, and it mustn't be brought back.
					const auto dst = m.sandboxes.find({dst_sbox_id});
					if (!dst) {
						not_created = request_error::sandbox_not_running;
						return m;
					}
					if (!m.devices.find(new_dev_id) || !m.plugins.find(plugin)) {
						not_created = request_error::failed;
						return m;
					}
					not_created.reset();
					// The new device is created with the source's state (see create_plugin_device_async), which is also
					// what it's given if the destination sandbox has to be restarted before it has been saved. (Unless
					// the host has loaded a state into it while it was waiting: that's the one it gets.)
					m.devices = m.devices.update_if_exists(new_dev_id, [&src_state](device dev) {
						if (dev.last_saved_state->empty()) {
							dev.last_saved_state = src_state;
						}
						dev.flags.value &= ~client_device_flags::awaiting_source_state;
						return dev;
					});
					return create_plugin_device_async(std::move(m), fx, new_dev_id, *dst, m.plugins.at(plugin), fn);
				});
				if (not_created) {
					fn(create_failure(new_dev_id, *not_created));
				}
			};
			const auto save_deadline = src_service->request_deadline(state_request_timeout(2 * src_state_size), request_speed::slow);
			const auto save_cb       = src_service->return_buffers.states.put(on_saved, save_deadline);
			src_service->enqueue(msg::in::device_request_state{src_dev_id.value, save_cb});
		});
		// The device exists (without a remote counterpart) from now on, as far as the host is concerned.
		scuff::device dev;
		dev.id            = new_dev_id;
		dev.sbox          = dst_sbox.id;
		dev.plugin_ext_id = plugin_ext_id;
		dev.plugin        = plugin;
		dev.type          = type;
		dev.service       = std::make_shared<device_service>();
		dev.flags.value  |= client_device_flags::awaiting_source_state;
		m = scuff::add_device_to_sandbox(std::move(m), dst_sbox.id, dev.id);
		m.devices = m.devices.insert(dev);
		return m;
	});
	return new_dev_id;
}

static
auto duplicate(ez::nort_t, id::device src_dev_id, id::sandbox dst_sbox_id) -> create_device_result {
	blocking_sandbox_operation<create_device_result> bso;
	const auto src_sbox_id = DATA_->model.read(ez::nort).devices.at(src_dev_id).sbox;
	const auto new_dev_id  = duplicate_async(ez::nort, src_dev_id, dst_sbox_id, bso.make_fn(), false);
	// The source is saved, and when its state arrives the new device is created and the state is loaded into it. Until
	// then the save's deadline is the one which counts, and after that the creation's and the load's. (If the plugin
	// isn't known, the callback has already been called with plugin_not_found and the wait is over straight away.)
	const auto deadline = [src_sbox_id, dst_sbox_id] { return std::max(last_request_deadline(src_sbox_id), last_request_deadline(dst_sbox_id)); };
	const auto result   = bso.wait([dst_sbox_id]{ return is_gone(dst_sbox_id); }, deadline);
	if (!result) {
		// The new device exists, so the host has to be given its ID.
		return create_failure(new_dev_id, no_answer_error(dst_sbox_id));
	}
	return *result;
}

[[nodiscard]] static
auto find(ez::nort_t, id::device dev_id, ext::id::param param_id) -> idx::param {
	const auto m   = DATA_->model.read(ez::nort);
	const auto dev = m.devices.at(dev_id);
	for (size_t i = 0; i < dev.param_info.size(); i++) {
		const auto& info = dev.param_info[i];
		if (info.id == param_id) {
			return {i};
		}
	}
	return {};
}

[[nodiscard]] static
auto get_features(ez::nort_t, id::plugin plugin) -> std::vector<std::string> {
	const auto list = DATA_->model.read(ez::nort).plugins.at(plugin).features;
	std::vector<std::string> out;
	for (const auto& feature : list) {
		out.push_back(feature);
	}
	return out;
}

[[nodiscard]] static
auto get_param_count(ez::nort_t, id::device dev) -> size_t {
	const auto m       = DATA_->model.read(ez::nort);
	const auto& device = m.devices.at(dev);
	return device.param_info.size();
}

[[nodiscard]] static
auto get_plugin(ez::nort_t, id::device dev) -> id::plugin {
	return DATA_->model.read(ez::nort).devices.at(dev).plugin;
}

[[nodiscard]] static
auto has_gui(ez::nort_t, id::device dev) -> bool {
	const auto m       = DATA_->model.read(ez::nort);
	const auto& device = m.devices.at(dev);
	return device.flags.value & client_device_flags::has_gui;
}

[[nodiscard]] static
auto has_gui(ez::nort_t, id::plugin id) -> bool {
	const auto m       = DATA_->model.read(ez::nort);
	const auto& plugin = m.plugins.at(id);
	return plugin.has_gui;
}

[[nodiscard]] static
auto has_params(ez::nort_t, id::device dev) -> bool {
	const auto m       = DATA_->model.read(ez::nort);
	const auto& device = m.devices.at(dev);
	return device.flags.value & client_device_flags::has_params;
}

[[nodiscard]] static
auto vst3_has_subcategory(const immer::vector<std::string>& subcategories, std::string_view subcategory) -> bool {
	return std::ranges::find(subcategories, subcategory) != subcategories.end();
}

// VST3's main categories (Steinberg::Vst::PlugType.)
[[nodiscard]] static
auto is_vst3_category(std::string_view str) -> bool {
	return str == "Fx" || str == "Instrument" || str == "Spatial" || str == "Analyzer" || str == "Up-Downmix";
}

// VST3 subcategories which say what the plugin supports, rather than what kind of plugin it is.
[[nodiscard]] static
auto is_vst3_capability(std::string_view str) -> bool {
	return str == "Mono" || str == "Stereo" || str == "Surround" || str == "Ambisonics" || str == "OnlyRT" ||
	       str == "OnlyOfflineProcess" || str == "NoOfflineProcess" || str == "OnlyARA";
}

[[nodiscard]] static
auto get_vst3_category(const immer::vector<std::string>& subcategories) -> std::string_view {
	for (const auto& sub : subcategories) {
		if (is_vst3_category(sub)) { return sub; }
	}
	return "";
}

[[nodiscard]] static
auto get_vst3_subcategory(const immer::vector<std::string>& subcategories) -> std::string_view {
	for (const auto& sub : subcategories) {
		if (is_vst3_category(sub) || is_vst3_capability(sub)) { continue; }
		return sub;
	}
	return "";
}

[[nodiscard]] static
auto has_instrument_features(const immer::vector<std::string>& features) -> bool {
	for (const auto& feature : features) {
		if (feature == CLAP_PLUGIN_FEATURE_INSTRUMENT) { return true; }
	}
	return false;
}

[[nodiscard]] static
auto has_rack_features(const immer::vector<std::string>& features) -> bool {
	for (const auto& feature : features) {
		if (feature == CLAP_PLUGIN_FEATURE_ANALYZER)     { return true; }
		if (feature == CLAP_PLUGIN_FEATURE_AUDIO_EFFECT) { return true; }
	}
	return false;
}

[[nodiscard]] static
auto has_instrument_features(ez::nort_t, id::plugin id) -> bool {
	const auto m = DATA_->model.read(ez::nort);
	const auto& plugin = m.plugins.at(id);
	switch (plugin.type) {
		case plugin_type::clap: { return has_instrument_features(plugin.features); }
		case plugin_type::vst3: { return vst3_has_subcategory(plugin.features, "Instrument"); }
		default:                { return false; }
	}
}

[[nodiscard]] static
auto has_rack_features(ez::nort_t, id::plugin id) -> bool {
	const auto m       = DATA_->model.read(ez::nort);
	const auto& plugin = m.plugins.at(id);
	switch (plugin.type) {
		case plugin_type::clap: { return has_rack_features(plugin.features); }
		case plugin_type::vst3: { return vst3_has_subcategory(plugin.features, "Fx") || vst3_has_subcategory(plugin.features, "Analyzer") || vst3_has_subcategory(plugin.features, "Spatial"); }
		default:                { return false; }
	}
}

static
auto set_render_mode(ez::nort_t, id::group group_id, render_mode mode) -> void {
	transact([group_id, mode](model&& m, effects& fx){
		auto group        = m.groups.at(group_id);
		group.render_mode = mode;
		m.groups          = m.groups.insert(group);
		for (const auto sbox_id : group.sandboxes) {
			const auto& sbox = m.sandboxes.at(sbox_id);
			if (is_running(sbox)) {
				fx.add([service = sbox.service, mode] { service->enqueue(scuff::msg::in::set_render_mode{mode}); });
			}
		}
		return m;
	});
}

static
auto set_autosave_callback(ez::nort_t, id::device dev_id, return_bytes fn) -> void {
	transact([dev_id, fn](model&& m, effects&) {
		std::ignore = m.devices.at(dev_id); // Throws if the device doesn't exist.
		m.devices = m.devices.update_if_exists(dev_id, [fn](device dev) {
			dev.autosave_callback = fn;
			return dev;
		});
		return m;
	});
}

static
auto set_autosave_interval(ez::nort_t, id::device dev_id, std::chrono::steady_clock::duration interval) -> void {
	// Zero means as often as possible. Less than that doesn't mean anything.
	if (interval.count() < 0) {
		throw std::runtime_error("The autosave interval can't be negative.");
	}
	transact([dev_id, interval](model&& m, effects& fx) {
		const auto dev = m.devices.at(dev_id);
		m.devices = m.devices.update_if_exists(dev_id, [interval](device dev) {
			dev.autosave_interval = interval;
			return dev;
		});
		if (!exists_remotely(dev)) {
			// It's given the interval when it's created.
			return m;
		}
		fx.add([service = m.sandboxes.at(dev.sbox).service, dev_id, interval] {
			const auto ms = std::chrono::duration<double, std::milli>{interval}.count();
			service->enqueue(scuff::msg::in::set_autosave_interval{dev_id.value, ms});
		});
		return m;
	});
}

static
auto set_track_color(ez::nort_t, id::device dev_id, std::optional<rgba32> color) -> void {
	transact([dev_id, color](model&& m, effects& fx) {
		const auto dev = m.devices.at(dev_id);
		m.devices = m.devices.update_if_exists(dev_id, [color](device dev) {
			dev.track_color = color;
			return dev;
		});
		if (!exists_remotely(dev)) {
			// It's given the color when it's created.
			return m;
		}
		fx.add([service = m.sandboxes.at(dev.sbox).service, dev_id, color] {
			service->enqueue(scuff::msg::in::set_track_color{dev_id.value, color});
		});
		return m;
	});
}

static
auto set_track_name(ez::nort_t, id::device dev_id, std::string_view name) -> void {
	transact([dev_id, name = std::string{name}](model&& m, effects& fx) {
		const auto dev = m.devices.at(dev_id);
		m.devices = m.devices.update_if_exists(dev_id, [&name](device dev) {
			dev.track_name = name;
			return dev;
		});
		if (!exists_remotely(dev)) {
			// It's given the name when it's created.
			return m;
		}
		fx.add([service = m.sandboxes.at(dev.sbox).service, dev_id, name] {
			service->enqueue(scuff::msg::in::set_track_name{dev_id.value, name});
		});
		return m;
	});
}

[[nodiscard]] static
auto get_broken_plugfiles(ez::nort_t) -> std::vector<id::plugfile> {
	std::vector<id::plugfile> out;
	const auto m = DATA_->model.read(ez::nort);
	for (const auto& pf : m.plugfiles) {
		if (!pf.error->empty()) {
			out.push_back(pf.id);
		}
	}
	return out;
}

[[nodiscard]] static
auto get_broken_plugins(ez::nort_t) -> std::vector<id::plugin> {
	std::vector<id::plugin> out;
	const auto m = DATA_->model.read(ez::nort);
	for (const auto& plugin : m.plugins) {
		if (!plugin.error->empty()) {
			out.push_back(plugin.id);
		}
	}
	return out;
}

[[nodiscard]] static
auto is_clap_category(std::string_view str) -> bool {
	if (str == CLAP_PLUGIN_FEATURE_INSTRUMENT) { return true; }
	if (str == CLAP_PLUGIN_FEATURE_AUDIO_EFFECT) { return true; }
	if (str == CLAP_PLUGIN_FEATURE_NOTE_EFFECT) { return true; }
	if (str == CLAP_PLUGIN_FEATURE_NOTE_DETECTOR) { return true; }
	if (str == CLAP_PLUGIN_FEATURE_ANALYZER) { return true; }
	return false;
}

[[nodiscard]] static
auto is_clap_audio_cap(std::string_view str) -> bool {
	if (str == CLAP_PLUGIN_FEATURE_MONO) { return true; }
	if (str == CLAP_PLUGIN_FEATURE_STEREO) { return true; }
	if (str == CLAP_PLUGIN_FEATURE_SURROUND) { return true; }
	if (str == CLAP_PLUGIN_FEATURE_AMBISONIC) { return true; }
	return false;
}

[[nodiscard]] static
auto get_category(const immer::vector<std::string>& features) -> std::string_view {
	for (const auto& feature : features) {
		if (is_clap_category(feature)) return feature;
	}
	return "";
}

[[nodiscard]] static
auto get_subcategory(const immer::vector<std::string>& features) -> std::string_view {
	for (const auto& feature : features) {
		if (is_clap_audio_cap(feature)) continue;
		if (is_clap_category(feature)) continue;
		return feature;
	}
	return "";
}

[[nodiscard]] static
auto get_category(ez::nort_t, id::plugin id) -> std::string {
	const auto m = DATA_->model.read(ez::nort);
	const auto& plugin = m.plugins.at(id);
	switch (plugin.type) {
		case plugin_type::clap: { return std::string{get_category(plugin.features)}; }
		case plugin_type::vst3: { return std::string{get_vst3_category(plugin.features)}; }
		default:                { throw std::runtime_error("Unknown plugin type."); }
	}
}

[[nodiscard]] static
auto get_subcategory(ez::nort_t, id::plugin id) -> std::string {
	const auto m = DATA_->model.read(ez::nort);
	const auto& plugin = m.plugins.at(id);
	switch (plugin.type) {
		case plugin_type::clap: { return std::string{get_subcategory(plugin.features)}; }
		case plugin_type::vst3: { return std::string{get_vst3_subcategory(plugin.features)}; }
		default:                { throw std::runtime_error("Unknown plugin type."); }
	}
}

[[nodiscard]] static
auto get_devices(ez::nort_t, id::sandbox sbox_id) -> std::vector<id::device> {
	const auto m     = DATA_->model.read(ez::nort);
	const auto& sbox = m.sandboxes.at(sbox_id);
	std::vector<id::device> out;
	for (const auto dev_id : sbox.devices) {
		out.push_back(dev_id);
	}
	return out;
}

static
auto gui_hide(ez::nort_t, id::device dev) -> void {
	const auto m       = DATA_->model.read(ez::nort);
	const auto& device = m.devices.at(dev);
	const auto& sbox   = m.sandboxes.at(device.sbox);
	if (!exists_remotely(device)) {
		return; // Its sandbox doesn't have it, so it has no editor to hide.
	}
	sbox.service->enqueue(scuff::msg::in::device_gui_hide{dev.value});
}

static
auto gui_show(ez::nort_t, id::device dev) -> void {
	const auto m       = DATA_->model.read(ez::nort);
	const auto& device = m.devices.at(dev);
	const auto& sbox   = m.sandboxes.at(device.sbox);
	if (!exists_remotely(device)) {
		return; // Its sandbox doesn't have it, so there's no editor to show.
	}
	sbox.service->enqueue(scuff::msg::in::device_gui_show{dev.value});
}

[[nodiscard]] static
auto was_created_successfully(ez::nort_t, id::device dev) -> bool {
	return DATA_->model.read(ez::nort).devices.at(dev).flags.value & client_device_flags::has_remote;
}

[[nodiscard]] static
auto create_group(ez::nort_t, void* parent_window_handle, const audio_config& config) -> id::group {
	if (!scuff::is_valid(config)) {
		throw std::runtime_error("Invalid audio config.");
	}
	const auto group_id = id::group{id_gen_++};
	// The shared memory is created before the model is touched, so a failure here leaves the model alone.
	scuff::group group;
	group.id                   = group_id;
	group.parent_window        = os::get_window_id(parent_window_handle);
	group.config               = config;
	group.service              = std::make_shared<group_service>();
	group.service->zeros.assign(scuff::floats_per_buffer(config), 0.0f);
	group.service->event_backlog.reserve(group_service::EVENT_BACKLOG_SIZE);
	group.service->shm         = shm::create_group(shm::make_group_id(DATA_->instance_id, group.id), true, config);
	group.service->signaler    = {&group.service->shm.signaling, &group.service->shm.data->signaling};
	transact([group](model&& m, effects&){
		m.groups = m.groups.insert(group);
		return m;
	});
	return group_id;
}

static
auto is_scanning(ez::safe_t) -> bool {
	return DATA_->scanning;
}

static
auto get_value_async(ez::nort_t, id::device dev_id, idx::param param, return_double fn) -> void {
	const auto& m       = DATA_->model.read(ez::nort);
	const auto& device  = m.devices.at(dev_id);
	const auto& sbox    = m.sandboxes.at(device.sbox);
	const auto wrapper = [group = sbox.group, fn](request_result<double> value) -> void {
		ui::enqueue(ez::nort, group, [value, fn](const group_ui&){ fn(value); });
	};
	if (!exists_remotely(device)) {
		wrapper(std::unexpected{not_in_sandbox_error(m, device)});
		return;
	}
	const auto deadline = sbox.service->request_deadline(std::chrono::milliseconds{REQUEST_TIMEOUT_MS}, request_speed::quick);
	const auto callback = sbox.service->return_buffers.doubles.put(wrapper, deadline);
	sbox.service->enqueue(scuff::msg::in::get_param_value{dev_id.value, param.value, callback});
}

// A synchronous request which got no answer. Either the sandbox has gone, or it took too long.
[[noreturn]] static
auto throw_no_answer(id::sandbox sbox_id, std::string_view what) -> void {
	if (is_gone(sbox_id)) {
		throw std::runtime_error(std::format("{} {}", what, to_string(request_error::sandbox_not_running)));
	}
	throw std::runtime_error(std::format("{} {}", what, to_string(request_error::timed_out)));
}

static
auto get_value(ez::nort_t, id::device dev_id, idx::param param) -> double {
	blocking_sandbox_operation<request_result<double>> bso;
	const auto m        = DATA_->model.read(ez::nort);
	const auto& device  = m.devices.at(dev_id);
	const auto& sbox    = m.sandboxes.at(device.sbox);
	if (!exists_remotely(device)) {
		throw std::runtime_error(std::format("The device couldn't provide the value. {}", to_string(not_in_sandbox_error(m, device))));
	}
	const auto deadline = sbox.service->request_deadline(std::chrono::milliseconds{REQUEST_TIMEOUT_MS}, request_speed::quick);
	const auto callback = sbox.service->return_buffers.doubles.put(bso.make_fn(), deadline);
	sbox.service->enqueue(scuff::msg::in::get_param_value{dev_id.value, param.value, callback});
	const auto result = bso.wait([sbox_id = sbox.id]{ return is_gone(sbox_id); }, [sbox_id = sbox.id]{ return last_request_deadline(sbox_id); });
	if (!result) {
		throw_no_answer(sbox.id, "The device couldn't provide the value.");
	}
	if (!*result) {
		throw std::runtime_error(std::format("The device couldn't provide the value. {}", to_string(result->error())));
	}
	return **result;
}

[[nodiscard]] static
auto get_port_info(ez::nort_t, id::device dev_id) -> device_port_info {
	return DATA_->model.read(ez::nort).devices.at(dev_id).port_info;
}

[[nodiscard]] static
auto get_info(ez::nort_t, id::device dev_id, idx::param param) -> client_param_info {
	const auto m   = DATA_->model.read(ez::nort);
	const auto dev = m.devices.at(dev_id);
	if (param.value >= dev.param_info.size()) {
		throw std::runtime_error("Invalid parameter index.");
	}
	return dev.param_info[param.value];
}

static
auto push_event(ez::nort_t, id::device dev, const scuff::event& event) -> void {
	if (!scuff::is_valid(event)) {
		// The sandbox would drop it (it can't do anything with it), so it's an error here and now, where the host can see it.
		throw std::runtime_error("Invalid event: its header's event_type isn't its type's, or it's a sysex event bigger than MAX_SYSEX_SIZE.");
	}
	const auto m       = DATA_->model.read(ez::nort);
	const auto& device = m.devices.at({dev});
	if (!exists_remotely(device)) {
		// The sandbox doesn't have the device, and hasn't been asked to make it (its plugin isn't known, its creation
		// failed, or its sandbox is being restarted.) The event would go nowhere, so it isn't sent.
		return;
	}
	const auto& sbox   = m.sandboxes.at(device.sbox);
	if (const auto t = std::get_if<scuff::events::transport>(&event)) {
		// Remembered, like the ones given to audio_process. It gets to the sandbox in the next cycle (at the start.)
		if (const auto group = m.groups.find(sbox.group)) {
			const auto epoch = group->service->last_epoch.load(std::memory_order_relaxed) + 1;
			group->service->record_transport(sent_transport{dev, *t, epoch, 0});
		}
	}
	sbox.service->enqueue(scuff::msg::in::event{dev.value, event});
}

[[nodiscard]] static
auto get_path(ez::nort_t, id::plugfile plugfile) -> std::filesystem::path {
	return *DATA_->model.read(ez::nort).plugfiles.at({plugfile}).path;
}

[[nodiscard]] static
auto get_plugfile(ez::nort_t, id::plugin plugin) -> id::plugfile {
	return DATA_->model.read(ez::nort).plugins.at({plugin}).plugfile;
}

[[nodiscard]] static
auto get_error(ez::nort_t, id::device dev) -> std::string {
	return *DATA_->model.read(ez::nort).devices.at(dev).error;
}

[[nodiscard]] static
auto get_error(ez::nort_t, id::plugfile plugfile) -> std::string {
	return *DATA_->model.read(ez::nort).plugfiles.at({plugfile}).error;
}

[[nodiscard]] static
auto get_error(ez::nort_t, id::plugin plugin) -> std::string {
	return *DATA_->model.read(ez::nort).plugins.at({plugin}).error;
}

[[nodiscard]] static
auto get_ext_id(ez::nort_t, id::plugin plugin) -> ext::id::plugin {
	return DATA_->model.read(ez::nort).plugins.at(plugin).ext_id;
}

[[nodiscard]] static
auto get_latency(ez::nort_t, id::device dev_id) -> uint32_t {
	return DATA_->model.read(ez::nort).devices.at(dev_id).latency;
}

[[nodiscard]] static
auto get_name(ez::nort_t, id::plugin plugin) -> std::string {
	return *DATA_->model.read(ez::nort).plugins.at({plugin}).name;
}

[[nodiscard]] static
auto get_plugin_ext_id(ez::nort_t, id::device dev) -> ext::id::plugin {
	return DATA_->model.read(ez::nort).devices.at(dev).plugin_ext_id;
}

static
auto get_value_text_async(ez::nort_t, id::device dev_id, idx::param param, double value, return_string fn) -> void {
	const auto m     = DATA_->model.read(ez::nort);
	const auto& dev  = m.devices.at(dev_id);
	const auto& sbox = m.sandboxes.at(dev.sbox);
	const auto wrapper = [group = sbox.group, fn](request_result<std::string_view> text) -> void {
		// The text has to outlive the message it came in.
		auto owned = text.transform([](std::string_view t) { return std::string{t}; });
		ui::enqueue(ez::nort, group, [owned = std::move(owned), fn](const group_ui&){
			fn(owned.transform([](const std::string& t) { return std::string_view{t}; }));
		});
	};
	if (!exists_remotely(dev)) {
		wrapper(std::unexpected{not_in_sandbox_error(m, dev)});
		return;
	}
	const auto deadline = sbox.service->request_deadline(std::chrono::milliseconds{REQUEST_TIMEOUT_MS}, request_speed::quick);
	const auto callback = sbox.service->return_buffers.strings.put(wrapper, deadline);
	sbox.service->enqueue(scuff::msg::in::get_param_value_text{dev_id.value, param.value, value, callback});
}

[[nodiscard]] static
auto get_value_text(ez::nort_t, id::device dev_id, idx::param param, double value) -> std::string {
	blocking_sandbox_operation<request_result<std::string>> bso;
	const auto m        = DATA_->model.read(ez::nort);
	const auto& dev     = m.devices.at(dev_id);
	const auto& sbox    = m.sandboxes.at(dev.sbox);
	if (!exists_remotely(dev)) {
		throw std::runtime_error(std::format("The device couldn't provide the value text. {}", to_string(not_in_sandbox_error(m, dev))));
	}
	// The text is allowed to be empty. We know the reply arrived because the result is set.
	const auto deadline = sbox.service->request_deadline(std::chrono::milliseconds{REQUEST_TIMEOUT_MS}, request_speed::quick);
	const auto callback = sbox.service->return_buffers.strings.put(bso.make_fn<request_result<std::string_view>>(), deadline);
	sbox.service->enqueue(scuff::msg::in::get_param_value_text{dev_id.value, param.value, value, callback});
	const auto result = bso.wait([sbox_id = sbox.id]{ return is_gone(sbox_id); }, [sbox_id = sbox.id]{ return last_request_deadline(sbox_id); });
	if (!result) {
		throw_no_answer(sbox.id, "The device couldn't provide the value text.");
	}
	if (!*result) {
		throw std::runtime_error(std::format("The device couldn't provide the value text. {}", to_string(result->error())));
	}
	return **result;
}

[[nodiscard]] static
auto get_vendor(ez::nort_t, id::plugin plugin) -> std::string {
	return *DATA_->model.read(ez::nort).plugins.at({plugin}).vendor;
}

[[nodiscard]] static
auto get_version(ez::nort_t, id::plugin plugin) -> std::string {
	return *DATA_->model.read(ez::nort).plugins.at({plugin}).version;
}

static
// If the sandbox stops before it replies then fn is called with request_error::sandbox_not_running.
auto load_async(ez::nort_t, const model& m, const scuff::device& dev, const scuff::bytes& state, return_load_device_result fn) -> void {
	const auto sbox     = m.sandboxes.at(dev.sbox);
	const auto deadline = sbox.service->request_deadline(state_request_timeout(state.size()), request_speed::slow);
	// Once the state has been loaded, it's the one to restore the device with if the sandbox has to be restarted. Most
	// plugins don't report a change of state which the host made, so otherwise a restart would bring back the state
	// from before the load. (The sandbox autosaves after a load too, which replaces this with what the plugin made of
	// it.)
	const auto wrapper = [dev_id = dev.id, state, fn](load_device_result result) {
		if (result) { update_saved_state_with_returned_bytes(ez::nort, dev_id, state); }
		fn(result);
	};
	const auto callback = sbox.service->return_buffers.device_load_results.put(wrapper, deadline);
	sbox.service->enqueue(msg::in::device_load{dev.id.value, state, callback});
}

// A state which is too big to send to a sandbox in one message.
static
auto check_state_size(const scuff::bytes& state) -> void {
	if (state.size() > MAX_STATE_SIZE) {
		throw std::runtime_error(std::format("The state is too big ({} bytes.) The limit is {} bytes.", state.size(), size_t(MAX_STATE_SIZE)));
	}
}

[[nodiscard]] static
// A device which its running sandbox doesn't have, and hasn't been asked to make (see exists_remotely), can't be given a
// state now. The state is kept instead, as the device's saved state: it's what save returns, and the device is created
// with it if it's created later (when a scan finds its plugin, or its sandbox is restarted.) Returns false, and keeps
// nothing, for a device which its sandbox has (or has been asked to make), which the state has to be sent to, and for a
// sandbox which isn't running, which fails the request as usual.
auto keep_state_for_later(ez::nort_t, id::device dev_id, const scuff::bytes& state) -> bool {
	auto kept = false;
	transact([dev_id, &state, &kept](model&& m, effects&) {
		auto dev = m.devices.at(dev_id);
		if (exists_remotely(dev) || not_in_sandbox_error(m, dev) == request_error::sandbox_not_running) {
			return m;
		}
		dev.last_saved_state = state;
		m.devices = m.devices.insert(dev);
		kept      = true;
		return m;
	});
	return kept;
}

static
auto load_async(ez::nort_t, id::device dev_id, const scuff::bytes& state, return_load_device_result fn) -> void {
	check_state_size(state);
	const auto group = [dev_id] {
		const auto m = DATA_->model.read(ez::nort);
		return m.sandboxes.at(m.devices.at(dev_id).sbox).group;
	}();
	if (keep_state_for_later(ez::nort, dev_id, state)) {
		ui::enqueue(ez::nort, group, [fn](const group_ui&){ fn(load_device_result{}); });
		return;
	}
	const auto m    = DATA_->model.read(ez::nort);
	const auto& dev = m.devices.at(dev_id);
	// The return callback will be called in the poll thread so this wrapper
	// is to pass it back to the UI thread to be called there instead.
	const auto wrapper = [group, fn](load_device_result result) {
		ui::enqueue(ez::nort, group, [result, fn](const group_ui&){ fn(result); });
	};
	load_async(ez::nort, m, dev, state, wrapper);
}

static
auto panic(ez::nort_t) -> void {
	const auto m = DATA_->model.read(ez::nort);
	for(const auto& group : m.groups) {
		for(const auto& sbox_id : group.sandboxes) {
			const auto& sbox = m.sandboxes.at(sbox_id);
			if(is_running(sbox)) {
				sbox.service->enqueue(scuff::msg::in::panic{});
			}
		}
	}
}

// Creates the shared memory for a sandbox and then launches the sandbox process which will open it.
// The process is launched last, so it can never run ahead of the shared memory it needs.
[[nodiscard]] static
auto launch_sandbox(const scuff::group& group, id::sandbox sbox_id, int generation, const std::filesystem::path& sbox_exe_path) -> std::shared_ptr<sandbox_service> {
	const auto group_shmid   = group.service->shm.seg.id;
	const auto sandbox_shmid = shm::make_sandbox_id(DATA_->instance_id, sbox_id, generation);
	const auto exe_args      = make_sbox_exe_args(std::to_string(os::get_process_id()), group_shmid, sandbox_shmid, group.parent_window);
	auto service             = std::make_shared<sandbox_service>(shm::create_sandbox(sandbox_shmid, true));
	// The same way as the scanner is started (so on Windows there's no console window.) The sandbox has no use for the
	// host's input. Its output is left alone, because that's where its log goes. (File descriptors which the client
	// opens itself are close-on-exec. Closing every other descriptor in the child, which boost::process's limit_handles
	// does, isn't safe in a multithreaded process: it allocates memory between fork and exec.)
	service->set_process(os::start_child_process(sbox_exe_path, exe_args, bp::v1::std_in < bp::v1::null));
	if (!service->is_alive()) {
		throw std::runtime_error("Failed to launch sandbox process.");
	}
	return service;
}

static
auto restart(ez::nort_t, id::sandbox sbox_id, const std::filesystem::path& sbox_exe_path) -> void {
	// The new process's shared memory is named after the sandbox's generation, so two restarts of the same sandbox
	// at once would both try to make the same one. Restarts are quick (the old process is stopped in the background.)
	auto restart_lock    = std::lock_guard{DATA_->restart_mutex};
	const auto current   = DATA_->model.read(ez::nort);
	const auto& sandbox0 = current.sandboxes.at(sbox_id);
	const auto& group0   = current.groups.at(sandbox0.group);
	// A restarted sandbox gets a new process, new shared memory and new message queues. Nothing at all
	// is carried over from the one that has gone, which may have died half way through anything.
	// This can throw but nothing has been changed yet if it does.
	const auto new_service = launch_sandbox(group0, sbox_id, sandbox0.generation + 1, sbox_exe_path);
	scuff::sandbox restarted;
	transact([sbox_id, new_service, &restarted](model&& m, effects& fx) {
		auto sandbox      = m.sandboxes.at(sbox_id);
		const auto group  = m.groups.at(sandbox.group);
		const auto old    = sandbox.service;
		sandbox.service   = new_service;
		sandbox.generation++;
		sandbox.flags.value |= sandbox_flags::launched;
		sandbox.flags.value &= ~sandbox_flags::confirmed_active;
		sandbox.activation = 0;
		m.sandboxes = m.sandboxes.insert(sandbox);
		restarted   = sandbox;
		std::vector<id::device> restorable;
		for (const auto dev_id : sandbox.devices) {
			m.devices = m.devices.update_if_exists(dev_id, [&](device dev) {
				// The remote counterpart is gone. A new one will be made if we know how to.
				dev.flags.value &= ~(client_device_flags::has_remote | client_device_flags::create_sent);
				dev.editor_window_native_handle = nullptr;
				dev.service = std::make_shared<device_service>();
				// (A duplicate which is waiting for its source's state is created when the state arrives, see
				// duplicate_async. Creating it now as well would create it twice.)
				const auto awaiting = dev.flags.value & client_device_flags::awaiting_source_state;
				if (!awaiting && dev.plugin && m.plugins.find(dev.plugin) && m.plugfiles.find(m.plugins.at(dev.plugin).plugfile)) {
					dev.flags.value |= client_device_flags::create_sent;
					restorable.push_back(dev.id);
				}
				return dev;
			});
		}
		auto old_sbox    = sandbox;
		old_sbox.service = old;
		fx.add([old, shmids = get_device_shmids(old_sbox)] {
			// The old process is asked to shut down cleanly. (If it's stuck, it's killed soon.)
			retire(old, shmids);
		});
		for (const auto dev_id : restorable) {
			const auto dev      = m.devices.at(dev_id);
			const auto plugin   = m.plugins.at(dev.plugin);
			const auto plugfile = m.plugfiles.at(plugin.plugfile);
			// The device is created with the state it last saved, before the sandbox is activated (see queue_activation
			// below), so it never processes anything with the plugin's default state. Its creation is reported once the
			// state has been loaded.
			const auto with_created_device = [dev_id](create_device_result result) {
				if (!result && result.error().error == request_error::sandbox_not_running) {
					// The new process has stopped too (or it has been restarted again.) That's reported some other way.
					return;
				}
				const auto m   = DATA_->model.read(ez::nort);
				const auto dev = m.devices.find(dev_id);
				if (!dev) {
					return;
				}
				const auto sbox = m.sandboxes.at(dev->sbox);
				// A device which was created, but whose state couldn't be loaded, has still been restored, with the
				// plugin's default state.
				const auto created = result || has_remote(*dev);
				ui::on_device_late_create(ez::nort, sbox, created ? create_device_result{dev_id} : result);
				if (!created) {
					ui::error(ez::nort, sbox, std::format("Failed to restore device {} after sandbox restart.", dev_id.value));
					return;
				}
				if (!result) {
					ui::error(ez::nort, sbox, std::format("Failed to restore the state of device {} after sandbox restart: {}", dev_id.value, to_string(result.error().error)));
				}
			};
			fx.add([service = new_service, gs = group.service, dev, path = *plugfile.path, has_gui = plugin.has_gui, with_created_device] {
				// (A device which has never been saved has nothing to load. Most plugins consider an empty state to be an
				// error.)
				send_device_create(*service, dev.id, dev.type, path, dev.plugin_ext_id, has_gui, *dev.last_saved_state, with_created_device, [dev_id = dev.id](request_error reason) { ui::late_create_state_load_failed(ez::nort, dev_id, reason); });
				// Whatever the host told the old device, the new one is told too.
				send_device_settings(*service, dev);
				// And it's where the transport is now, as if it had been there all along. (The sandbox moves the
				// transport on from the cycle it was sent in. The new process hasn't been activated yet, so the device is
				// inactive when it gets this, see queue_activation below.)
				if (const auto t = gs->get_last_transport(dev.id)) {
					service->enqueue(scuff::msg::in::device_transport{dev.id.value, t->event, t->epoch, t->time});
				}
			});
		}
		// Connections between the devices in the sandbox are made again, after the devices are created. A connection
		// to a device which isn't being created now, but still exists, is kept: it can be created later (its plugin
		// isn't known yet, or it's a duplicate waiting for its source's state), and the connection is made when both
		// ends exist (see connections_to_make.) Only a connection to a device which has gone is forgotten.
		for (const auto& conn : sandbox.conns) {
			const auto restored = [&restorable](id::device id) { return std::ranges::find(restorable, id) != restorable.end(); };
			const auto keep     = [&](id::device id) { return restored(id) || m.devices.find(id) != nullptr; };
			if (!keep(conn.out_dev_id) || !keep(conn.in_dev_id)) {
				m.sandboxes = m.sandboxes.update_if_exists(sbox_id, [conn](scuff::sandbox sbox) {
					sbox.conns = sbox.conns.erase(conn);
					return sbox;
				});
				continue;
			}
			if (!restored(conn.out_dev_id) || !restored(conn.in_dev_id)) {
				continue; // Kept for later.
			}
			fx.add([service = new_service, conn] {
				service->enqueue(scuff::msg::in::device_connect{conn.out_dev_id.value, conn.out_port, conn.in_dev_id.value, conn.in_port});
			});
		}
		// Don't activate a group that was never activated. The sample rate would be zero.
		if (group.flags.value & group_flags::is_active) {
			m = queue_activation(std::move(m), fx, sbox_id, group);
		}
		return m;
	});
	// The old process's shared memory lasts as long as anything refers to it, and the model's old versions do. Many
	// restarts in a row shouldn't have to wait for the next collection to let go of it (shared memory can be scarce.)
	DATA_->model.gc(ez::nort);
	ui::on_sbox_started(ez::nort, restarted);
}

[[nodiscard]] static
auto load(ez::nort_t, id::device dev_id, const scuff::bytes& bytes) -> load_device_result {
	check_state_size(bytes);
	if (keep_state_for_later(ez::nort, dev_id, bytes)) {
		return {};
	}
	blocking_sandbox_operation<load_device_result> bso;
	// The callback is called by the poll thread. Nobody would be calling ui_update while we wait.
	const auto m       = DATA_->model.read(ez::nort);
	const auto& dev    = m.devices.at(dev_id);
	const auto sbox_id = dev.sbox;
	load_async(ez::nort, m, dev, bytes, bso.make_fn());
	const auto result = bso.wait([sbox_id]{ return is_gone(sbox_id); }, [sbox_id]{ return last_request_deadline(sbox_id); });
	if (!result) {
		return std::unexpected{no_answer_error(sbox_id)};
	}
	return *result;
}

[[nodiscard]] static
auto save(ez::nort_t, id::device dev_id) -> scuff::bytes {
	blocking_sandbox_operation<request_result<scuff::bytes>> bso;
	const auto m    = DATA_->model.read(ez::nort);
	const auto& dev = m.devices.at(dev_id);
	const auto sbox = m.sandboxes.at(dev.sbox);
	if (!exists_remotely(dev)) {
		const auto state = local_state(m, dev);
		if (!state) {
			throw std::runtime_error(std::format("The device couldn't be saved. {}", to_string(state.error())));
		}
		return *state;
	}
	auto fn         = bso.make_fn<const request_result<scuff::bytes>&>();
	auto wrapper_fn = [dev_id = dev.id, fn](const request_result<scuff::bytes>& state){
		// If there's no new state, the one we have is kept.
		if (state) { update_saved_state_with_returned_bytes(ez::nort, dev_id, *state); }
		fn(state);
	};
	// The size of the state is not known until it arrives so allow for twice what the last one was.
	const auto deadline = sbox.service->request_deadline(state_request_timeout(2 * dev.last_saved_state->size()), request_speed::slow);
	sbox.service->enqueue(msg::in::device_request_state{dev.id.value, sbox.service->return_buffers.states.put(wrapper_fn, deadline)});
	const auto result = bso.wait([sbox_id = sbox.id]{ return is_gone(sbox_id); }, [sbox_id = sbox.id]{ return last_request_deadline(sbox_id); });
	if (!result) {
		throw_no_answer(sbox.id, "The device couldn't be saved.");
	}
	if (!*result) {
		throw std::runtime_error(std::format("The device couldn't be saved. {}", to_string(result->error())));
	}
	return **result;
}

static
auto do_scan(ez::nort_t, const std::filesystem::path& scan_exe_path, scan_flags flags, const std::vector<std::filesystem::path>& additional_search_paths) -> void {
	auto lock = std::lock_guard{DATA_->scan_mutex};
	scan_::stop_if_it_is_already_running();
	scan_::start(scan_exe_path, flags, additional_search_paths);
}

[[nodiscard]] static
auto add_sandbox_to_group(model m, id::group group, id::sandbox sbox) -> model {
	m.groups = m.groups.update_if_exists(group, [sbox](scuff::group g) {
		g.sandboxes = g.sandboxes.insert(sbox);
		return g;
	});
	return m;
}

[[nodiscard]] static
auto remove_sandbox_from_group(model&& m, id::group group, id::sandbox sbox) -> model {
	m.groups = m.groups.update_if_exists(group, [sbox](scuff::group g) {
		g.sandboxes = g.sandboxes.erase(sbox);
		return g;
	});
	return m;
}

[[nodiscard]] static
auto create_sandbox(ez::nort_t, id::group group_id, const std::filesystem::path& sbox_exe_path) -> id::sandbox {
	const auto sbox_id = id::sandbox{id_gen_++};
	// The shared memory is created, and then the process launched, before the model is touched.
	// If the transaction fails, the sandbox service goes away and takes the process with it.
	const auto group = DATA_->model.read(ez::nort).groups.at(group_id);
	sandbox sbox;
	sbox.id         = sbox_id;
	sbox.group      = group_id;
	sbox.service    = launch_sandbox(group, sbox_id, 0, sbox_exe_path);
	sbox.flags.value |= sandbox_flags::launched;
	transact([sbox](model&& m, effects& fx){
		const auto group = m.groups.at(sbox.group); // A copy: m is moved below.
		m.sandboxes = m.sandboxes.insert(sbox);
		m = add_sandbox_to_group(std::move(m), sbox.group, sbox.id);
		if (group.flags.value & group_flags::is_active) {
			// The group is already active so the new sandbox needs to be brought up to speed.
			m = queue_activation(std::move(m), fx, sbox.id, group);
		}
		return m;
	});
	ui::on_sbox_started(ez::nort, sbox);
	return sbox_id;
}

[[nodiscard]] static auto is_marked_for_delete(const group& g) -> bool { return g.flags.value & group_flags::marked_for_delete; } 
[[nodiscard]] static auto is_marked_for_delete(const sandbox& s) -> bool { return s.flags.value & sandbox_flags::marked_for_delete; } 
[[nodiscard]] static auto is_ready_to_erase(const group& g) -> bool { return is_marked_for_delete(g) && g.sandboxes.empty(); } 
[[nodiscard]] static auto is_ready_to_erase(const sandbox& s) -> bool { return is_marked_for_delete(s) && s.devices.empty(); } 
[[nodiscard]] static auto mark_for_delete(group&& g) -> group { g.flags.value |= group_flags::marked_for_delete; return g; }
[[nodiscard]] static auto mark_for_delete(sandbox&& s) -> sandbox { s.flags.value |= sandbox_flags::marked_for_delete; return s; }

[[nodiscard]] static
auto mark_for_delete(model&& m, id::group group_id) -> model {
	auto group = m.groups.at(group_id);
	group = mark_for_delete(std::move(group));
	m.groups = m.groups.insert(group);
	return m;
}

[[nodiscard]] static
auto mark_for_delete(model&& m, id::sandbox sbox_id) -> model {
	auto sbox = m.sandboxes.at(sbox_id);
	sbox = mark_for_delete(std::move(sbox));
	m.sandboxes = m.sandboxes.insert(sbox);
	return m;
}

[[nodiscard]] static
auto actually_erase(model&& m, id::group group_id) -> model {
	m.groups = m.groups.erase(group_id);
	return m;
}

[[nodiscard]] static
auto actually_erase(model&& m, effects& fx, id::sandbox sbox_id) -> model {
	const auto sbox  = m.sandboxes.at(sbox_id);
	// The process is asked to shut down cleanly (after it has dealt with everything it has already been sent.)
	fx.add([service = sbox.service, shmids = get_device_shmids(sbox)] {
		retire(service, shmids);
	});
	m = remove_sandbox_from_group(std::move(m), sbox.group, sbox_id);
	m.sandboxes = m.sandboxes.erase(sbox_id);
	const auto group = m.groups.at(sbox.group);
	if (is_ready_to_erase(group)) {
		m = actually_erase(std::move(m), group.id);
	}
	return m;
}

[[nodiscard]] static
auto actually_erase(model&& m, effects& fx, id::device dev_id) -> model {
	const auto dev = m.devices.at(dev_id);
	if (const auto sbox = m.sandboxes.find(dev.sbox)) {
		if (exists_remotely(dev)) {
			// Tell the sandbox to get rid of its counterpart. If it hasn't said that it has made it yet, it will have
			// by the time it gets this. (Messages are handled in order.)
			fx.add([service = sbox->service, dev_id] { service->enqueue(msg::in::device_erase{dev_id.value}); });
		}
		if (const auto group = m.groups.find(sbox->group)) {
			fx.add([gs = group->service, dev_id] { gs->forget_transport(dev_id); });
		}
		// Forget any connections that the device is part of. (The sandbox forgets its own when it erases the device.)
		m.sandboxes = m.sandboxes.update_if_exists(sbox->id, [dev_id](scuff::sandbox sbox) {
			// Iterated over a copy, because sbox.conns is replaced on the way.
			const auto conns = sbox.conns;
			for (const auto& conn : conns) {
				if (conn.in_dev_id == dev_id || conn.out_dev_id == dev_id) {
					sbox.conns = sbox.conns.erase(conn);
				}
			}
			return sbox;
		});
		m.groups = m.groups.update_if_exists(sbox->group, [dev_id](scuff::group group) {
			// Iterated over a copy, because group.cross_sbox_conns is replaced on the way.
			const auto conns = group.cross_sbox_conns;
			for (const auto& conn : conns) {
				if (conn.in_dev_id == dev_id || conn.out_dev_id == dev_id) {
					group.cross_sbox_conns = group.cross_sbox_conns.erase(conn);
				}
			}
			return group;
		});
	}
	m = remove_device_from_sandbox(std::move(m), dev.sbox, dev_id);
	m.devices = m.devices.erase(dev_id);
	if (const auto sbox = m.sandboxes.find(dev.sbox); sbox && is_ready_to_erase(*sbox)) {
		m = actually_erase(std::move(m), fx, sbox->id);
	}
	return m;
}

[[nodiscard]] static
auto erase(model&& m, id::group group_id) -> model {
	auto group = m.groups.at(group_id);
	if (group.sandboxes.empty()) { return actually_erase(std::move(m), group_id); }
	else                         { return mark_for_delete(std::move(m), group_id); }
}

[[nodiscard]] static
auto erase(model&& m, effects& fx, id::sandbox sbox_id) -> model {
	auto sbox = m.sandboxes.at(sbox_id);
	if (sbox.devices.empty()) { return actually_erase(std::move(m), fx, sbox_id); }
	else                      { return mark_for_delete(std::move(m), sbox_id); }
}

static auto erase(ez::nort_t, id::group group_id) -> void  { transact([group_id](model&& m, effects&){ return erase(std::move(m), group_id); }); }
static auto erase(ez::nort_t, id::sandbox sbox_id) -> void { transact([sbox_id](model&& m, effects& fx){ return erase(std::move(m), fx, sbox_id); }); }
static auto erase(ez::nort_t, id::device dev_id) -> void   { transact([dev_id](model&& m, effects& fx){ return actually_erase(std::move(m), fx, dev_id); }); }

[[nodiscard]] static
auto get_working_plugins(ez::nort_t) -> std::vector<id::plugin> {
	std::vector<id::plugin> out;
	const auto m = DATA_->model.read(ez::nort);
	for (const auto& plugin : m.plugins) {
		if (plugin.error->empty()) {
			out.push_back(plugin.id);
		}
	}
	return out;
}

// Reference counting is part of the model, so a count can never be out of step with the thing it counts.
// Reference counting something which doesn't exist (any more) does nothing. This has to be so,
// because handles are released by destructors which have nowhere to report an error to.
auto ref(ez::nort_t, id::device id) -> void {
	transact([id](model&& m, effects&) {
		m.devices = m.devices.update_if_exists(id, [](device x) { x.ref_count++; return x; });
		return m;
	});
}

auto ref(ez::nort_t, id::group id) -> void {
	transact([id](model&& m, effects&) {
		m.groups = m.groups.update_if_exists(id, [](scuff::group x) { x.ref_count++; return x; });
		return m;
	});
}

auto ref(ez::nort_t, id::sandbox id) -> void {
	transact([id](model&& m, effects&) {
		m.sandboxes = m.sandboxes.update_if_exists(id, [](sandbox x) { x.ref_count++; return x; });
		return m;
	});
}

auto unref(ez::nort_t, id::device id) -> void {
	if (!DATA_) { return; }
	transact([id](model&& m, effects& fx) {
		const auto dev = m.devices.find(id);
		if (!dev) {
			return m;
		}
		if (dev->ref_count > 1) {
			m.devices = m.devices.update_if_exists(id, [](device x) { x.ref_count--; return x; });
			return m;
		}
		return actually_erase(std::move(m), fx, id);
	});
}

auto unref(ez::nort_t, id::group id) -> void {
	if (!DATA_) { return; }
	transact([id](model&& m, effects&) {
		const auto group = m.groups.find(id);
		if (!group) {
			return m;
		}
		if (group->ref_count > 1) {
			m.groups = m.groups.update_if_exists(id, [](scuff::group x) { x.ref_count--; return x; });
			return m;
		}
		return erase(std::move(m), id);
	});
}

auto unref(ez::nort_t, id::sandbox id) -> void {
	if (!DATA_) { return; }
	transact([id](model&& m, effects& fx) {
		const auto sbox = m.sandboxes.find(id);
		if (!sbox) {
			return m;
		}
		if (sbox->ref_count > 1) {
			m.sandboxes = m.sandboxes.update_if_exists(id, [](sandbox x) { x.ref_count--; return x; });
			return m;
		}
		return erase(std::move(m), fx, id);
	});
}

[[nodiscard]] static
auto get_lock_file_path(int pid) -> fs::path {
	return shm::get_shm_emulation_root_dir(fu::detail::os::get_data_home_dir()) / std::format("{}.lock", pid);
}

// Whether the client process with this ID has gone, so the things it left behind can be removed. Each client holds a
// lock file for as long as it's alive, which can't be fooled by its process ID being given to another process, or by
// another process with the same ID in a different PID namespace. Clients which didn't make one (older versions) are
// asked about by process ID instead.
[[nodiscard]] static
auto client_has_gone(int pid) -> bool {
	switch (os::get_lock_state(get_lock_file_path(pid))) {
		case os::lock_state::held:    return false;
		case os::lock_state::free:    return true;
		case os::lock_state::no_lock: return pid != os::get_process_id() && !os::process_is_running(pid);
	}
	return false;
}

// Parses "<pid>" at the start of `text`, up to `end_char` (or the end.)
[[nodiscard]] static
auto parse_pid(std::string_view text, char end_char) -> std::optional<int> {
	text = text.substr(0, text.find(end_char));
	int pid = 0;
	const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), pid);
	if (ec != std::errc{} || ptr != text.data() + text.size() || text.empty()) {
		return std::nullopt;
	}
	return pid;
}

// The file in a client process's folder where the names of the IPC objects it creates are recorded (see
// ipc::set_record_file.)
static constexpr auto IPC_RECORD_FILE_NAME = "ipc-objects";

auto make_shm_emulation_process_folder() -> void {
	const auto dir = shm::get_shm_emulation_process_dir(fu::detail::os::get_data_home_dir(), std::to_string(os::get_process_id()));
	fs::create_directories(dir);
	ipc::set_record_file(dir / IPC_RECORD_FILE_NAME);
}

// The folders (and lock files) of client processes which have gone. If `only_pid` is given, only that process's.
auto cleanup_shm_emulation_folders(std::optional<int> only_pid = std::nullopt) -> void {
	try {
		const auto root_dir = shm::get_shm_emulation_root_dir(fu::detail::os::get_data_home_dir());
		for (const auto& entry : fs::directory_iterator(root_dir, fs::directory_options::skip_permission_denied)) {
			// One bad entry doesn't stop the rest from being cleaned up.
			try {
				const auto name    = entry.path().filename().string();
				const auto is_lock = name.ends_with(".lock");
				if (!is_lock && !entry.is_directory()) {
					continue;
				}
				const auto pid = parse_pid(name, '.');
				if (!pid || (only_pid && *pid != *only_pid) || (!only_pid && *pid == os::get_process_id())) {
					continue;
				}
				if (client_has_gone(*pid)) {
					// The system objects which it created and which would otherwise outlast it (see ipc::set_record_file.)
					ipc::unlink_recorded(root_dir / std::to_string(*pid) / IPC_RECORD_FILE_NAME);
					// The folder first, while the lock file still says that its owner has gone.
					fs::remove_all(root_dir / std::to_string(*pid));
					fs::remove(get_lock_file_path(*pid));
				}
			}
			catch (...) {}
		}
	}
	catch (...) {}
}

// Where shared memory is real (Linux), it lasts until somebody removes it. If a client process died, whatever shared
// memory it (or its sandboxes) had is still there. It's removed here, by the next client. (Where the system can't list
// shared memory, there's nothing to go through.) If `only_pid` is given, only the shared memory of that process is
// looked at.
auto cleanup_dead_shm(std::optional<int> only_pid = std::nullopt) -> void {
	try {
		static constexpr std::string_view PREFIX = "scuff+";
		for (const auto& name : os::get_shared_memory_names()) {
			try {
				if (!name.starts_with(PREFIX)) {
					continue;
				}
				// The name starts with the id of the client instance, which is "scuff+<pid>".
				const auto pid = parse_pid(std::string_view{name}.substr(PREFIX.size()), '+');
				if (!pid || (only_pid && *pid != *only_pid) || (!only_pid && *pid == os::get_process_id())) {
					continue;
				}
				if (client_has_gone(*pid)) {
					shm::remove(name);
				}
			}
			catch (...) {}
		}
	}
	catch (...) {}
}

// init() and shutdown() take turns, if they are called from different threads at the same time.
static std::mutex lifecycle_mutex_;

auto init() -> void {
	const auto lock = std::lock_guard{lifecycle_mutex_};
	if (scuff::initialized_) { return; }
	try {
		scuff::DATA_               = std::make_unique<scuff::data>();
		scuff::DATA_->instance_id  = "scuff+" + std::to_string(scuff::os::get_process_id());
		make_shm_emulation_process_folder();
		const auto pid = scuff::os::get_process_id();
		// Whatever a process which had our process ID before us left behind (e.g. one which crashed, in another PID
		// namespace or before the ID was reused.) Unless it's still alive, in which case its lock is still held and
		// nothing is removed, or we have it ourselves, because the library has been shut down and started again.
		if (scuff::os::get_lock_state(get_lock_file_path(pid)) == scuff::os::lock_state::free) {
			cleanup_shm_emulation_folders(pid);
			make_shm_emulation_process_folder();
			cleanup_dead_shm(pid);
		}
		if (scuff::os::get_lock_state(get_lock_file_path(pid)) != scuff::os::lock_state::held) {
			scuff::DATA_->instance_lock = scuff::os::acquire_instance_lock(get_lock_file_path(pid));
		}
		cleanup_shm_emulation_folders();
		cleanup_dead_shm();
		scuff::DATA_->poll_thread  = scuff::jthread{impl::poll_thread};
		scuff::initialized_        = true;
	} catch (const std::exception&) {
		scuff::DATA_.reset();
		throw;
	} catch (...) {
		scuff::DATA_.reset();
		throw std::runtime_error("Unknown error during initialization");
	}
}

auto shutdown() -> void {
	const auto lock = std::lock_guard{lifecycle_mutex_};
	if (!scuff::initialized_) { return; }
	if (scuff::api_depth_ > 0) {
		// E.g. from a callback which ui_update is calling. The call underneath would carry on with a library which has gone.
		throw std::runtime_error("shutdown() can't be called from inside a call into the library (e.g. from a callback.)");
	}
	// No new calls get past the check from now on. Wait for any that already have. (A blocking call which is waiting for
	// a sandbox gives up as soon as it sees that the library is shutting down, see is_gone.)
	scuff::initialized_.store(false, std::memory_order_seq_cst);
	while (scuff::audio_users_.load(std::memory_order_seq_cst) > 0 || scuff::api_users_.load(std::memory_order_seq_cst) > 0) {
		// An audio_process call is over quickly, but another call could take a while to give up, so this doesn't spin.
		std::this_thread::sleep_for(std::chrono::microseconds{200});
	}
	scuff::DATA_->poll_thread.request_stop();
	{
		auto lock = std::lock_guard{scuff::DATA_->scan_mutex};
		scuff::DATA_->scan_thread.request_stop();
		if (scuff::DATA_->scan_thread.joinable()) {
			scuff::DATA_->scan_thread.join();
		}
	}
	if (scuff::DATA_->poll_thread.joinable()) {
		scuff::DATA_->poll_thread.join();
	}
	// Every sandbox is asked to shut down cleanly, all at once, and the ones which don't in time are killed.
	for (const auto& sbox : scuff::DATA_->model.read(ez::nort).sandboxes) {
		if (sbox.service && launched(sbox)) {
			retire(sbox.service, get_device_shmids(sbox));
		}
	}
	while (!process_stopping_sandboxes(ez::nort)) {
		std::this_thread::sleep_for(std::chrono::milliseconds{POLL_INTERVAL_MS});
	}
	scuff::DATA_.reset();
	ipc::set_record_file({});
}

} // impl

namespace scuff {

namespace {

// Everything except init() and shutdown() needs the library to have been initialized, and is counted while it runs,
// so that shutdown() can wait for it to finish before it tears anything down. (The same as audio_process does.)
struct api_scope {
	api_scope() {
		scuff::api_users_.fetch_add(1, std::memory_order_seq_cst);
		scuff::api_depth_++;
		// After the count has gone up. shutdown() stops new calls by doing these the other way around.
		if (!scuff::initialized_.load(std::memory_order_seq_cst)) {
			leave();
			throw std::runtime_error("scuff::init() has not been called.");
		}
	}
	~api_scope() { leave(); }
	api_scope(const api_scope&) = delete;
	api_scope& operator=(const api_scope&) = delete;
private:
	static auto leave() -> void {
		scuff::api_depth_--;
		scuff::api_users_.fetch_sub(1, std::memory_order_seq_cst);
	}
};

// A callback which is null means that the caller doesn't want the result. It's replaced with one which does nothing,
// rather than being called later (on another thread, or in ui_update) and throwing std::bad_function_call there.
template <typename Fn> [[nodiscard]]
auto or_noop(Fn fn) -> Fn {
	if (fn) {
		return fn;
	}
	return [](auto&&...) {};
}

} // namespace

auto audio_process(const group_process& process) -> void {
	audio_process(std::span{&process, 1});
}

auto audio_process(std::span<const group_process> processes) -> void {
	// The audio thread may keep going for a moment after shutdown has started. shutdown() waits for any call which
	// is already in here to leave before it tears anything down, and any call which arrives after that has started
	// sees that the library isn't initialized and leaves straight away.
	scuff::audio_users_.fetch_add(1, std::memory_order_seq_cst);
	struct leave { ~leave() { scuff::audio_users_.fetch_sub(1, std::memory_order_seq_cst); } } leave;
	if (!scuff::initialized_.load(std::memory_order_seq_cst)) {
		return;
	}
	const auto audio = scuff::DATA_->model.read(ez::audio);
	// Every group is started before any of them is waited for, so they all run at the same time.
	for (const auto& process : processes) {
		if (const auto group = audio->groups.find({process.group})) {
			impl::process_inputs(ez::audio, *audio, *group, process.audio_inputs, process.input_events);
			impl::begin_sandbox_processing(ez::audio, audio, *group);
		}
	}
	for (const auto& process : processes) {
		if (const auto group = audio->groups.find({process.group})) {
			const auto cycle = impl::finish_sandbox_processing(ez::audio, audio, *group);
			impl::process_outputs(ez::audio, *audio, *group, process.audio_outputs, process.output_events, cycle);
			continue;
		}
		// The group doesn't exist (any more.) The host still gets silence rather than whatever was in its buffers. The
		// size of its buffers isn't known, so this is as big as a buffer can be. (It's in zero-initialized static
		// storage, so it doesn't cost anything until it's read.)
		static const std::array<float, size_t(MAX_VECTOR_SIZE) * MAX_CHANNEL_COUNT> SILENCE{};
		for (const auto& output : process.audio_outputs) {
			if (output.read_from) {
				output.read_from(SILENCE.data());
			}
		}
	}
}

auto init() -> void {
	try { impl::init(); } SCUFF_EXCEPTION_WRAPPER;
}

auto shutdown() -> void {
	try { impl::shutdown(); } SCUFF_EXCEPTION_WRAPPER;
}

auto activate(id::group group, double sr) -> void {
	try { const auto api = api_scope{}; impl::activate(ez::nort, group, sr); } SCUFF_EXCEPTION_WRAPPER;
}

auto close_all_editors() -> void {
	try { const auto api = api_scope{}; impl::close_all_editors(ez::nort); } SCUFF_EXCEPTION_WRAPPER;
}

auto connect(id::device dev_out, size_t port_out, id::device dev_in, size_t port_in) -> void {
	try { const auto api = api_scope{}; impl::connect(ez::nort, dev_out, port_out, dev_in, port_in); } SCUFF_EXCEPTION_WRAPPER;
}

auto create_device(id::sandbox sbox, id::plugin plugin_id) -> create_device_result {
	try { const auto api = api_scope{}; return impl::create_device(ez::nort, sbox, plugin_id); } SCUFF_EXCEPTION_WRAPPER;
}

auto create_device(id::sandbox sbox, plugin_type type, ext::id::plugin plugin_id) -> create_device_result {
	try { const auto api = api_scope{}; return impl::create_device(ez::nort, sbox, type, plugin_id); } SCUFF_EXCEPTION_WRAPPER;
}

auto create_device_async(id::sandbox sbox, id::plugin plugin_id, return_create_device_result fn) -> id::device {
	try { const auto api = api_scope{}; return impl::create_device_async(ez::nort, sbox, plugin_id, or_noop(fn)); } SCUFF_EXCEPTION_WRAPPER;
}

auto create_device_async(id::sandbox sbox, plugin_type type, ext::id::plugin plugin_id, return_create_device_result fn) -> id::device {
	try { const auto api = api_scope{}; return impl::create_device_async(ez::nort, sbox, type, plugin_id, or_noop(fn)); } SCUFF_EXCEPTION_WRAPPER;
}

auto create_sandbox(id::group group_id, const std::filesystem::path& sbox_exe_path) -> id::sandbox {
	try { const auto api = api_scope{}; return impl::create_sandbox(ez::nort, group_id, sbox_exe_path); } SCUFF_EXCEPTION_WRAPPER;
}

auto deactivate(id::group group) -> void {
	try { const auto api = api_scope{}; impl::deactivate(ez::nort, group); } SCUFF_EXCEPTION_WRAPPER;
}

auto disconnect(id::device dev_out, size_t port_out, id::device dev_in, size_t port_in) -> void {
	try { const auto api = api_scope{}; impl::device_disconnect(ez::nort, dev_out, port_out, dev_in, port_in); } SCUFF_EXCEPTION_WRAPPER;
}

auto duplicate(id::device dev, id::sandbox sbox) -> create_device_result {
	try { const auto api = api_scope{}; return impl::duplicate(ez::nort, dev, sbox); } SCUFF_EXCEPTION_WRAPPER;
}

auto duplicate_async(id::device dev, id::sandbox sbox, return_create_device_result fn) -> id::device {
	try { const auto api = api_scope{}; return impl::duplicate_async(ez::nort, dev, sbox, or_noop(fn), true); } SCUFF_EXCEPTION_WRAPPER;
}

auto erase(id::device dev) -> void {
	try { const auto api = api_scope{}; impl::erase(ez::nort, {dev}); } SCUFF_EXCEPTION_WRAPPER;
}

auto erase(id::sandbox sbox) -> void {
	try { const auto api = api_scope{}; impl::erase(ez::nort, sbox); } SCUFF_EXCEPTION_WRAPPER;
}

auto find(id::device dev, ext::id::param param_id) -> idx::param {
	try { const auto api = api_scope{}; return impl::find(ez::nort, dev, param_id); } SCUFF_EXCEPTION_WRAPPER;
}

auto find(ext::id::plugin plugin_id) -> id::plugin {
	try { const auto api = api_scope{}; return impl::find(ez::nort, plugin_id); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_param_count(id::device dev) -> size_t {
	try { const auto api = api_scope{}; return impl::get_param_count(ez::nort, dev); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_plugin(id::device dev) -> id::plugin {
	try { const auto api = api_scope{}; return impl::get_plugin(ez::nort, dev); } SCUFF_EXCEPTION_WRAPPER;
}

auto gui_hide(id::device dev) -> void {
	try { const auto api = api_scope{}; impl::gui_hide(ez::nort, dev); } SCUFF_EXCEPTION_WRAPPER;
}

auto gui_show(id::device dev) -> void {
	try { const auto api = api_scope{}; impl::gui_show(ez::nort, dev); } SCUFF_EXCEPTION_WRAPPER;
}

auto create_group(void* parent_window_handle) -> id::group {
	try { const auto api = api_scope{}; return impl::create_group(ez::nort, parent_window_handle, {}); } SCUFF_EXCEPTION_WRAPPER;
}

auto create_group(void* parent_window_handle, const audio_config& config) -> id::group {
	try { const auto api = api_scope{}; return impl::create_group(ez::nort, parent_window_handle, config); } SCUFF_EXCEPTION_WRAPPER;
}

auto erase(id::group group) -> void {
	try { const auto api = api_scope{}; impl::erase(ez::nort, {group}); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_broken_plugfiles() -> std::vector<id::plugfile> {
	try { const auto api = api_scope{}; return impl::get_broken_plugfiles(ez::nort); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_broken_plugins() -> std::vector<id::plugin> {
	try { const auto api = api_scope{}; return impl::get_broken_plugins(ez::nort); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_category(id::plugin plugin) -> std::string {
	try { const auto api = api_scope{}; return impl::get_category(ez::nort, plugin); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_subcategory(id::plugin plugin) -> std::string {
	try { const auto api = api_scope{}; return impl::get_subcategory(ez::nort, plugin); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_devices(id::sandbox sbox) -> std::vector<id::device> {
	try { const auto api = api_scope{}; return impl::get_devices(ez::nort, sbox); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_error(id::device device) -> std::string {
	try { const auto api = api_scope{}; return impl::get_error(ez::nort, device); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_error(id::plugfile plugfile) -> std::string {
	try { const auto api = api_scope{}; return impl::get_error(ez::nort, plugfile); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_error(id::plugin plugin) -> std::string {
	try { const auto api = api_scope{}; return impl::get_error(ez::nort, plugin); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_ext_id(id::plugin plugin) -> ext::id::plugin {
	try { const auto api = api_scope{}; return impl::get_ext_id(ez::nort, plugin); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_features(id::plugin plugin) -> std::vector<std::string> {
	try { const auto api = api_scope{}; return impl::get_features(ez::nort, plugin); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_port_info(id::device dev) -> device_port_info {
	try { const auto api = api_scope{}; return impl::get_port_info(ez::nort, dev); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_info(id::device dev, idx::param param) -> client_param_info {
	try { const auto api = api_scope{}; return impl::get_info(ez::nort, dev, param); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_latency(id::device dev) -> uint32_t {
	try { const auto api = api_scope{}; return impl::get_latency(ez::nort, dev); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_name(id::plugin plugin) -> std::string {
	try { const auto api = api_scope{}; return impl::get_name(ez::nort, plugin); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_path(id::plugfile plugfile) -> std::filesystem::path {
	try { const auto api = api_scope{}; return impl::get_path(ez::nort, plugfile); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_plugfile(id::plugin plugin) -> id::plugfile {
	try { const auto api = api_scope{}; return impl::get_plugfile(ez::nort, plugin); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_plugin_ext_id(id::device dev) -> ext::id::plugin {
	try { const auto api = api_scope{}; return impl::get_plugin_ext_id(ez::nort, dev); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_type(id::plugin plugin) -> plugin_type {
	try { const auto api = api_scope{}; return impl::get_type(ez::nort, plugin); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_value(id::device dev, idx::param param) -> double {
	try { const auto api = api_scope{}; return impl::get_value(ez::nort, dev, param); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_value_async(id::device dev, idx::param param, return_double fn) -> void {
	try { const auto api = api_scope{}; impl::get_value_async(ez::nort, dev, param, or_noop(fn)); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_value_text(id::device dev, idx::param param, double value) -> std::string {
	try { const auto api = api_scope{}; return impl::get_value_text(ez::nort, dev, param, value); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_value_text_async(id::device dev, idx::param param, double value, return_string fn) -> void {
	try { const auto api = api_scope{}; impl::get_value_text_async(ez::nort, dev, param, value, or_noop(fn)); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_vendor(id::plugin plugin) -> std::string {
	try { const auto api = api_scope{}; return impl::get_vendor(ez::nort, plugin); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_version(id::plugin plugin) -> std::string {
	try { const auto api = api_scope{}; return impl::get_version(ez::nort, plugin); } SCUFF_EXCEPTION_WRAPPER;
}

auto get_working_plugins() -> std::vector<id::plugin> {
	try { const auto api = api_scope{}; return impl::get_working_plugins(ez::nort); } SCUFF_EXCEPTION_WRAPPER;
}

auto has_gui(id::device dev) -> bool {
	try { const auto api = api_scope{}; return impl::has_gui(ez::nort, dev); } SCUFF_EXCEPTION_WRAPPER;
}

auto has_gui(id::plugin plugin) -> bool {
	try { const auto api = api_scope{}; return impl::has_gui(ez::nort, plugin); } SCUFF_EXCEPTION_WRAPPER;
}

auto has_instrument_features(id::plugin plugin) -> bool {
	try { const auto api = api_scope{}; return impl::has_instrument_features(ez::nort, plugin); } SCUFF_EXCEPTION_WRAPPER;
}

auto has_params(id::device dev) -> bool {
	try { const auto api = api_scope{}; return impl::has_params(ez::nort, dev); } SCUFF_EXCEPTION_WRAPPER;
}

auto has_rack_features(id::plugin plugin) -> bool {
	try { const auto api = api_scope{}; return impl::has_rack_features(ez::nort, plugin); } SCUFF_EXCEPTION_WRAPPER;
}

auto is_running(id::sandbox sbox) -> bool {
	try { const auto api = api_scope{}; return impl::is_running(sbox); } SCUFF_EXCEPTION_WRAPPER;
}

auto is_scanning() -> bool {
	try { const auto api = api_scope{}; return impl::is_scanning(ez::nort); } SCUFF_EXCEPTION_WRAPPER;
}

auto load(id::device dev, const scuff::bytes& bytes) -> load_device_result {
	try { const auto api = api_scope{}; return impl::load(ez::nort, dev, bytes); } SCUFF_EXCEPTION_WRAPPER;
}

auto load_async(id::device dev, const scuff::bytes& bytes, return_load_device_result fn) -> void {
	try { const auto api = api_scope{}; impl::load_async(ez::nort, dev, bytes, or_noop(fn)); } SCUFF_EXCEPTION_WRAPPER;
}

auto push_event(id::device dev, const scuff::event& event) -> void {
	try { const auto api = api_scope{}; impl::push_event(ez::nort, dev, event); } SCUFF_EXCEPTION_WRAPPER;
}

auto ui_update(const general_ui& ui) -> void {
	try { const auto api = api_scope{}; ui::process(ez::ui, ui); } SCUFF_EXCEPTION_WRAPPER;
}

auto ui_update(id::group group_id, const group_ui& ui) -> void {
	try { const auto api = api_scope{}; ui::process(ez::ui, group_id, ui); } SCUFF_EXCEPTION_WRAPPER;
}

auto panic() -> void {
	try { const auto api = api_scope{}; impl::panic(ez::nort); } SCUFF_EXCEPTION_WRAPPER;
}

auto restart(id::sandbox sbox, const std::filesystem::path& sbox_exe_path) -> void {
	try { const auto api = api_scope{}; impl::restart(ez::nort, sbox, sbox_exe_path); return; } SCUFF_EXCEPTION_WRAPPER;
}

auto save(id::device dev) -> scuff::bytes {
	try { const auto api = api_scope{}; return impl::save(ez::nort, dev); } SCUFF_EXCEPTION_WRAPPER;
}

auto save_async(id::device dev, return_state fn) -> void {
	try { const auto api = api_scope{}; impl::save_async(ez::nort, dev, or_noop(fn), true); } SCUFF_EXCEPTION_WRAPPER;
}

auto save_async_direct(id::device dev, return_state fn) -> void {
	try { const auto api = api_scope{}; impl::save_async(ez::nort, dev, or_noop(fn), false); } SCUFF_EXCEPTION_WRAPPER;
}

auto scan(const std::filesystem::path& scan_exe_path, scan_flags flags, const std::vector<std::filesystem::path>& additional_search_paths) -> void {
	try { const auto api = api_scope{}; impl::do_scan(ez::nort, scan_exe_path, flags, additional_search_paths); } SCUFF_EXCEPTION_WRAPPER;
}

auto set_autosave_callback(id::device dev, return_bytes bytes) -> void {
	try { const auto api = api_scope{}; impl::set_autosave_callback(ez::nort, dev, bytes); } SCUFF_EXCEPTION_WRAPPER;
}

auto set_autosave_interval(id::device dev, std::chrono::steady_clock::duration interval) -> void {
	try { const auto api = api_scope{}; impl::set_autosave_interval(ez::nort, dev, interval); } SCUFF_EXCEPTION_WRAPPER;
}

auto set_render_mode(id::group group, render_mode mode) -> void {
	try { const auto api = api_scope{}; impl::set_render_mode(ez::nort, group, mode); } SCUFF_EXCEPTION_WRAPPER;
}

auto set_track_color(id::device dev, std::optional<rgba32> color) -> void {
	try { const auto api = api_scope{}; impl::set_track_color(ez::nort, dev, color); } SCUFF_EXCEPTION_WRAPPER;
}

auto set_track_name(id::device dev, std::string_view name) -> void {
	try { const auto api = api_scope{}; impl::set_track_name(ez::nort, dev, name); } SCUFF_EXCEPTION_WRAPPER;
}

auto was_created_successfully(id::device dev) -> bool {
	try { const auto api = api_scope{}; return impl::was_created_successfully(ez::nort, dev); } SCUFF_EXCEPTION_WRAPPER;
}

auto ref(id::device id) -> void {
	try { const auto api = api_scope{}; impl::ref(ez::nort, id); } SCUFF_EXCEPTION_WRAPPER;
}

auto ref(id::group id) -> void {
	try { const auto api = api_scope{}; impl::ref(ez::nort, id); } SCUFF_EXCEPTION_WRAPPER;
}

auto ref(id::sandbox id) -> void {
	try { const auto api = api_scope{}; impl::ref(ez::nort, id); } SCUFF_EXCEPTION_WRAPPER;
}

auto unref(id::device id) -> void {
	// Called from destructors, so it can't be allowed to throw.
	try { const auto api = api_scope{}; impl::unref(ez::nort, id); } catch (...) {}
}

auto unref(id::group id) -> void {
	// Called from destructors, so it can't be allowed to throw.
	try { const auto api = api_scope{}; impl::unref(ez::nort, id); } catch (...) {}
}

auto unref(id::sandbox id) -> void {
	// Called from destructors, so it can't be allowed to throw.
	try { const auto api = api_scope{}; impl::unref(ez::nort, id); } catch (...) {}
}

} // scuff

namespace boost::interprocess::ipcdetail {

auto get_shared_dir(std::string& shared_dir) -> void  {
	shared_dir = scuff::shm::get_shm_emulation_process_dir(fu::detail::os::get_data_home_dir(), std::to_string(scuff::os::get_process_id())).string();
} 

auto get_shared_dir(std::wstring& shared_dir) -> void {
	shared_dir = scuff::shm::get_shm_emulation_process_dir(fu::detail::os::get_data_home_dir(), std::to_string(scuff::os::get_process_id())).wstring();
} 

} // namespace boost::interprocess::ipcdetail
