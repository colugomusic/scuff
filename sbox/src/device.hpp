#pragma once

// What every kind of device (CLAP, VST3) needs, which isn't specific to its format: flags, the log queue, timers and
// file descriptors, waiting for the audio thread, and the shared memory operations.

#include "common-event-buffer.hpp"
#include "common-messages.hpp"
#include "common-shm.hpp"
#include "data.hpp"
#include "os.hpp"
#include <fulog.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <variant>
#include <vector>

namespace scuff::sbox {

[[nodiscard]] static
// For device_service::client_state_hash. If two different states had the same hash, the second wouldn't be sent: with
// 64 bits that's accepted (a plugin which wanted to lose its own state has easier ways.)
auto hash_state(const std::vector<std::byte>& state) -> size_t {
	return std::hash<std::string_view>{}(std::string_view{reinterpret_cast<const char*>(state.data()), state.size()});
}

// Flags ////////////////////////////////////////////////////////////////////////////////////////////////////////////

[[nodiscard]] static
auto is_flag_set(uint32_t flags, uint32_t flag) -> bool {
	return (flags & flag) == flag;
}

[[nodiscard]] static
auto unset_flag(uint32_t flags, uint32_t flag) -> uint32_t {
	return flags & ~flag;
}

[[nodiscard]] static
auto is_flag_set(const device_atomic_flags& flags, uint32_t flag) -> bool {
	return is_flag_set(flags.value.load(std::memory_order_relaxed), flag);
}

static
auto set_flags(device_atomic_flags* atomic_flags, uint32_t flags_to_set) -> void {
	auto old_flags = atomic_flags->value.load(std::memory_order_relaxed);
	auto new_flags = old_flags | flags_to_set;
	while (!atomic_flags->value.compare_exchange_weak(old_flags, new_flags, std::memory_order_relaxed)) {
		new_flags = old_flags | flags_to_set;
	}
}

static
auto unset_flags(device_atomic_flags* atomic_flags, uint32_t flags_to_unset) -> void {
	auto old_flags = atomic_flags->value.load(std::memory_order_relaxed);
	auto new_flags = old_flags & ~flags_to_unset;
	while (!atomic_flags->value.compare_exchange_weak(old_flags, new_flags, std::memory_order_relaxed)) {
		new_flags = old_flags & ~flags_to_unset;
	}
}

// The audio thread //////////////////////////////////////////////////////////////////////////////////////////////////

static
// Waits until the audio thread isn't in the middle of a cycle which started before the call.
// After this returns, the audio thread can't be using anything that was in a model which has been replaced.
// Returns false if it took too long, which means the audio thread (or a plugin in it) is stuck.
auto wait_for_audio_cycle(ez::main_t, sbox::app* app) -> bool {
	// The model which the caller has just published has to be visible to the audio thread before we look at the
	// counter (a store followed by a load of a different variable.) A release store doesn't promise that on its own.
	// The audio thread does the opposite: it bumps the counter (a seq_cst read-modify-write) and then reads the model.
	std::atomic_thread_fence(std::memory_order_seq_cst);
	const auto cycle = app->audio_cycle.load(std::memory_order_seq_cst);
	if (cycle % 2 == 0) {
		return true;
	}
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
	while (app->audio_cycle.load(std::memory_order_seq_cst) == cycle) {
		if (std::chrono::steady_clock::now() > deadline) {
			return false;
		}
		std::this_thread::sleep_for(std::chrono::microseconds{100});
	}
	return true;
}

static
// For when wait_for_audio_cycle has timed out: `fn` is called once the audio thread has finished the cycle it was in
// (see run_deferred_work), however long that takes, or when the sandbox shuts down (after the audio thread has stopped.)
// What it takes down is never freed if the audio thread never finishes the cycle, but nothing it might still be using
// is taken away from under it.
auto defer_until_audio_cycle(ez::main_t, sbox::app* app, std::function<void()> fn) -> void {
	std::atomic_thread_fence(std::memory_order_seq_cst);
	app->deferred.push_back({app->audio_cycle.load(std::memory_order_seq_cst), std::move(fn)});
}

static
// Once a frame, and with `all` when the audio thread has stopped.
auto run_deferred_work(ez::main_t, sbox::app* app, bool all) -> void {
	if (app->deferred.empty()) {
		return;
	}
	const auto cycle = app->audio_cycle.load(std::memory_order_seq_cst);
	auto ready = std::vector<deferred_work>{};
	std::erase_if(app->deferred, [&](deferred_work& work) {
		// Deferred in the middle of a cycle (an odd count), it's ready once the count has moved on.
		if (all || work.audio_cycle % 2 == 0 || cycle != work.audio_cycle) {
			ready.push_back(std::move(work));
			return true;
		}
		return false;
	});
	for (auto& work : ready) {
		try                               { work.fn(); }
		catch (const std::exception& err) { fu::log(std::format("ERROR: {}", err.what())); }
	}
}

static
// Gets the audio thread to call stop_processing on every device which isn't active, and waits for it to be done.
auto request_stop_processing_on_audio_thread(ez::main_t, sbox::app* app) -> void {
	if (!app->audio_thread.joinable()) {
		// The audio thread calls stop_processing on everything when it stops.
		return;
	}
	const auto request = app->stop_processing_requests.fetch_add(1, std::memory_order_acq_rel) + 1;
	app->sandbox_signaler.local->work_begin.set();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
	while (app->stop_processing_done.load(std::memory_order_acquire) < request) {
		if (std::chrono::steady_clock::now() > deadline) {
			return;
		}
		std::this_thread::sleep_for(std::chrono::microseconds{100});
	}
}

// Queues which plugins write to from any thread /////////////////////////////////////////////////////////////////////

// The device queues have one producer, and plugins call into the host from any thread, so producers take turns.
// Whoever has the lock only holds it for a few enqueues, which don't allocate. But it could be a normal priority thread
// which is preempted while it holds it, and the realtime audio thread mustn't spin behind that (priority inversion.)
// So the audio thread only tries for a short while, and then gives up (the message is dropped.) Any other thread yields
// after a while, to let the holder run.
struct queue_lock {
	queue_lock(std::atomic_flag* flag, const sbox::app* app) : flag_{flag} {
		static constexpr auto SPINS_BEFORE_YIELD     = 64;
		static constexpr auto MAX_AUDIO_THREAD_SPINS = 1024;
		const auto is_audio_thread = app && app->audio_thread_id.load(std::memory_order_relaxed) == std::this_thread::get_id();
		for (int spins = 0; flag_->test_and_set(std::memory_order_acquire); spins++) {
			if (is_audio_thread) {
				if (spins >= MAX_AUDIO_THREAD_SPINS) {
					flag_ = nullptr;
					return;
				}
				continue;
			}
			if (spins >= SPINS_BEFORE_YIELD) {
				std::this_thread::yield();
			}
		}
	}
	~queue_lock() { if (flag_) { flag_->clear(std::memory_order_release); } }
	queue_lock(const queue_lock&) = delete;
	queue_lock& operator=(const queue_lock&) = delete;
	// False if the lock couldn't be taken (on the audio thread only.)
	explicit operator bool() const { return flag_ != nullptr; }
private:
	std::atomic_flag* flag_;
};

static
// Can be called from any thread, including the audio thread, so it doesn't allocate. It goes straight to the device's
// service, so it works before the device is in the model (plugins log while they're being created.)
auto log(ez::safe_t, const sbox::app* app, sbox::device_service* service, log_severity severity, const char* msg) -> void {
	if (!msg || !service) {
		return;
	}
	// The whole log message goes into the queue in one go, so that the parts of two messages which are logged
	// at the same time (from different threads) can't be mixed up. If the queue fills up part of the way through,
	// the receiver sees a message without an end, and drops it.
	const auto lock = queue_lock{&service->log_q_lock, app};
	if (!lock || !service->log_q.try_enqueue(log_msg::begin{severity})) {
		return;
	}
	// Send the message in chunks of 64 characters
	const auto len        = std::strlen(msg);
	const auto chunk_size = log_msg::text::MAX;
	for (size_t i = 0; i < len; i += chunk_size) {
		const auto count = std::min(chunk_size, len - i);
		if (!service->log_q.try_enqueue(log_msg::text{{msg + i, count}})) {
			return;
		}
	}
	std::ignore = service->log_q.try_enqueue(log_msg::end{});
}

static
auto process_log_msg(ez::main_t, sbox::app* app, sbox::device_service* service, const log_msg::begin& msg) -> void {
	// If there was a message in progress then it never got to the end, because the queue was full. It's dropped.
	service->log_collector.severity = msg.severity;
	service->log_collector.chunks.clear();
}

static
auto process_log_msg(ez::main_t, sbox::app* app, sbox::device_service* service, const log_msg::text& msg) -> void {
	if (!service->log_collector.severity) {
		// Part of a message whose beginning was dropped.
		return;
	}
	service->log_collector.chunks.push_back(msg.text);
}

static
auto process_log_msg(ez::main_t, sbox::app* app, sbox::device_service* service, const log_msg::end& msg) -> void {
	auto& collector = service->log_collector;
	if (!collector.severity) {
		// The beginning of this message was dropped because the queue was full.
		collector.chunks.clear();
		return;
	}
	std::string text;
	for (const auto& chunk : collector.chunks) {
		text.append(chunk.c_str());
	}
	switch (*collector.severity) {
		default:
		case log_severity::debug:
		case log_severity::info: {
			fu::debug_log("msg out -> report_info");
			app->msgs_out.lock()->push_back(scuff::msg::out::report_info{text});
			break;
		}
		case log_severity::warning: {
			fu::debug_log("msg out -> report_warning");
			app->msgs_out.lock()->push_back(scuff::msg::out::report_warning{text});
			break;
		}
		case log_severity::error: {
			fu::debug_log("msg out -> report_error");
			app->msgs_out.lock()->push_back(scuff::msg::out::report_error{text});
			break;
		}
	}
	collector.severity = std::nullopt;
	collector.chunks.clear();
}

static
// Main thread only. Reports what the device logged to the client.
auto process_log_msgs(ez::main_t, sbox::app* app, sbox::device_service* service) -> void {
	log_msg::msg msg;
	while (service->log_q.try_dequeue(msg)) {
		std::visit([app, service](const auto& msg) { process_log_msg(ez::main, app, service, msg); }, msg);
	}
}

// Callbacks from plugins ////////////////////////////////////////////////////////////////////////////////////////////

// The plugin calls into the host through C function pointers (or COM methods.) A C++ exception must never unwind
// through the plugin's frames, so every callback which does any real work goes through this. Anything which goes wrong
// is logged, and the plugin gets the fallback answer.
template <typename Fallback, typename Fn>
auto guard_callback(const char* name, Fallback fallback, Fn&& fn) noexcept {
	using result_t = std::invoke_result_t<Fn>;
	const auto report = [name](const char* what) {
		try { fu::log(std::format("ERROR: Host callback {} failed: {}", name, what)); } catch (...) {}
	};
	try                               { return fn(); }
	catch (const std::exception& err) { report(err.what()); }
	catch (...)                       { report("Unknown error"); }
	if constexpr (std::is_void_v<result_t>) { return; }
	else                                    { return result_t(fallback); }
}

// Timers and file descriptors ///////////////////////////////////////////////////////////////////////////////////////

static
// Main thread only. Returns the timer's ID.
auto register_timer(ez::main_t, sbox::device_service* service, std::chrono::milliseconds period, std::function<void(uint64_t id)> callback) -> uint64_t {
	// The main loop can't call it more often than once a frame anyway. (And a period of zero would mean every frame.)
	period        = std::max(period, std::chrono::milliseconds{1});
	const auto id = service->next_timer_id++;
	service->timers.push_back({id, period, std::chrono::steady_clock::now() + period, [callback = std::move(callback), id] { callback(id); }});
	return id;
}

static
// Main thread only. Returns false if there was no such timer.
auto unregister_timer(ez::main_t, sbox::device_service* service, uint64_t id) -> bool {
	return std::erase_if(service->timers, [id](const auto& t) { return t.id == id; }) > 0;
}

// Calls the plugin back for the timers it registered whose time has come. (Their resolution is the main loop's frame.)
static
auto run_timers(ez::main_t, sbox::device_service* service) -> void {
	auto& timers = service->timers;
	if (timers.empty()) {
		return;
	}
	const auto now = std::chrono::steady_clock::now();
	std::vector<uint64_t> due;
	for (auto& timer : timers) {
		if (now >= timer.next) {
			due.push_back(timer.id);
			// A timer which is late (e.g. the main loop was held up) is called once, not once for every period it missed.
			timer.next = std::max(timer.next + timer.period, now);
		}
	}
	for (const auto id : due) {
		// The plugin can register and unregister timers from its callback. One which has gone isn't called. (The callback
		// is copied, because registering a timer can move the others.)
		const auto pos = std::ranges::find_if(timers, [id](const auto& t) { return t.id == id; });
		if (pos != timers.end()) {
			const auto callback = pos->callback;
			callback();
		}
	}
}

// Calls the plugin back for the file descriptors it registered which are ready. (Checked once a frame, without waiting.)
static
auto run_fds(ez::main_t, sbox::device_service* service) -> void {
	auto& fds = service->fds;
	if (fds.empty()) {
		return;
	}
	std::vector<fd_watch> watches;
	for (const auto& r : fds) {
		watches.push_back({r.fd, r.flags});
	}
	for (const auto& ready : os::poll_fds(watches)) {
		// It may have been unregistered (or changed) by an earlier callback. Only what it's still watching for is reported.
		const auto pos = std::ranges::find_if(fds, [&ready](const auto& r) { return r.fd == ready.fd; });
		if (pos == fds.end()) {
			continue;
		}
		if (const auto flags = ready.flags & pos->flags) {
			const auto callback = pos->callback;
			callback(flags);
		}
	}
}

// Shared memory /////////////////////////////////////////////////////////////////////////////////////////////////////

[[nodiscard]] static
// The shared memory is removed when it is no longer used, unless the device is created successfully in sandbox mode.
// Then it belongs to the client, which removes it when it's done with it. (Until the client hears that the device
// was created it doesn't know that the shared memory exists, so if creation fails then nobody else would remove it.)
// `sbox_shmid` is the sandbox's ID (options.sbox_shmid), which every device's shared memory ID starts with. In sandbox
// mode it's the ID of the sandbox's own shared memory. In the other modes, which have none, it's made up for the
// process (see use_own_shm_ids in main.cpp.)
auto make_shm_device(ez::main_t, std::string_view sbox_shmid, id::device dev_id, const audio_config& config) -> shm::device {
	return shm::create_device(shm::make_device_id(sbox_shmid, dev_id), true, config);
}

// The events in the device's shared memory, which the client wrote. Nothing there is believed without checking, so
// they are copied out (the ones which make sense) into `out`.
static
auto read_shm_events_in(const sbox::device& dev, scuff::event_buffer* out) -> void {
	out->clear();
	dev.service->shm.data->events_in.read_into(out);
}

static
// An inactive plugin's parameters are flushed on the main thread, so its events are handed over to the main thread.
auto pass_events_to_main(ez::audio_t, const sbox::device& dev) -> void {
	const auto& events_in = dev.service->shm.data->events_in;
	for (size_t i = 0; i < events_in.size(); i++) {
		const auto event = events_in.get(i);
		if (!event) {
			continue;
		}
		if (!dev.service->input_events_for_main.try_enqueue(*event)) {
			fu::debug_log("WARNING: Dropping events for an inactive device because its queue is full.");
			break;
		}
	}
	dev.service->shm.data->events_in.clear();
}

[[nodiscard]] static
auto output_is_quiet(ez::audio_t, const shm::device& shm) -> bool {
	static constexpr auto THRESHOLD = 0.0001f;
	for (const auto buffer : shm::audio_out(shm)) {
		for (const auto frame : buffer) {
			if (std::abs(frame) > THRESHOLD) {
				return false;
			}
		}
	}
	return true;
}

[[nodiscard]] static
auto inputs_are_quiet(ez::audio_t, const shm::device& shm) -> bool {
	static constexpr auto THRESHOLD = 0.0001f;
	for (const auto buffer : shm::audio_in(shm)) {
		for (const auto frame : buffer) {
			if (std::abs(frame) > THRESHOLD) {
				return false;
			}
		}
	}
	return true;
}

static
// A device which isn't processing doesn't write to its output buffers. They have to be silenced, otherwise
// whatever was in them the last time it processed would be heard again on every cycle.
auto zero_outputs(ez::audio_t, const shm::device& shm) -> void {
	for (const auto buffer : shm::audio_out(shm)) {
		std::fill(buffer.begin(), buffer.end(), 0.0f);
	}
}

static
// On the first cycle after the device is activated, its outputs are silenced before it's processed. The plugin only
// writes to the channels it has, and the shared memory may still have something else in the rest (from when it had
// more channels, before its buffers were last made.) Buffers are only made while the device is inactive, and it's
// always activated again before it's processed. Only the audio thread writes to a device's outputs, which is why it's
// done here rather than where the buffers are made.
auto zero_outputs_if_scheduled(ez::audio_t, const sbox::device& dev) -> void {
	const auto old_flags = dev.service->atomic_flags.value.fetch_and(~int(device_atomic_flags::schedule_zero_outputs), std::memory_order_relaxed);
	if (is_flag_set(uint32_t(old_flags), device_atomic_flags::schedule_zero_outputs)) {
		zero_outputs(ez::audio, dev.service->shm);
	}
}

static
// Copies audio between a port and a shared memory buffer which have different numbers of channels.
// - From mono, every channel gets a copy.
// - To mono, the channels are mixed. It's the average of them, so that something which was mono to begin with stays as
//   loud as it was.
// - Otherwise the channels which both of them have are copied, and the rest are left alone.
auto copy_channels(ez::audio_t, size_t vector_size, const float* src, size_t src_channels, float* dst, size_t dst_channels) -> void {
	if (src_channels == 1) {
		for (size_t c = 0; c < dst_channels; c++) {
			std::copy_n(src, vector_size, dst + (vector_size * c));
		}
		return;
	}
	if (dst_channels == 1) {
		const auto scale = 1.0f / float(src_channels);
		for (size_t i = 0; i < vector_size; i++) {
			auto sum = 0.0f;
			for (size_t c = 0; c < src_channels; c++) {
				sum += src[(vector_size * c) + i];
			}
			dst[i] = sum * scale;
		}
		return;
	}
	std::copy_n(src, vector_size * std::min(src_channels, dst_channels), dst);
}

// Some ports have private buffers (see make_channel_buffers.) These copy between the private buffer and the shared one.
static
auto copy_private_inputs(ez::audio_t, const audio_config& config, const channel_buffers& buffers) -> void {
	for (size_t port = 0; port < buffers.scratch.size(); port++) {
		if (buffers.scratch[port].empty()) { continue; }
		// (The first channel pointer is the start of the private buffer.)
		const auto& channels = buffers.arrays[port];
		copy_channels(ez::audio, config.vector_size, buffers.shm_buffers[port].data(), config.channel_count, channels.front(), channels.size());
	}
}

static
auto copy_private_outputs(ez::audio_t, const audio_config& config, const channel_buffers& buffers) -> void {
	for (size_t port = 0; port < buffers.scratch.size(); port++) {
		const auto& scratch = buffers.scratch[port];
		if (scratch.empty()) { continue; }
		copy_channels(ez::audio, config.vector_size, scratch.data(), buffers.arrays[port].size(), buffers.shm_buffers[port].data(), config.channel_count);
	}
}

[[nodiscard]] static
// A port can use its shared memory buffer directly if its channels are the first channels of the buffer. That's not so
// if it has more of them, or if one is mono and the other isn't (see copy_channels.)
auto needs_private_buffer(uint32_t port_channels, uint32_t shm_channels) -> bool {
	return port_channels > shm_channels || (port_channels == 1 && shm_channels > 1);
}

static
// Makes the channel pointers for ports with the given channel counts, in one direction. Each format wraps them in its
// own structures.
auto make_channel_buffers(ez::main_t, const shm::audio_buffers_view& shm_buffers, const audio_config& config, std::span<const uint32_t> channel_counts, channel_buffers* out) -> void {
	*out = {};
	out->arrays.resize(channel_counts.size());
	out->scratch.resize(channel_counts.size());
	out->shm_buffers.resize(channel_counts.size());
	for (size_t port_index = 0; port_index < channel_counts.size(); port_index++) {
		const auto channel_count = channel_counts[port_index];
		auto& arr                = out->arrays[port_index];
		const auto shm_span      = shm_buffers[port_index];
		arr.resize(channel_count);
		out->shm_buffers[port_index] = shm_span;
		if (!needs_private_buffer(channel_count, config.channel_count)) {
			for (uint32_t c = 0; c < channel_count; c++) {
				arr[c] = shm_span.data() + (size_t(config.vector_size) * c);
			}
			// (The channels the plugin doesn't have are silenced by the audio thread, see zero_outputs_if_scheduled.)
		}
		else {
			// If the port has more channels than the shared memory buffer (and that isn't mono) then the channels which
			// don't fit are silent, and whatever the plugin writes to them is lost.
			auto& scratch = out->scratch[port_index];
			scratch.assign(size_t(config.vector_size) * channel_count, 0.0f);
			for (uint32_t c = 0; c < channel_count; c++) {
				arr[c] = scratch.data() + (size_t(config.vector_size) * c);
			}
		}
	}
}

template <typename PortInfo> [[nodiscard]] static
// The shared memory has room for MAX_AUDIO_PORTS ports in each direction. A plugin with more than that only gets
// the first MAX_AUDIO_PORTS of them. (A plugin which has too many ports when it is created is refused, but a plugin can
// change its ports later.) Returns false if ports had to be left out. PortInfo has `inputs` and `outputs` vectors.
auto limit_audio_ports(PortInfo* info) -> bool {
	const auto too_many = info->inputs.size() > MAX_AUDIO_PORTS || info->outputs.size() > MAX_AUDIO_PORTS;
	if (info->inputs.size() > MAX_AUDIO_PORTS)  { info->inputs.resize(MAX_AUDIO_PORTS); }
	if (info->outputs.size() > MAX_AUDIO_PORTS) { info->outputs.resize(MAX_AUDIO_PORTS); }
	return !too_many;
}

static
// The client, and the audio thread, find out how many audio buffers are in use from the shared memory.
auto publish_audio_port_counts(ez::main_t, const shm::device& shm, size_t input_count, size_t output_count) -> void {
	shm.data->audio_in_count.store(static_cast<uint32_t>(std::min<size_t>(input_count, MAX_AUDIO_PORTS)));
	shm.data->audio_out_count.store(static_cast<uint32_t>(std::min<size_t>(output_count, MAX_AUDIO_PORTS)));
}

} // scuff::sbox
