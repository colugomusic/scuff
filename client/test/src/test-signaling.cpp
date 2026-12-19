// Tests of the lower-level pieces which the client and the sandbox are built on. None of these start a sandbox.

#include "test-utils.hpp"
#include "common-event-buffer.hpp"
#include "common-events-clap.hpp"
#include "common-ipc-event.hpp"
#include "common-message-send-rcv.hpp"
#include "common-os.hpp"
#include "common-serialize-messages.hpp"
#include "common-shm.hpp"
#include "common-signaling.hpp"
#include "jthread.hpp"
#include "common-slot-buffer.hpp"
#include "common-util.hpp"
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <tuple>

TEST_CASE("slot_buffer: every pending item gets its own slot") {
	slot_buffer<std::function<void(int)>> buffer;
	std::vector<int> calls;
	std::set<size_t> slots;
	// More than the initial capacity, so the buffer has to grow.
	for (int i = 0; i < 100; i++) {
		slots.insert(buffer.put([&calls, i](int) { calls.push_back(i); }));
	}
	CHECK(slots.size() == 100);
	for (const auto slot : slots) {
		CHECK(call(buffer, slot, 0));
	}
	CHECK(calls.size() == 100);
	// Each callback was called exactly once.
	std::set<int> unique{calls.begin(), calls.end()};
	CHECK(unique.size() == 100);
}

TEST_CASE("slot_buffer: a slot can only be taken once") {
	slot_buffer<std::function<void()>> buffer;
	int count = 0;
	const auto slot = buffer.put([&count] { count++; });
	CHECK(call(buffer, slot));
	CHECK(!call(buffer, slot));
	CHECK(count == 1);
	// A slot which has been freed is never used again, so a late answer to the old one can't reach the new item.
	const auto slot2 = buffer.put([&count] { count += 10; });
	CHECK(slot2 != slot);
	CHECK(!call(buffer, slot));
	CHECK(count == 1);
	CHECK(call(buffer, slot2));
	CHECK(count == 11);
}

TEST_CASE("slot_buffer: items whose deadline has passed can be taken") {
	slot_buffer<std::function<void()>> buffer;
	const auto now = std::chrono::steady_clock::now();
	const auto old_slot   = buffer.put([] {}, now - std::chrono::seconds(1));
	const auto young_slot = buffer.put([] {}, now + std::chrono::hours(1));
	const auto forever    = buffer.put([] {});
	CHECK(buffer.take_expired(now).size() == 1);
	CHECK(!call(buffer, old_slot));
	CHECK(call(buffer, young_slot));
	CHECK(call(buffer, forever));
	CHECK(buffer.size() == 0);
}

TEST_CASE("slot_buffer: bogus slots are ignored") {
	slot_buffer<std::function<void()>> buffer;
	CHECK(!call(buffer, slot_buffer<std::function<void()>>::NO_SLOT));
	CHECK(!call(buffer, 12345));
	CHECK(!call(buffer, 0));
}

TEST_CASE("slot_buffer: take_all lets go of everything") {
	slot_buffer<std::function<void()>> buffer;
	int count = 0;
	for (int i = 0; i < 40; i++) { std::ignore = buffer.put([&count] { count++; }); }
	CHECK(buffer.take_all().size() == 40);
	CHECK(buffer.take_all().empty());
	CHECK(count == 0);
}

TEST_CASE("slot_buffer: once closed, everything pending and everything put in later is handed back") {
	slot_buffer<std::function<void(int)>> buffer;
	std::vector<int> calls;
	const auto a = buffer.put([&calls](int v) { calls.push_back(v); });
	auto pending = buffer.close([](std::function<void(int)> fn) { fn(2); });
	REQUIRE(pending.size() == 1);
	pending[0](1);
	CHECK_FALSE(call(buffer, a, 0));
	// A value which is put in after the buffer was closed (e.g. by a thread which hadn't heard yet) isn't left there.
	CHECK(buffer.put([&calls](int v) { calls.push_back(v); }) == slot_buffer<std::function<void(int)>>::NO_SLOT);
	CHECK(buffer.size() == 0);
	CHECK(calls == std::vector<int>{1, 2});
}

TEST_CASE("serialization: device_create keeps its callback, its path and whether it has a GUI") {
	scuff::msg::in::device_create in;
	in.dev_id        = 7;
	in.type          = scuff::plugin_type::clap;
	in.plugfile_path = std::filesystem::path{u8"/some/K\u00f6nig/\u97f3.clap"};
	in.plugin_id     = "some.plugin";
	in.has_gui       = true;
	in.callback      = 12;
	const auto bytes = serialize(scuff::msg::in::msg{in});
	scuff::msg::in::msg out;
	deserialize(bytes, &out);
	const auto& result = std::get<scuff::msg::in::device_create>(out);
	CHECK(result.dev_id == 7);
	CHECK(result.plugfile_path == in.plugfile_path);
	CHECK(result.plugin_id == "some.plugin");
	CHECK(result.has_gui);
	CHECK(result.callback == 12);
}

