# VST3 readiness assessment

Scope: VST3 only. VST2 is out of scope, but most of the refactoring below would help VST2 later too.

Sources: the current tree (HEAD `14cf3f3`), the Steinberg VST 3 developer portal
(<https://steinbergmedia.github.io/vst3_dev_portal/>), and the interface headers in
`steinbergmedia/vst3_pluginterfaces` and `steinbergmedia/vst3_public_sdk`. When a statement depends on the spec, the
page or header it comes from is named.

---

## 1. Verdict

The framework is in good shape for a second format. The process, IPC and shared-memory layers, the immutable model,
the audio-thread cycle protocol, the client API and the event format need no changes for VST3. CLAP-specific code is
already kept in `clap.hpp` and `clap-data.hpp` for the most part.

The **sandbox is not format-neutral yet**. In about a dozen places outside `clap.hpp`, generic code calls into `clap::`
directly or keeps CLAP types in generic structs. Some machinery that VST3 also needs (the device message/log queue,
the timers and fds, the audio buffer and shared-memory helpers, `stop_processing` bookkeeping, `wait_for_audio_cycle`)
lives in the `clap` namespace. If VST3 were started now, `vst3.hpp` would either copy all of that or include
`clap.hpp`, and generic code would get `if clap … else if vst3 …` ladders in even more places.

So yes, some refactoring should come first. None of it is a redesign. It is mostly *moving* code and *finishing the
dispatch boundary* that `gui.hpp` and `op.hpp` already started. Section 3 lists it in priority order. Section 4 covers
the VST3-only work that belongs in `vst3.hpp`, and section 5 lists the decisions that are yours to make.

---

## 2. What is already in VST3's favour

| Area | Why it fits |
|---|---|
| Separate generic and per-format device tables (`model::devices` + `model::clap_devices`, `sbox/src/data.hpp:88`) | A `vst3_devices` table slots in alongside it. |
| `plugin_type` already has `vst3` (`common/include/common-plugin-type.hpp`), and it is carried through `msg::in::device_create`, the client API and the scanner protocol | No protocol change is needed to *ask* for a VST3 device. |
| Shared-memory audio layout: one non-interleaved float32 block of channels per port | This matches `AudioBusBuffers::channelBuffers32` exactly. The "wide port → private scratch buffer" logic (`clap.hpp:599-617`, `726-763`) works unchanged for buses with more channels than `audio_config.channel_count`. |
| Port model is "index N in each direction", capped at `MAX_AUDIO_PORTS` | Maps to VST3 audio bus indices (main + aux/sidechain). |
| `ext::id::param` is a `uint32_t` (`common-types.hpp`) | VST3 `ParamID` is `uint32`. `find(dev, ext::id::param)` works as-is. |
| `ext::id::plugin` is a string | A VST3 class ID (16 bytes) fits as its 32-character hex string. |
| Audio thread "processing" flag + stop-processing requests (`audio.hpp:139-155`, `clap.hpp:537-552`, `1910-1926`) | VST3 `IAudioProcessor::setProcessing` may be called on "UI-thread or processing-thread" (`ivstaudioprocessor.h`), so the same audio-thread start/stop scheme can be used. |
| Main thread = UI thread, with a frame loop | The VST3 docs say "All initialisation/de-initialisation are done in the UI Thread" and "All Edit Controller methods must be called from the UI Thread". The sandbox's main thread is the obvious place, as it is for CLAP. |
| `gui.hpp` already dispatches every GUI operation on `dev.type` with `vst3` stubs | The VST3 resize protocol (`resizeView` → host resizes → `onSize`; `checkSizeConstraint` ≈ CLAP `adjust_size`; `canResize` ≈ `can_resize`) uses the same `scheduled_window_resize` flow. |
| Events: `scuff::event` is CLAP-shaped, and `note-routing.hpp` converts between dialects | VST3 note events are a subset of CLAP's (see 4.5). The routing layer can be reused if VST3 event buses are described as accepting `clap | midi` and `vst3.hpp` turns MIDI into VST3 events / parameter changes. |
| Robustness patterns: `guard_callback`, per-device error isolation, `do_processing_guarded` | These apply directly to VST3's COM-style callbacks. |

---

## 3. Refactoring recommended *before* starting VST3

Ordered by how much they would get in the way. R1–R4 are the ones I would really insist on. R5–R9 can be done while
VST3 is being written, but they are cheaper done first.

### R1. Finish the format-dispatch boundary (generic code must not call `clap::` directly)

Right now these generic files reach into CLAP:

| Place | What it does | Problem for VST3 |
|---|---|---|
| `sbox/src/audio.hpp:63` | `do_processing` switch, `vst3` case is "not implemented" | Fine as a switch. It just needs the case. |
| `sbox/src/audio.hpp:82-95` `report_device_processing_error` | Looks the device up in `clap_devices` and logs through the **CLAP device's** message queue. It returns silently for anything else. | An exception while processing a VST3 device would never be reported. |
| `sbox/src/audio.hpp:104` | `clap::zero_outputs` | Generic shared-memory operation that sits in the `clap` namespace. |
| `sbox/src/audio.hpp:139-155` | `do_requested_stop_processing` / `on_audio_thread_stopping` call only `clap::stop_processing_inactive/all` | VST3 devices would never get `setProcessing(false)` when the audio thread stops. |
| `sbox/src/main.cpp:193`, `221` | The frame calls `clap::update` only | There is no per-frame hook for other formats (message queue, restart requests, inactive-device param flush, run-loop timers). |
| `sbox/src/main.cpp:215` | `gui_test` mode hard-codes `plugin_type::clap` | Needs the type from the command line, or detection from the file extension. |
| `sbox/src/msg-proc.hpp:102-119`, `172-188`, `190-204` | `device_load`, `get_param_value`, `get_param_value_text` each have their own `if (type == clap)` ladder | They belong in `op::` like `op::save` does. |
| `sbox/src/op.hpp:226-280` `device_erase` | Calls `clap::deactivate` and `clap::destroy` directly, erases from `clap_devices`, and uses `clap::wait_for_audio_cycle` | This is the biggest one. Erasure is format-specific in the middle of a generic sequence. |
| `sbox/src/op.hpp:207-223` `device_create` | `if clap … throw "Unsupported"` | Fine, needs the case. |

**Recommendation:** keep the existing style (free functions plus `switch (dev.type)`) rather than introducing a
virtual "backend" interface. It suits the immer value model. Make `op.hpp` and `gui.hpp` the **only** places that
switch on `plugin_type`:

- add `op::update(ez::main_t, app*)`, `op::load`, `op::get_param_value`, `op::get_param_value_text`,
  `op::stop_processing_inactive/all(ez::audio_t, …)`, `op::destroy(…)` and `op::process(ez::audio_t, …)`;
- split `device_erase` into a generic part (GUI hide, model removal, connection cleanup, wait for the audio cycle) and
  a per-format `deactivate` + `destroy`;
- after this, `audio.hpp`, `main.cpp` and `msg-proc.hpp` should not mention `clap::` at all. A grep is the test.

### R2. Move format-neutral machinery out of the `clap` namespace

These are not CLAP-specific, and VST3 needs every one of them. Move them into a shared header, for example
`sbox/src/device-common.hpp` (or into `data.hpp` / a new `device.hpp`), in namespace `scuff::sbox`:

| Currently | Used by VST3 for |
|---|---|
| `clap::wait_for_audio_cycle` (`clap.hpp:67-88`) | Erasure and deactivation. It is pure app logic. |
| `clap::is_flag_set / set_flags / unset_flags` (`clap.hpp:34-65`; the file already says "FIXME: move these operations into common lib") | Everywhere. |
| `clap::device_atomic_flags` (`clap-data.hpp:96-110`): `processing`, `schedule_restart`, `schedule_param_flush`, `schedule_panic`, `plugin_activated` | VST3 needs the same states. `restartComponent` → `schedule_restart`, and `setProcessing` ↔ `processing`. |
| The device message queue: `device_msg::q`, `msg_q_lock`, `send_msg`, `log`, `device_log_collector`, the log_begin/text/end messages (`clap-data.hpp:156-190`, `clap.hpp:105-185`, `1202-1253`) | VST3 has no plugin log API, but the **host** logs through it from the audio thread (R1, `report_device_processing_error`). VST3 callbacks such as `restartComponent`, `resizeView` and `setDirty` also need the same "queue for the main thread" path. Put the queue and the log collector on `sbox::device_service`. The per-format message variants can stay per-format, or the queue can carry a generic variant plus a per-format one. |
| `zero_outputs`, `output_is_quiet`, `inputs_are_quiet`, `copy_wide_inputs/outputs`, `limit_audio_ports`, `publish_audio_port_counts`, `read_shm_events_in`, `pass_events_to_main` (`clap.hpp:326-332`, `503-535`, `599-617`, `772-788`, `651-666`) | All of them operate on `shm::device` and scuff events only. |
| The shared-memory half of `make_audio_buffers` (`clap.hpp:725-763`): pick a pointer into shared memory or a scratch buffer for each channel, and silence unused channels | VST3 needs exactly this, filling `AudioBusBuffers` instead of `clap_audio_buffer_t`. Split it into a generic "channel pointer table" builder (`std::vector<std::vector<float*>>` + scratch + spans) and a small per-format wrapper that builds the format's struct. |
| `make_shm_device` (`clap.hpp:1697-1703`) | Device creation. |
| `request_stop_processing_on_audio_thread` (`clap.hpp:1910-1926`) | Deactivation. It is generic app signalling. |
| `guard_callback` (`clap.hpp:1412-1426`) | Every VST3 host-interface method (`IComponentHandler`, `IPlugFrame`, `IRunLoop`, `IBStream`, …). |
| Timers and fd registrations (`device_service_data::timers`/`fds`, `run_timers`, `run_fds`, `clap.hpp:1328-1371`, `sbox/src/os*.hpp` `poll_fds`) | **Linux VST3 GUIs need these.** `iplugview.h`: the host must provide `Steinberg::Linux::IRunLoop` ("there's no global event run loop defined"), implemented by the `IPlugFrame` object or passed through `IPlugFactory3::setHostContext`, with `registerEventHandler(handler, fd)` / `registerTimer(handler, ms)`. This is the same thing as CLAP timer-support + posix-fd-support, except that the callbacks are COM objects instead of `(plugin, id)`. Make the registration generic: `{fd or period, next, std::function<void(flags)>}` or a small variant. Then `clap` and `vst3` each register their own callback, and one generic `run_timers` / `run_fds` drives both. `sbox::os::poll_fds` currently takes a `clap::device_service_data::fd_registration` and uses `CLAP_POSIX_FD_*` flags. Give it its own type. |
| `rwq` alias, `bc` alias (`clap-data.hpp:21-23`) | Generic. `data.hpp` only gets them through `clap-data.hpp`. |

`data.hpp` should then include `clap-data.hpp` (and later `vst3-data.hpp`) only for the per-format device table types.

### R3. Make the generic parameter info format-neutral

- `sbox_param_info` has `struct { void* cookie; } clap;` (`common/include/common-param-info.hpp:45-49`). It is
  harmless, but it lives in a **common** header that the client sees too. Either move the cookie into the
  `clap::param` side table (that is where `clap.hpp:1158` gets it from anyway), or make it a small per-format union.
  VST3 needs nothing extra per parameter on the audio thread except possibly a `stepCount` (see D3).
- `sbox::device::param_index` is `immer::map<clap_id, size_t>` (`sbox/src/data.hpp:84`). Change the key to
  `ext::id::param` or `uint32_t`. VST3 `ParamID` is also a `uint32`.
- `make_local_param_flags` maps CLAP flags onto `scuff::param_flags`, and the comment at `common-param-info.hpp:8-13`
  says it was expected to change for VST3. From `ivsteditcontroller.h`, VST3 `ParameterInfo::flags` are only
  `kCanAutomate`, `kIsReadOnly`, `kIsWrapAround`, `kIsList`, `kIsHidden`, `kIsProgramChange` and `kIsBypass`, plus
  `stepCount` (0 = continuous, 1 = toggle, n = n steps). All of these except `kIsProgramChange` already have scuff
  equivalents (`automatable`, `readonly`, `periodic`, `enum`, `hidden`, `bypass`, `stepped`). **The only additions
  needed are `param_is_program_change`, and possibly a `step_count` field (see D3).** VST3 has no per-note, per-key,
  per-channel or per-port automation or modulation, so those flags are simply never set.

### R4. Make render mode part of activation, not a separate call after it

`msg_from_client(device_create)` calls `op::set_render_mode` *after* the device has been created, and maybe already
activated (`msg-proc.hpp:31-33`, `op.hpp:213-219`). `set_render_mode` for all devices is also a plain call while
active (`msg-proc.hpp:146-153`). That works for CLAP, whose render extension can be switched at any time.

For VST3, `ProcessSetup::processMode` is set by `setupProcessing`, which is "Called in disable state (setActive not
called with true)". Switching between kRealtime and kPrefetch needs no new `setupProcessing`, but switching to or
from kOffline "requires that the host calls IAudioProcessor::setupProcessing" (`ivstaudioprocessor.h`). So for VST3,
a render-mode change means **deactivate → setupProcessing → reactivate**, and doing that just after creation means
activating twice.

