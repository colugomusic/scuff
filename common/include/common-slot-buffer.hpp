#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory_resource>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

// A thread-safe table of pending callbacks, addressed by slot ID.
// Every value which is put in gets an ID which is never used again, so an answer which arrives late (after its
// value has been taken some other way, e.g. because it timed out) can never be mistaken for the answer to a newer
// request. Slots are cleared when they are taken, so a callback can only ever be invoked once.
template <typename T>
struct slot_buffer {
	using clock     = std::chrono::steady_clock;
	using time_point = clock::time_point;
	using value_type = T;
	// Can be passed as a callback ID to indicate that no callback is wanted.
	static constexpr auto NO_SLOT = SIZE_MAX;
	// `deadline` is when the value is given up on (see take_expired.) By default, never.
	// If the buffer has been closed then the value isn't kept: it is given to the closed buffer's handler straight away
	// (on this thread), and NO_SLOT is returned.
	auto put(T value, time_point deadline = time_point::max()) -> size_t {
		auto lock = std::unique_lock(mutex_);
		if (on_closed_) {
			auto on_closed = on_closed_;
			lock.unlock();
			on_closed(std::move(value));
			return NO_SLOT;
		}
		const auto id = next_id_++;
		entries_.emplace(id, entry{std::move(value), deadline});
		return id;
	}
	// Removes and returns the value in the slot.
	// Returns a default-constructed (empty) value if the slot is not in use.
	auto take(size_t id) -> T {
		auto lock = std::unique_lock(mutex_);
		const auto pos = entries_.find(id);
		if (pos == entries_.end()) {
			return T{};
		}
		auto value = std::move(pos->second.value);
		entries_.erase(pos);
		return value;
	}
	// Removes every pending value and returns them.
	auto take_all() -> std::vector<T> {
		auto lock = std::unique_lock(mutex_);
		std::vector<T> out;
		out.reserve(entries_.size());
		for (auto& [id, e] : entries_) {
			out.push_back(std::move(e.value));
		}
		entries_.clear();
		return out;
	}
	// Removes every pending value and returns them, like take_all. From now on, put() hands values to `on_closed`
	// instead of keeping them. (For values which are never going to be taken, because whatever would have answered them
	// has gone. Without this, a value which is put in just after take_all would be left there forever.)
	auto close(std::function<void(T)> on_closed) -> std::vector<T> {
		auto lock = std::unique_lock(mutex_);
		on_closed_ = std::move(on_closed);
		std::vector<T> out;
		out.reserve(entries_.size());
		for (auto& [id, e] : entries_) {
			out.push_back(std::move(e.value));
		}
		entries_.clear();
		return out;
	}
	// Removes and returns the values whose deadline has passed.
	auto take_expired(time_point now) -> std::vector<T> {
		auto lock = std::unique_lock(mutex_);
		std::vector<T> out;
		for (auto pos = entries_.begin(); pos != entries_.end();) {
			if (pos->second.deadline <= now) {
				out.push_back(std::move(pos->second.value));
				pos = entries_.erase(pos);
			}
			else {
				++pos;
			}
		}
		return out;
	}
	[[nodiscard]] auto size() const -> size_t {
		auto lock = std::unique_lock(mutex_);
		return entries_.size();
	}
private:
	struct entry {
		T value;
		time_point deadline;
	};
	mutable std::mutex mutex_;
	size_t next_id_ = 0;
	std::function<void(T)> on_closed_;
	// An entry is put in for every request which is waiting for an answer, and taken out again when the answer arrives,
	// so the map's nodes come from a pool which reuses them. The table is only touched under mutex_, so the pool doesn't
	// need its own synchronization. (It has to be declared before the map, which uses it until it's destroyed.)
	std::pmr::unsynchronized_pool_resource pool_;
	std::pmr::unordered_map<size_t, entry> entries_{&pool_};
};

// Removes the value in the slot and invokes it, if there is one.
// Does nothing if the slot is not in use (e.g. NO_SLOT, or a stale or bogus ID.)
template <typename T, typename... Args>
auto call(slot_buffer<T>& buffer, size_t id, Args&&... args) -> bool {
	auto fn = buffer.take(id);
	if (!fn) {
		return false;
	}
	fn(std::forward<Args>(args)...);
	return true;
}
