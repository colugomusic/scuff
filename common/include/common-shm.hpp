#pragma once

#include <cstring>
#include <filesystem>
#include "common-event-buffer.hpp"
#include "common-os.hpp"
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
#include <boost/interprocess/mapped_region.hpp>
#include <boost/interprocess/shared_memory_object.hpp>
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
static constexpr auto OBJECT_DATA      = "+data";

// The name to give Boost.Interprocess for a shared memory ID (see os::shm_name.) The IDs themselves are always ASCII.
[[nodiscard]] inline
auto native_id(std::string_view id) -> os::shm_name {
	return os::shm_name(id.begin(), id.end());
}

// Removes the shared memory object with the ID, if there is one.
inline
auto remove(std::string_view id) -> bool {
	return bip::shared_memory_object::remove(native_id(id).c_str());
}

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
				shm::remove(id);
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
			shm::remove(id);
		}
	}
};

// A plain mapping of a shared memory object, with a fixed layout. Used for the segments which the sandbox makes and
// the client opens. (A managed segment keeps an index of its objects, and a mutex, in the segment itself, so the client
// would have to trust the sandbox not to have tampered with them.)
struct region_raii {
	bip::mapped_region region;
	std::string id;
	bool remove_when_done = false;
	region_raii() = default;
	region_raii(const region_raii&) = delete;
	region_raii& operator=(const region_raii&) = delete;
	region_raii(region_raii&& rhs) noexcept
		: region{std::move(rhs.region)}
		, id{std::move(rhs.id)}
		, remove_when_done{rhs.remove_when_done}
	{
		rhs.remove_when_done = false;
	}
	region_raii& operator=(region_raii&& rhs) noexcept {
		if (this != &rhs) {
			if (remove_when_done) {
				shm::remove(id);
			}
			region           = std::move(rhs.region);
			id               = std::move(rhs.id);
			remove_when_done = rhs.remove_when_done;
			rhs.remove_when_done = false;
		}
		return *this;
	}
	~region_raii() {
		if (remove_when_done) {
			shm::remove(id);
		}
	}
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
		return bip::managed_shared_memory{bip::create_only, native_id(id).c_str(), segment_size};
	}
	catch (const bip::interprocess_exception& err) {
		if (err.get_error_code() != bip::already_exists_error) {
			shm::remove(id);
		}
		throw;
	}
}

// A lock-free single-producer single-consumer byte ring.
// There is no mutex, so a process dying in the middle of a read or write can't leave anything locked.
// Both positions live in shared memory, so the other process can write anything to them (the sandbox is not trusted.)
// Every copy is bounded by the ring itself, whatever the positions say, and positions which can't be right (more bytes
// in the ring than it holds) throw corrupt_msg_buffer, so that the caller can stop trusting the other process.
struct corrupt_msg_buffer : std::runtime_error {
	corrupt_msg_buffer() : std::runtime_error{"The shared message ring is corrupt."} {}
};

struct msg_buffer {
	// Consumer side. Returns the number of bytes read, which is less than `count` if the ring runs out of bytes.
	[[nodiscard]]
	auto read(std::byte* bytes, size_t count) -> size_t {
		const auto read_pos  = read_pos_.load(std::memory_order_relaxed);
		const auto write_pos = write_pos_.load(std::memory_order_acquire);
		count = std::min<size_t>(count, used(read_pos, write_pos));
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
		count = std::min<size_t>(count, MSG_BUFFER_SIZE - used(read_pos, write_pos));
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
	// The number of bytes in the ring. (The positions only ever go up, so the subtraction is right even when they wrap.)
	[[nodiscard]] static
	auto used(uint64_t read_pos, uint64_t write_pos) -> size_t {
		const auto n = write_pos - read_pos;
		if (n > uint64_t(MSG_BUFFER_SIZE)) {
			throw corrupt_msg_buffer{};
		}
		return size_t(n);
	}
	std::atomic<uint64_t> read_pos_;
	std::atomic<uint64_t> write_pos_;
	std::array<std::byte, MSG_BUFFER_SIZE> bytes_;
};

// A device segment has a fixed layout: device_data at the start, then the audio buffers at DEVICE_AUDIO_OFFSET:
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
	// The other way round: the sandbox increments this on every frame of its main loop, and before each thing in a frame
	// which can take a long time (see sbox::signal_main_thread_alive), so that the client can tell a sandbox which is
	// stuck (still running, but not answering anything) from one which is only busy. A process which is
	// stuck is still running as far as the system is concerned. See SANDBOX_HEARTBEAT_TIMEOUT_MS.
	std::atomic<uint64_t> sandbox_heartbeat;
	// How many event messages (msg::in::event) the sandbox has received. The client compares it with how many it has
	// sent, so that events it writes straight to the shared memory can't overtake the ones it sent as messages.
	std::atomic<uint64_t> msg_events_received;
};

struct group_data {
	signaling::group_shm_data signaling;
	audio_config config;
};

template <typename T> static
auto find_shm_obj(bip::managed_shared_memory* seg, std::string_view id, T** out_ptr) -> size_t {
	const auto [found_ptr, count] = seg->find<T>(std::string{id}.c_str());
	*out_ptr = found_ptr;
	return count;
}