**Recommendation:** pass `app->render_mode` into `activate` (CLAP applies it after `activate`, VST3 puts it in
`ProcessSetup`), and make `op::set_render_mode` a per-format operation that is allowed to restart the device. The
generic restart path from R2 (`schedule_restart`) already exists.

### R5. Plugin module loading: the `dso` cache and entry refcount assume CLAP

- `scuff::os::dso::find_fn` (`common/include/common-os-dso.hpp`) loads a library from a *file path* and returns one
  symbol. It never exposes the library handle and never unloads.
- From the VST 3 module-architecture page: on **Linux** `ModuleEntry` / `ModuleExit` are "required!" (the host must
  reject plug-ins without them), and `ModuleEntry` is "intended for providing the plug-in with the platform specific
  instance handle", which is the `dlopen` handle (the SDK's `module_linux.cpp` declares it as
  `bool (PLUGIN_API*)(void*)`). On **macOS** `bundleEntry` / `bundleExit` are required and take the `CFBundleRef`. On
  **Windows** `InitDll` / `ExitDll` are optional. In every case it is entry → `GetPluginFactory` → … → exit before
  unload.
- A VST3 "plug-in file" is a **bundle directory** whose binary has to be found inside it: `Contents/x86_64-win/X.vst3`,
  `Contents/MacOS/X`, or `Contents/<uname -m>-linux/X.so` (Plugin Format page). The single-file `.vst3` DLL on Windows
  is "deprecated since VST 3.6.10", but not forbidden.
