#pragma once

#include "common-colors.hpp"
#include "common-constants.hpp"
#include "common-device-info.hpp"
#include "common-events.hpp"
#include "common-param-info.hpp"
#include "common-plugin-type.hpp"
#include "common-render-mode.hpp"
#include "common-types.hpp"
#include <chrono>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace scuff {

// OBJECT LIFETIMES
// ----------------
// - Sandboxes can have devices.
// - Groups can have sandboxes.
// - If erase(sandbox) is called, and it still has at least one device, it will be marked for delete and then
//   automatically deleted when its final device is deleted. Otherwise it will be deleted immediately.
// - If erase(group) is called, and it still has at least one sandbox, it will be marked for delete and then
//   automatically deleted when its final sandbox is deleted. Otherwise it will be deleted immediately.

// WHEN ARE EXCEPTIONS THROWN?
// ---------------------------
// Generally speaking this library can throw in the following situations:
// - An invalid input, e.g. passing in an invalid ID.
// - Calling ui_update() without providing all of the callbacks.
// - Forgetting to call init().
// - Attempting to connect two devices which exist in different groups.
// - A bug in the sandboxing system.
//
// This library does NOT throw in any of these situations:
// - An error occurring during plugin scanning (this is reported via a callback instead.)
// - A sandbox crashing (this is reported via a callback instead.)
// - A device failing to load correctly (the device is created, but remains in an "unloaded" state.)
// - One of the 'find(...)' overloads failing to find the requested thing (a special 'invalid' value is
//   returned instead, to indicate failure.)

// EXCEPTION SAFETY
// ----------------
// https://en.wikipedia.org/wiki/Exception_safety
// This library provides "strong exception safety" throughout, meaning if an exception is thrown then there will
// be no side effects. If this is ever not the case, then I consider it a bug in the sandboxing system.
//
// How that's done: changes to the library's state are made in transactions, on a copy of the state, and
// the copy only replaces the real thing if the transaction succeeds. Things which have effects outside the
// library's state (sending messages to a sandbox, calling your callbacks) are held back until the transaction
// has succeeded. Things which have to be done first (creating the shared memory of a sandbox, launching the
// process) are done before the transaction starts, and are undone if it fails.
// The exceptions: a blocking call which times out has still asked the sandbox to do its work, and the sandbox
// may still do it. And if one of the held-back effects fails (which shouldn't happen, short of running out of
// memory) the change has already been made: the rest of the effects still happen, and then the error is thrown.

// WHICH EXCEPTION TYPES ARE THROWN?
// ---------------------------------
// Only this one:
struct runtime_error : public std::runtime_error {
	runtime_error(std::string_view function_name, const char* what) : std::runtime_error(what), function_name{function_name} {}
	std::string function_name;
};

struct scan_flags {
	enum e {
		retry_failed_devices = 1 << 0, // When a working plugin is scanned, try again to create the
		                               // devices of that plugin which their sandbox doesn't have: ones
		                               // which were asked for before the plugin was known, and, in a
		                               // sandbox which is running, ones whose creation failed (e.g.
		                               // because the copy of the plugin they were created from was
		                               // broken then.) Each one is reported through
		                               // group_ui::on_device_late_create.
	};
	int value = 0;
};

// Why a request to a sandbox has no result.
enum class request_error {
	// The sandbox stopped before it answered, or it wasn't running when the request was made.
	sandbox_not_running,
	// The sandbox answered, but it couldn't do what was asked (e.g. the plugin failed to save its state, or the
	// parameter doesn't exist.) The details are reported to the group's on_sbox_error callback.
	failed,
	// The device's plugin hasn't been found by a scan (yet.) See create_device.
	plugin_not_found,
	// The sandbox is running but it didn't answer in time (e.g. a plugin is stuck.)
	timed_out,
	// A duplicate was created, but the plugin rejected the state of the device it was duplicated from, so it has its
	// default state. (See duplicate.)
	state_load_failed,
};