TEST_CASE("message queue: messages bigger than the ring arrive intact") {
	static scuff::shm::msg_buffer ring;
	scuff::msg::sender<scuff::msg::in::msg> sender;
	scuff::msg::receiver<scuff::msg::in::msg> receiver;
	// A state which is a few times the size of the ring.
	std::vector<std::byte> state(3 * size_t(scuff::MSG_BUFFER_SIZE) + 123);
	for (size_t i = 0; i < state.size(); i++) { state[i] = std::byte(i * 31 + 7); }
	sender.enqueue(scuff::msg::in::device_load{5, state, 9});
	sender.enqueue(scuff::msg::in::panic{});
	std::vector<scuff::msg::in::msg> received;
	const auto send    = [](const std::byte* bytes, size_t count) { return ring.write(bytes, count); };
	const auto receive = [](std::byte* bytes, size_t count) { return ring.read(bytes, count); };
	for (int i = 0; i < 100 && received.size() < 2; i++) {
		sender.send(send);
		for (const auto& msg : receiver.receive(receive)) { received.push_back(msg); }
	}
	REQUIRE(received.size() == 2);
	const auto& load = std::get<scuff::msg::in::device_load>(received[0]);
	CHECK(load.dev_id == 5);
	CHECK(load.callback == 9);
	CHECK(load.state == state);
	CHECK(std::holds_alternative<scuff::msg::in::panic>(received[1]));
}

TEST_CASE("message queue: a corrupt size is an error, not a huge allocation") {
	static scuff::shm::msg_buffer ring;
	const uint64_t bogus = uint64_t(1) << 60;
	CHECK(ring.write(reinterpret_cast<const std::byte*>(&bogus), sizeof(bogus)) == sizeof(bogus));
	scuff::msg::receiver<scuff::msg::in::msg> receiver;
	const auto receive = [](std::byte* bytes, size_t count) { return ring.read(bytes, count); };
	CHECK_THROWS(receiver.receive(receive));
}

TEST_CASE("message ring: wraps around") {
	static scuff::shm::msg_buffer ring;
	std::vector<std::byte> out(1000);
	size_t counter = 0;
	for (int round = 0; round < 3000; round++) {
		std::vector<std::byte> in(777);
		for (auto& b : in) { b = std::byte(counter++); }
		REQUIRE(ring.write(in.data(), in.size()) == in.size());
		REQUIRE(ring.read(out.data(), in.size()) == in.size());
		REQUIRE(std::equal(in.begin(), in.end(), out.begin()));
	}
	// Nothing left, and full means the write is cut short rather than overwriting anything.
	CHECK(ring.read(out.data(), 1) == 0);
	std::vector<std::byte> big(scuff::MSG_BUFFER_SIZE + 10);
	CHECK(ring.write(big.data(), big.size()) == size_t(scuff::MSG_BUFFER_SIZE));
	CHECK(ring.write(big.data(), 1) == 0);
}

namespace {
// The positions of a ring, as the other process could write them. (They are the first two members.)
static_assert(std::is_standard_layout_v<scuff::shm::msg_buffer>);
auto ring_positions(scuff::shm::msg_buffer* ring) -> std::atomic<uint64_t>* {
	return reinterpret_cast<std::atomic<uint64_t>*>(ring);
}
} // namespace

TEST_CASE("message ring: positions which can't be right are an error, not a copy past the end of the ring") {
	static scuff::shm::msg_buffer ring;
	std::vector<std::byte> big(4 * size_t(scuff::MSG_BUFFER_SIZE));
	SUBCASE("the reader is ahead of the writer") {
		ring_positions(&ring)[0].store(3 << 20);
		ring_positions(&ring)[1].store(0);
		CHECK_THROWS_AS(std::ignore = ring.write(big.data(), big.size()), scuff::shm::corrupt_msg_buffer);
		CHECK_THROWS_AS(std::ignore = ring.read(big.data(), big.size()), scuff::shm::corrupt_msg_buffer);
	}
	SUBCASE("the writer is more than a ring ahead of the reader") {
		ring_positions(&ring)[0].store(0);
		ring_positions(&ring)[1].store(uint64_t(scuff::MSG_BUFFER_SIZE) + 1);
		CHECK_THROWS_AS(std::ignore = ring.read(big.data(), big.size()), scuff::shm::corrupt_msg_buffer);
		CHECK_THROWS_AS(std::ignore = ring.write(big.data(), big.size()), scuff::shm::corrupt_msg_buffer);
	}
	SUBCASE("a full ring near the point where the positions wrap is fine") {
		const auto pos = std::numeric_limits<uint64_t>::max() - 100;
		ring_positions(&ring)[0].store(pos);
		ring_positions(&ring)[1].store(pos);
		CHECK(ring.write(big.data(), big.size()) == size_t(scuff::MSG_BUFFER_SIZE));
		CHECK(ring.read(big.data(), big.size()) == size_t(scuff::MSG_BUFFER_SIZE));
	}
}