- `app::clap_entry_refs` (`data.hpp:139`) is a per-CLAP-entry refcount on `app`.

**Recommendation:** don't stretch `dso` for this. The SDK's `VST3::Hosting::Module::create(path, error)`
(`public.sdk/source/vst/hosting/module.h`, with `module_linux.cpp`, `module_win32.cpp` and `module_mac.mm`) already
handles bundle layout, entry and exit on all three platforms, and returns a shared pointer whose destructor calls the
exit function. Keep a `std::map<path, VST3::Hosting::Module::Ptr>` with refcounts on `app`, next to
`clap_entry_refs`. Rename the CLAP one to make the pattern obvious. If you decide against the SDK hosting code (D1),
`dso` needs `open_lib` exposed with the handle, plus bundle path resolution per platform.

### R6. Scanner: search paths, bundle recursion, and the VST3 stubs

These are real problems that would show up on the first VST3 scan:

1. **Search paths are CLAP-only.** `scuff::os::get_system_search_paths()` returns the CLAP directories (plus
   `CLAP_PATH`) on every platform, and the scanner walks those for both formats (`scan/src/main.cpp:97-108`). It
   should take a `plugin_type`. VST3 locations (Plugin Locations page):
   - Windows: `%LOCALAPPDATA%/Programs/Common/VST3/`, `<Program Files>/Common Files/VST3/` (and the x86 one for
     32-bit plug-ins, which don't apply here);
   - macOS: `~/Library/Audio/Plug-ins/VST3/`, `/Library/Audio/Plug-ins/VST3/`, `/Network/Library/Audio/Plug-ins/VST3/`;
   - Linux: `$HOME/.vst3/`, `/usr/lib64/vst3/`, `/usr/lib/vst3/`, `/usr/local/lib64/vst3/`, `/usr/local/lib/vst3/`.

   `CLAP_PATH` must not be used for VST3. VST3 defines no environment variable, so `--search-paths` covers extra
   locations.
2. **The recursive walk descends into bundles.** `find_plugfiles` (`scan/src/main.cpp:117-131`) recurses into every
   directory, including a matched `.vst3` bundle. On Windows the bundle contains `Contents/x86_64-win/X.vst3`, which
   is a *file* with the `.vst3` extension, so every bundled VST3 plug-in would be reported **twice** (bundle and
   inner DLL). Call `pos.disable_recursion_pending()` when a directory matches, and treat a `.vst3` file as a plug-in
   only when it is not inside a `.vst3` bundle. (macOS `.clap` bundles have the same structure. They happen to be
   safe today only because the inner binary has no `.clap` extension.)
3. **Symlinks.** The spec warns that "Links, Symbolic links or Shortcuts could be used from these predefined folders",
   and says the host "recursively scans these folders". `recursive_directory_iterator` does not follow directory
   symlinks by default. Consider `follow_directory_symlink`, with a visited-set to guard against cycles. This applies
   to CLAP as well.
4. `scan_vst3_plugfile_safe` / `scan_vst3_plugfile_full` are empty, so the client never even learns about VST3 files.
   The "safe" one only needs `report_plugfile(pf)`. The "full" one is VST3-specific work: walk the factory, and keep
   only classes whose category is `kVstAudioEffectClass` ("Audio Module Class"). Use `IPluginFactory2::getClassInfo2`
   for `subCategories`, vendor and version, and `IPluginFactory3` for Unicode names. `moduleinfo.json`
   (`Contents/Resources/moduleinfo.json`, since 3.7.5, moved there in 3.7.8) holds the same information without
   loading the binary, but it is optional, so it can only be a fast path.

### R7. Client: plugin metadata is CLAP-shaped

- `scuff::plugin::clap_features` (`client/src/data.hpp:364`), and `has_instrument_features` / `has_rack_features` /
  `get_category` / `get_subcategory` (`client/src/client.cpp:1555-1640`, `1741-1795`) either `throw "VST3 plugins not implemented
  yet"` or return false for VST3.
- `read_plugin` and `read_broken_plugin` (`client/src/scan.hpp:158-195`, `448-520`) parse the common fields (name, id,
  vendor, version, path, has-gui) *inside* the `clap` case. The VST3 case is `// Not implemented`. The duplicate
  handling and `retry_failed_devices` are buried in the CLAP case too.

**Recommendation:** parse the common fields for every type. Keep a generic `features` list per plugin (CLAP feature
strings, or the VST3 `subCategories` string split on `|`, e.g. `Fx|Delay`, `Instrument|Synth`), and make only the
"is this an instrument / rack effect / which category" questions per-type. `get_features` is already documented as
"might change", so the public API needs no change. Fix the header comments that say "For VST3 I have no idea yet".

### R8. Native window handles

`sbox::os::make_clap_window_ref` returns a `clap_window_t`, and `scuff::os::get_clap_window_api()` lives in the
*common* library. VST3 wants `IPlugView::attached(void* parent, FIDString type)`, with `type` one of `"HWND"`,
`"NSView"` or `"X11EmbedWindowID"` (`iplugview.h`). Add a format-neutral `os::get_native_parent(edwin::window*) ->
void*` (an X11 `Window` id cast to `void*` on Linux, `HWND`, `NSView*`) and build each format's struct from it.
`init_gui` in CLAP checks `is_api_supported`. The VST3 equivalent is `IPlugView::isPlatformTypeSupported`, which needs
a view to have been created (see D5).

### R9. Latency changes

CLAP `latency.changed` is ignored ("I don't do anything with this yet", `clap.hpp:1521-1523`). VST3
`restartComponent(kLatencyChanged)` means "host deactivates and reactivates, then calls getLatencySamples"
(`ivsteditcontroller.h`). Both need the same generic path: a restart request, then `msg::out::device_latency`. If it
is built once now, VST3 only has to set the flag.

---

## 4. VST3-specific work (this goes in `vst3.hpp` / `vst3-data.hpp`)

None of this needs refactoring first. These are notes on where VST3 differs from CLAP in ways that affect the design,
with the spec reference for each.

### 4.1 Lifecycle

`IPluginFactory::createInstance(cid, IComponent::iid)` → `IComponent::initialize(hostContext)` →
`getControllerClassId` → create the `IEditController` (or `queryInterface` on the component for single-component
plug-ins) → `initialize` → connect both `IConnectionPoint`s → controller `setComponentState(component state)` →
`setComponentHandler` → `setupProcessing` (inactive only) → `setBusArrangements` / `activateBus` (UI thread,
inactive) → `setActive(true)` → `setProcessing(true)` → `process` (Audio Processor Call Sequence page; API
documentation: "Configurations are only allowed when the processor is inactive").

- The host context must be an `IHostApplication` whose `createInstance` can make `IMessage` and `IAttributeList`.
  The SDK's `ComponentBase` allocates connection messages through it, so split processor/controller plug-ins can't
  talk without it. `public.sdk/source/vst/hosting/hostclasses.cpp` provides `HostApplication`, `HostMessage` and
  `HostAttributeList`.
- A `vst3::device` holds roughly: the module pointer, `IPtr<IComponent>`, `IPtr<IAudioProcessor>`,
  `IPtr<IEditController>`, the two connection points, a host-side `IComponentHandler` (+ `IComponentHandler2` for
  `setDirty`) object per device, and an optional `IMidiMapping` pointer. These are COM refcounted, not trivially
  copyable, but `immer::box`/`shared_ptr` handles them like the CLAP `iface` box.

### 4.2 Audio buses

- Get counts and channels from `getBusCount/getBusInfo(kAudio, …)`. The arrangement can be negotiated with
  `setBusArrangements`. The simplest approach is to accept the plug-in's default arrangement and let the existing
  scratch-buffer logic deal with ports that are wider than `audio_config.channel_count`.
- "The host must provide buffer data - even for inactive busses ... The actual data buffer can point to a null
  pointer" (API documentation). Activating every bus up to `MAX_AUDIO_PORTS` with `activateBus` is simplest.
- `restartComponent(kIoChanged)`: "host deactivates, re-queries bus configuration, adapts its graph, reactivates".
  This is the same as CLAP's audio-port rescan path (`rescan_audio_ports`), plus a restart.

### 4.3 Processing

- VST3 has no "sleep" / `request_process`. An active, processing VST3 device is called on every cycle, so none of
  CLAP's wake-up logic applies (the `try_to_wake_up` / `handle_*_process_result` path stays CLAP-only).
- Parameter flushing: "the host can call process without buffers (numInputs and numOutputs ... are zeroed, numSamples
  too), in order to flush parameters" (API documentation). That covers an *active* device. An **inactive** VST3
  component cannot be processed at all, so `flush_inactive_device_events` has no direct equivalent. Parameter changes
  for an inactive device go to the controller (`setParamNormalized`, main thread) and are kept, to be handed to the
  processor in the first `process` after activation.