[[nodiscard]] inline
auto to_string(request_error error) -> std::string_view {
	switch (error) {
		case request_error::sandbox_not_running: return "The sandbox is not running.";
		case request_error::failed:              return "The sandbox could not do it.";
		case request_error::plugin_not_found:    return "The plugin has not been found.";
		case request_error::timed_out:           return "The sandbox did not answer in time.";
		case request_error::state_load_failed:   return "The plugin could not load the state.";
		default:                                 return "Unknown error.";
	}
}

template <typename T>
using request_result = std::expected<T, request_error>;

// A device whose creation fails still exists (see create_device), so the error says which device it is.
struct create_device_error {
	id::device id;
	request_error error;
};

// The device, or why it couldn't be created.
using create_device_result = std::expected<id::device, create_device_error>;

// The ID of the device, whether or not it was created successfully.
[[nodiscard]] inline
auto device_id(const create_device_result& result) -> id::device {
	return result ? *result : result.error().id;
}

using load_device_result = request_result<void>;

using bytes = std::vector<std::byte>;

struct input_event {
	id::device device_id;
	scuff::event event;
};

struct output_event {
	id::device device_id;
	scuff::event event;
};

using on_device_editor_visible_changed = std::function<auto (id::device dev, bool visible, int64_t native_handle) -> void>;
using on_device_late_create            = std::function<auto (create_device_result result) -> void>;
using on_device_flags_changed          = std::function<auto (id::device dev) -> void>;
using on_device_ports_changed          = std::function<auto (id::device dev) -> void>;
using on_device_latency_changed        = std::function<auto (id::device dev) -> void>;
using on_device_params_changed         = std::function<auto (id::device dev) -> void>;
using on_device_param_cleared          = std::function<auto (id::device dev, ext::id::param param, uint32_t flags) -> void>;
using on_error                         = std::function<auto (std::string_view error) -> void>;
using on_plugfile_broken               = std::function<auto (id::plugfile plugfile) -> void>;
using on_plugfile_scanned              = std::function<auto (id::plugfile plugfile) -> void>;
using on_plugin_broken                 = std::function<auto (id::plugin plugin) -> void>;
using on_plugin_scanned                = std::function<auto (id::plugin plugin) -> void>;
using on_sbox_crashed                  = std::function<auto (id::sandbox sbox, std::string_view error) -> void>;
using on_sbox_error                    = std::function<auto (id::sandbox sbox, std::string_view error) -> void>;
using on_sbox_info                     = std::function<auto (id::sandbox sbox, std::string_view info) -> void>;
using on_sbox_started                  = std::function<auto (id::sandbox sbox) -> void>;
using on_sbox_warning                  = std::function<auto (id::sandbox sbox, std::string_view warning) -> void>;
// `completed` is true if the scan ran to the end: every plugin file was listed, and scanned. It's false if the scan was
// stopped before then (by another call to scan, which starts a new one straight after this is reported, or by shutdown),
// or if the plugin files couldn't all be listed (which on_scan_error has said why.)
using on_scan_complete                 = std::function<auto (bool completed) -> void>;
using on_scan_error                    = std::function<auto (std::string_view error) -> void>;
using on_scan_started                  = std::function<auto () -> void>;
using on_scan_warning                  = std::function<auto (std::string_view warning) -> void>;
// The functions which the *_async functions take can be null, which means that the result isn't wanted.
using return_bytes                     = std::function<auto (const scuff::bytes& bytes) -> void>;
using return_state                     = std::function<auto (const request_result<scuff::bytes>& state) -> void>;
using return_create_device_result      = std::function<auto (create_device_result result) -> void>;
using return_load_device_result        = std::function<auto (load_device_result result) -> void>;
using return_double                    = std::function<auto (request_result<double> value) -> void>;
using return_string                    = std::function<auto (request_result<std::string_view> text) -> void>;
using write_audio                      = std::function<auto (float* floats) -> void>;
using read_audio                       = std::function<auto (const float* floats) -> void>;
using get_input_events_count           = std::function<auto () -> size_t>;
using pop_input_events                 = std::function<auto (size_t count, scuff::input_event* buffer) -> size_t>;
using push_output_event                = std::function<auto (const scuff::output_event& event) -> void>;

struct audio_input {
	id::device dev_id;
	size_t port_index;
	write_audio write_to;
};

struct audio_output {
	id::device dev_id;
	size_t port_index;
	read_audio read_from;
};