TEST_CASE("message queue: a big message is not allocated before its bytes arrive") {
	// The size says the biggest message there can be, but only a few bytes of it ever turn up.
	static scuff::shm::msg_buffer ring;
	const uint64_t size = scuff::MAX_MSG_SIZE;
	REQUIRE(ring.write(reinterpret_cast<const std::byte*>(&size), sizeof(size)) == sizeof(size));
	std::vector<std::byte> some(100);
	REQUIRE(ring.write(some.data(), some.size()) == some.size());
	scuff::msg::receiver<scuff::msg::in::msg> receiver;
	size_t biggest_request = 0;
	const auto receive = [&biggest_request](std::byte* bytes, size_t count) {
		biggest_request = std::max(biggest_request, count);
		return ring.read(bytes, count);
	};
	CHECK(receiver.receive(receive).empty());
	CHECK(biggest_request <= size_t(scuff::MSG_BUFFER_SIZE));
}

TEST_CASE("device shared memory: the client only uses the config it expects") {
	const auto id     = std::format("scuff-test-dev-{}", scuff::os::get_process_id());
	const auto config = scuff::audio_config{64, 2};
	auto sbox_side    = scuff::shm::create_device(id, true, config);
	SUBCASE("a segment which is too small for the client's config is refused") {
		CHECK_THROWS(std::ignore = scuff::shm::open_device(id, false, scuff::audio_config{128, 2}));
	}
	SUBCASE("a segment with some other config is refused, even if it is big enough") {
		CHECK_THROWS(std::ignore = scuff::shm::open_device(id, false, scuff::audio_config{32, 2}));
	}
	SUBCASE("a config which the sandbox changes afterwards makes no difference to the client") {
		const auto client_side = scuff::shm::open_device(id, false, config);
		const auto before_in   = scuff::shm::audio_in(client_side)[1];
		const auto before_out  = scuff::shm::audio_out(client_side)[1];
		sbox_side.data->config = scuff::audio_config{scuff::MAX_VECTOR_SIZE, 8};
		CHECK(scuff::shm::get_config(client_side) == config);
		CHECK(scuff::shm::audio_in(client_side)[1].data() == before_in.data());
		CHECK(scuff::shm::audio_out(client_side)[1].data() == before_out.data());
		CHECK(scuff::shm::audio_out(client_side)[1].size() == scuff::floats_per_buffer(config));
	}
	SUBCASE("the audio buffers are shared") {
		const auto client_side = scuff::shm::open_device(id, false, config);
		scuff::shm::audio_out(sbox_side)[3][5] = 0.5f;
		CHECK(scuff::shm::audio_out(client_side)[3][5] == 0.5f);
	}
}

TEST_CASE("events: a wait with a timeout times out") {
	static scuff::ipc::shared_event shared;
	scuff::ipc::init(scuff::ipc::shared_event_create{&shared, "scuff-test-event-1"});
	scuff::ipc::local_event event{scuff::ipc::local_event_create{&shared}};
	const auto start = test::clock::now();
	CHECK(!event.wait_for(std::chrono::milliseconds{50}));
	const auto elapsed = test::clock::now() - start;
	CHECK(elapsed >= std::chrono::milliseconds{40});
	CHECK(elapsed < std::chrono::seconds{5});
}

TEST_CASE("events: a signal is consumed by exactly one wait") {
	static scuff::ipc::shared_event shared;
	scuff::ipc::init(scuff::ipc::shared_event_create{&shared, "scuff-test-event-2"});
	scuff::ipc::local_event event{scuff::ipc::local_event_create{&shared}};
	event.set();
	CHECK(event.wait_for(std::chrono::milliseconds{1000}));
	// If the event stayed set then this would return immediately, and we'd see a signal that nobody sent.
	CHECK(!event.wait_for(std::chrono::milliseconds{20}));
	// Setting an event more than once before it's waited on is still one signal.
	event.set();
	event.set();
	CHECK(event.wait_for(std::chrono::milliseconds{1000}));
	CHECK(!event.wait_for(std::chrono::milliseconds{20}));
}

TEST_CASE("events: a wait is woken by another thread") {
	static scuff::ipc::shared_event shared;
	scuff::ipc::init(scuff::ipc::shared_event_create{&shared, "scuff-test-event-3"});
	scuff::ipc::local_event event{scuff::ipc::local_event_create{&shared}};
	std::thread thread{[&event] {
		std::this_thread::sleep_for(std::chrono::milliseconds{30});
		event.set();
	}};
	CHECK(event.wait_for(std::chrono::seconds{5}));
	thread.join();
}