- Transport: scuff transport events (CLAP fixed-point `beattime`/`sectime`) become the `ProcessContext` struct for the
  cycle (the latest transport event wins). Consider implementing `IProcessContextRequirements` to know what the plug-in
  wants.

### 4.4 Parameters: processor and controller have to be kept in sync by the host

VST3 parameters live in two objects, and the **host** moves values between them (Parameters and Automation page; API
documentation):

- Host/automation → processor: `IParameterChanges` / `IParamValueQueue` in `ProcessData` (sample-accurate points,
  normalized), **and** → controller: `setParamNormalized` on the main thread, so the GUI follows.
- GUI → host: the controller calls `beginEdit`/`performEdit`/`endEdit` ("must be called in the UI-Thread"). The host
  must forward the value to the processor in the next `process`, and should tell the client (as
  `param_gesture_begin`/`param_value`/`param_gesture_end` output events, so the DAW can record automation).
- Processor → controller: `ProcessData::outputParameterChanges` is delivered to the controller with
  `setParamNormalized`, which "must never pass this value-change back to the host via the IComponentHandler".

For scuff this means two **new queues per VST3 device**: main → audio (performEdit values, which can reuse
`device_service::input_events_from_main` with `param_value` events) and audio → main (output parameter changes, which
the main thread applies to the controller and sends to the client). The existing queues are close, but
`input_events_for_main` means "events for an inactive device", so a separate VST3 queue is clearer.