struct input_events {
	get_input_events_count count;
	pop_input_events pop;
};

struct output_events {
	push_output_event push;
};

using audio_inputs  = std::vector<scuff::audio_input>;
using audio_outputs = std::vector<scuff::audio_output>;

struct group_process {
	id::group group;
	scuff::audio_inputs audio_inputs;
	scuff::audio_outputs audio_outputs;
	scuff::input_events input_events;
	scuff::output_events output_events;
};

struct general_ui {
	scuff::on_error on_error;
	scuff::on_plugfile_broken on_plugfile_broken;
	scuff::on_plugfile_scanned on_plugfile_scanned;
	scuff::on_plugin_broken on_plugin_broken;
	scuff::on_plugin_scanned on_plugin_scanned;
	scuff::on_scan_complete on_scan_complete;
	scuff::on_scan_error on_scan_error;
	scuff::on_scan_started on_scan_started;
	scuff::on_scan_warning on_scan_warning;
};

struct group_ui {
	scuff::on_device_editor_visible_changed on_device_editor_visible_changed;
	scuff::on_device_flags_changed on_device_flags_changed;
	scuff::on_device_ports_changed on_device_ports_changed;
	// The device's latency (get_latency) has changed. It can change whenever the device is activated or restarted.
	// Optional: unlike the other callbacks, this one can be left empty.
	scuff::on_device_latency_changed on_device_latency_changed;
	scuff::on_device_params_changed on_device_params_changed;
	// The plugin asked the host to forget what it has to do with one of its parameters: its automation, its
	// modulation, or both (`flags` is param_clear_flags.) A plugin does this when it removes a parameter, or changes
	// what it means. The parameter is given by its ID, because it may already have gone from the device's parameters
	// (and its index with it.) CLAP only. Optional: it can be left empty.
	scuff::on_device_param_cleared on_device_param_cleared;
	scuff::on_device_late_create on_device_late_create;
	scuff::on_error on_error;
	scuff::on_sbox_crashed on_sbox_crashed;
	scuff::on_sbox_error on_sbox_error;
	scuff::on_sbox_info on_sbox_info;
	scuff::on_sbox_started on_sbox_started;
	scuff::on_sbox_warning on_sbox_warning;
};

/////////////////////////////////////////////////////////////////////////////////////////
// Audio thread
/////////////////////////////////////////////////////////////////////////////////////////

// Process the sandbox group.
//
// This is meant for a realtime thread, and it takes care to not wait for longer than it can help:
// - It never waits for a sandbox for more than a few vectors' worth of time (offline render mode excepted.)
//   If a sandbox doesn't finish in time then the cycle is dropped and every output is silent. The
//   sandbox which was late isn't given more work until it has caught up.
// - It doesn't throw. (It does nothing at all if the library isn't initialized.)
// - Events which can't be delivered immediately (because the sandbox isn't processing audio yet) are queued
//   and sent in the background. If there are too many they are dropped.
// - Invalid events are dropped: one whose header's event_type isn't one of its type's (e.g. a midi event whose header
//   says note_on, which is what a value-initialized header says), or a sysex event bigger than events::MAX_SYSEX_SIZE.
//
// This may not be "strictly" realtime-safe depending on the OS (see README.md)
//
// Different groups can be processed at the same time, on different threads (or on one, see below), but a single group can't.
//
// The buffers it reads and writes are floats_per_buffer(audio_config) floats, which is vector_size frames
// of channel_count channels laid out one channel after another. (See create_group.)
auto audio_process(const group_process& process) -> void;

// Process several groups at the same time, on one thread. Every group is started before any of them is waited for, so
// this takes about as long as the slowest group, rather than as long as all of them added together (if there are enough
// CPU cores.) Otherwise it's the same as processing each of them by itself. In particular:
// - If one of the groups doesn't finish in time then only that group is silent.
// - The time which a group is allowed starts when the group does, so several slow groups don't add up either.
// All of the inputs are asked for before any of the outputs are given, so the output of one group can't be the input of
// another in the same call. The same group can't be in it twice.
auto audio_process(std::span<const group_process> processes) -> void;

