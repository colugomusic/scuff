#pragma once

#include "client.hpp"
#include <chrono>
#include <compare>
#include <condition_variable>
#include <format>
#include <memory>
#include <mutex>

namespace scuff {

struct device_state {
	device_state() = default;
	device_state(const device_state& rhs) = default;
	device_state& operator=(const device_state& rhs) = default;
	device_state(device_state&& rhs) noexcept = default;
	device_state& operator=(device_state&& rhs) noexcept = default;
	device_state(scuff::bytes&& bytes) : body_{std::make_shared<body>()} { body_->bytes = std::move(bytes); }
	static auto save_async(id::device id) -> device_state { return device_state{id}; }
	// Will have to block if we are still waiting
	// for the data to be returned from the sandbox.
	// To avoid this, check is_ready() first.
	// It is safe to call this from the UI thread. The state doesn't depend on ui_update.
	// Throws if the sandbox doesn't answer in time, or if there is no state (see request_error.)
	auto get_bytes() const -> const scuff::bytes& {
		// The request itself is given up on (and the state gets request_error::timed_out) once its deadline has passed. That
		// depends on how big the state is, which isn't known here, so this allows for the longest deadline there can be (the
		// library allows for twice the size of the last state, which can be the biggest state there can be.) It only
		// matters if the library itself is stuck.
		static constexpr auto MAX_WAIT = std::chrono::milliseconds{STATE_REQUEST_TIMEOUT_MS + 2 * (MAX_STATE_SIZE / 1024)} + std::chrono::seconds{10};
		if (!body_) {
			throw std::runtime_error("Device state is invalid.");
		}
		auto lock  = std::unique_lock{body_->mutex};
		auto ready = [this] { return !body_->awaiting; };
		if (!ready() && !body_->cv.wait_for(lock, MAX_WAIT, ready)) {
			throw std::runtime_error("Timed out waiting for the device state.");
		}
		if (body_->error) {
			throw std::runtime_error(std::format("The device couldn't be saved. {}", to_string(*body_->error)));
		}
		return body_->bytes;
	}
	auto is_ready() const -> bool {
		if (!body_) {
			return false;
		}
		auto lock  = std::unique_lock{body_->mutex};
		return !body_->awaiting;
	}
	friend auto operator==(const device_state& lhs, const device_state& rhs) -> bool {
		return lhs.body_ == rhs.body_;
	}
	operator bool() const { return bool(body_); }
private:
	// Asynchronous save
	device_state(id::device id)
		: body_{std::make_shared<body>()}
	{
		auto fn = [body = body_](const request_result<scuff::bytes>& state) {
			if (body.use_count() == 1) {
				// If this is the only remaining reference
				// then we can ignore the result.
				return;
			}
			auto lock = std::unique_lock{body->mutex};
			if (state) { body->bytes = *state; }
			else       { body->error = state.error(); }
			body->awaiting = false;
			body->cv.notify_all();
		};
		body_->awaiting = true;
		scuff::save_async_direct(id, fn);
	}
	struct body {
		std::mutex mutex;
		std::condition_variable cv;
		scuff::bytes bytes;
		std::optional<request_error> error;
		bool awaiting = false;
	};
	std::shared_ptr<body> body_;
};

} // scuff