namespace {

// Both ends of the signalling, in one process.
struct signaling_rig {
	scuff::ipc::shared_event group_event;
	scuff::ipc::shared_event sbox_event;
	scuff::signaling::group_local_data group_local;
	scuff::signaling::group_shm_data group_shm{};
	scuff::signaling::sandbox_local_data sbox_local;
	scuff::signaling::sandbox_shm_data sbox_shm{};
	signaling_rig(std::string_view name) {
		// Both ends use the same local objects here, which is fine: they are only ever one thread each.
		scuff::signaling::init(scuff::signaling::clientside_group_init{name, {&group_local, &group_shm}});
		scuff::signaling::init(scuff::signaling::clientside_sandbox_init{std::string{name} + "+sbox", {&sbox_local, &sbox_shm}});
	}
	[[nodiscard]] auto client_sandbox() { return scuff::signaling::clientside_sandbox{&sbox_local, &sbox_shm}; }
	[[nodiscard]] auto client_group() { return scuff::signaling::clientside_group{&group_local, &group_shm}; }
	[[nodiscard]] auto sandbox_sandbox() { return scuff::signaling::sandboxside_sandbox{&sbox_local, &sbox_shm}; }
	[[nodiscard]] auto sandbox_group() { return scuff::signaling::sandboxside_group{&group_local, &group_shm}; }
};

} // namespace

TEST_CASE("signaling: a cycle completes when the sandbox reports its epoch") {
	signaling_rig rig{"scuff-test-sig-1"};
	scuff::stop_source stop;
	std::thread sandbox{[&] {
		uint64_t epoch = 0;
		while (scuff::signaling::wait_for_work_begin(rig.sandbox_sandbox(), stop.get_token(), &epoch) == scuff::signaling::sandbox_wait_result::signaled) {
			scuff::signaling::notify_sandbox_done(rig.sandbox_group(), rig.sandbox_sandbox(), epoch);
		}
	}};
	for (int i = 0; i < 100; i++) {
		const auto epoch = scuff::signaling::begin_cycle(rig.client_group());
		REQUIRE(scuff::signaling::is_idle(rig.client_sandbox()));
		scuff::signaling::work_begin(rig.client_sandbox(), epoch);
		const auto result = scuff::signaling::wait_for_cycle_done(rig.client_group(), std::chrono::seconds{5}, [&] { return scuff::signaling::is_done(rig.client_sandbox(), epoch); });
		REQUIRE(result == scuff::signaling::client_wait_result::done);
	}
	stop.request_stop();
	scuff::signaling::unblock_self(rig.sandbox_sandbox());
	sandbox.join();
}

TEST_CASE("signaling: a sandbox which never answers can't hold the client up forever") {
	signaling_rig rig{"scuff-test-sig-2"};
	const auto epoch = scuff::signaling::begin_cycle(rig.client_group());
	scuff::signaling::work_begin(rig.client_sandbox(), epoch);
	const auto start  = test::clock::now();
	const auto result = scuff::signaling::wait_for_cycle_done(rig.client_group(), std::chrono::milliseconds{100}, [&] { return scuff::signaling::is_done(rig.client_sandbox(), epoch); });
	CHECK(result == scuff::signaling::client_wait_result::not_responding);
	CHECK(test::clock::now() - start < std::chrono::seconds{5});
	// The sandbox is still busy so it's not given more work.
	CHECK(!scuff::signaling::is_idle(rig.client_sandbox()));
}

TEST_CASE("signaling: a stale or spurious signal doesn't count as work") {
	signaling_rig rig{"scuff-test-sig-3"};
	scuff::stop_source stop;
	std::atomic<int> processed = 0;
	std::thread sandbox{[&] {
		uint64_t epoch = 0;
		while (scuff::signaling::wait_for_work_begin(rig.sandbox_sandbox(), stop.get_token(), &epoch) == scuff::signaling::sandbox_wait_result::signaled) {
			processed++;
			scuff::signaling::notify_sandbox_done(rig.sandbox_group(), rig.sandbox_sandbox(), epoch);
		}
	}};
	// Wake the sandbox up a few times for no reason.
	for (int i = 0; i < 5; i++) {
		scuff::signaling::unblock_self(rig.sandbox_sandbox());
		std::this_thread::sleep_for(std::chrono::milliseconds{5});
	}
	CHECK(processed == 0);
	const auto epoch = scuff::signaling::begin_cycle(rig.client_group());
	scuff::signaling::work_begin(rig.client_sandbox(), epoch);
	CHECK(scuff::signaling::wait_for_cycle_done(rig.client_group(), std::chrono::seconds{5}, [&] { return scuff::signaling::is_done(rig.client_sandbox(), epoch); }) == scuff::signaling::client_wait_result::done);
	CHECK(processed == 1);
	stop.request_stop();
	scuff::signaling::unblock_self(rig.sandbox_sandbox());
	sandbox.join();
}

