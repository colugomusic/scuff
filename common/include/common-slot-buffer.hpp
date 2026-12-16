#pragma once

#include <cassert>
#include <cstdint>
#include <mutex>
#include <numeric>
#include <utility>
#include <vector>

// A thread-safe table of pending callbacks, addressed by slot index.
// Slots are cleared when they are taken, so a callback can only ever be invoked once.
template <typename T>
struct slot_buffer {
	// Can be passed as a callback index to indicate that no callback is wanted.
	static constexpr auto NO_SLOT = SIZE_MAX;
	slot_buffer() {
		reset_capacity(INITIAL_CAPACITY);
	}
	auto put(T value) -> size_t {
		auto lock = std::unique_lock(mutex);
		if (free_indices.empty()) {
			add_capacity();
		}
		const auto index = pop_free_index();
		buffer[index]    = std::move(value);
		used[index]      = true;
		return index;
	}
	// Removes and returns the value in the slot.
	// Returns a default-constructed (empty) value if the slot is not in use.
	auto take(size_t index) -> T {
		auto lock = std::unique_lock(mutex);
		if (index >= buffer.size() || !used[index]) {
			return T{};
		}
		auto value   = std::move(buffer[index]);
		buffer[index] = T{};
		used[index]   = false;
		push_free_index(index);
		return value;
	}
	// Removes every pending value and returns them.
	auto take_all() -> std::vector<T> {
		auto lock = std::unique_lock(mutex);
		std::vector<T> out;
		for (size_t i = 0; i < buffer.size(); ++i) {
			if (used[i]) {
				out.push_back(std::move(buffer[i]));
				buffer[i] = T{};
				used[i]   = false;
				push_free_index(i);
			}
		}
		return out;
	}
private:
	static constexpr size_t INITIAL_CAPACITY = 32;
	auto reset_capacity(size_t capacity) -> void {
		buffer.resize(capacity);
		used.assign(capacity, false);
		free_indices.resize(capacity);
		std::iota(free_indices.rbegin(), free_indices.rend(), size_t{0});
	}
	auto add_capacity() -> void {
		static constexpr auto STRANGE_CAPACITY = 1024;
		assert (buffer.size() < STRANGE_CAPACITY && "slot_buffer capacity is really high");
		const auto old_capacity = buffer.size();
		const auto new_capacity = old_capacity * 2;
		buffer.resize(new_capacity);
		used.resize(new_capacity, false);
		free_indices.resize(new_capacity - old_capacity);
		std::iota(free_indices.rbegin(), free_indices.rend(), old_capacity);
	}
	auto pop_free_index() -> size_t {
		assert (!free_indices.empty());
		const auto index = free_indices.back();
		free_indices.pop_back();
		return index;
	}
	auto push_free_index(size_t index) -> void {
		free_indices.push_back(index);
	}
	std::mutex mutex;
	std::vector<T> buffer;
	std::vector<bool> used;
	std::vector<size_t> free_indices;
};

// Removes the value in the slot and invokes it, if there is one.
// Does nothing if the slot is not in use (e.g. NO_SLOT, or a stale or bogus index.)
template <typename T, typename... Args>
auto call(slot_buffer<T>& buffer, size_t index, Args&&... args) -> bool {
	auto fn = buffer.take(index);
	if (!fn) {
		return false;
	}
	fn(std::forward<Args>(args)...);
	return true;
}
