#pragma once

#include <cstring>
#include <filesystem>
#include "common-event-buffer.hpp"
#include "common-param-info.hpp"
#include "common-signaling.hpp"
#include "common-messages.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <boost/container/static_vector.hpp>
#include <boost/interprocess/containers/string.hpp>
#include <boost/interprocess/containers/vector.hpp>
#include <boost/interprocess/managed_shared_memory.hpp>
#include <boost/interprocess/segment_manager.hpp>
#include <boost/interprocess/ipc/message_queue.hpp>
#include <boost/static_string.hpp>
#include <deque>
#include <numeric>
#include <span>
#include <stdexcept>
#include <string>

namespace bc  = boost::container;
namespace bip = boost::interprocess;
namespace fs  = std::filesystem;

namespace scuff::shm {

static constexpr auto SEGMENT_OVERHEAD = 2048;
static constexpr auto OBJECT_AUDIO     = "+audio";
static constexpr auto OBJECT_DATA      = "+data";

struct segment_raii {
	bip::managed_shared_memory seg;
	std::string id;
	bool remove_when_done = false;
	segment_raii() = default;
	segment_raii(const segment_raii&) = delete;
	segment_raii& operator=(const segment_raii&) = delete;
	segment_raii(segment_raii&& rhs) noexcept
		: seg{std::move(rhs.seg)}
		, id{std::move(rhs.id)}
		, remove_when_done{rhs.remove_when_done}
	{
		rhs.remove_when_done = false;
	}
	segment_raii& operator=(segment_raii&& rhs) noexcept {
		if (this != &rhs) {
			// Whatever we already had is going to be replaced, so it's the end of it.
			if (remove_when_done) {
				bip::shared_memory_object::remove(id.c_str());
			}
			seg              = std::move(rhs.seg);
			id               = std::move(rhs.id);
			remove_when_done = rhs.remove_when_done;
			rhs.remove_when_done = false;
		}
		return *this;
	}
	~segment_raii() {
		if (remove_when_done) {
			bip::shared_memory_object::remove(id.c_str());
		}
	}
};

struct open_or_create_segment_result {
	bip::managed_shared_memory seg;
	bool was_created;
};

[[nodiscard]] static
auto is_valid(const segment_raii& seg) -> bool {
	return !seg.id.empty();
}

[[nodiscard]] static
// If making the segment fails part of the way through (e.g. there isn't enough room for it) then whatever was made is
// removed, or nobody would ever remove it. A segment which was already there isn't ours, so it's left alone.
auto create_segment(std::string_view id, size_t segment_size) -> bip::managed_shared_memory {
	try {
		return bip::managed_shared_memory{bip::create_only, id.data(), segment_size};
	}
	catch (const bip::interprocess_exception& err) {
		if (err.get_error_code() != bip::already_exists_error) {
			bip::shared_memory_object::remove(id.data());
		}
		throw;
	}
}

[[nodiscard]] static
auto open_or_create_segment(std::string_view id, size_t segment_size) -> open_or_create_segment_result {
	open_or_create_segment_result result;
	try {
		result.seg         = bip::managed_shared_memory{bip::open_only, id.data()};
		result.was_created = false;
	}
	catch (const bip::interprocess_exception&) {
		result.seg         = create_segment(id, segment_size);
		result.was_created = true;
	}
	return result;
}

// A lock-free single-producer single-consumer byte ring.
// There is no mutex, so a process dying in the middle of a read or write can't leave anything locked.
struct msg_buffer {
	// Consumer side. Returns the number of bytes read, which is less than `count` if the ring runs out of bytes.
	[[nodiscard]]
	auto read(std::byte* bytes, size_t count) -> size_t {
		const auto read_pos  = read_pos_.load(std::memory_order_relaxed);
		const auto write_pos = write_pos_.load(std::memory_order_acquire);
		count = std::min<size_t>(count, size_t(write_pos - read_pos));
		if (count == 0) {
			return 0;
		}
		// At most two copies: up to the end of the ring, then from the start of it.
		const auto start = size_t(read_pos % MSG_BUFFER_SIZE);
		const auto first = std::min(count, MSG_BUFFER_SIZE - start);
		std::memcpy(bytes, bytes_.data() + start, first);
		std::memcpy(bytes + first, bytes_.data(), count - first);
		read_pos_.store(read_pos + count, std::memory_order_release);
		return count;
	}
	// Producer side. Returns the number of bytes written, which is less than `count` if the ring runs out of room.
	[[nodiscard]]
	auto write(const std::byte* bytes, size_t count) -> size_t {
		const auto write_pos = write_pos_.load(std::memory_order_relaxed);
		const auto read_pos  = read_pos_.load(std::memory_order_acquire);
		count = std::min<size_t>(count, size_t(MSG_BUFFER_SIZE - (write_pos - read_pos)));
		if (count == 0) {
			return 0;
		}
		const auto start = size_t(write_pos % MSG_BUFFER_SIZE);
		const auto first = std::min(count, MSG_BUFFER_SIZE - start);
		std::memcpy(bytes_.data() + start, bytes, first);
		std::memcpy(bytes_.data(), bytes + first, count - first);
		write_pos_.store(write_pos + count, std::memory_order_release);
		return count;
	}
private:
	std::atomic<uint64_t> read_pos_;
	std::atomic<uint64_t> write_pos_;
	std::array<std::byte, MSG_BUFFER_SIZE> bytes_;
};

// The audio buffers of a device live in the device's segment, after device_data:
// MAX_AUDIO_PORTS input buffers followed by MAX_AUDIO_PORTS output buffers.
// Each buffer is floats_per_buffer(audio_config) floats, laid out channel after channel.
struct device_data {
	scuff::shm_event_buffer events_in;
	scuff::shm_event_buffer events_out;
	audio_config config;
	// How many of the buffers are in use. Written by the sandbox.
	std::atomic<uint32_t> audio_in_count;
	std::atomic<uint32_t> audio_out_count;
};

// A view of a set of audio buffers in a device segment.
// This lives in the process which looks at the segment, it can't live in the segment itself
// because the segment is mapped at different addresses in different processes.
struct audio_buffers_view {
	using buffer = std::span<float>;
	audio_buffers_view() = default;
	audio_buffers_view(float* first, size_t floats_per_buffer, const std::atomic<uint32_t>* count)
		: first_{first}, stride_{floats_per_buffer}, count_{count}
	{}
	[[nodiscard]] auto size() const -> size_t           { return count_ ? std::min<size_t>(count_->load(std::memory_order_relaxed), MAX_AUDIO_PORTS) : 0; }
	// The sandbox is trusted no more than any other plugin host, so out of range indices are the caller's job to avoid.
	[[nodiscard]] auto operator[](size_t i) const -> buffer { return buffer{first_ + i * stride_, stride_}; }
	[[nodiscard]] auto at(size_t i) const -> buffer     { if (i >= size()) { throw std::out_of_range{"Audio port index out of range."}; } return (*this)[i]; }
	struct iterator {
		const audio_buffers_view* view; size_t i;
		auto operator*() const -> buffer         { return (*view)[i]; }
		auto operator++() -> iterator&           { ++i; return *this; }
		auto operator!=(const iterator& o) const -> bool { return i != o.i; }
	};
	[[nodiscard]] auto begin() const -> iterator { return {this, 0}; }
	[[nodiscard]] auto end() const -> iterator   { return {this, size()}; }
private:
	float* first_ = nullptr;
	size_t stride_ = 0;
	const std::atomic<uint32_t>* count_ = nullptr;
};

struct sandbox_data {
	msg_buffer msgs_in;
	msg_buffer msgs_out;
	signaling::sandbox_shm_data signaling;
	// The client increments this regularly to show that it is still alive. This is out of
	// band (not a message) so that it can't get stuck behind a big message in the queue.
	std::atomic<uint64_t> client_heartbeat;
};

struct group_data {
	signaling::group_shm_data signaling;
	audio_config config;
};

template <typename T> static
auto find_shm_obj(bip::managed_shared_memory* seg, std::string_view id, T** out_ptr) -> size_t {
	const auto [found_ptr, count] = seg->find<T>(id.data());
	*out_ptr = found_ptr;
	return count;
}

template <typename T> [[nodiscard]] static
auto find_shm_obj_value(bip::managed_shared_memory* seg, std::string_view id, T* out_value) -> size_t {
	const auto [found_ptr, count] = seg->find<T>(id.data());
	if (!found_ptr) {
		return 0;
	}
	*out_value = *found_ptr;
	return count;
}

template <typename T> static
auto require_shm_obj(bip::managed_shared_memory* seg, std::string_view id, size_t required_count, T** out_ptr) -> void {
	const auto count = find_shm_obj(seg, id, out_ptr);
	if (count < required_count) {
		throw std::runtime_error{"Could not find shared memory object: " + std::string{id}};
	}
}

struct group {
	segment_raii seg;
	group_data* data = nullptr;
	signaling::group_local_data signaling;
};

struct sandbox {
	segment_raii seg;
	sandbox_data* data = nullptr;
	signaling::sandbox_local_data signaling;
};

struct device {
	segment_raii seg;
	device_data* data = nullptr;
	float* audio_floats = nullptr; // The first float of the first buffer (the first input buffer.)
};

[[nodiscard]] static
auto get_config(const device& shm) -> const audio_config& {
	return shm.data->config;
}

[[nodiscard]] static
auto audio_in(const device& shm) -> audio_buffers_view {
	return audio_buffers_view{shm.audio_floats, floats_per_buffer(shm.data->config), &shm.data->audio_in_count};
}

[[nodiscard]] static
auto audio_out(const device& shm) -> audio_buffers_view {
	const auto stride = floats_per_buffer(shm.data->config);
	return audio_buffers_view{shm.audio_floats + MAX_AUDIO_PORTS * stride, stride, &shm.data->audio_out_count};
}

static constexpr auto GROUP_SEGMENT_SIZE   = sizeof(group_data) + SEGMENT_OVERHEAD;
static constexpr auto SANDBOX_SEGMENT_SIZE = sizeof(sandbox_data) + SEGMENT_OVERHEAD;

[[nodiscard]] static
auto get_device_segment_size(const audio_config& config) -> size_t {
	return sizeof(device_data) + 2 * MAX_AUDIO_PORTS * scuff::floats_per_buffer(config) * sizeof(float) + 2 * SEGMENT_OVERHEAD;
}

[[nodiscard]] static
auto create_group(std::string_view shmid, bool remove_when_done, const audio_config& config) -> group {
	group shm;
	shm.seg.seg              = create_segment(shmid, GROUP_SEGMENT_SIZE);
	shm.seg.id               = shmid;
	shm.seg.remove_when_done = remove_when_done;
	shm.data                 = shm.seg.seg.construct<group_data>(OBJECT_DATA)();
	shm.data->config         = config;
	signaling::init(signaling::clientside_group_init{shmid, {&shm.signaling, &shm.data->signaling}});
	return shm;
}

[[nodiscard]] static
auto open_group(std::string_view shmid) -> group {
	group shm;
	shm.seg.seg             = bip::managed_shared_memory{bip::open_only, shmid.data()};
	shm.seg.id              = shmid;
	require_shm_obj<group_data>(&shm.seg.seg, OBJECT_DATA, 1, &shm.data);
	signaling::init(signaling::sandboxside_group_init{shmid, {&shm.signaling, &shm.data->signaling}});
	return shm;
}

[[nodiscard]] static
auto make_group_id(std::string_view instance_id, id::group group_id) -> std::string {
	return std::format("{}+group+{}", instance_id, group_id.value);
}

[[nodiscard]] static
auto create_sandbox(std::string_view shmid, bool remove_when_done) -> sandbox {
	sandbox shm;
	shm.seg.seg              = create_segment(shmid, SANDBOX_SEGMENT_SIZE);
	shm.seg.id               = shmid;
	shm.seg.remove_when_done = remove_when_done;
	shm.data = shm.seg.seg.construct<sandbox_data>(OBJECT_DATA)();
	signaling::init(signaling::clientside_sandbox_init{shmid, {&shm.signaling, &shm.data->signaling}});
	return shm;
}

[[nodiscard]] static
auto open_sandbox(std::string_view shmid) -> sandbox {
	sandbox shm;
	shm.seg.seg             = bip::managed_shared_memory{bip::open_only, shmid.data()};
	shm.seg.id              = shmid;
	require_shm_obj<sandbox_data>(&shm.seg.seg, OBJECT_DATA, 1, &shm.data);
	signaling::init(signaling::sandboxside_sandbox_init{shmid, {&shm.signaling, &shm.data->signaling}});
	return shm;
}

[[nodiscard]] static
// Every launch of a sandbox gets its own shared memory, so the generation is part of the ID.
auto make_sandbox_id(std::string_view instance_id, id::sandbox sbox_id, int generation) -> std::string {
	return std::format("{}+sbox+{}+{}", instance_id, sbox_id.value, generation);
}

[[nodiscard]] static
auto send_bytes_to_client(const sandbox& shm, const std::byte* bytes, size_t count) -> size_t {
	return shm.data->msgs_out.write(bytes, count);
}

[[nodiscard]] static
auto send_bytes_to_sandbox(const sandbox& shm, const std::byte* bytes, size_t count) -> size_t {
	return shm.data->msgs_in.write(bytes, count);
}

[[nodiscard]] static
auto receive_bytes_from_client(const sandbox& shm, std::byte* bytes, size_t count) -> size_t {
	return shm.data->msgs_in.read(bytes, count);
}

[[nodiscard]] static
auto receive_bytes_from_sandbox(const sandbox& shm, std::byte* bytes, size_t count) -> size_t {
	return shm.data->msgs_out.read(bytes, count);
}

static
auto on_device_created(device* shm, const audio_config& config) -> void {
	shm->data         = shm->seg.seg.construct<device_data>(OBJECT_DATA)();
	shm->data->config = config;
	shm->audio_floats = shm->seg.seg.construct<float>(OBJECT_AUDIO)[2 * MAX_AUDIO_PORTS * scuff::floats_per_buffer(config)](0.0f);
}

static
auto on_device_opened(device* shm) -> void {
	require_shm_obj<device_data>(&shm->seg.seg, OBJECT_DATA, 1, &shm->data);
	// The sandbox is not trusted. Don't believe anything it says about the size of its buffers without looking.
	const auto config = shm->data->config;
	if (!scuff::is_valid(config)) {
		throw std::runtime_error{"Device shared memory has an invalid audio config."};
	}
	require_shm_obj<float>(&shm->seg.seg, OBJECT_AUDIO, 2 * MAX_AUDIO_PORTS * scuff::floats_per_buffer(config), &shm->audio_floats);
}

[[nodiscard]] static
auto open_device(std::string_view id, bool remove_when_done) -> device {
	device shm;
	shm.seg.seg              = bip::managed_shared_memory{bip::open_only, id.data()};
	shm.seg.id               = id;
	shm.seg.remove_when_done = remove_when_done;
	on_device_opened(&shm);
	return shm;
}

[[nodiscard]] static
auto open_or_create_device(std::string_view id, bool remove_when_done, const audio_config& config) -> device {
	device shm;
	auto result              = open_or_create_segment(id, get_device_segment_size(config));
	shm.seg.seg              = std::move(result.seg);
	shm.seg.id               = id;
	shm.seg.remove_when_done = remove_when_done;
	if (result.was_created) {
		on_device_created(&shm, config);
	}
	else {
		on_device_opened(&shm);
	}
	return shm;
}

[[nodiscard]] static
auto make_device_id(std::string_view sbox_shmid, id::device dev_id) -> std::string {
	return std::format("{}+dev+{}", sbox_shmid, dev_id.value);
}

[[nodiscard]] static
auto get_shm_emulation_root_dir(fs::path data_home_dir) -> fs::path {
	return data_home_dir / "scuff";
}

[[nodiscard]] static
auto get_shm_emulation_process_dir(fs::path data_home_dir, std::string_view pid) -> fs::path {
	return get_shm_emulation_root_dir(data_home_dir) / pid;
}

} // scuff::shm