`get_param_value` → `IEditController::getParamNormalized`. `get_param_value_text` → `getParamStringByValue` (UTF-16
`String128`, which needs converting to UTF-8; the SDK has `VST3::StringConvert`).

`param_mod` events and the per-note/key/channel fields of `param_value` have no VST3 equivalent and are dropped.

### 4.5 Notes and MIDI

- Event types (`ivstevents.h`): `kNoteOnEvent`, `kNoteOffEvent`, `kDataEvent` (SysEx), `kPolyPressureEvent`,
  `kNoteExpressionValueEvent`, `kNoteExpressionTextEvent`, `kChordEvent`, `kScaleEvent`, `kNoteExpressionIntValueEvent`
  (3.8.0), and `kLegacyMIDICCOutEvent` (output only). **There is no MIDI 2.0 event.** `note_routing` already turns
  MIDI 2.0 channel-voice messages into MIDI 1.0 for ports that don't take `midi2`.
- **MIDI CC, pitch bend, channel pressure and program change are *not* events in VST3.** The controller's
  `IMidiMapping::getMidiControllerAssignment(busIndex, channel, ctrlNumber, ParamID&)` maps them to parameters, using
  `kPitchBend = 129`, `kAfterTouch = 128` and `kCtrlProgramChange = 130` for the non-CC messages
  (`ivstmidicontrollers.h`). Because that is a controller (UI thread) call, the host has to **build the CC → ParamID
  table on the main thread and publish it in the model** for the audio thread, and rebuild it on
  `restartComponent(kMidiCCAssignmentChanged)`. This suits the immer model well. The audio thread then turns incoming
  CC into parameter changes, and those changes also need to reach the controller (the audio → main queue from 4.4).
