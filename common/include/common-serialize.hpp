#pragma once

#include <stdexcept>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <span>
#include <type_traits>
#include <variant>
#include <vector>

namespace concepts {

// Types which are serialized field by field even though they could be copied as bytes (because a field,
// like a bool, can't hold just any bit pattern.) Specialize this for such a type and write its serializers.
template <typename T> struct serialize_by_field : std::false_type {};

// Trivial (std::is_trivial is deprecated in C++26, this is what it means.)
template <typename T> concept is_pod     = std::is_trivially_copyable_v<T> && std::is_trivially_default_constructible_v<T> && !serialize_by_field<T>::value;
template <typename T> concept is_variant = requires { typename std::variant_size<T>::type; };

} // concepts

template <typename T> auto deserialize(std::span<const std::byte>* bytes, T*) -> void;
template <typename T> auto serialize(const T& value, std::vector<std::byte>* bytes) -> void;

// Everything which is deserialized came from another process, which might have gone wrong, so none of it
// is believed without checking. If a message doesn't make sense then it's an error (and not a crash.)
static
auto require_bytes(const std::span<const std::byte>& bytes, size_t count) -> void {
	if (count > bytes.size()) {
		throw std::runtime_error{"Message is shorter than it says it is."};
	}
}

template <concepts::is_pod T> static
auto deserialize(std::span<const std::byte>* bytes, T* out) -> void {
	require_bytes(*bytes, sizeof(T));
	std::memcpy(out, bytes->data(), sizeof(T));
	*bytes = bytes->subspan(sizeof(T));
}

// A bool which isn't 0 or 1 is undefined behaviour, so it's read as a byte and checked.
static
auto deserialize(std::span<const std::byte>* bytes, bool* out) -> void {
	uint8_t value;
	deserialize(bytes, &value);
	if (value > 1) {
		throw std::runtime_error{"Invalid bool in message."};
	}
	*out = value == 1;
}

static
auto serialize(bool value, std::vector<std::byte>* bytes) -> void {
	bytes->push_back(std::byte{uint8_t(value ? 1 : 0)});
}

static
auto deserialize(std::span<const std::byte>* bytes, std::string* out) -> void {
	size_t size;
	deserialize(bytes, &size);
	require_bytes(*bytes, size);
	const auto data = reinterpret_cast<const char*>(bytes->data());
	*out = std::string(data, size);
	*bytes = bytes->subspan(size * sizeof(char));
}

static
auto deserialize(std::span<const std::byte>* bytes, std::filesystem::path* out) -> void {
	std::string utf8;
	deserialize(bytes, &utf8);
	*out = std::filesystem::path{std::u8string_view{reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()}};
}

static
auto deserialize(std::span<const std::byte>* bytes, std::vector<std::byte>* out) -> void {
	size_t size;
	deserialize(bytes, &size);
	require_bytes(*bytes, size);
	out->resize(size);
	std::memcpy(out->data(), bytes->data(), size);
	*bytes = bytes->subspan(size);
}

template <typename T> static
auto deserialize(std::span<const std::byte>* bytes, std::vector<T>* ts) -> void {
	size_t elem_count;
	deserialize(bytes, &elem_count);
	// Every element takes up at least one byte, so there can't be more elements than there are bytes left.
	require_bytes(*bytes, elem_count);
	ts->resize(elem_count);
	for (auto& t : *ts) {
		deserialize(bytes, &t);
	}
}

template <size_t Index, concepts::is_variant VariantT> static
auto deserialize(size_t type, std::span<const std::byte>* bytes, VariantT* out, std::string_view variant_desc) -> void {
	if (type == Index) {
		auto alt = std::variant_alternative_t<Index, VariantT>{};
		deserialize(bytes, &alt);
		*out = alt;
		return;
	}
	if constexpr (Index + 1 < std::variant_size_v<VariantT>) {
		deserialize<Index + 1>(type, bytes, out, variant_desc);
		return;
	}
	throw std::runtime_error{std::format("Invalid {} type", variant_desc)};
}

template <concepts::is_variant VariantT> static
auto deserialize(size_t type, std::span<const std::byte>* bytes, VariantT* out, std::string_view desc) -> void {
	return deserialize<0>(type, bytes, out, desc);
}

template <concepts::is_variant VariantT> static
auto deserialize(std::span<const std::byte>* bytes, VariantT* out, std::string_view desc) -> void {
	auto type = size_t{};
	deserialize(bytes, &type);
	deserialize(type, bytes, out, desc);
}

template <concepts::is_variant VariantT> static
auto deserialize(const std::vector<std::byte>& bytes, VariantT* out, std::string_view desc) -> void {
	auto span = std::span<const std::byte>{bytes};
	deserialize(&span, out, desc);
	if (!span.empty()) {
		throw std::runtime_error{std::format("{} is longer than it should be.", desc)};
	}
}

template <concepts::is_pod T> static
auto serialize(const T& value, std::vector<std::byte>* bytes) -> void {
	const auto offset = bytes->size();
	bytes->resize(offset + sizeof(T));
	std::memcpy(bytes->data() + offset, &value, sizeof(T));
}

static
auto serialize(std::string_view value, std::vector<std::byte>* bytes) -> void {
	serialize(value.size(), bytes);
	const auto offset = bytes->size();
	bytes->resize(offset + (value.size() * sizeof(char)));
	const auto dest = reinterpret_cast<char*>(bytes->data() + offset);
	std::copy(value.begin(), value.end(), dest);
}

static
auto serialize(const std::string& value, std::vector<std::byte>* bytes) -> void {
	serialize(std::string_view{value}, bytes);
}

// A path goes between processes as UTF-8, whatever the platform's native encoding is.
static
auto serialize(const std::filesystem::path& value, std::vector<std::byte>* bytes) -> void {
	const auto utf8 = value.u8string();
	serialize(std::string_view{reinterpret_cast<const char*>(utf8.data()), utf8.size()}, bytes);
}

static
auto serialize(const std::vector<std::byte>& value, std::vector<std::byte>* bytes) -> void {
	serialize(value.size(), bytes);
	const auto offset = bytes->size();
	bytes->resize(offset + value.size());
	std::memcpy(bytes->data() + offset, value.data(), value.size());
}

template <typename T> static
auto serialize(const std::vector<T>& ts, std::vector<std::byte>* bytes) -> void {
	serialize(ts.size(), bytes);
	for (const auto& t : ts) {
		serialize(t, bytes);
	}
}

template <concepts::is_variant VariantT> static
auto serialize(const VariantT& value, std::vector<std::byte>* bytes) -> void {
	serialize(value.index(), bytes);
	std::visit([bytes](const auto& alt) { serialize(alt, bytes); }, value);
}

template <concepts::is_variant VariantT> [[nodiscard]] static
auto serialize(const VariantT& value) -> std::vector<std::byte> {
	auto bytes = std::vector<std::byte>{};
	serialize(value, &bytes);
	return bytes;
}
