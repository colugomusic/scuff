#include "test-plugin-os-vst3.hpp"
#include "pluginterfaces/base/funknownimpl.h"
#include <fcntl.h>
#include <unistd.h>

namespace plugin_os {

auto vst3_platform_type() -> Steinberg::FIDString {
	return Steinberg::kPlatformTypeX11EmbedWindowID;
}

namespace {

// The host keeps references to these for as long as they're registered (and maybe longer, if it's broken), so they're
// objects of their own, which are told when the run loop has gone.
class timer_handler : public Steinberg::U::Implements<Steinberg::U::Directly<Steinberg::Linux::ITimerHandler>> {
public:
	explicit timer_handler(std::function<void()> fn) : fn_{std::move(fn)} {}
	auto detach() -> void { fn_ = nullptr; }
	void PLUGIN_API onTimer() override { if (fn_) { fn_(); } }
private:
	std::function<void()> fn_;
};

class event_handler : public Steinberg::U::Implements<Steinberg::U::Directly<Steinberg::Linux::IEventHandler>> {
public:
	explicit event_handler(std::function<void(int)> fn) : fn_{std::move(fn)} {}
	auto detach() -> void { fn_ = nullptr; }
	void PLUGIN_API onFDIsSet(Steinberg::Linux::FileDescriptor fd) override { if (fn_) { fn_(fd); } }
private:
	std::function<void(int)> fn_;
};

class linux_run_loop : public editor_run_loop {
public:
	linux_run_loop(Steinberg::IPtr<Steinberg::Linux::IRunLoop> loop, int read_fd, int write_fd, std::function<void()> on_tick, std::function<void()> on_read)
		: loop_{std::move(loop)}, read_fd_{read_fd}, write_fd_{write_fd}
	{
		timer_ = Steinberg::owned(new timer_handler([this, on_tick = std::move(on_tick)] {
			on_tick();
			const char byte = 1;
			[[maybe_unused]] const auto n = ::write(write_fd_, &byte, 1);
		}));
		events_ = Steinberg::owned(new event_handler([this, on_read = std::move(on_read)](int fd) {
			char buffer[64];
			while (::read(read_fd_, buffer, sizeof(buffer)) > 0) {}
			if (fd == read_fd_) { on_read(); }
		}));
		loop_->registerEventHandler(events_, read_fd_);
		loop_->registerTimer(timer_, 10);
	}
	~linux_run_loop() override {
		loop_->unregisterTimer(timer_);
		loop_->unregisterEventHandler(events_);
		timer_->detach();
		events_->detach();
		::close(read_fd_);
		::close(write_fd_);
	}
private:
	Steinberg::IPtr<Steinberg::Linux::IRunLoop> loop_;
	int read_fd_;
	int write_fd_;
	Steinberg::IPtr<timer_handler> timer_;
	Steinberg::IPtr<event_handler> events_;
};

} // namespace

auto open_editor_run_loop(Steinberg::IPlugFrame* frame, std::function<void()> on_tick, std::function<void()> on_read) -> std::unique_ptr<editor_run_loop> {
	const auto loop = Steinberg::U::cast<Steinberg::Linux::IRunLoop>(frame);
	if (!loop) {
		return nullptr;
	}
	int fds[2];
	if (::pipe(fds) != 0) {
		return nullptr;
	}
	::fcntl(fds[0], F_SETFL, O_NONBLOCK);
	::fcntl(fds[1], F_SETFL, O_NONBLOCK);
	return std::make_unique<linux_run_loop>(loop, fds[0], fds[1], std::move(on_tick), std::move(on_read));
}

} // plugin_os