- Report each VST3 event bus as a `note_port_info` with `supported_dialects = clap | midi`, so that `note_routing`
  passes both note events and MIDI through and `vst3.hpp` makes the final conversion. VST3 has no note-dialect
  concept. Document in `note-routing.hpp` that the dialect flags describe what the *backend's converter* accepts.
- Note mapping: `port_index → busIndex`, `key → pitch`, `channel → channel`, `velocity → velocity` (both 0..1),
  `note_id → noteId` (-1 = none). `note_choke` → note off with velocity 0. VST3 has no wildcard notes, so `note_off`
  with key -1 is dropped (or expanded over the active notes the host tracks).
- Note expressions are addressed by `noteId` only. To support CLAP-style expressions addressed by key/channel (or MIDI
  poly pressure → `kPolyPressureEvent`, which has `noteId` too), the host must give every note-on a `noteId` and track
  the active notes per device on the audio thread.
- Expression value conversion (`ivstnoteexpression.h`). Volume: VST3 "plain = 20 * log (4 * norm)" and CLAP's volume
  is a linear gain 0..4, so `norm = gain / 4` exactly. Tuning: `norm = 0.5 + semitones / 240`. Pan: 0..1 on both
  sides. Vibrato, expression and brightness: VST3 gives no fixed range (it comes from the plug-in's
  `NoteExpressionValueDescription`), so pass CLAP's 0..1 through.