TEST_CASE("audio_config: validation") {
	CHECK(scuff::is_valid(scuff::audio_config{}));
	CHECK(scuff::is_valid(scuff::audio_config{64, 1}));
	CHECK(scuff::is_valid(scuff::audio_config{4096, 8}));
	CHECK(!scuff::is_valid(scuff::audio_config{0, 2}));
	CHECK(!scuff::is_valid(scuff::audio_config{256, 0}));
	CHECK(!scuff::is_valid(scuff::audio_config{scuff::MAX_VECTOR_SIZE + 1, 2}));
	CHECK(scuff::floats_per_buffer(scuff::audio_config{64, 3}) == 192);
}

TEST_CASE("deserialization: a message which lies about its size is an error") {
	// A device_load message whose state claims to be much bigger than the message.
	const auto good = serialize(scuff::msg::in::msg{scuff::msg::in::device_load{1, std::vector<std::byte>(10), 2}});
	{
		scuff::msg::in::msg out;
		CHECK_NOTHROW(deserialize(good, &out));
	}
	// Chop bits off the end.
	for (size_t n = 0; n < good.size(); n++) {
		std::vector<std::byte> cut(good.begin(), good.begin() + n);
		scuff::msg::in::msg out;
		CHECK_THROWS(deserialize(cut, &out));
	}
	// Make the length of the state enormous.
	auto bad = good;
	const uint64_t huge = ~uint64_t(0) / 2;
	std::memcpy(bad.data() + sizeof(size_t) + sizeof(int64_t), &huge, sizeof(huge));
	scuff::msg::in::msg out;
	CHECK_THROWS(deserialize(bad, &out));
	// A message type which doesn't exist.
	auto no_such_type = good;
	const uint64_t type = 9999;
	std::memcpy(no_such_type.data(), &type, sizeof(type));
	CHECK_THROWS(deserialize(no_such_type, &out));
}

TEST_CASE("message queue: a message which makes no sense is dropped, and the ones around it still arrive") {
	static scuff::shm::msg_buffer ring;
	const auto send    = [](const std::byte* bytes, size_t count) { return ring.write(bytes, count); };
	const auto receive = [](std::byte* bytes, size_t count) { return ring.read(bytes, count); };
	scuff::msg::sender<scuff::msg::in::msg> sender;
	scuff::msg::receiver<scuff::msg::in::msg> receiver;
	sender.enqueue(scuff::msg::in::device_erase{1});
	sender.send(send);
	// A message whose size is fine but whose contents are nonsense (a variant index which doesn't exist.)
	const std::vector<std::byte> garbage(16, std::byte{0xFF});
	const size_t garbage_size = garbage.size();
	REQUIRE(ring.write(reinterpret_cast<const std::byte*>(&garbage_size), sizeof(garbage_size)) == sizeof(garbage_size));
	REQUIRE(ring.write(garbage.data(), garbage.size()) == garbage.size());
	sender.enqueue(scuff::msg::in::device_erase{2});
	sender.enqueue(scuff::msg::in::device_erase{3});
	sender.send(send);
	const auto received = receiver.receive(receive);
	REQUIRE(received.size() == 3);
	CHECK(std::get<scuff::msg::in::device_erase>(received[0]).dev_id == 1);
	CHECK(std::get<scuff::msg::in::device_erase>(received[1]).dev_id == 2);
	CHECK(std::get<scuff::msg::in::device_erase>(received[2]).dev_id == 3);
	CHECK(receiver.take_errors().size() == 1);
	CHECK(receiver.take_errors().empty());
}

TEST_CASE("message queue: the type of a dropped message is remembered, if it's a real one") {
	static scuff::shm::msg_buffer ring;
	const auto send    = [](const std::byte* bytes, size_t count) { return ring.write(bytes, count); };
	const auto receive = [](std::byte* bytes, size_t count) { return ring.read(bytes, count); };
	scuff::msg::sender<scuff::msg::in::msg> sender;
	scuff::msg::receiver<scuff::msg::in::msg> receiver;
	// An event message whose event is invalid (a midi event whose header says note_on.) The sender doesn't check.
	scuff::events::midi midi{};
	sender.enqueue(scuff::msg::in::event{1, midi});
	sender.send(send);
	// A message whose type doesn't exist.
	const std::vector<std::byte> garbage(16, std::byte{0xFF});
	const size_t garbage_size = garbage.size();
	REQUIRE(ring.write(reinterpret_cast<const std::byte*>(&garbage_size), sizeof(garbage_size)) == sizeof(garbage_size));
	REQUIRE(ring.write(garbage.data(), garbage.size()) == garbage.size());
	sender.enqueue(scuff::msg::in::device_erase{2});
	sender.send(send);
	const auto received = receiver.receive(receive);
	REQUIRE(received.size() == 1);
	CHECK(std::get<scuff::msg::in::device_erase>(received[0]).dev_id == 2);
	CHECK(receiver.take_errors().size() == 2);
	const auto dropped = receiver.take_dropped_types();
	REQUIRE(dropped.size() == 1);
	CHECK(dropped[0] == scuff::msg::in::msg{scuff::msg::in::event{}}.index());
	CHECK(receiver.take_dropped_types().empty());
}