/////////////////////////////////////////////////////////////////////////////////////////
// The rest of these functions are thread-safe, but NOT necessarily realtime-safe.
// 
// Functions with the *_async suffix return immediately and call the provided function
// with the result when the operation is complete, on the next call to ui_update.
// In a UI processing thread, it is recommended to use the asynchronous functions over
// their blocking variants when possible because these operations require a
// back-and-forth between the client and sandbox processes in order to do their work.
/////////////////////////////////////////////////////////////////////////////////////////

// Call this before anything else.
//  - The thread this is called from is considered the "UI thread" until shutdown() is
//    called.
auto init() -> void;

// Call this when you're done with the sandboxing system.
//  - Don't call anything else after this, except for init() to reinitialize. (Calls made after this throw, apart from
//    the ones made by the destructors of managed handles, which do nothing.)
//  - Calls which are already under way on other threads are waited for. Blocking calls which are waiting for a sandbox
//    give up straight away (with request_error::sandbox_not_running.)
//  - The callbacks of asynchronous operations which haven't completed yet, and anything which hasn't been delivered
//    by ui_update yet, are dropped without being called.
//  - It can't be called from inside a call into the library, e.g. from a callback which ui_update is calling.
auto shutdown(void) -> void;

// Call this periodically to receive general messages for the sandboxing system.
// - If you don't call this then messages will pile up and consume memory.
auto ui_update(const general_ui& ui) -> void;

// Call this periodically to receive messages for the group.
// - In a simple audio application with one audio thread and one UI thread you might call
//   this in your UI message loop.
// - If you are doing offline processing in a background thread then maybe you could call
//   this once per audio buffer.
// - If you don't call this then messages will pile up and consume memory.
// - For a group which has been erased, this does nothing. Anything which was still waiting to be reported for it is
//   dropped.
auto ui_update(scuff::id::group group, const group_ui& ui) -> void;

// Activate audio processing for the sandbox group.
// Throws if the sample rate isn't a positive, finite number.
auto activate(id::group group, double sr) -> void;

// Deactivate audio processing for the sandbox group.
auto deactivate(id::group group) -> void;

// Close all editor windows.
auto close_all_editors(void) -> void;

// Connect the audio output of one device to the audio input of another device.
//  - The devices don't have to belong to the same sandbox - the connections are allowed
//    to cross from one sandbox to another, within the same sandbox group.
//  - An input port can only have one connection. Throws if something is already connected to it.
//  - An input port which has a connection takes its audio from the connection only. Audio which the host gives
//    audio_process for that port is ignored.
//    (An output port can be connected to any number of inputs.)
auto connect(id::device dev_out, size_t port_out, id::device dev_in, size_t port_in) -> void;

// Create a device and add it to the sandbox, synchronously.
//  - This involves a round-trip to the sandbox process.
//  - If the device fails to load, it will still be created, but it will be in an unloaded
//    state. The error in the result carries its ID.
//  - You can create a device with an ext::id that hasn't been scanned yet. The result is
//    request_error::plugin_not_found, but the device is created in an unloaded state and will remain
//    that way until the plugin is found by a future scan where the retry_failed_devices flag is set.
//    That creation is reported through group_ui::on_device_late_create. Whatever you set on the device
//    in the meantime (its connections, track name and colour, autosave interval, and a state you loaded
//    into it) is given to it then. If the state can't be loaded, the result is request_error::state_load_failed,
//    although the device has been created (with the plugin's default state.)
//  - If the sandbox doesn't answer within CREATE_REQUEST_TIMEOUT_MS, the result is request_error::timed_out. The
//    device still exists (with the ID in the error) and the sandbox may still create it later. Erase it if you
//    don't want it. If you keep it, the sandbox's answer when it does come (the device was created, or it failed to
//    be) is reported through group_ui::on_device_late_create. If it was created with a state (see above) which then
//    couldn't be loaded, that's reported through the group's on_error.
[[nodiscard]]
auto create_device(id::sandbox sbox, id::plugin plugin_id) -> create_device_result;
[[nodiscard]]
auto create_device(id::sandbox sbox, plugin_type type, ext::id::plugin plugin_id) -> create_device_result;