- Output: VST3 note events → scuff `note`, `kLegacyMIDICCOutEvent` → scuff `midi` (with `controlNumber` 128/129 →
  channel pressure / pitch bend), `kDataEvent` → `midi_sysex`.

### 4.6 State

- Component (DSP) state and controller (GUI-only) state are **separate streams**. On restore, "A host must always pass
  that state to the processor first", then the controller's `setComponentState` with the same bytes, then the
  controller's own `setState` (API documentation, persistence). After restoring, the host rescans parameters.
- One scuff state blob therefore has to hold two streams (see D4).
- `IBStream` needs `seek`/`tell`. Use the SDK's `MemoryStream` (`public.sdk/source/common/memorystream.cpp`) or write
  a small one that enforces `MAX_STATE_SIZE` the way `clap::save` does.
- Dirty marking: `IComponentHandler2::setDirty(true)` and every `performEdit` → `dirty_marker++`.

### 4.7 GUI

- `IEditController::createView("editor")` → `isPlatformTypeSupported` → `setFrame(IPlugFrame*)` →
  `attached(parent, type)` → … → `removed()` → release.
- Plug-in-initiated resize: `IPlugFrame::resizeView(view, newSize)` → host resizes its window → `view->onSize(newSize)`
  ("Please only resize the platform representation of the view when IPlugView::onSize () is called"). Host-initiated
  resize: `canResize()`, then `checkSizeConstraint(rect)` during the drag, then `onSize`. This matches the existing
  `scheduled_window_resize` + `on_native_window_resize` flow almost exactly.
- On Linux the `IPlugFrame` object must also implement `Linux::IRunLoop` (R2). X11 coordinates are physical pixels.

### 4.8 `restartComponent` flags (`ivsteditcontroller.h`)

| Flag | Host action | Existing scuff path |
|---|---|---|
| `kReloadComponent` | Unload and reload the plug-in | Destroy + create + load the last state (like a sandbox restart, for one device) |
| `kIoChanged` | Deactivate, re-query buses, reactivate | `rescan_audio_ports` + restart → `device_port_info` |
| `kParamValuesChanged` | Re-read values | Nothing cached. Could raise `on_device_params_changed`. |
| `kParamTitlesChanged` | Re-read `ParameterInfo` | `params_rescan` → `device_param_info` |
| `kLatencyChanged` | Deactivate/reactivate, `getLatencySamples` | R9 |
| `kMidiCCAssignmentChanged` | Rebuild the CC map | 4.5 |
| `kNoteExpressionChanged`, `kIoTitlesChanged`, `kKeyswitchChanged`, `kRoutingInfoChanged`, `kPrefetchableSupportChanged`, `kParamIDMappingChanged` | | Ignore at first (report names on `kIoTitlesChanged`) |

`restartComponent` is UI-thread-only, so it can act directly, but queuing it like CLAP's `request_restart` keeps
plug-in re-entrancy out of the picture.

---

## 5. Decisions for you

### D1. Use the SDK's hosting helpers, or `pluginterfaces` only? *(important)*