TEST_CASE("serialization: a bool is one byte, and only 0 or 1") {
	const auto msg = scuff::msg::out::msg{scuff::msg::out::device_editor_visible_changed{7, true, 1234}};
	auto bytes = serialize(msg);
	scuff::msg::out::msg out;
	REQUIRE_NOTHROW(deserialize(bytes, &out));
	const auto& changed = std::get<scuff::msg::out::device_editor_visible_changed>(out);
	CHECK(changed.dev_id == 7);
	CHECK(changed.visible);
	CHECK(changed.native_handle == 1234);
	// Bytes left over at the end mean the message isn't what it claims to be.
	auto longer = bytes;
	longer.push_back(std::byte{0});
	CHECK_THROWS(deserialize(longer, &out));
}

TEST_CASE("events: a note expression keeps its channel on the way to the plugin and back") {
	scuff::events::note_expression e{};
	e.header.event_type = scuff::events::type::note_expression;
	e.id         = scuff::events::note_expression_id::volume;
	e.note_id    = 3;
	e.port_index = 1;
	e.channel    = 9;
	e.key        = 60;
	e.value      = 0.5;
	const auto to_clap = scuff::events::clap::scuff_to_clap_conversion_fns{
		[](scuff::idx::param) -> void* { return nullptr; },
		[](scuff::idx::param p) -> clap_id { return clap_id(p.value); }};
	const auto from_clap = scuff::events::clap::clap_to_scuff_conversion_fns{
		[](clap_id id) -> scuff::idx::param { return {size_t(id)}; }};
	const auto clap_event = scuff::events::clap::from_scuff(scuff::event{e}, to_clap);
	CHECK(std::get<clap_event_note_expression_t>(clap_event).channel == 9);
	const auto back = std::get<scuff::events::note_expression>(scuff::events::clap::to_scuff(clap_event, from_clap));
	CHECK(back.channel == 9);
	CHECK(back.key == 60);
	CHECK(back.note_id == 3);
	CHECK(back.value == 0.5);
}

TEST_CASE("events: the end which opened an event and the end which created it signal each other") {
	static scuff::ipc::shared_event shared;
	scuff::ipc::init(scuff::ipc::shared_event_create{&shared, "scuff-test-event-4"});
	scuff::ipc::local_event creator{scuff::ipc::local_event_create{&shared}};
	scuff::ipc::local_event opener{scuff::ipc::local_event_open{&shared}};
	// One way.
	opener.set();
	CHECK(creator.wait_for(std::chrono::milliseconds{1000}));
	CHECK(!creator.wait_for(std::chrono::milliseconds{20}));
	// And the other.
	creator.set();
	CHECK(opener.wait_for(std::chrono::milliseconds{1000}));
	CHECK(!opener.wait_for(std::chrono::milliseconds{20}));
	// Across threads, the way the client and a sandbox use them.
	std::thread thread{[&opener] {
		std::this_thread::sleep_for(std::chrono::milliseconds{30});
		opener.set();
	}};
	CHECK(creator.wait_for(std::chrono::seconds{5}));
	thread.join();
}

TEST_CASE("events: signals from several ends, before anyone waits, are one signal") {
	// The signal says "there's something to look at", not how many things. If they piled up, then later waits would
	// return straight away for signals which were already dealt with.
	static scuff::ipc::shared_event shared;
	scuff::ipc::init(scuff::ipc::shared_event_create{&shared, "scuff-test-event-5"});
	scuff::ipc::local_event creator{scuff::ipc::local_event_create{&shared}};
	scuff::ipc::local_event opener_a{scuff::ipc::local_event_open{&shared}};
	scuff::ipc::local_event opener_b{scuff::ipc::local_event_open{&shared}};
	for (int round = 0; round < 3; round++) {
		opener_a.set();
		opener_b.set();
		opener_a.set();
		CHECK(creator.wait_for(std::chrono::milliseconds{1000}));
		CHECK(!creator.wait_for(std::chrono::milliseconds{20}));
	}
	// A wait with no timeout at all doesn't consume more than one signal either.
	opener_a.set();
	opener_b.set();
	creator.wait();
	CHECK(!creator.wait_for(std::chrono::milliseconds{20}));
}

