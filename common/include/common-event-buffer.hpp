#pragma once

#include "common-constants.hpp"
#include "common-events.hpp"
#include <algorithm>
#include <array>
#include <boost/container/static_vector.hpp>
#include <cstddef>
#include <cstring>
#include <optional>
#include <type_traits>
#include <variant>

namespace bc = boost::container;

namespace scuff {

// A buffer of events which lives in the process's own memory.
using event_buffer = bc::static_vector<event, scuff::EVENT_PORT_SIZE>;

// An event as it is kept in shared memory: which kind of event it is, and its bytes.
// A std::variant can't be kept in shared memory, because the other process can write anything at all there, and a
// variant whose index is nonsense is undefined behaviour as soon as it's copied. This is plain data, and it's checked
// on the way out.
struct shm_event {
	uint32_t index;
	alignas(event) std::byte bytes[sizeof(event)];
};

namespace detail {

template <size_t I = 0>
auto encode(const event& e, shm_event* out) -> void {
	if constexpr (I < std::variant_size_v<event>) {
		if (e.index() == I) {
			using T = std::variant_alternative_t<I, event>;
			static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_default_constructible_v<T>);
			out->index = static_cast<uint32_t>(I);
			std::memcpy(out->bytes, &std::get<I>(e), sizeof(T));
			return;
		}
		encode<I + 1>(e, out);
	}
}

template <size_t I = 0>
auto decode(const shm_event& in) -> std::optional<event> {
	if constexpr (I < std::variant_size_v<event>) {
		if (in.index == I) {
			using T = std::variant_alternative_t<I, event>;
			T alt;
			std::memcpy(&alt, in.bytes, sizeof(T));
			auto out = event{alt};
			if (!is_valid(out)) {
				return std::nullopt;
			}
			return out;
		}
		return decode<I + 1>(in);
	}
	return std::nullopt;
}

} // detail

// A fixed-capacity buffer of events in shared memory. Neither process trusts what the other has written: the size
// is clamped, and events which make no sense are skipped when they're read.
struct shm_event_buffer {
	static constexpr auto max_size() -> size_t { return EVENT_PORT_SIZE; }
	[[nodiscard]] auto size() const -> size_t  { return std::min<size_t>(size_, max_size()); }
	[[nodiscard]] auto empty() const -> bool   { return size() == 0; }
	[[nodiscard]] auto full() const -> bool    { return size() >= max_size(); }
	auto clear() -> void                       { size_ = 0; }
	// Returns false (and drops the event) if the buffer is full.
	auto push_back(const event& e) -> bool {
		const auto n = size();
		if (n >= max_size()) {
			return false;
		}
		detail::encode(e, &events_[n]);
		size_ = static_cast<uint32_t>(n + 1);
		return true;
	}
	// Returns nothing if the event at the index makes no sense.
	[[nodiscard]] auto get(size_t index) const -> std::optional<event> {
		if (index >= size()) {
			return std::nullopt;
		}
		return detail::decode(events_[index]);
	}
	// Adds the events which make sense to `out`, as many as fit.
	template <size_t N>
	auto read_into(bc::static_vector<event, N>* out) const -> void {
		const auto n = size();
		for (size_t i = 0; i < n && out->size() < out->capacity(); i++) {
			if (auto e = get(i)) {
				out->push_back(*e);
			}
		}
	}
private:
	uint32_t size_ = 0;
	std::array<shm_event, EVENT_PORT_SIZE> events_;
};

static_assert(std::is_trivially_copyable_v<shm_event_buffer>);

} // scuff