The VST3 SDK has been MIT-licensed since 3.8 ("Licensing under GPLv3 and the Steinberg proprietary license is no
longer available"; using the VST name or logo is optional, but must follow Steinberg's trademark rules if you do). So
licensing is no longer a reason to avoid the SDK.

- **Option A (recommended): `pluginterfaces` + selected files from `public.sdk/source/vst/hosting`**: `module*.cpp`
  (bundle loading, entry/exit), `hostclasses.cpp` (`IHostApplication`, `IMessage`, `IAttributeList`),
  `parameterchanges.cpp`, `eventlist.cpp`, `processdata.cpp`, `connectionproxy.cpp` and `pluginterfacesupport.cpp`,
  plus `public.sdk/source/common/memorystream.cpp` and `base/source` as their dependencies require. This is
  well-tested code for exactly the tedious parts. Its main cost is that it allocates (`ParameterChanges`/`EventList`
  grow on demand). Pre-size them and reuse them per device, and they are fine on the audio thread.
- **Option B: `pluginterfaces` headers only**, writing the COM objects, the module loader and the change/event lists
  ourselves. It gives full control (no allocation, no `base` dependency), but means re-implementing a lot of easy-to-
  get-wrong COM boilerplate on three platforms.

### D2. How the SDK gets into the build *(important)*

The SDK's CMake has no `install()`/export rules (I checked the top-level `CMakeLists.txt` of `vst3sdk`), so dip's
"build, install, `find_package`" model doesn't work as-is. dip does fetch submodules recursively (`git.hpp`). Options:

- a dip entry with a mode that only fetches the sources (if dip has, or gets, one), plus a small
  `extern/vst3/CMakeLists.txt` in scuff that builds a static `scuff::vst3sdk` target from the files chosen in D1;
- a git submodule of `vst3_pluginterfaces` (+ `vst3_public_sdk` + `vst3_base`) under `extern/`;
- `FetchContent`.

I'd suggest the first or second, with `SMTG_ENABLE_VSTGUI_SUPPORT` and the examples irrelevant because we wouldn't use
the SDK's own CMake at all. This is your call because it touches how the project manages dependencies.

### D3. Units of VST3 parameter values in scuff *(important; part of the public contract)*

VST3 "Parameter values are always transmitted in a normalized floating point (64bit double) representation [0.0,
1.0]". The plain ↔ normalized conversion is a **controller** method (`normalizedParamToPlain`), which may only be
called on the UI thread, so it can't run on the audio thread for every event.

- **Option A (recommended): expose VST3 parameters as normalized**: `min = 0`, `max = 1`, `default =
  defaultNormalizedValue`. Events pass straight through on the audio thread, and the host formats them with
  `get_value_text`. This is lossless and simple.
- **Option A′: as A, but discrete parameters (`stepCount > 0`) in step units** `[0, stepCount]`. The spec defines that
  mapping (normalize = value / stepCount; denormalize = min(stepCount, normalized × (stepCount + 1))), so it is safe on
  the audio thread. It gives hosts integer values for enums and toggles, like CLAP's stepped parameters do.
- **Option B: plain values via the controller.** This is not workable for automation, because of the threading rule
  above.

Either way it would help to add `step_count` to `param_info` (CLAP stepped parameters can fill it in with
`max - min`), so hosts can quantize. This changes the message format and the client API.

### D4. Format of a VST3 device state blob

The blob has to carry the component stream and the controller stream.

- **Recommended:** the Steinberg `.vstpreset` layout (header with class ID, then a chunk list with `Comp` and `Cont`
  chunks; `public.sdk/source/vst/vstpresetfile.cpp`). The blobs are then interchangeable with `.vstpreset` files, and
  they carry the class ID.
- **Alternative:** a minimal scuff container (`magic, version, u64 len, component bytes, u64 len, controller bytes`).

Either is fine, but whichever you pick is permanent once users have saved projects.

### D5. How much the scanner instantiates

- `has-gui` for VST3 can only be known by creating the component and controller and calling `createView("editor")`
  (and `isPlatformTypeSupported`). The CLAP scanner already creates *and activates* every plug-in, in its own
  process, so doing the same for VST3 is consistent. Many hosts skip it and find out at device creation, though. The
  device flags already update `has_gui` at creation, so the cheap option works too.
- **Duplicate resolution:** the VST3 spec says "The host should scan, at first, higher level of priority. First found
  plug-in (for a given Processor UID) has to be used", with user folders before global ones. scuff's client currently
  prefers the *newest version* when the same ID is found in two files (`client/src/scan.hpp:480-510`). Do you want the
  spec's location priority for VST3, or the same "newest wins" rule for both formats?

### D6. Testing

All client tests run against the in-tree CLAP test plugin (`client/test/plugin/test-clap-plugin.cpp`). VST3 needs an
equivalent. Options: write a minimal VST3 test plugin with the SDK (it is MIT now, so it can live in the repo), or use
an SDK example (`again`, `note_expression_synth`) for the basics and only write custom behaviour (state, restart
flags, MIDI mapping) where needed. I'd write one, kept parallel to the CLAP test plugin, so most test cases can be run
against both formats.

---

## 6. Suggested order of work

1. R1 + R2 together (pure moves and dispatch; no behaviour change; the existing CLAP tests are the safety net).
2. R3, R4, R9 (small changes to generic behaviour; CLAP keeps working).
3. R6 + R7 (scanner and client metadata). This could even land before any sandbox VST3 code, so VST3 plug-ins show
   up in scans.
4. Decide D1/D2, bring in the SDK, R5.
5. `vst3.hpp`: create, destroy, activate, process with audio only, state, then GUI (Windows first, Linux with
   `IRunLoop`), then parameters + processor/controller sync, then events/MIDI mapping/note expressions, then the
   restart flags.
6. The VST3 test plugin (D6) alongside step 5.