TEST_CASE("events: two events with the same name given at creation are still separate events") {
	// Each shared event is named by the end which creates it, and names which collide would mean one sandbox's signal
	// waking another. (On Windows the names are generated, on Linux the event is the shared memory itself, and on macOS
	// they're named semaphores.)
	static scuff::ipc::shared_event shared_a;
	static scuff::ipc::shared_event shared_b;
	scuff::ipc::init(scuff::ipc::shared_event_create{&shared_a, "scuff-test-event-6"});
	scuff::ipc::local_event a{scuff::ipc::local_event_create{&shared_a}};
	scuff::ipc::init(scuff::ipc::shared_event_create{&shared_b, "scuff-test-event-7"});
	scuff::ipc::local_event b{scuff::ipc::local_event_create{&shared_b}};
	a.set();
	CHECK(!b.wait_for(std::chrono::milliseconds{20}));
	CHECK(a.wait_for(std::chrono::milliseconds{1000}));
}

namespace {

// The shared memory event buffer, as the other process sees it: bytes it can write anything at all to.
struct shm_event_buffer_bytes {
	scuff::shm_event_buffer buffer{};
	[[nodiscard]] auto raw() -> std::byte* { return reinterpret_cast<std::byte*>(&buffer); }
	// The events come after the size, and fill the rest of the buffer.
	[[nodiscard]] auto events_offset() const -> size_t { return sizeof(buffer) - sizeof(std::array<scuff::shm_event, scuff::EVENT_PORT_SIZE>); }
	auto set_size(uint32_t size) -> void { std::memcpy(raw(), &size, sizeof(size)); }
	[[nodiscard]] auto event(size_t i) -> scuff::shm_event* { return reinterpret_cast<scuff::shm_event*>(raw() + events_offset()) + i; }
};

[[nodiscard]] auto make_sysex(uint32_t size) -> scuff::events::midi_sysex {
	scuff::events::midi_sysex sysex{};
	sysex.header.event_type = scuff::events::type::midi_sysex;
	sysex.size = size;
	return sysex;
}

} // namespace

TEST_CASE("shared memory events: what the other process wrote is checked before it's believed") {
	shm_event_buffer_bytes shm;
	REQUIRE(shm.buffer.push_back(test::make_param_event({}, 3, 0.5).event));
	REQUIRE(shm.buffer.push_back(make_sysex(4)));
	REQUIRE(shm.buffer.push_back(test::make_param_event({}, 4, 0.25).event));
	REQUIRE(shm.buffer.size() == 3);
	// The events survive the trip.
	const auto first = shm.buffer.get(0);
	REQUIRE(first.has_value());
	REQUIRE(std::holds_alternative<scuff::events::param_value>(*first));
	CHECK(std::get<scuff::events::param_value>(*first).param == 3);
	CHECK(std::get<scuff::events::midi_sysex>(*shm.buffer.get(1)).size == 4);
	SUBCASE("a kind of event which doesn't exist is skipped") {
		shm.event(1)->index = 9999;
		CHECK(!shm.buffer.get(1).has_value());
		scuff::event_buffer out;
		shm.buffer.read_into(&out);
		REQUIRE(out.size() == 2);
		CHECK(std::get<scuff::events::param_value>(out[1]).param == 4);
	}
	SUBCASE("a sysex event which says it's bigger than it can be is skipped") {
		auto sysex = make_sysex(scuff::events::MAX_SYSEX_SIZE + 1);
		std::memcpy(shm.event(1)->bytes, &sysex, sizeof(sysex));
		CHECK(!shm.buffer.get(1).has_value());
		auto biggest = make_sysex(scuff::events::MAX_SYSEX_SIZE);
		std::memcpy(shm.event(1)->bytes, &biggest, sizeof(biggest));
		CHECK(shm.buffer.get(1).has_value());
	}
	SUBCASE("a size which is too big is clamped") {
		shm.set_size(~uint32_t(0));
		CHECK(shm.buffer.size() == scuff::EVENT_PORT_SIZE);
		CHECK(shm.buffer.full());
		CHECK(!shm.buffer.push_back(test::make_param_event({}, 5, 1.0).event));
		CHECK(!shm.buffer.get(scuff::EVENT_PORT_SIZE).has_value());
		// Whatever else is in there, reading it is safe, and only events which make sense come out.
		scuff::event_buffer out;
		shm.buffer.read_into(&out);
		CHECK(out.size() <= scuff::EVENT_PORT_SIZE);
		shm.buffer.clear();
		CHECK(shm.buffer.empty());
	}
	SUBCASE("a full buffer drops what doesn't fit") {
		shm.buffer.clear();
		for (size_t i = 0; i < scuff::EVENT_PORT_SIZE; i++) {
			REQUIRE(shm.buffer.push_back(test::make_param_event({}, i, 0.0).event));
		}
		CHECK(!shm.buffer.push_back(test::make_param_event({}, 999, 0.0).event));
		CHECK(shm.buffer.size() == scuff::EVENT_PORT_SIZE);
	}
}