// Create a device and add it to the sandbox asynchronously.
//  - When the operation is complete, the callback will be called on the next call to ui_update(group).
//  - If the sandbox stops before it answers, the result is a failure.
//  - It times out like create_device does, and an answer which comes after that is reported the same way (through
//    group_ui::on_device_late_create.)
//  - Before the operation is complete, the returned device ID will be valid, but the device will be in an unloaded state.
//  - For an ext::id that hasn't been scanned yet, the result is request_error::plugin_not_found, straight away (on the
//    next call to ui_update), as it is for create_device.
[[nodiscard]]
auto create_device_async(id::sandbox sbox, id::plugin plugin_id, return_create_device_result fn) -> id::device;
[[nodiscard]]
auto create_device_async(id::sandbox sbox, plugin_type type, ext::id::plugin plugin_id, return_create_device_result fn) -> id::device;

// Create a new group.
// - Every sandbox has to belong to a group.
// - This is what allows data to travel between sandboxes.
// - The windows of the group's plugin editors belong to the parent window, which is one of your top-level windows: they
//   stay above it, they're hidden while it's minimised, and they have no taskbar buttons of their own. It can be null,
//   and then they're independent windows.
//     Windows: HWND
//     Linux:   X11 window ID (cast to a pointer)
//     macOS:   NSWindow*, or an NSView* which is in the window. Call this from the main thread, after the window has been
//              shown. (If it hasn't been, the editors only follow your application, not the window.)
[[nodiscard]]
auto create_group(void* parent_window_handle) -> id::group;
// Create a group with the given audio configuration. The vector size is the number of frames, and the
// channel count the number of channels, of every audio buffer which is exchanged with the devices of the group.
// The buffers passed to audio_process (see audio_input and audio_output) are floats_per_buffer(config) long.
[[nodiscard]]
auto create_group(void* parent_window_handle, const audio_config& config) -> id::group;

// Create a new sandbox.
// - Every sandbox has to belong to a group.
// - Data can travel between sandboxes in the same group.
[[nodiscard]]
auto create_sandbox(id::group group, const std::filesystem::path& sbox_exe_path) -> id::sandbox;

// Remove the given connection between two devices. Does nothing if they aren't connected.
auto disconnect(id::device dev_out, size_t port_out, id::device dev_in, size_t port_in) -> void;

// Create a device by duplicating an existing device, and add it to the sandbox, synchronously.
// - This involves a round-trip to the sandbox process.
// - The target device can belong to a different sandbox.
// - The target device can belong to a different group.
// - If the plugin hasn't been found by a scan, the result is request_error::plugin_not_found straight away. The new
//   device still exists, in an unloaded state, like one made by create_device for a plugin which isn't known yet. It
//   has the original's last saved state (see save), which it's created with if the plugin is found later.
// - Like create_device, a duplication which takes too long is request_error::timed_out, and the new device's ID is in
//   the error.
// - The result only arrives once the state of the original has been loaded into the duplicate. If the plugin rejects
//   it, the result is request_error::state_load_failed. The duplicate still exists (its ID is in the error), with the
//   plugin's default state.
[[nodiscard]]
auto duplicate(id::device dev, id::sandbox sbox) -> create_device_result;

// Duplicate a device asynchronously.
// - When the operation is complete, the callback will be called on the next call to ui_update(group).
// - Before the operation is complete, the returned device ID will be valid, but the device will be in an unloaded state.
// - The result is the same as duplicate's, request_error::state_load_failed included.
// - Whatever you set on the duplicate before the operation is complete (its connections, track name and colour,
//   autosave interval) is given to it when it's created.
[[nodiscard]]
auto duplicate_async(id::device dev, id::sandbox sbox, return_create_device_result fn) -> id::device;

// Erase a device.
// It's OK to do this while the audio thread is processing. The internal device
// data will be erased when it's safe to do so.
auto erase(id::device dev) -> void;

// Erase a group.
// It's OK to do this while the audio thread is processing. The internal group
// data will be erased when it's safe to do so.
auto erase(id::group group) -> void;

// Erase a sandbox.
// It's OK to do this while the audio thread is processing. The internal sandbox
// data will be erased when it's safe to do so.
auto erase(id::sandbox sbox) -> void;

