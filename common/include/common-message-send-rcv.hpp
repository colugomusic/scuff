#pragma once

#include "common-constants.hpp"
#include "common-serialize-messages.hpp"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <deque>
#include <format>
#include <memory_resource>
#include <stdexcept>
#include <vector>
#include <cs_plain_guarded.h>
#include <iostream>
#include <string>
#include <utility>
#include <variant>

namespace lg = libguarded;

namespace scuff::msg {

template <typename MsgT>
struct sender {
	auto enqueue(const MsgT& msg) -> void {
		local_queue_.lock()->push_back(msg);
	}
	template <typename SendFn>
	auto send(SendFn send) -> void {
		for (;;) {
			if (bytes_remaining_ > 0) {
				const auto bytes_to_send = bytes_remaining_;
				const auto offset        = buffer_.size() - bytes_remaining_;
				const auto bytes_sent    = send(buffer_.data() + offset, bytes_to_send);
				bytes_remaining_ -= bytes_sent;
				if (bytes_sent < bytes_to_send) {
					return;
				}
			}
			const auto local_queue = local_queue_.lock();
			if (local_queue->empty()) {
				return;
			}
			// The message is serialized straight into the send buffer, after room for its size, which is filled in
			// once it's known. (The same bytes as serializing it on its own and then serializing those bytes, without
			// a temporary buffer for every message. The send buffer keeps its capacity from one message to the next.)
			// It's taken off the queue first, so that if it can't be serialized (e.g. bad_alloc), it is the only
			// thing that's lost. Otherwise it would stay at the front, and fail again every time, for ever.
			const auto msg = std::move(local_queue->front());
			local_queue->pop_front();
			buffer_.resize(sizeof(size_t));
			try {
				serialize(msg, &buffer_);
			}
			catch (const std::exception& err) {
				errors_.push_back(std::format("A message couldn't be serialized, so it wasn't sent: {}", err.what()));
				buffer_.clear();
				continue;
			}
			const size_t msg_size = buffer_.size() - sizeof(size_t);
			if (msg_size == 0 || msg_size > MAX_MSG_SIZE) {
				// The receiver would take this to mean that the stream is corrupt, and it could never find the start of
				// the next message again. So it isn't sent at all. Whoever sends something this big has to be told
				// some other way (see take_errors.)
				errors_.push_back(std::format("A message of {} bytes is too big to send. The limit is {} bytes.", msg_size, size_t(MAX_MSG_SIZE)));
				buffer_.clear();
				continue;
			}
			std::memcpy(buffer_.data(), &msg_size, sizeof(size_t));
			bytes_remaining_ = buffer_.size();
		}
	}
	// Messages which were too big to send, or couldn't be serialized, since the last call. They were dropped.
	[[nodiscard]]
	auto take_errors() -> std::vector<std::string> {
		return std::exchange(errors_, {});
	}
private:
	std::vector<std::string> errors_;
	std::vector<std::byte> buffer_;
	size_t bytes_remaining_ = 0;
	// Messages are queued and dequeued all the time (every event is one), and a message is too big for a deque to put
	// more than one in a block (so a plain deque allocates for every message.) The blocks come from a pool instead, so
	// they are reused. The pool is only used by the queue, and the queue is only touched under its lock, so it doesn't
	// need its own synchronization. (It has to be declared before the queue, which uses it until it's destroyed.)
	std::pmr::unsynchronized_pool_resource local_queue_pool_;
	lg::plain_guarded<std::pmr::deque<MsgT>> local_queue_{&local_queue_pool_};
};

template <typename MsgT>
struct receiver {
	template <typename ReceiveFn>
	auto receive(ReceiveFn receive) -> const std::vector<MsgT>& {
		msg_buffer_.clear();
		for (;;) {
			if (bytes_remaining_ > 0) {
				if (byte_buffer_.size() == received_) {
					// Only a message body gets here (the buffer for a size is already the right size.) The buffer
					// grows as the bytes arrive, so the size which the other process announces isn't allocated
					// before any of the message has turned up.
					byte_buffer_.resize(received_ + std::min<size_t>(bytes_remaining_, MSG_BUFFER_SIZE));
				}
				const auto bytes_to_get = byte_buffer_.size() - received_;
				const auto bytes_got    = receive(byte_buffer_.data() + received_, bytes_to_get);
				assert (bytes_got <= bytes_to_get);
				received_        += bytes_got;
				bytes_remaining_ -= bytes_got;
				if (bytes_got < bytes_to_get) {
					return msg_buffer_;
				}
				if (bytes_remaining_ > 0) {
					continue;
				}
				if (msg_size_ == 0) {
					// Just got the message size
					assert (byte_buffer_.size() == sizeof(size_t));
					std::memcpy(&msg_size_, byte_buffer_.data(), sizeof(size_t));
					if (msg_size_ == 0 || msg_size_ > MAX_MSG_SIZE) {
						// The stream is corrupt. This can only happen if the other process has gone wrong.
						reset();
						throw std::runtime_error{"Invalid message size in message stream."};
					}
					bytes_remaining_ = msg_size_;
					received_        = 0;
					byte_buffer_.clear();
					continue;
				}
				// Finished receiving all the bytes for a message. Whatever happens next, the next thing in the
				// stream is the size of the next message, so the receiver is ready for that before the message
				// is looked at. A message which doesn't make sense is an error, but it doesn't desynchronize the stream.
				msg_size_        = 0;
				bytes_remaining_ = 0;
				MsgT msg;
				try {
					deserialize(byte_buffer_, &msg);
				}
				catch (const std::exception& err) {
					// Dropped. The messages around it are still good. See take_errors() and take_dropped_types().
					errors_.push_back(err.what());
					// The message starts with its type (the variant index), which is remembered if it's a real one,
					// even though the rest of the message didn't make sense.
					auto span = std::span<const std::byte>{byte_buffer_};
					auto type = size_t{};
					if (span.size() >= sizeof(type)) {
						deserialize(&span, &type);
						if (type < std::variant_size_v<MsgT>) {
							dropped_types_.push_back(type);
						}
					}
					continue;
				}
				msg_buffer_.push_back(msg);
				continue;
			}
			// Setup to receive the size of the next message
			byte_buffer_.resize(sizeof(size_t));
			received_        = 0;
			bytes_remaining_ = sizeof(size_t);
		}
	}
	// Messages which arrived intact but didn't make sense, since the last call. They were dropped.
	[[nodiscard]]
	auto take_errors() -> std::vector<std::string> {
		return std::exchange(errors_, {});
	}
	// The types (variant indices) of the dropped messages whose type could be read, since the last call. For anything
	// which has to be counted whether the message made sense or not (see msg_events_received.)
	[[nodiscard]]
	auto take_dropped_types() -> std::vector<size_t> {
		return std::exchange(dropped_types_, {});
	}
	// Throw away any partially received message.
	auto reset() -> void {
		msg_buffer_.clear();
		byte_buffer_.clear();
		bytes_remaining_ = 0;
		received_        = 0;
		msg_size_        = 0;
	}
private:
	std::vector<std::string> errors_;
	std::vector<size_t> dropped_types_;
	std::vector<MsgT> msg_buffer_;
	std::vector<std::byte> byte_buffer_;
	size_t bytes_remaining_ = 0;
	size_t received_ = 0; // Bytes of the current size or message which have arrived so far.
	size_t msg_size_ = 0;
};

} // scuff::msg