TEST_CASE("deserialization: a sysex event which says it's bigger than it can be is an error") {
	scuff::msg::out::device_events msg;
	msg.dev_id = 1;
	msg.events.push_back(make_sysex(scuff::events::MAX_SYSEX_SIZE));
	const auto good = serialize(scuff::msg::out::msg{msg});
	{
		scuff::msg::out::msg out;
		CHECK_NOTHROW(deserialize(good, &out));
	}
	msg.events[0] = make_sysex(scuff::events::MAX_SYSEX_SIZE + 1);
	const auto bad = serialize(scuff::msg::out::msg{msg});
	scuff::msg::out::msg out;
	CHECK_THROWS(deserialize(bad, &out));
}

TEST_CASE("instance lock: another process can tell whether its holder is alive") {
	const auto dir  = std::filesystem::temp_directory_path() / std::format("scuff-test-lock-{}", scuff::os::get_process_id());
	std::filesystem::create_directories(dir);
	const auto path = dir / "1234.lock";
	std::filesystem::remove(path);
	CHECK(scuff::os::get_lock_state(path) == scuff::os::lock_state::no_lock);
	{
		auto lock = scuff::os::acquire_instance_lock(path);
		CHECK(lock.is_valid());
		CHECK(std::filesystem::exists(path));
		// It's held, even when asked about from this process (which is what a second copy of the library in the same
		// process would do.)
		CHECK(scuff::os::get_lock_state(path) == scuff::os::lock_state::held);
		// Moving it doesn't let go of it.
		auto moved = std::move(lock);
		CHECK(scuff::os::get_lock_state(path) == scuff::os::lock_state::held);
	}
	// Let go of cleanly, the file is removed.
	CHECK(scuff::os::get_lock_state(path) == scuff::os::lock_state::no_lock);
	// A file which nobody holds (what a process which crashed leaves behind) is free.
	std::ofstream{path} << "x";
	CHECK(scuff::os::get_lock_state(path) == scuff::os::lock_state::free);
	// And it can be taken over.
	{
		auto lock = scuff::os::acquire_instance_lock(path);
		CHECK(scuff::os::get_lock_state(path) == scuff::os::lock_state::held);
	}
	std::filesystem::remove_all(dir);
}

TEST_CASE("parent process: this process's parent is alive") {
	// The test runner was started by something which is still waiting for it.
	const auto parent = scuff::os::get_parent_process_id();
	REQUIRE(parent.has_value());
	const auto process = scuff::os::watch_parent_process(*parent);
	CHECK(process.is_parent);
	CHECK(scuff::os::is_alive(process));
}

TEST_CASE("events: an event whose header type doesn't match what kind of event it is isn't used") {
	const auto fns = scuff::events::clap::scuff_to_clap_conversion_fns{
		[](scuff::idx::param) -> void* { return nullptr; },
		[](scuff::idx::param) -> clap_id { return 0; }};
	scuff::events::midi midi{};
	midi.header.event_type = scuff::events::type::midi_sysex;
	CHECK_FALSE(scuff::is_valid(scuff::event{midi}));
	CHECK_THROWS(std::ignore = scuff::events::clap::from_scuff(scuff::event{midi}, fns));
	midi.header.event_type = scuff::events::type::midi;
	CHECK(scuff::is_valid(scuff::event{midi}));
	CHECK(scuff::events::clap::to_header(scuff::events::clap::from_scuff(scuff::event{midi}, fns)).type == CLAP_EVENT_MIDI);
	scuff::events::param_gesture gesture{};
	gesture.header.event_type = scuff::events::type::param_gesture_end;
	CHECK(scuff::is_valid(scuff::event{gesture}));
	gesture.header.event_type = scuff::events::type::param_value;
	CHECK_FALSE(scuff::is_valid(scuff::event{gesture}));
	// And it's dropped on the way through the shared memory.
	scuff::shm_event_buffer buffer{};
	midi.header.event_type = scuff::events::type::midi_sysex;
	REQUIRE(buffer.push_back(scuff::event{midi}));
	CHECK_FALSE(buffer.get(0).has_value());
}

TEST_CASE("paths: paths go between processes as UTF-8") {
	const auto utf8 = std::string{"/plug-ins/K\xc3\xb6nig/\xe9\x9f\xb3.clap"};
	const auto path = scuff::util::path_from_utf8(utf8);
	CHECK(path.u8string() == std::u8string{u8"/plug-ins/K\u00f6nig/\u97f3.clap"});
	CHECK(scuff::util::path_to_utf8(path) == utf8);
	CHECK(scuff::util::has_extension_case_insensitive(path, ".CLAP"));
	CHECK(scuff::util::has_extension_case_insensitive(scuff::util::path_from_utf8("\xe9\x9f\xb3.Clap"), ".clap"));
}