// Find the device parameter with the given id.
// The id is either a Steinberg::Vst::ParamID or a clap_id.
// - This will return an invalid index if the device hasn't finished being created yet.
// - A parameter index is only good until the device's parameters change (on_device_params_changed): the plugin can add,
//   remove or reorder its parameters, and then the same index can mean a different parameter. An event which was
//   already on its way with an old index goes to whichever parameter has that index now. Hosts which keep indices
//   (e.g. for automation) should find them again by ID when that callback is called.
[[nodiscard]]
auto find(id::device dev, ext::id::param param_id) -> idx::param;

// Find a scanned plugin with the given string ID.
// Returns < 0 if the plugin was not found.
[[nodiscard]]
auto find(ext::id::plugin plugin_id) -> id::plugin;

// Return a list of plugin files which failed to load.
[[nodiscard]]
auto get_broken_plugfiles() -> std::vector<id::plugfile>;

// Return a list of plugins which failed to load.
[[nodiscard]]
auto get_broken_plugins() -> std::vector<id::plugin>;

// Return the category of the plugin.
// For CLAP plugins this is one of the CLAP_PLUGIN_FEATURE_* strings.
// For VST3 plugins it's the main category of its subcategories: "Fx", "Instrument", "Spatial", "Analyzer" or "Up-Downmix".
// If the plugin has more than one then the first one is used. Empty if it has none.
[[nodiscard]]
auto get_category(id::plugin plugin) -> std::string;

[[nodiscard]]
auto get_devices(id::sandbox sbox) -> std::vector<id::device>;

// If the device failed to load successfully, return the error string.
[[nodiscard]]
auto get_error(id::device dev) -> std::string;

// If the plugin file failed to scan, return the error string.
[[nodiscard]]
auto get_error(id::plugfile plugfile) -> std::string;

// If the plugin failed to load, return the error string.
[[nodiscard]]
auto get_error(id::plugin plugin) -> std::string;

// Returns the plugin ID string.
[[nodiscard]]
auto get_ext_id(id::plugin plugin) -> ext::id::plugin;

// Return device port info: how many audio ports it has, and its note ports. It changes when the plugin rescans its
// ports (see group_ui::on_device_ports_changed.)
[[nodiscard]]
auto get_port_info(id::device dev) -> device_port_info;

// Return the parameter info. The value range is the same whatever the plugin's format, so code which sets a value
// doesn't need to know it: use min_value, max_value and default_value. (A VST3 parameter's value is normalized, so it
// goes from 0 to 1, or from 0 to step_count if it's stepped.) step_count is how many whole steps a stepped parameter
// has (param_is_stepped), and zero for a continuous one.
[[nodiscard]]
auto get_info(id::device dev, idx::param param) -> client_param_info;

// Return the device latency in samples. It's zero until the device has been activated (see
// group_ui::on_device_latency_changed.)
[[nodiscard]]
auto get_latency(id::device dev) -> uint32_t;

// Returns the plugin name
[[nodiscard]]
auto get_name(id::plugin plugin) -> std::string;

// Return the file path of the plugin file.
[[nodiscard]]
auto get_path(id::plugfile plugfile) -> std::filesystem::path;

// Return the plugin file for the given plugin.
[[nodiscard]]
auto get_plugfile(id::plugin plugin) -> id::plugfile;

// Get the current value of the parameter, synchronously.
//  - This involves a round-trip to the sandbox process.
//  - Throws if there is no value (see request_error.) A device which its sandbox doesn't have (its plugin isn't known,
//    or its creation failed, or the sandbox isn't running) has none, and that's known straight away. The same goes for
//    the other functions which ask a sandbox about a device.
[[nodiscard]]
auto get_value(id::device dev, idx::param param) -> double;

// Get the current value of the parameter, asynchronously.
//  - When the result is ready, call the given function with it on the next call to ui_update(group).
//  - If there is no value, the function is called with the reason why.
auto get_value_async(id::device dev, idx::param param, return_double fn) -> void;

// Returns the plugin vendor.
[[nodiscard]]
auto get_vendor(id::plugin plugin) -> std::string;

// Returns the plugin version string.
[[nodiscard]]
auto get_version(id::plugin plugin) -> std::string;