template <typename T> [[nodiscard]] static
auto find_shm_obj_value(bip::managed_shared_memory* seg, std::string_view id, T* out_value) -> size_t {
	const auto [found_ptr, count] = seg->find<T>(std::string{id}.c_str());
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
	region_raii seg;
	device_data* data = nullptr;
	float* audio_floats = nullptr; // The first float of the first buffer (the first input buffer.)
	// A local copy of the config, taken (and checked) when the segment was made or opened. The copy in the segment can
	// be changed by the other process at any time, so nothing in here is worked out from it after that.
	audio_config config;
	size_t floats_per_buffer = 0;
};

[[nodiscard]] static
auto get_config(const device& shm) -> const audio_config& {
	return shm.config;
}

[[nodiscard]] static
auto audio_in(const device& shm) -> audio_buffers_view {
	return audio_buffers_view{shm.audio_floats, shm.floats_per_buffer, &shm.data->audio_in_count};
}

[[nodiscard]] static
auto audio_out(const device& shm) -> audio_buffers_view {
	return audio_buffers_view{shm.audio_floats + MAX_AUDIO_PORTS * shm.floats_per_buffer, shm.floats_per_buffer, &shm.data->audio_out_count};
}

static constexpr auto GROUP_SEGMENT_SIZE   = sizeof(group_data) + SEGMENT_OVERHEAD;
static constexpr auto SANDBOX_SEGMENT_SIZE = sizeof(sandbox_data) + SEGMENT_OVERHEAD;

static constexpr size_t DEVICE_AUDIO_OFFSET = (sizeof(device_data) + 63) & ~size_t{63};

[[nodiscard]] static
auto get_device_segment_size(const audio_config& config) -> size_t {
	return DEVICE_AUDIO_OFFSET + 2 * MAX_AUDIO_PORTS * scuff::floats_per_buffer(config) * sizeof(float);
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
	shm.seg.seg             = bip::managed_shared_memory{bip::open_only, native_id(shmid).c_str()};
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
	shm.seg.seg             = bip::managed_shared_memory{bip::open_only, native_id(shmid).c_str()};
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
auto set_device_pointers(device* shm, const audio_config& config) -> void {
	const auto base        = static_cast<std::byte*>(shm->seg.region.get_address());
	shm->data              = reinterpret_cast<device_data*>(base);
	shm->audio_floats      = reinterpret_cast<float*>(base + DEVICE_AUDIO_OFFSET);
	shm->config            = config;
	shm->floats_per_buffer = scuff::floats_per_buffer(config);
}

// Sandbox side.
[[nodiscard]] static
auto create_device(std::string_view id, bool remove_when_done, const audio_config& config) -> device {
	device shm;
	const auto size = get_device_segment_size(config);
	auto obj = bip::shared_memory_object{bip::create_only, native_id(id).c_str(), bip::read_write};
	// From here on, if anything goes wrong then seg removes what was made, or nobody would ever remove it. (It isn't
	// set up before the object is made, because an object which was already there isn't ours.)
	shm.seg.id               = id;
	shm.seg.remove_when_done = remove_when_done;
	obj.truncate(static_cast<bip::offset_t>(size));
	shm.seg.region = bip::mapped_region{obj, bip::read_write, 0, size};
	set_device_pointers(&shm, config);
	std::construct_at(shm.data);
	shm.data->config = config;
	std::uninitialized_fill_n(shm.audio_floats, 2 * MAX_AUDIO_PORTS * shm.floats_per_buffer, 0.0f);
	return shm;
}

// Client side. The sandbox is not trusted, so nothing it says about the segment is believed without looking: the
// segment has to be big enough for the config which the client expects, and the client only ever uses its own config.
// Known limitation (Linux): the size is only checked here, when the segment is mapped. On Linux a POSIX shared memory
// object is a file in /dev/shm which anyone who can write to it can resize, so a sandbox could ftruncate this segment
// (or the group and sandbox segments, which it opens read-write) to something smaller afterwards. The client's next
// access past the new end would then raise SIGBUS and crash the client. A plugin which is merely buggy won't do that,
// only one which sets out to, and protecting the client from deliberately malicious plugins is out of scope. (It could
// be prevented with memfd_create and F_SEAL_SHRINK, which Boost.Interprocess doesn't support.) Windows and macOS are
// not affected: a section can't be resized there, and a POSIX shared memory object can only be sized once.
[[nodiscard]] static
auto open_device(std::string_view id, bool remove_when_done, const audio_config& expected_config) -> device {
	if (!scuff::is_valid(expected_config)) {
		throw std::runtime_error{"Invalid audio config."};
	}
	device shm;
	auto obj = bip::shared_memory_object{bip::open_only, native_id(id).c_str(), bip::read_write};
	shm.seg.id               = id;
	shm.seg.remove_when_done = remove_when_done;
	bip::offset_t obj_size = 0;
	const auto size = get_device_segment_size(expected_config);
	if (!obj.get_size(obj_size) || obj_size < 0 || static_cast<uint64_t>(obj_size) < size) {
		throw std::runtime_error{"Device shared memory is too small."};
	}
	shm.seg.region = bip::mapped_region{obj, bip::read_write, 0, size};
	set_device_pointers(&shm, expected_config);
	if (shm.data->config != expected_config) {
		throw std::runtime_error{"Device shared memory has the wrong audio config."};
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