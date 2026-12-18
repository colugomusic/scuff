#include "common-os.hpp"
#include "device.hpp"
#include "main.hpp"
#include "os.hpp"
#include "os-posix.hpp"
#include <edwin-ext.hpp>
#include <pluginterfaces/base/funknownimpl.h>
#include <pluginterfaces/gui/iplugview.h>
#include <algorithm>
#include <chrono>

namespace scuff::sbox::os {

auto make_clap_window_ref(edwin::window* wnd) -> clap_window_t {
	clap_window_t ref;
	ref.api = scuff::os::get_clap_window_api();
	ref.x11 = edwin::get_xwindow(*wnd);
	return ref;
}

auto get_vst3_parent(edwin::window* wnd) -> void* {
	return reinterpret_cast<void*>(static_cast<uintptr_t>(edwin::get_xwindow(*wnd)));
}

auto get_vst3_platform_type() -> Steinberg::FIDString {
	return Steinberg::kPlatformTypeX11EmbedWindowID;
}

namespace {

// A VST3 editor's run loop. Its timers and file descriptors go in with the device's others, which the main loop calls
// back (see run_timers and run_fds.) It's a COM object of its own, which the plugin may keep a reference to for as long
// as it likes, so it's told when the editor has gone (detach), and ignores calls after that.
class vst3_run_loop : public Steinberg::U::Implements<Steinberg::U::Directly<Steinberg::Linux::IRunLoop>> {
public:
	using base = Steinberg::U::Implements<Steinberg::U::Directly<Steinberg::Linux::IRunLoop>>;
	vst3_run_loop(sbox::device_service* service, Steinberg::FUnknown* frame) : service_{service}, frame_{frame} {}
	// It's part of the frame, as far as the plugin is concerned, so anything else is asked of the frame.
	Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override {
		const auto result = base::queryInterface(iid, obj);
		if (result == Steinberg::kResultOk || !frame_) {
			return result;
		}
		return frame_->queryInterface(iid, obj);
	}
	auto detach() -> void {
		if (service_) {
			for (const auto& r : event_handlers_) { std::erase_if(service_->fds, [fd = r.fd](const auto& x) { return x.fd == fd; }); }
			for (const auto& r : timers_)         { unregister_timer(ez::main, service_, r.id); }
		}
		event_handlers_.clear();
		timers_.clear();
		service_ = nullptr;
		frame_   = nullptr;
	}
	Steinberg::tresult PLUGIN_API registerEventHandler(Steinberg::Linux::IEventHandler* handler, Steinberg::Linux::FileDescriptor fd) override {
		if (!service_ || !handler || fd < 0) { return Steinberg::kInvalidArgument; }
		if (std::ranges::any_of(service_->fds, [fd](const auto& r) { return r.fd == fd; })) {
			return Steinberg::kResultFalse;
		}
		// The handler is kept until it's unregistered. (The callback has its own reference, so that it's still there if
		// the handler unregisters itself while it's being called.)
		const auto h = Steinberg::IPtr<Steinberg::Linux::IEventHandler>{handler};
		service_->fds.push_back({fd, fd_flags::read, [h, fd](uint32_t) { h->onFDIsSet(fd); }});
		event_handlers_.push_back({h, fd});
		return Steinberg::kResultTrue;
	}
	Steinberg::tresult PLUGIN_API unregisterEventHandler(Steinberg::Linux::IEventHandler* handler) override {
		if (!service_ || !handler) { return Steinberg::kInvalidArgument; }
		auto found = false;
		for (auto pos = event_handlers_.begin(); pos != event_handlers_.end();) {
			if (pos->handler.get() != handler) { ++pos; continue; }
			std::erase_if(service_->fds, [fd = pos->fd](const auto& r) { return r.fd == fd; });
			pos   = event_handlers_.erase(pos);
			found = true;
		}
		return found ? Steinberg::kResultTrue : Steinberg::kResultFalse;
	}
	Steinberg::tresult PLUGIN_API registerTimer(Steinberg::Linux::ITimerHandler* handler, Steinberg::Linux::TimerInterval ms) override {
		if (!service_ || !handler) { return Steinberg::kInvalidArgument; }
		const auto h  = Steinberg::IPtr<Steinberg::Linux::ITimerHandler>{handler};
		const auto id = register_timer(ez::main, service_, std::chrono::milliseconds{std::max<Steinberg::uint64>(ms, 1)}, [h](uint64_t) { h->onTimer(); });
		timers_.push_back({h, id});
		return Steinberg::kResultTrue;
	}
	Steinberg::tresult PLUGIN_API unregisterTimer(Steinberg::Linux::ITimerHandler* handler) override {
		if (!service_ || !handler) { return Steinberg::kInvalidArgument; }
		auto found = false;
		for (auto pos = timers_.begin(); pos != timers_.end();) {
			if (pos->handler.get() != handler) { ++pos; continue; }
			unregister_timer(ez::main, service_, pos->id);
			pos   = timers_.erase(pos);
			found = true;
		}
		return found ? Steinberg::kResultTrue : Steinberg::kResultFalse;
	}
private:
	struct event_handler_reg { Steinberg::IPtr<Steinberg::Linux::IEventHandler> handler; int fd; };
	struct timer_reg         { Steinberg::IPtr<Steinberg::Linux::ITimerHandler> handler; uint64_t id; };
	sbox::device_service* service_;
	Steinberg::FUnknown* frame_;
	std::vector<event_handler_reg> event_handlers_;
	std::vector<timer_reg> timers_;
};

class vst3_run_loop_ext : public vst3_frame_ext {
public:
	vst3_run_loop_ext(sbox::device_service* service, Steinberg::FUnknown* frame) : loop_{Steinberg::owned(new vst3_run_loop(service, frame))} {}
	~vst3_run_loop_ext() override { loop_->detach(); }
	auto query_interface(const Steinberg::TUID iid, void** obj) -> Steinberg::tresult override {
		if (Steinberg::FUnknownPrivate::iidEqual(iid, Steinberg::Linux::IRunLoop::iid)) {
			return loop_->queryInterface(iid, obj);
		}
		*obj = nullptr;
		return Steinberg::kNoInterface;
	}
	auto detach() -> void override { loop_->detach(); }
private:
	Steinberg::IPtr<vst3_run_loop> loop_;
};

} // namespace

auto make_vst3_frame_ext(sbox::device_service* service, Steinberg::FUnknown* frame) -> std::unique_ptr<vst3_frame_ext> {
	return std::make_unique<vst3_run_loop_ext>(service, frame);
}

auto edwin_destroys_windows_closed_by_user() -> bool {
	return true;
}

// X11 has no scale of its own: this is the desktop's (the Xft.dpi setting.) Sizes are in pixels.
auto get_editor_scale(const edwin::window& wnd) -> std::optional<double> {
	return edwin::get_scale(wnd).value;
}

auto has_posix_fd_support() -> bool {
	return true;
}

auto poll_fds(const std::vector<sbox::fd_watch>& fds) -> std::vector<sbox::fd_watch> {
	return posix::poll_fds(fds);
}

} // scuff::sbox::os

// The entry point. Command line arguments are already UTF-8 here.
auto main(int argc, char* argv[]) -> int {
	return scuff::sbox::main::go(argc, argv);
}