// For CLAP plugins, return the list of feature strings. For VST3 plugins, return its subcategories, which it gives as
// one string separated by '|' (e.g. "Fx|Delay" is "Fx", "Delay".)
[[nodiscard]]
auto get_features(id::plugin plugin) -> std::vector<std::string>;

// Return the number of parameters for the given device.
[[nodiscard]]
auto get_param_count(id::device dev) -> size_t;

// Return the plugin for the given device.
[[nodiscard]]
auto get_plugin(id::device dev) -> id::plugin;

// Returns the plugin ID string for the given device.
[[nodiscard]]
auto get_plugin_ext_id(id::device dev) -> ext::id::plugin;

// Return the subcategory of the plugin.
// For CLAP plugins this is one of the CLAP_PLUGIN_FEATURE_* strings.
// For VST3 plugins it's the subcategory which follows the main one (e.g. "Delay" for "Fx|Delay", "Synth" for
// "Instrument|Synth"), leaving out the ones which only say what the plugin supports ("Mono", "Stereo", "OnlyRT"...)
// If the plugin has more than one then the first one is used. Empty if it has none.
[[nodiscard]]
auto get_subcategory(id::plugin plugin) -> std::string;

// Return the plugin type.
[[nodiscard]]
auto get_type(id::plugin plugin) -> plugin_type;

// Calculate the string representation of the given value, synchronously.
// - This involves a round-trip to the sandbox process.
// - Throws if there is no text (see request_error.) The text itself can be empty.
[[nodiscard]]
auto get_value_text(id::device dev, idx::param param, double value) -> std::string;

// Calculate the string representation of the given value, asynchronously.
//  - When it is ready, call the given function with it, on the next call to ui_update(group).
//  - If there is no text, the function is called with the reason why. (The text itself can be empty.)
auto get_value_text_async(id::device dev, idx::param param, double value, return_string fn) -> void;

// Return a list of plugins which at least appear to be working
// (they did not fail to load during plugin scanning.)
[[nodiscard]]
auto get_working_plugins() -> std::vector<id::plugin>;

// Hide the device editor window.
auto gui_hide(id::device dev) -> void;

// Show the device editor window.
auto gui_show(id::device dev) -> void;

// Return true if the device has a GUI.
[[nodiscard]]
auto has_gui(id::device dev) -> bool;

// Return true if the plugin has a GUI.
[[nodiscard]]
auto has_gui(id::plugin plugin) -> bool;

// Return true if this plugin is suitable for use as an "instrument". Generally speaking
// this means it produces sounds without any input audio.
// For CLAP this checks the plugin features for "instrument". For VST3 it checks the subcategories for "Instrument".
[[nodiscard]]
auto has_instrument_features(id::plugin plugin) -> bool;

// Return true if the device has parameters.
[[nodiscard]]
auto has_params(id::device dev) -> bool;

// Return true if this plugin is suitable for use in a "rack", for example it is an audio
// effect or analyzer of some kind.
// For CLAP this checks the plugin features for "audio-effect" or "analyzer". For VST3 it checks the subcategories for
// "Fx", "Analyzer" or "Spatial".
[[nodiscard]]
auto has_rack_features(id::plugin plugin) -> bool;

// Check if the given sandbox is running.
[[nodiscard]]
auto is_running(id::sandbox sbox) -> bool;

// Return true if the plugin scanner process is currently running.
[[nodiscard]]
auto is_scanning(void) -> bool;

// Load the device state and block until the operation is complete.
// Returns the reason why, if the state couldn't be loaded (request_error::timed_out if the sandbox didn't answer by
// the request's deadline, which is STATE_REQUEST_TIMEOUT_MS plus 1 ms per KiB of state.)
// A device which its running sandbox doesn't have (its plugin isn't known yet, or its creation failed) keeps the state
// instead, and that's a success: save returns it, and the device is created with it if it's created later (see
// scan_flags::retry_failed_devices, and restart.) If the plugin rejects it then, that's reported through
// group_ui::on_device_late_create.
[[nodiscard]]
auto load(id::device dev, const scuff::bytes& bytes) -> load_device_result;

