#pragma once

#include "common-events.hpp"
#include "common-serialize.hpp"

static
auto deserialize(std::span<const std::byte>* bytes, scuff::event* e) -> void {
	deserialize(bytes, e, "scuff::event");
	if (!scuff::is_valid(*e)) {
		throw std::runtime_error{"Invalid scuff::event (its header's event_type isn't its type's, or it's a sysex event which is bigger than it can be.)"};
	}
}
