#pragma once

#include "data.hpp"
#include "ui-types.hpp"

namespace scuff {

namespace ui {

static
auto update_editor_window_handle(ez::ui_t, id::device dev_id, bool visible, int64_t native_handle) -> void {
	transact([dev_id, visible, native_handle](model&& m, effects&) {
		// The device may have been erased since this was queued.
		m.devices = m.devices.update_if_exists(dev_id, [visible, native_handle](device dev) {
			dev.editor_window_native_handle = visible ? (void*)(native_handle) : nullptr;
			return dev;
		});
		return m;
	});
}

template <typename Task> [[nodiscard]] static
auto pop_task(ui::q<Task>* ui_q) -> Task {
	const auto q = ui_q->lock();
	if (q->empty()) {
		return nullptr;
	}
	auto task = q->front();
	q->pop_front();
	return task;
}

// The documentation of ui_update says that it's an error to not provide all of the callbacks.
static
auto check_complete(const general_ui& ui) -> void {
	if (!ui.on_error || !ui.on_plugfile_broken || !ui.on_plugfile_scanned || !ui.on_plugin_broken || !ui.on_plugin_scanned ||
	    !ui.on_scan_complete || !ui.on_scan_error || !ui.on_scan_started || !ui.on_scan_warning) {
		throw std::runtime_error("ui_update: Not all of the callbacks were provided.");
	}
}

static
auto check_complete(const group_ui& ui) -> void {
	if (!ui.on_device_editor_visible_changed || !ui.on_device_flags_changed || !ui.on_device_ports_changed || !ui.on_device_params_changed ||
	    !ui.on_device_late_create || !ui.on_error || !ui.on_sbox_crashed || !ui.on_sbox_error || !ui.on_sbox_info ||
	    !ui.on_sbox_started || !ui.on_sbox_warning) {
		throw std::runtime_error("ui_update: Not all of the callbacks were provided.");
	}
}

static
auto process(ez::ui_t, const general_ui& ui) -> void {
	check_complete(ui);
	while (const auto task = pop_task(&DATA_->ui)) {
		task(ui);
	}
}

static
auto process(ez::ui_t, scuff::id::group group_id, const group_ui& ui) -> void {
	check_complete(ui);
	const auto m     = DATA_->model.read(ez::ui);
	const auto group = m.groups.find(group_id);
	if (!group) {
		// The group has been erased. (A host may keep calling this until its own teardown.) Anything which was waiting to
		// be reported for it went with it: the host has said it doesn't care about the group any more.
		return;
	}
	while (const auto task = pop_task(&group->service->ui)) {
		task(ui);
	}
}

template <typename Task> static
auto enqueue(ez::nort_t, Task&& task) -> void {
	DATA_->ui.lock()->push_back(std::forward<Task>(task));
}

template <typename Task> static
auto enqueue(ez::nort_t, const scuff::group& group, Task&& task) -> void {
	group.service->ui.lock()->push_back(std::forward<Task>(task));
}

template <typename Task> static
auto enqueue(ez::nort_t, id::group group_id, Task&& task) -> void {
	if (const auto group = DATA_->model.read(ez::nort).groups.find(group_id)) {
		enqueue(ez::nort, *group, std::forward<Task>(task));
	}
}

template <typename Task> static
auto enqueue(ez::nort_t, const scuff::sandbox& sbox, Task&& task) -> void {
	if (const auto group = DATA_->model.read(ez::nort).groups.find(sbox.group)) {
		enqueue(ez::nort, *group, std::forward<Task>(task));
	}
}

template <typename UI, typename Fn, typename... Args> static
auto invoke_if_not_null(const UI& ui, Fn fn, Args&&... args) -> void {
	if (ui.*fn) {
		(ui.*fn)(std::forward<Args>(args)...);
	}
}

static
auto error(ez::nort_t, std::string_view error) -> void {
	enqueue(ez::nort, [error = std::string{error}](const general_ui& ui) {
		invoke_if_not_null(ui, &general_ui::on_error, error);
	});
}

// An error to do with a particular group (one of its sandboxes or devices) goes to that group's UI.
static
auto error(ez::nort_t, const sandbox& sbox, std::string_view error) -> void {
	enqueue(ez::nort, sbox, [error = std::string{error}](const group_ui& ui) {
		invoke_if_not_null(ui, &group_ui::on_error, error);
	});
}

static
auto on_device_editor_visible_changed(ez::nort_t, const sandbox& sbox, id::device dev_id, bool visible, int64_t native_handle) -> void {
	enqueue(ez::nort, sbox, [dev_id, visible, native_handle](const group_ui& ui) {
		update_editor_window_handle(ez::ui, dev_id, visible, native_handle);
		invoke_if_not_null(ui, &group_ui::on_device_editor_visible_changed, dev_id, visible, native_handle);
	});
}

static
auto on_sbox_started(ez::nort_t, const sandbox& sbox) -> void {
	enqueue(ez::nort, sbox, [id = sbox.id](const group_ui& ui) {
		invoke_if_not_null(ui, &group_ui::on_sbox_started, id);
	});
}

static
auto on_device_flags_changed(ez::nort_t, const sandbox& sbox, id::device dev_id) -> void {
	enqueue(ez::nort, sbox, [dev_id](const group_ui& ui) {
		invoke_if_not_null(ui, &group_ui::on_device_flags_changed, dev_id);
	});
}

static
auto on_device_late_create(ez::nort_t, const scuff::group& group, create_device_result result) -> void {
	enqueue(ez::nort, group, [result](const group_ui& ui) {
		invoke_if_not_null(ui, &group_ui::on_device_late_create, result);
	});
}

static
auto on_device_late_create(ez::nort_t, id::group group, create_device_result result) -> void {
	enqueue(ez::nort, group, [result](const group_ui& ui) {
		invoke_if_not_null(ui, &group_ui::on_device_late_create, result);
	});
}

static
auto on_device_late_create(ez::nort_t, const scuff::sandbox& sbox, create_device_result result) -> void {
	enqueue(ez::nort, sbox, [result](const group_ui& ui) {
		invoke_if_not_null(ui, &group_ui::on_device_late_create, result);
	});
}

static
// For send_device_create's on_late_load_failure: a device's creation, with a state, was answered too late, so it went to
// on_device_late_create, and then its state couldn't be loaded. It's only reported if the device was created (otherwise
// the failure to create it is what was reported) and its sandbox is still running (otherwise that's what's reported.)
auto late_create_state_load_failed(ez::nort_t, id::device dev_id, request_error reason) -> void {
	if (reason == request_error::sandbox_not_running) {
		return;
	}
	const auto m   = DATA_->model.read(ez::nort);
	const auto dev = m.devices.find(dev_id);
	if (!dev || !impl::has_remote(*dev)) {
		return;
	}
	if (const auto sbox = m.sandboxes.find(dev->sbox)) {
		// Only a plugin which refused the state is known to have its default one. A sandbox which didn't answer in time
		// might still load it.
		const auto text = reason == request_error::state_load_failed
			? std::format("Device {} was created, but its plugin couldn't load its state, so it has the plugin's default state.", dev_id.value)
			: std::format("Device {} was created, but its state might not have been loaded: {}", dev_id.value, to_string(reason));
		error(ez::nort, *sbox, text);
	}
}

static
auto on_device_params_changed(ez::nort_t, const sandbox& sbox, id::device dev_id) -> void {
	enqueue(ez::nort, sbox, [dev_id](const group_ui& ui) {
		invoke_if_not_null(ui, &group_ui::on_device_params_changed, dev_id);
	});
}

static
auto on_device_param_cleared(ez::nort_t, const sandbox& sbox, id::device dev_id, ext::id::param param, uint32_t flags) -> void {
	enqueue(ez::nort, sbox, [dev_id, param, flags](const group_ui& ui) {
		invoke_if_not_null(ui, &group_ui::on_device_param_cleared, dev_id, param, flags);
	});
}

static
auto on_device_latency_changed(ez::nort_t, const sandbox& sbox, id::device dev_id) -> void {
	enqueue(ez::nort, sbox, [dev_id](const group_ui& ui) {
		invoke_if_not_null(ui, &group_ui::on_device_latency_changed, dev_id);
	});
}

static
auto on_device_ports_changed(ez::nort_t, const sandbox& sbox, id::device dev_id) -> void {
	enqueue(ez::nort, sbox, [dev_id](const group_ui& ui) {
		invoke_if_not_null(ui, &group_ui::on_device_ports_changed, dev_id);
	});
}

static
auto on_plugfile_broken(ez::nort_t, id::plugfile plugfile_id) -> void {
	enqueue(ez::nort, [plugfile_id](const general_ui& ui) {
		invoke_if_not_null(ui, &general_ui::on_plugfile_broken, plugfile_id);
	});
}

static
auto on_plugfile_scanned(ez::nort_t, id::plugfile plugfile_id) -> void {
	enqueue(ez::nort, [plugfile_id](const general_ui& ui) {
		invoke_if_not_null(ui, &general_ui::on_plugfile_scanned, plugfile_id);
	});
}

static
auto on_plugin_broken(ez::nort_t, id::plugin plugin_id) -> void {
	enqueue(ez::nort, [plugin_id](const general_ui& ui) {
		invoke_if_not_null(ui, &general_ui::on_plugin_broken, plugin_id);
	});
}

static
auto on_plugin_scanned(ez::nort_t, id::plugin plugin_id) -> void {
	enqueue(ez::nort, [plugin_id](const general_ui& ui) {
		invoke_if_not_null(ui, &general_ui::on_plugin_scanned, plugin_id);
	});
}

static
auto on_sbox_crashed(ez::nort_t, const sandbox& sbox, std::string_view error) -> void {
	enqueue(ez::nort, sbox, [sbox_id = sbox.id, error = std::string{error}](const group_ui& ui) {
		invoke_if_not_null(ui, &group_ui::on_sbox_crashed, sbox_id, error);
	});
}

static
auto on_sbox_error(ez::nort_t, const sandbox& sbox, std::string_view error) -> void {
	enqueue(ez::nort, sbox, [sbox_id = sbox.id, error = std::string{error}](const group_ui& ui) {
		invoke_if_not_null(ui, &group_ui::on_sbox_error, sbox_id, error);
	});
}

static
auto on_sbox_info(ez::nort_t, const sandbox& sbox, std::string_view info) -> void {
	enqueue(ez::nort, sbox, [sbox_id = sbox.id, info = std::string{info}](const group_ui& ui) {
		invoke_if_not_null(ui, &group_ui::on_sbox_info, sbox_id, info);
	});
}

static
auto on_sbox_warning(ez::nort_t, const sandbox& sbox, std::string_view warning) -> void {
	enqueue(ez::nort, sbox, [sbox_id = sbox.id, warning = std::string{warning}](const group_ui& ui) {
		invoke_if_not_null(ui, &group_ui::on_sbox_warning, sbox_id, warning);
	});
}

static
auto scan_complete(ez::nort_t, bool completed) -> void {
	enqueue(ez::nort, [completed](const general_ui& ui) {
		invoke_if_not_null(ui, &general_ui::on_scan_complete, completed);
	});
}

static
auto scan_error(ez::nort_t, std::string_view msg) -> void {
	enqueue(ez::nort, [msg = std::string{msg}](const general_ui& ui) {
		invoke_if_not_null(ui, &general_ui::on_scan_error, msg);
	});
}

static
auto scan_started(ez::nort_t) -> void {
	enqueue(ez::nort, [](const general_ui& ui) {
		invoke_if_not_null(ui, &general_ui::on_scan_started);
	});
}

static
auto scan_warning(ez::nort_t, std::string_view msg) -> void {
	enqueue(ez::nort, [msg = std::string{msg}](const general_ui& ui) {
		invoke_if_not_null(ui, &general_ui::on_scan_warning, msg);
	});
}

} // ui

} // scuff