// Load the device state, asynchronously.
//  - When the operation is complete, call the given function,
//    on the next call to ui_update(group).
//  - If the sandbox stops (or isn't running) before it answers, the result is a failure.
//  - A device which its running sandbox doesn't have keeps the state, like it does for load.
auto load_async(id::device dev, const scuff::bytes& bytes, return_load_device_result fn) -> void;

// "Reset" all devices (kill reverb tails, etc.)
auto panic() -> void;

// Push a device event. A note or MIDI event goes to the note input port its port_index names, and is converted to a
// dialect the port supports, or dropped if it can't be (see device_port_info.)
// Throws if the event is invalid: its header's event_type isn't one of its type's (e.g. a midi event whose header says
// note_on, which is what a value-initialized header says), or it's a sysex event bigger than events::MAX_SYSEX_SIZE.
auto push_event(id::device dev, const scuff::event& event) -> void;

// Restart the sandbox.
auto restart(id::sandbox sbox, const std::filesystem::path& sbox_exe_path) -> void;

// Save the device state.
// For a device which its running sandbox doesn't have (its plugin isn't known yet, or its creation failed), this is the
// state it last had: the one it last saved, or was given by load. Throws if there is no state.
[[nodiscard]]
auto save(id::device dev) -> scuff::bytes;

// Save the device state, asynchronously.
//  - When the operation is complete, call the given function with the result,
//    on the next call to ui_update(group).
//  - If there is no state, the function is called with the reason why.
auto save_async(id::device dev, return_state fn) -> void;

// Like save_async, except that the function is not held back until the next call to ui_update.
// It is called as soon as the state is returned, by a thread which is internal to this library. (For a device which
// its sandbox doesn't have, there's nothing to wait for, and it's called before this returns, by the calling thread.)
// The function must be safe to call from any thread, and it must not call into this library.
// If there is no state, the function is called with the reason why.
auto save_async_direct(id::device dev, return_state fn) -> void;

// Scan the system for plugins. If the scanner process is already
// running, it is restarted.
// Plugins are looked for where each format's documentation says they're installed (and, for CLAP, in CLAP_PATH), and
// then in the additional search paths, in that order. When the same VST3 plugin is found more than once, the first one
// found is the one which is used, as the VST3 documentation says. (When the same CLAP plugin is found more than once,
// the newest version is used.)
auto scan(const std::filesystem::path& scan_exe_path, scan_flags flags, const std::vector<std::filesystem::path>& additional_search_paths = {}) -> void;

// Set a function to call each time the device is autosaved.
// The function is called on the next call to ui_update(group).
// This can be set to nullptr.
auto set_autosave_callback(id::device dev, return_bytes bytes) -> void;

// Set the autosave interval for the device.
// Devices will be automatically saved at regular intervals but only if their
// parameters have changed since the previous save. (A change to a read-only parameter, like a meter, doesn't count.)
// A new interval takes effect straight away: if it's shorter than the time left until the next autosave, that one
// is brought forward.
// The default autosave interval in milliseconds is scuff::DEFAULT_AUTOSAVE_MS. Zero means as often as possible (the
// sandbox checks every SBOX_FRAME_INTERVAL_MS.) A negative interval is an error. The interval is kept if the sandbox is
// restarted.
//
// If an autosave fails (the plugin can't save its state, or its state is bigger than MAX_STATE_SIZE), it's tried again,
// but the time until the next try doubles with each failure in a row: it starts from the interval (or one second, if the
// interval is shorter than that), and it stops doubling at five minutes (or at the interval, if that's longer.) The
// first failure in a row is reported (through the group's on_sbox_error or on_sbox_warning callback), and the rest
// aren't. Once an autosave succeeds, or this is called, it's back to the interval.
auto set_autosave_interval(id::device dev, std::chrono::steady_clock::duration interval) -> void;

// Set the render mode for the given group.
auto set_render_mode(id::group group, render_mode mode) -> void;

// Associate a track color with the device.
auto set_track_color(id::device dev, std::optional<rgba32> color) -> void;

// Associate a track name with the device.
auto set_track_name(id::device dev, std::string_view name) -> void;

// Return true if the device was created successfully.
[[nodiscard]]
auto was_created_successfully(id::device dev) -> bool;

} // scuff
