#pragma once

#include "common-constants.hpp"
#include <compare>
#include <cstdint>
#include <stdexcept>
#include <limits>
#include <string>

namespace scuff {

// The shape of the audio which flows between the client and the sandboxes of a group.
// This is chosen when the group is created, because it determines how big the shared memory
// of every device in the group has to be. Each device's shared memory holds 2 * MAX_AUDIO_PORTS buffers of
// vector_size * channel_count floats, so the largest config (MAX_VECTOR_SIZE frames of MAX_CHANNEL_COUNT channels) makes
// it about 128 MiB per device. On Linux shared memory lives in /dev/shm, which can be small (64 MB by default in Docker
// containers), and running out of it shows up as devices which can't be created.
struct audio_config {
	// The number of frames in every audio buffer. This is also the maximum number of frames that the
	// host can ask a plugin to process at once.
	uint32_t vector_size   = DEFAULT_VECTOR_SIZE;
	// The number of channels in every audio buffer. A plugin's port can have a different number:
	// - A mono input port gets a mix (the average) of the channels, and a mono output port is copied to every channel.
	//   If the buffers are mono, and the port isn't, then it's the other way around.
	// - Otherwise the port only gets the channels which both have. Any others are silent.
	uint32_t channel_count = DEFAULT_CHANNEL_COUNT;
	auto operator<=>(const audio_config& rhs) const = default;
};

[[nodiscard]] constexpr
auto floats_per_buffer(const audio_config& config) -> size_t {
	return size_t(config.vector_size) * config.channel_count;
}

[[nodiscard]] constexpr
auto is_valid(const audio_config& config) -> bool {
	return config.vector_size > 0 && config.vector_size <= MAX_VECTOR_SIZE && config.channel_count > 0 && config.channel_count <= MAX_CHANNEL_COUNT;
}

} // scuff

namespace scuff::idx {

static constexpr auto INVALID = std::numeric_limits<size_t>::max();

struct param {
	size_t value = INVALID;
	explicit operator bool() const { return value != INVALID; }
	[[nodiscard]] auto operator<=>(const param& rhs) const = default;
};

} // scuff::idx

namespace scuff::id {

static constexpr int64_t INVALID = -1;

struct device   { using type = int64_t; type value = INVALID; explicit operator bool() const { return value != INVALID; } auto operator<=>(const device& rhs) const = default; };
struct sandbox  { using type = int64_t; type value = INVALID; explicit operator bool() const { return value != INVALID; } auto operator<=>(const sandbox& rhs) const = default; };
struct group    { using type = int64_t; type value = INVALID; explicit operator bool() const { return value != INVALID; } auto operator<=>(const group& rhs) const = default; };
struct plugin   { using type = int64_t; type value = INVALID; explicit operator bool() const { return value != INVALID; } auto operator<=>(const plugin& rhs) const = default; };
struct plugfile { using type = int64_t; type value = INVALID; explicit operator bool() const { return value != INVALID; } auto operator<=>(const plugfile& rhs) const = default; };

} // scuff::id

namespace scuff::ext::id {

struct param  { uint32_t value = std::numeric_limits<uint32_t>::max(); [[nodiscard]] auto operator<=>(const param& rhs) const = default; };
struct plugin { std::string value; [[nodiscard]] auto operator<=>(const plugin& rhs) const = default; };

} // scuff::ext::id

namespace std {

template <> struct hash<scuff::id::device>   { size_t operator()(const scuff::id::device& d) const { return std::hash<int64_t>{}(d.value); } };
template <> struct hash<scuff::id::group>    { size_t operator()(const scuff::id::group& d) const { return std::hash<int64_t>{}(d.value); } };
template <> struct hash<scuff::id::plugfile> { size_t operator()(const scuff::id::plugfile& d) const { return std::hash<int64_t>{}(d.value); } };
template <> struct hash<scuff::id::plugin>   { size_t operator()(const scuff::id::plugin& d) const { return std::hash<int64_t>{}(d.value); } };
template <> struct hash<scuff::id::sandbox>  { size_t operator()(const scuff::id::sandbox& d) const { return std::hash<int64_t>{}(d.value); } };

} // std