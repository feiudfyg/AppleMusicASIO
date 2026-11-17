# AppleMusicASIO - Full Code Review

- Repository: `E:\CodeProjects\applemusicasio`
- Baseline: `bfb8611 feat: select output devices and release 0.7.0`
- Scope: all first-party C/C++ sources in `src`, build/release scripts, installer,
  verifier shim, persistence helper, repository layout.
- Method: full static read, `git` history inspection, clean build with the
  project script, and an additional `/W4` compile of all first-party sources.
- Limits: no Apple Music runtime, no real ASIO/WASAPI hardware, no load or
  stress test was executed. Concurrency findings are based on code paths and
  are marked as such. Anything requiring hardware confirmation is written as
  "likely" rather than "confirmed".

This document is ASCII-only by design.

---

## 1. Executive summary

The project is a technically ambitious reverse-engineering and audio-hook
product. The overall structure is better than a typical research prototype:
the bridge, sinks, format layer, installer and verifier shim are separated,
the build enforces ASCII source text and a static CRT, and the normal playback
path has a real fail-open fallback to the Windows shared path.

The code is not production-grade in its current form. The main problems are:

1. **Audio-thread object lifetime is not safe.** Persistent ASIO consumers and
   WASAPI feeder threads can still be using a ring buffer, sink or stream while
   another thread detaches or frees it. Several paths can produce a
   use-after-free, not just a glitch.
2. **The capture path is best-effort but reports success.** If the capture sink
   cannot open, the app is told that initialization succeeded and then plays
   into nothing. The runtime switch to capture can also leave the client in a
   state that was never initialized on the real endpoint.
3. **Production behavior contains diagnostic leftovers.** The shipped
   `AMPrefsPersist.dll` is the diagnostic `prefs_probe.c` in disguise. It hooks
   `WriteFile` in the whole agent, can dump user preference files, and keeps
   those hooks installed for the process lifetime. `AudioQueueEnqueue` is also
   logged on every buffer at default log level.
4. **The installer and the audio configuration have lifecycle bugs.** Manual
   `Mode=monitor/off` is overridden by `Device`, a stale System32 hard link can
   permanently block reinstall, and elevation as a different admin account
   writes HKCU/APPDATA for the wrong user.
5. **The new 0.7.0 device-selection feature is incomplete for WASAPI.** The
   bridge negotiates only the app's current format/rate against the selected
   endpoint. It does not query the selected endpoint's mix format, and it
   silently falls back to the default device or shared mode on failure.
6. **Apple-specific assumptions are hard-coded with no version gate.** This is
   expected for a hook project, but the code treats undocumented offsets,
   FourCC values, property IDs, a package family name and an undocumented
   Application Verifier descriptor as stable API.

### Findings at a glance

| ID | Severity | Area | Finding |
|----|----------|------|---------|
| C1 | Critical | Concurrency | ASIO callback can read a freed ring or a torn consumer struct |
| C2 | Critical | Concurrency | WASAPI feeder is abandoned after a 3 s timeout, then the sink is freed |
| C3 | Critical | Security | Elevated installer copies through user-controlled junctions/reparse points |
| H1 | High | Privacy | Shipped persistence DLL is a diagnostic probe with permanent file hooks |
| H2 | High | Real-time | Every AudioQueue enqueue is logged to disk; converter path takes a lock per buffer |
| H3 | High | Reliability | Capture sink failure still returns success; app gets silence |
| H4 | High | Reliability | Runtime capture switch can leave the client without a usable sink |
| H5 | High | Correctness | Capture clock starts when the sink opens, not when the app renders |
| H6 | High | Memory | About 128 MiB allocated per capture stream |
| H7 | High | Installer | Stale System32 hard link can block reinstall after uninstall |
| H8 | High | Config | `Device` always overrides `Mode`; monitor/off cannot be selected after install |
| H9 | High | Compatibility | Selected WASAPI device is not negotiated at its own format/rate |
| H10 | High | ASIO | Driver is never closed and prewarms continuously |
| H11 | High | ASIO | Driver-initiated rate change and reset request are ignored |
| H12 | High | Capture | Stale qlac rate, implicit `fabs`, 15 percent rate heuristic, forced format |
| H13 | High | Installer | Over-the-shoulder elevation writes settings for the admin, not the user |
| M1 | Medium | Correctness | `Stop` does not gate the ASIO callback; `Reset` does not clear capture ring |
| M2 | Medium | Compatibility | `IAudioClock2` and several audio services are unsupported |
| M3 | Medium | Compatibility | ASIO 32-bit-only drivers, no message pump, `init(NULL)` |
| M4 | Medium | Installer | Partial install/rollback and release hash cross-check are missing |
| M5 | Medium | Config | Several documented options are no-ops or prewarm-only |
| M6 | Medium | Diagnostics | Unbounded logs, non-ASCII runtime paths, synchronous disk I/O |
| M7 | Medium | Security | Shim hash covers only the bridge, not the persistence DLL |
| M8 | Medium | Compatibility | Apple version, package family and internal ABI have no gate |
| L1 | Low | Hygiene | Dead code, duplicated GUIDs, legacy injectors, tracked binaries |
| L2 | Low | Build | No `/WX`, no static analysis, no tests, no CI, unquoted paths |
| L3 | Low | UX | Fixed-DPI installer layout, synchronous device probing on the UI thread |

---

## 2. What is done well

These points should be preserved when fixing the issues above.

- The normal (non-capture) path fails open. `Hook_Initialize` falls back to the
  original Windows path if the bridge cannot be set up (`src/hooks.c:800-805`).
- Format conversion is explicit and avoids resampling. Float-to-integer
  conversion, packed 24-bit handling and the ASIO sample-type table are
  written out rather than hidden behind a generic library.
- The build checks for a dynamic VC runtime and for non-ASCII source and
  release text (`build.ps1:24-41`, `build.ps1:99-109`).
- The installer protects the Program Files directory and the shim with an
  explicit DACL, refuses to overwrite another `VerifierDlls` provider, backs up
  the original IFEO values, and verifies the shim hash before uninstalling.
- The shim is small and its package-family check prevents a fake process name
  from loading the bridge.
- Logging is centralized in `log.c`; the log has a process-wide lock and a
  debugger mirror, which is useful for this class of software.
- The README is unusually honest about the risk model and the tested
  configuration, including the fact that a machine-wide IFEO entry is a
  persistent code-loading point.

---

## 3. Critical findings

### C1. ASIO callback can use freed rings and a torn consumer struct

**Files:** `src/asio_host.c:761-885`, `src/asio_host.c:521-534`,
`src/stream.c:704-752`, `src/stream.c:1119-1209`, `src/sink_asio.c:114-141`

The ASIO driver callback runs on a driver-owned thread. It reads the global
`g_asio.consumer` structure and then reads `g_asio.consumer.ring` and its
`data` pointer. The control thread writes the whole structure with a plain
assignment:

```c
g_asio.consumer = *c;            /* src/asio_host.c:525 */
```

This is not atomic. A callback can observe a new `ring` with old `frame_bytes`,
or a new `gate` with an old `ring`. The `BufferSwitch` code then performs
`Ring_Fill`/`Ring_Read` with a mismatched frame size or a stale pointer. That
is an out-of-bounds read or a use-after-free.

The detach path is also not a handshake:

```c
if (g_asio.consumer.ring == ring) {      /* src/asio_host.c:500 */
    ZeroMemory(&g_asio.consumer, sizeof(g_asio.consumer));
}
```

A callback that already loaded `c->ring` can still be inside `Ring_Read` when
the control thread returns from `AsioHost_DetachConsumer`. `Stream_CloseSinkLocked`
then frees the sink and later `Ring_Free` frees the ring
(`src/stream.c:704-752`, `src/stream.c:801-802`, `src/stream.c:878-881`).
The ASIO driver is persistent (see H10), so the callback is still running for
the whole process lifetime, which makes this race very easy to reach on a
track change or on a pause/stop.

The same class of problem exists for `s->sink` in
`Stream_WriteCapture` (`src/stream.c:1181-1199`): the code copies `s->sink`
into `start_sink`, releases `s->lock`, and then calls `start_sink->Start`.
`Stream_EndFake` can close and free that same sink between those two points.

**Impact:** random crash, heap corruption, distorted audio. This is the most
serious issue in the project.

**Fix direction:**
- Replace the raw consumer struct with an immutable, generation-tagged
  consumer object. The control thread publishes a new generation atomically;
  the callback reads a generation, uses a function-local copy of all fields,
  and re-checks the generation after the read before touching the ring.
- Or add a real reader lock/epoch around `Ring_Read` in the callback and make
  `DetachConsumer` wait for all in-flight readers before returning.
- Never free a ring while the persistent driver can call into it. Keep retired
  rings alive until the driver is stopped, or stop the driver before freeing.
- Hold a reference to the sink for the duration of `start_sink->Start`, or
  perform the start while holding `s->lock` with a non-blocking start path.
- Do not use a plain struct assignment for a structure read on another thread.

### C2. WASAPI feeder is abandoned after 3 seconds and then freed

**Files:** `src/sink_wasapi.c:222-277`, `src/sink_wasapi.c:519-569`

`WasapiSink_Stop` waits only 3 seconds for the feeder thread:

```c
if (sink->thread) {
    WaitForSingleObject(sink->thread, 3000);
    CloseHandle(sink->thread);           /* src/sink_wasapi.c:528-530 */
    sink->thread = NULL;
}
```

After that it returns. `WasapiSink_Close` then releases the render client,
the clock and the client, and `Stream_CloseSinkLocked` frees the sink and its
ring. If the feeder was blocked in `GetBuffer`, `ReleaseBuffer`, a driver call
or a slow disk operation, it continues to dereference `sink`, `sink->render`,
`sink->client` and `s->ring` after they have been released/freed.

The feeder also has no error exit. A device invalidation
(`AUDCLNT_E_DEVICE_INVALIDATED`) is ignored and the loop keeps polling forever.
There is no path to signal the failure back to the app.

**Impact:** use-after-free, crash on device removal or app shutdown.

**Fix direction:**
- On timeout, do not free the sink or release the client. Leak it (or park it
  in a retired list) until the thread confirms exit. A small leak is better
  than a UAF.
- Use a proper thread-exit handshake: a `done` event the feeder sets in all
  exits, and wait on both the event and the thread.
- Handle `AUDCLNT_E_DEVICE_INVALIDATED`/`AUDCLNT_E_RESOURCES_INVALIDATED` and
  either recreate the client or report a fatal sink error to `Stream`.

### C3. Elevated installer traverses user-controlled reparse points

**Files:** `src/setup_common.c:99-126`, `src/setup_common.c:283-408`

`Setup_Install` runs elevated and calls `Setup_EnsurePreferencesJunction(TRUE,
...)`. If `%APPDATA%\Apple Computer\Preferences` exists as a real directory,
the installer recursively copies it into the package LocalCache:

```c
CopyTree(link, target);                 /* src/setup_common.c:366 */
```

`CopyTree` uses `FindFirstFile`/`CopyFileEx` and recursively descends into every
directory it finds (`src/setup_common.c:116-118`). It does not reject reparse
points and does not track visited directories. A standard user can create:

- a junction inside their own Preferences directory that points to a sensitive
  directory readable by the elevated installer, which turns the elevated copy
  into an information-disclosure primitive, or
- a junction cycle, which makes the elevated installer recurse until the stack
  overflows or the process is killed.

The same function also ignores the `CopyTree` return value and then moves the
original directory to a backup and creates the junction. A partially failed
copy is reported as success, and the user's newer preferences can be
overwritten by older files.

**Impact:** privilege-boundary violation and/or data loss during install.

**Fix direction:**
- Do not recurse through reparse points. Use
  `FILE_FLAG_OPEN_REPARSE_POINT`/`GetFileAttributes` and either skip or reject
  any reparse point, or copy through a handle opened with
  `FILE_FLAG_OPEN_REPARSE_POINT` after validating the final path.
- Track visited directory identities (volume serial + file index) and cap the
  recursion depth.
- Check the result of `CopyTree` and abort before renaming the original
  directory if the copy failed.
- Do not run elevated file copies inside a user-writable tree at all. Prefer a
  non-elevated helper for the per-user junction, or create the junction from
  the bridge at user integrity (as it already does at startup).

---

## 4. High-severity findings

### H1. The shipped persistence helper is a diagnostic probe

**Files:** `build.ps1:88-89`, `src/prefs_probe.c:75-108`,
`src/prefs_probe.c:178-247`, `src/prefs_probe.c:270-299`

`build.ps1` builds `AMPrefsPersist.dll` from `src/prefs_probe.c`. That file is
not a persistence component with an optional diagnostic mode. It is the probe:

- It patches the IAT of every loaded module for `WriteFile`, `CreateFileW`
  and `DeleteFileW` (`src/prefs_probe.c:178-267`).
- It scans all modules for 30 seconds after load (`src/prefs_probe.c:294-297`).
- `Hook_WriteFile` calls `GetFinalPathNameByHandleW` on every write and, if the
  path contains `.plist` or `Preferences`, writes a copy of the buffer to a
  `PrefsDumps` directory (`src/prefs_probe.c:46-108`). If the DLL is loaded
  from a writable location, this exfiltrates library/preference data to a
  predictable user-writable directory.
- The hooks are not removed when the 30-second scan ends. Modules patched in
  that window keep the hook for the process lifetime, so the production
  process permanently pays the per-write cost.
- The special `.plist.Xa` handling writes the buffer to the final `.plist`
  path without `ReplaceFile`, without preserving attributes/ACLs and without
  any synchronization with the app's own rename. That can corrupt settings.

`Setup_EnsurePreferencesJunction` is the actual documented persistence fix.
The probe is redundant with it and introduces a privacy and performance risk.

**Fix direction:**
- Remove `AMPrefsPersist.dll` from the released product, or replace it with a
  small, purpose-built component that only handles the specific Apple write
  pattern and has no dump path.
- If the probe is kept for diagnostics, build it as a separate
  `AMPrefsProbe.dll` only, gated by an opt-in switch, with a bounded scan and
  hook removal.
- Do not ship code that copies `.plist` contents to disk.

### H2. Diagnostic logging and locks in real-time audio paths

**Files:** `src/app_hooks.c:906-954`, `src/app_hooks.c:213-239`,
`src/app_hooks.c:1075-1137`, `src/log.c:101-145`

`Hook_AudioQueueEnqueueBufferWithParameters` logs an INFO line for **every**
enqueue after the first 12:

```c
} else {
    LOGI("AudioQueueEnqueue: call=%ld tid=%lu queue=%p buf=%p bytes=%lu cap=%lu",
         ...);                      /* src/app_hooks.c:942-947 */
}
```

At typical 10-100 ms buffers this is 10-100 synchronous `WriteFile` calls per
second on the audio producer thread, forever, at the default `LogLevel=2`.
`Log_Write` calls `OutputDebugStringA` for levels <= 2 and then takes a
process-wide critical section for `WriteFile` (`src/log.c:134-144`). Both are
synchronous kernel calls on the audio thread. This can cause dropouts and it
grows the log without bound.

The converter path adds a second real-time problem:
`Hook_AudioConverterFillComplexBuffer` calls `NoteConverterCall`, which takes
an **exclusive** SRW lock and linearly scans 32 converters on every buffer
(`src/app_hooks.c:213-239`, `src/app_hooks.c:1086`). It also calls
`AudioConverterGetProperty` on every buffer to read the output format
(`src/app_hooks.c:1096-1099`). The convert/fill hooks do the same lock on their
paths (`src/app_hooks.c:1009`, `src/app_hooks.c:1025`).

`AsioSink_Stop` also logs "persistent stream kept running" on every stop, and
`Hook_GetCurrentPadding` logs every 500 calls; these are lower volume but still
in the audio path.

**Impact:** buffer underruns, crackles, UI stalls, unbounded log growth.

**Fix direction:**
- Log enqueue only for the first N calls, or rate-limit to one line per second.
  Move it to `LOGD`/`LOGT` and make it opt-in.
- Remove logging from the buffer-switch/render paths entirely. Use atomic
  counters and a separate low-frequency reporter.
- Replace `NoteConverterCall`'s lock with per-converter atomic counters, and
  cache the converter output format at creation/dispose instead of querying it
  per buffer.
- Add a log size cap and rotation; make `LogLevel=1` or `0` the shipped
  default for release, or at least document the cost.
- Never call `OutputDebugStringA` from an audio callback.

### H3. Capture sink failure is reported as success and produces silence

**Files:** `src/hooks.c:586-595`, `src/hooks.c:615-626`,
`src/stream.c:1032-1081`, `src/stream.c:1119-1209`

Both capture branches call `Stream_BeginCapture`, then
`Stream_EnsureCaptureSink`, log a warning on failure, and still return `S_OK`:

```c
if (!Stream_EnsureCaptureSink(s)) {
    LOGW("bridge: capture ASIO pre-open failed");
}
...
return S_OK;                            /* src/hooks.c:619-625 */
```

`Stream_BeginCapture` sets `s->fake = TRUE` and `s->capture = TRUE` but leaves
`s->sink = NULL` (`src/stream.c:912-919`). The app's `IAudioClient::Initialize`
returns success, `Start` returns success, and the app renders into a fake stream
with no consumer. `Stream_WriteCapture` tries to open a sink asynchronously on
each write (`src/stream.c:1122-1124`), but if that keeps failing the user hears
silence with no visible error.

The WASAPI capture branch has the same pattern
(`src/hooks.c:586-595`). It logs "WASAPI capture stream active" even when the
sink failed.

**Fix direction:**
- Treat the sink as part of initialization: if `s->sink == NULL` or
  `sink->Start` cannot be reached, call `Stream_EndFake` and fall through to
  `Stream_BeginFake` / the normal path. Do not return success for a capture
  stream that cannot play.
- Surface a user-visible error (setup UI or a documented diagnostic) when a
  selected backend cannot open. Silent fallback defeats the new device
  selection feature.

### H4. Runtime capture switch can leave the client unusable

**Files:** `src/hooks.c:278-334`, `src/hooks.c:821-856`,
`src/stream.c:794-868`

`Hooks_SwitchToCapture` is called from the converter hook and from
`AudioQueueStart`. It does:

```c
Stream_EndFake(s);
BOOL ok = FALSE;
if (Stream_BeginCapture(s, &app_fmt, &capture_fmt)) {
    ...
    if (!Stream_EnsureCaptureSink(s)) {
        LOGW(...);
    } else {
        ok = s->sink != NULL;
    }
}
Stream_Release(s);
return ok;                              /* src/hooks.c:321-333 */
```

If `Stream_BeginCapture` fails, the stream has already been torn down by
`Stream_EndFake` and is left with `fake = FALSE` and no sink. The app's
`IAudioClient` was initialized through the hook (the real `Initialize` was
never called), so a later `Hook_Start` forwards to the real `Start` and fails.
There is no fallback to `Stream_BeginFake`, unlike the initial
`BeginBridge` path.

The same partial state occurs if `Stream_ResumeCapture` fails and the
subsequent `BeginCapture` fails. The stream is then neither fake nor real.

**Fix direction:**
- Make the switch transactional: build the capture stream into a temporary
  state, and only replace the existing fake stream if the sink opens. On
  failure, restore the previous fake stream.
- If `BeginCapture` fails, call `Stream_BeginFake` with the previous format
  before returning.
- Do not call `Stream_EndFake` until the replacement is ready.

### H5. Capture clock starts when the sink opens, not when the app renders

**Files:** `src/stream.c:759-787`, `src/stream.c:1181-1199`,
`src/sink_wasapi.c:209-220`, `src/asio_host.c:761-885`

The code comments explain the problem and then only fix one half of it:

> The virtual endpoint clock starts at the first app render after the capture
> switch, not when the physical sink happens to open.

`Render_ReleaseBuffer` sets `app_clock_start` on the first app render, but
`Stream_GetAppFramesPlayed` returns the sink's played frames whenever a sink
exists:

```c
LONG64 played = s->sink && s->sink->GetPlayed
                    ? s->sink->GetPlayed(s->sink)
                    : ...;
if (!s->capture) return played;
...
if (!s->sink && app_clock_start != 0 ...) { /* QPC estimate only */ }
```

For ASIO, `frames_played` is incremented by the persistent driver callback from
the moment `SetRing` attaches the consumer, even before the app submits a
sample (`src/asio_host.c:875-878`). For WASAPI, `IAudioClock::GetPosition` is
the hardware clock since the exclusive client started. In both cases the
virtual clock can be far ahead of `app_submitted` at the first render, so
`pending` becomes negative and `Render_GetBuffer` stops pacing. The app then
renders as fast as it can into the large capture ring.

`Stream_ResumeCapture` resets `frames_played = 0`, but the WASAPI hardware
clock is not rebased, so a resume reuses a clock that is already minutes ahead.

**Fix direction:**
- Introduce an explicit clock base: record the sink's played value at the
  first app render and subtract it from all subsequent positions, for both
  ASIO and WASAPI.
- Alternatively, do not attach the consumer (or start counting frames) until
  the first app buffer is released.
- Rebase/reset the WASAPI clock baseline on `ResumeCapture`, or recreate the
  sink.
- Add an assertion/log when `submitted - played` is negative by more than one
  period; that is a sign the clock is wrong.

### H6. About 128 MiB allocated per capture stream

**Files:** `src/stream.c:896-904`

```c
uint32_t cap = 1u << 23;              /* 8,388,608 frames */
Ring_Init(&s->ring, cap, capture_fmt->frame_bytes);
s->staging = calloc(s->ring.cap_frames, app_fmt->frame_bytes);
```

At 2 channels of float32, this is 64 MiB for the ring plus 64 MiB for staging,
per capture stream. At 44.1 kHz the ring holds about 190 seconds of audio; at
192 kHz about 43 seconds. The decoder/tap writes blocks of a few thousand
frames, and the app's render client requests at most `AMB_APP_BUFFER_FRAMES`
(4096) frames, so the staging buffer never needs 8 million frames.

**Impact:** a background audio process consumes 128 MiB per stream. On systems
with several audio clients or memory pressure this is unacceptable, and it
masks producer/consumer pacing bugs by absorbing huge bursts.

**Fix direction:**
- Size staging to the maximum app request, e.g. 4096 or 8192 frames.
- Size the ring to a bounded latency target (for example 100-500 ms) and make
  overflow an explicit, counted, recovered event rather than a hidden
  multi-minute buffer.
- Replace `AMB_APP_BUFFER_FRAMES` with a documented latency policy.

### H7. Stale System32 hard link can block reinstall

**Files:** `src/verifier_install.c:444-473`,
`src/verifier_install.c:720-796`

`Verifier_Uninstall` tries to delete the System32 hard link while the shim may
still be loaded:

```c
if (HashFile(link, actual, 65) && _wcsicmp(actual, expectedHash) == 0) {
    DeleteFileW(link);                  /* return value ignored */
}
```

If Apple Music is running, the image section is mapped and `DeleteFileW` fails.
The target shim is then scheduled for deletion at reboot:

```c
if (!DeleteFileW(target)) {
    MoveFileExW(target, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
}
```

After reboot the target path is gone but `System32\AMVerifierShim.dll` remains
a hard link to the old file data. On reinstall, `EnsureSystemLink` sees an
existing link, `SameFile(link, target)` is false, the old `System32Path` value
was deleted with the machine key, so it refuses:

```c
SetMessage(message, count, L"Refusing to overwrite an unrelated System32 file");
```

**Impact:** the product cannot be reinstalled without manual deletion of a file
in System32. The UI reports a generic failure.

**Fix direction:**
- Store the System32 path outside the key that is deleted, or delete the key
  only after confirming link cleanup.
- On install, if the existing link is a hard link whose target hash matches the
  packaged shim, delete/replace it even if the registry state is missing.
- On uninstall, if the link cannot be deleted, schedule the link itself for
  deletion at reboot and keep enough state to recover on reinstall.
- Warn the user to close Apple Music before uninstall and retry if the link is
  locked.

### H8. `Device` always overrides `Mode`; monitor/off is broken

**Files:** `src/config.c:106-145`, `src/config.c:168-198`

The load order is:

1. Read `Mode` from INI.
2. Read `Mode` from HKCU and apply it.
3. Read `Device` from HKCU and, if present, force `g_cfg.mode` to ASIO or
   exclusive.

```c
if (g_registry_mode_valid) g_cfg.mode = g_registry_mode;
...
if (ReadRegistryDevice(device, 512)) {
    if (!_wcsnicmp(device, L"wasapi:", 7)) {
        g_cfg.mode = AMB_MODE_EXCLUSIVE;      /* src/config.c:137 */
    } else if (!_wcsnicmp(device, L"asio:", 5)) {
        g_cfg.mode = AMB_MODE_ASIO;           /* src/config.c:141 */
    }
}
```

The setup always writes a `Device` value. Therefore, after install,
`Mode=monitor` and `Mode=off` in the registry or INI are silently ignored at
startup. The README specifically advertises these modes for manual
troubleshooting.

`Config_ReloadIfChanged` behaves differently: if the registry `Mode` changes at
runtime, it applies the new mode and does not re-apply `Device`. So the same
registry value has different effects at startup and at runtime.

**Impact:** the documented troubleshooting modes do not work; a user cannot
force monitor/off without deleting `Device` by hand.

**Fix direction:**
- Define precedence explicitly. Recommended: an explicit `monitor`/`off` mode
  always wins; `auto` lets `Device` choose the backend; `asio`/`wasapi` select
  the backend while `Device` selects the endpoint.
- Apply the same precedence in `Config_Load` and `Config_ReloadIfChanged`.
- Add a unit test or a table-driven decision function for this.

### H9. Selected WASAPI device is not negotiated at its own format

**Files:** `src/sink_wasapi.c:295-383`, `src/sink_wasapi.c:341-370`,
`src/hooks.c:710-725`

`WasapiSink_Open` receives `fmt` from the app's `Initialize` call. That format
is the default endpoint's mix format (or whatever the app chose), not the
selected endpoint's mix format. It then tests only candidates at that rate and
channel count:

```c
Wasapi_PickExclusive(sink->client, &sink->fns, fmt, &chosen);
```

`Wasapi_PickExclusive` builds candidates from `mix->rate` and `mix->channels`
(`src/sink_wasapi.c:53-85`). It never calls `GetMixFormat` on the dedicated
client for the selected endpoint. If the selected USB DAC only supports 44.1
kHz while Apple is rendering at 48 kHz, exclusive initialization fails.

The failure then silently falls back:

- If the dedicated client activation fails, `sink->client = stream->client`
  (the app's default endpoint) and the selected device is ignored
  (`src/sink_wasapi.c:355-360`).
- If exclusive initialization fails, `BeginBridge` returns failure and
  `Hook_Initialize` forwards to the original shared path
  (`src/hooks.c:800-805`).

The user selected a device and a backend, but gets the default endpoint or
shared mode with only a log line.

**Impact:** the headline 0.7.0 feature works only when the selected device
supports the app's current format exactly. Many real devices will not.

**Fix direction:**
- Query the selected endpoint's mix format and supported exclusive formats.
- Present a coherent format to the app (fake `GetMixFormat` / `IsFormatSupported`
  for the selected device), or convert without resampling.
- If the selected device cannot be opened, fail the initialization with a
  user-visible error instead of silently using another device.
- Add a format negotiation matrix (rate x sample type x channels) and test it
  with at least one non-default endpoint.

### H10. ASIO driver is never closed and prewarms continuously

**Files:** `src/sink_asio.c:64-112`, `src/sink_asio.c:150-189`,
`src/stream.c:724-739`, `src/bridge.c:79-94`, `src/asio_host.c:663-675`

`AsioSink_Open` always sets `sink->persistent = TRUE`; it is never false.
`AsioSink_Stop` therefore only silences once and returns, and `AsioSink_Close`
only detaches the consumer. `Stream_EndFake` calls `AsioHost_CloseIfIdle`, but
`CloseIfIdleTask` returns immediately when `have_buffers` is true. The driver
buffers are never disposed and the driver object is never released.

The bridge also prewarms the driver at startup (`src/bridge.c:84-93`), which
calls `start` and keeps the driver running with no consumer. The callback fires
continuously and zeroes the output. From the moment Apple Music opens until it
exits, the audio device is held by the ASIO driver, even when nothing is
playing.

**Impact:** permanent CPU wakeups and device ownership; other applications
cannot open the ASIO device while Apple Music is merely open. README warns
about WASAPI exclusive holding the device, but ASIO has the same behavior and
worse (it starts before playback).

**Fix direction:**
- Make persistence configurable and default to false for idle periods.
- Add an idle timer: after N seconds without a started stream, stop the driver
  and dispose buffers; reopen lazily on the next start.
- If persistence is kept, document that the device is held for the whole
  session, and do not prewarm until the first stream is about to start.

### H11. ASIO rate change and reset request are ignored

**Files:** `src/asio_host.c:887-917`, `src/asio_host.c:187-211`,
`src/asio_host.c:330-423`

`Asio_SampleRateChanged` sets `g_asio.rate_changed = 1` but nothing reads that
field. The code logs a warning and continues. `SetExactSampleRate` returns
early when `g_asio.rate == rate`, so a driver that has changed rate externally
is never corrected. `OpenStreamTask` can also reuse the stream because
`fabs(g_asio.rate - a->rate) < 0.5` compares against the stale cached rate.

`Asio_Message(kAsioResetRequest)` returns 1 but does not stop or rebuild the
stream. A driver reset/resync request is acknowledged and ignored.

**Impact:** pitch/speed error after a driver rate change, or silent failure
after a device reset. This is a common ASIO failure mode when another
application or the driver control panel changes the clock.

**Fix direction:**
- On `sampleRateDidChange`, update `g_asio.rate` and mark the stream invalid.
  Stop and dispose buffers, then reopen at the new rate, or fall back to WASAPI.
- Handle `kAsioResetRequest`/`kAsioResyncRequest` by stopping the callback and
  requesting a rebuild from the control thread.
- Do not reuse buffers based only on the cached rate; query the driver's
  current rate before reuse.

### H12. Capture heuristics are fragile and one is outright broken

**Files:** `src/app_hooks.c:253-274`, `src/app_hooks.c:453-483`,
`src/app_hooks.c:472-473`, `src/app_hooks.c:878-880`,
`src/hooks.c:298-304`

Several separate issues combine here:

1. **`fabs` is used without `<math.h>`.** `src/app_hooks.c` includes
   `common.h`, `log.h`, `app_hooks.h`, `format.h`, `hooks.h` and `tlhelp32.h`,
   but not `<math.h>`. A `/W4` compile reports:
   `warning C4013: 'fabs' undefined; assuming extern returning int`
   (`src/app_hooks.c:472`). The heuristic in `UpdateCaptureUnit` is therefore
   meaningless: the return value is read as an integer, not a double. This can
   select the wrong AudioUnit as the capture source.

2. **The 15 percent tolerance cannot distinguish common rates.** The check is
   `error > source_rate * 0.15`, but 44.1 versus 48 kHz is 8.8 percent and
   88.2 versus 96 kHz is also 8.8 percent. A resampling unit can be accepted as
   the "source" unit. Use a tolerance of about 1 percent, or compare against
   the known rate set.

3. **`g_qlac_rate` is never cleared for non-qlac tracks.**
   `Hook_AudioQueueNewOutput` resets `g_source_rate` but only sets
   `g_qlac_rate` for qlac (`src/app_hooks.c:876-880`). `AppHooks_GetSourceRate`
   returns `g_qlac_rate` first, so a non-qlac track after a qlac track can
   inherit the previous qlac rate. Clear `g_qlac_rate` when the new format is
   not qlac.

4. **`SetSourceRate` only lowers the rate.** It accepts a new value only if
   `old == 0 || value < old` (`src/app_hooks.c:257-260`). An unrelated 44.1 kHz
   converter created before a 96 kHz source converter makes 44.1 win. Reset per
   queue helps, but the ordering is still a guess.

5. **The capture format is forced to 2 channels, float32, at the source rate.**
   `Hooks_SwitchToCapture` parses the tap format and then throws it away:
   `Format_Make(&capture_fmt, capture_rate, 2, AMB_SAMPLE_F32, 32)`
   (`src/hooks.c:304`). If the AudioQueue tap or the selected AudioUnit does
   not deliver exactly 2-channel float32 at that rate, the bridge mislabels the
   data. It can play at the wrong pitch or interpret integer samples as float.
   The tap callback also assumes 8 bytes/frame for interleaved or 4 bytes/
   channel for planar without validating the processing format
   (`src/hooks.c:161-188`).

**Impact:** source-rate following can be wrong, noisy, or silent depending on
the track and Apple build. This mode is opt-in, but it is advertised.

**Fix direction:**
- Include `<math.h>` and use `fabs`/`fabsf` correctly.
- Use a strict rate tolerance or exact match against a supported-rate table.
  Reject ambiguous units instead of picking the closest.
- Clear all per-track state (`g_qlac_rate`, codec, capture format, unit) when a
  new AudioQueue is created.
- Validate the actual capture format (channels, bits, interleaving) against
  the buffer before writing to the ring. If it does not match, disable capture
  rather than mislabel.
- Prefer the tap's reported processing format over a guessed source rate.

### H13. Over-the-shoulder elevation writes settings for the wrong user

**Files:** `src/setup.c:493-505`, `src/setup_common.c:462-492`,
`src/setup_common.c:283-408`, `src/setup_common.c:642-684`

The setup always relaunches itself with `runas` if not elevated. It then writes
`HKCU\Software\AppleMusicASIO\Mode` and `Device` using the elevated process
token (`src/setup_common.c:462-492`), and creates the preferences junction
under the elevated process's `%APPDATA%` (`src/setup_common.c:286-308`).

If a standard user starts the setup and enters an administrator's credentials,
the UAC process runs as that administrator, with that administrator's HKCU and
`%APPDATA%`. The bridge later runs as the standard user and reads the standard
user's HKCU; it finds no selected device and falls back to `auto`. The junction
is also created in the administrator's profile, not the standard user's.

The uninstall path has the same problem: it deletes the administrator's HKCU
key and removes the junction from the administrator's profile.

**Impact:** device selection and the settings-persistence fix silently do not
apply for standard users who use over-the-shoulder elevation. This is a common
home/SMB scenario.

**Fix direction:**
- Split the installer into an elevated machine-wide part and a non-elevated
  per-user helper. Use `CreateProcessWithTokenW`/`ShellExecute` from the
  original user, or write to the target user's hive
  (`HKEY_USERS\<SID>\Software\AppleMusicASIO`) and profile explicitly.
- Detect `TokenElevationType == TokenElevationTypeFull` versus a different
  token user, and warn/fail if the interactive user and the elevated user
  differ.
- For the junction, resolve the interactive user's profile path, not
  `%APPDATA%` of the elevated process.

---

## 5. Medium-severity findings

### M1. `IAudioClient::Stop`/`Reset` do not fully gate the stream

**Files:** `src/hooks.c:933-979`, `src/stream.c:704-722`

For the capture path, `Hook_Stop` sets `started = FALSE`, clears
`app_submitted` and `app_clock_start`, but does not set `s->suspended`. For
ASIO, `s->suspended` is the callback gate (`src/sink_asio.c:127`); the persistent
callback therefore keeps reading the ring after `Stop`. The ring is not
cleared, so a short tail can play. `Hook_Reset` for capture also does not clear
the ring.

For the normal path, `Hook_Stop` calls `sink->Stop`, but `AsioSink_Stop` only
silences once and the callback gate stays false. The ring is not cleared until
`Reset`, so `Stop` followed by `Start` can replay the old tail.

`Hook_StopCapture` from `AudioQueueStop` does call `Stream_SuspendCapture`, so
the Apple queue path is mostly covered. Direct `IAudioClient::Stop` is not.

**Fix direction:** In `Hook_Stop`, set `s->suspended = TRUE`, clear the ring for
capture, and reset the clock. In `Hook_Reset`, clear the capture ring as well.
If the ASIO driver is persistent, rely on the gate rather than one-shot memset.

### M2. Missing audio services and `IAudioClock2`

**Files:** `src/hooks.c:1002-1045`, `src/stream.c:160-254`

The fake client supports `IAudioRenderClient`, `IAudioClock`,
`ISimpleAudioVolume`, `IAudioStreamVolume`, `IAudioSessionControl` and
`IAudioSessionControl2`. It does not support `IAudioClock2` (device position),
`IAudioSessionManager`, `IAudioEffectsManager` or other services. `GetService`
returns `E_NOINTERFACE` for anything else (`src/hooks.c:1041-1042`).

`IAudioClock2::GetDevicePosition` is commonly used for sample-accurate sync.
An app that QIs for it will fall back or fail. The fake session never fires
session events, so the app cannot observe device removal or session changes
through the API it was given.

**Fix direction:** Implement `IAudioClock2` with a device position derived from
the sink clock, and decide which session services to stub explicitly. Log
unsupported service IIDs at WARN once per IID, not per call.

### M3. ASIO driver compatibility is narrower than advertised

**Files:** `src/asio_host.c:140-185`, `src/asio_host.c:574-615`,
`src/setup.c:185-217`

- `IASIO_CALL(asio, init, NULL)` passes a null system reference. Many drivers
  expect a valid window handle or at least a host message loop.
- The control thread calls `CoInitializeEx(COINIT_APARTMENTTHREADED)` but never
  pumps messages. Drivers that create a hidden window or require a message
  loop during `init`/`createBuffers` can hang.
- The setup lists every registry key under `HKLM\SOFTWARE\ASIO` without
  instantiating the driver or checking its bitness. A 32-bit-only ASIO driver
  is listed but cannot load in the 64-bit agent; a broken CLSID is listed and
  fails later.
- `CtlCall` waits with `INFINITE` (`src/asio_host.c:617-633`). A hung driver
  freezes the app's audio initialization with no timeout.
- `ChooseBufferSize` applies granularity as `lo + ((b - lo) / gran) * gran`
  (`src/asio_host.c:213-233`). The ASIO specification defines granularity as a
  multiple of the granularity value, not an offset from the minimum. This is a
  minor but real deviation.

**Fix direction:** Create a message-only window on the ASIO control thread and
pump its messages; call `init` with that HWND. Add a load/probe step in setup
that attempts to instantiate each driver in a 64-bit process. Add timeouts to
`CtlCall` and fail open. Fix the granularity formula to the spec.

### M4. Installer partial state and release integrity

**Files:** `src/setup_common.c:581-640`, `src/verifier_install.c:511-610`,
`release.ps1`

`Setup_Install` copies the shim and bridge, then calls `Verifier_Install`, then
copies bridge files again with `ReplaceFileIfNeeded`. If a later step fails,
the shim may already have been replaced with a new compile-time bridge hash
while the bridge on disk is still the old file. On the next launch the shim
logs a hash mismatch and does not load the bridge. There is no rollback.

`release.ps1` does not verify that the packaged shim's embedded hash matches
the packaged `AMAudioBridge.dll`. If two files from different builds are
mixed, the install "succeeds" and the bridge never loads.

**Fix direction:**
- Stage the entire install in a temporary directory, verify hashes there, then
  swap atomically or with a rollback journal.
- Add a `--verify-release` step to `release.ps1` that parses the hash from the
  shim or, more simply, runs a small tool that checks
  `AMAudioBridge.dll` against the hash compiled into `AMVerifierShim.dll`.
- Write an install state marker only after all files are in place.

### M5. Configuration options that do nothing or only affect prewarm

**Files:** `src/config.h`, `src/config.c:117-131`, `src/bridge.c:84-93`,
`src/sink_asio.c:64-72`, `src/asio_host.c:663-675`

| Option | Actual behavior |
|--------|-----------------|
| `[Bridge] StrictBitPerfect` | Read and logged, never enforced |
| `[ASIO] Channels` | Only used for prewarm; playback uses the app format channels |
| `[ASIO] SampleRate` | Only used for prewarm; playback uses the app/endpoint rate |
| `[ASIO] BufferSize` | Used for the stream, also prewarm |
| `[Bridge] Mode=auto` | Overridden by `Device` after install (H8) |
| `[Bridge] Mode=monitor/off` | Overridden by `Device` (H8) |
| `AmbConfig.device_poll_ms` | Never read |

The INI comments do not say that `Channels` and `SampleRate` are prewarm-only.
`StrictBitPerfect` has a name that implies behavior that does not exist.

**Fix direction:** Either implement these options (especially `StrictBitPerfect`
as a refusal to convert, and `SampleRate` as a forced ASIO rate) or remove them
from the config and README. A config option that silently does nothing is worse
than no option.

### M6. Diagnostics can hurt the product

**Files:** `src/log.c:25-68`, `src/log.c:101-145`, `src/app_hooks.c:942-947`

- The log file grows without any size limit or rotation. `LogLevel=2` is the
  default and includes per-enqueue lines (H2), so the log can reach hundreds of
  megabytes in a long session.
- `Log_Write` uses narrow `vsnprintf` with `%ls` for wide paths and driver
  descriptions. Under the default C locale, non-ASCII user names and device
  names can be dropped or mangled. A log line with a non-ASCII path may be
  missing entirely.
- `ShimLog` writes wide characters (UTF-16LE) to a file named `.log`, while the
  bridge log is ANSI/UTF-8-like bytes. A user reading the two logs in the same
  editor sees inconsistent encodings.
- The log path is derived from the module directory. If `GetModuleFileNameW`
  fails or hits `MAX_PATH`, `Log_Dir()` remains `"."` and both the log and the
  INI are read from the current working directory, which may be attacker
  controlled for a manually launched process.

**Fix direction:** Add size-based rotation and a hard cap. Use a UTF-8 logging
path (`WideCharToMultiByte(CP_UTF8, ...)`) or wide log files consistently. Fail
closed to LocalAppData if the module path cannot be resolved. Keep
`LogLevel=1` or `0` as the release default.

### M7. The bridge hash does not cover the persistence DLL

**Files:** `src/verifier_shim.c:195-229`, `src/bridge.c:30-42`,
`build.ps1:69-73`

The shim verifies only `AMAudioBridge.dll`. The bridge then loads
`AMPrefsPersist.dll` from its own directory with no hash or signature check
(`src/bridge.c:30-42`). The directory ACL is the only protection. If the ACL is
weakened, or if a future installer writes the file before applying the ACL, a
planted DLL is loaded into the agent at every start.

**Fix direction:** Extend the compile-time verification to every DLL the bridge
loads, or remove the persistence DLL (H1). At minimum, apply the ACL before
copying files and verify the persist DLL hash in the shim or bridge.

### M8. Apple-specific ABI assumptions have no version gate

**Files:** `src/app_hooks.c:11-83`, `src/app_hooks.c:314-365`,
`src/hooks.c:680-708`, `src/verifier_shim.c:48`

The code hard-codes:

- `AudioStreamBasicDescription`, `AudioQueueBuffer`, `AudioBufferList` layouts.
- FourCC values `lpcm`, `qlac`, `qaac`.
- Format flag bit `0x20` for non-interleaved.
- Property IDs `8`, `23`, `0x61636f64`.
- Package family `AppleInc.AppleMusicWin_nzyj5cx40ttqa`.
- The Application Verifier private descriptor layout.
- The assumption that the AudioQueue tap or selected AudioUnit delivers
  2-channel float32 at the source rate.

There is no check of the Apple Music version, the CoreAudioToolbox file version,
the export set, or the tap processing format. If Apple changes one of these,
the code either silently disables capture, mislabels audio, or crashes.

**Fix direction:** Add a compatibility module that records the expected Apple
version/module hashes and refuses to enable risky hooks when they do not match.
Validate every structure/format at runtime before use. Log a single explicit
"unsupported Apple build" warning and fall back to shared mode. This is more
honest than a best-effort guess.

---

## 6. Shortcut patterns and technical debt

This section collects the "it works on the test machine" patterns that are not
always separate bugs but are the main source of long-term risk.

### 6.1 Brute-force IAT patching plus MinHook

**Files:** `src/app_hooks.c:1196-1314`, `src/app_hooks.c:1288-1303`,
`src/app_hooks.c:1390-1394`

The code uses two hooking mechanisms for overlapping functions:

- MinHook inline hooks for `AudioConverterNew`, `AudioConverterNewSpecific`,
  `AudioConverterConvertBuffer`, `AudioConverterFillBuffer`,
  `AudioConverterFillComplexBuffer`, `AudioConverterDispose`,
  `AudioQueueEnqueueBufferWithParameters` and `AudioUnitSetProperty`.
- A hand-written PE import-table walker for `AudioQueueNewOutput`,
  `AudioQueueStart`, `AudioQueueStop` and the converter functions.

This is redundant and hard to reason about. The IAT scan runs every 100 ms for
30 seconds across every loaded module, marks a module as seen before it is
patched, and never scans again. A module loaded after 30 seconds is invisible;
a module that was still initializing when it was marked can be permanently
unpatched. The `__try/__except` around the walker hides failures instead of
reporting them.

**Debt:** two hook implementations, a 30-second CPU/battery cost at every app
start, no late-module coverage, no version/export gate, and no way to unhook.

**Direction:** Use one mechanism. Prefer a targeted inline hook with a clear
success/failure report, or use IAT patching only for modules that are known to
be the audio host. Re-scan on module load with `LdrRegisterDllNotification`
instead of a fixed 30-second loop. Record and expose hook status.

### 6.2 Unknown / stale Apple state carried across tracks

**Files:** `src/app_hooks.c:870-903`, `src/app_hooks.c:269-274`,
`src/app_hooks.c:297-312`

`g_qlac_rate`, `g_capture_format`, `g_unit_format_set`, `g_capture_unit`,
`g_capture_entries`, `g_tap_ctxs` and `g_normal_queue` form a large amount of
global state with inconsistent reset points. Some are reset per queue, some
only at startup, some never. The result is order-dependent behavior: the first
track after a qlac track can use the wrong rate, a stale AudioUnit format can
survive a track change, and a failed tap can leave the alternative capture
paths disabled.

**Direction:** Encapsulate all per-track state in a `TrackCapture` object with
an explicit `ResetForNewQueue` function. Make the reset a single operation and
assert that every field is initialized.

### 6.3 Fail-open is applied in some places but not others

The normal path falls back to the original shared stream. The capture path does
not (H3/H4). The selected device path silently falls back to the default device
or shared mode (H9). ASIO driver failure falls back to WASAPI exclusive and
then to shared. There is no consistent "what the user asked for vs. what
actually happened" state.

**Direction:** Define a single `BridgeResult` enum:
`bridged-asio`, `bridged-wasapi-exclusive`, `shared-fallback`,
`capture-failed`, `capture-active`. Expose it in the log and, where practical,
in the setup UI. A user who selected ASIO should not receive shared mode without
a visible message.

### 6.4 Magic numbers instead of a latency policy

**Files:** `src/stream.c:11-13`, `src/stream.c:833-835`,
`src/stream.c:896-904`, `src/stream.c:1181-1188`

`AMB_CAPTURE_SILENCE`, `AMB_CAPTURE_THROTTLE`, `AMB_APP_BUFFER_FRAMES = 4096`,
`cap = 1u << 23`, `prefill = 1024`, `cap = period * 4` and `cap = period * 2`
are undocumented. Several are experimental leftovers. The capture ring size and
staging size are not derived from any user-visible latency or memory policy.

**Direction:** Define a small `StreamPolicy` with `target_latency_ms`,
`max_latency_ms`, `staging_frames`, `ring_frames` and `prefill_frames`, derive
them from the format and sink period, and document the trade-off. Remove the
compile-time debug switches from the production build.

### 6.5 Dead configuration, dead code and duplicated GUIDs

**Files:** `src/hooks.c:680-708`, `src/stream.h:38-39`,
`src/stream.h:88`, `src/format.h:27,30`, `src/config.h:15`,
`src/config.c:118`, `src/guids.c`

Confirmed unused or dead:

- `IsFloatFormat` and `IsSupportedSourceRate` in `hooks.c` are never called.
- `Stream.plan_fmt` / `Stream.have_plan` are never set; the branch in
  `Hook_IsFormatSupported` that uses them is dead.
- `Stream_GetStats` is never called.
- `Format_Copy` and `Format_KindName` are never called.
- `AmbConfig.strict_bitperfect` is only logged.
- `AmbConfig.device_poll_ms` is never read.
- `AsioState.rate_changed` is written but never read.
- `AsioSink`'s non-persistent Stop/Close branches are unreachable because
  `persistent` is always true.
- `AsioHost_Probe` and `AsioHost_Close` are unused by the shipped path.
- `bridge.c` still exports `DllGetClassObject`/`DllCanUnloadNow` and has a
  COM forwarder, although the current architecture explicitly has no COM
  hijack. This is legacy and confusing.
- `src/injector.c`, `src/early_proxy.c`, `tools/*` and several legacy
  PowerShell scripts are not part of the current build but remain in the
  repository. Some implement remote-thread injection and COM hijacking that
  the README says are not part of the product. `src/probe.c`,
  `src/coreaudio_probe.c` and `src/asiotool.c` are built as diagnostic tools
  but are not packaged in the release.
- `guids.c` defines GUIDs that are normally supplied by `uuid.lib`, instead of
  using `DEFINE_GUID`/`INITGUID`. This works but is easy to get wrong and
  duplicates SDK values.

**Direction:** Delete or move legacy experiments to a clearly marked `research`
folder, remove dead branches, and compile with `/W4 /WX` so unused locals and
implicit declarations cannot accumulate.

### 6.6 Installer and repository lifecycle

**Files:** `src/setup_common.c:581-684`, `.gitignore`, `release/`,
`bridge.exp`, `bridge.lib`

- `Setup_Uninstall` removes the machine-wide verifier and some bridge files but
  intentionally leaves `AMAudioBridgeSetup.exe`, `README.md`, `LICENSE` and the
  public desktop shortcut. It then reports "Uninstalled". The result is
  confusing and not a real uninstall.
- The repository tracks binary release folders and zips for 0.2.0 through
  0.6.1, plus `bridge.exp` and `bridge.lib` at the root. These are generated
  artifacts and belong in a release service, not in source control.
- The root also contains `AMAudioBridgePreferences.log`, `*.obj` files,
  `Apple Music ASIO.cmd`, `watch-bridge.ps1`, `early-inject*.ps1`,
  `install-autostart.ps1` and `fix-preferences-junction.ps1`. Several of these
  implement the old injection/COM-hijack workflow that the current security
  model explicitly avoids. A user who runs them can create a second
  code-loading path and weaken the model.
- `AppleMusicASIO-RE` is about 1.8 GB of reverse-engineering databases and
  dumps. It is ignored by git, but it is still a large and legally sensitive
  workspace artifact.
- The GPL-3.0-or-later project has no copyright/license header in source
  files and no `NOTICE`; the `LICENSE` file is the GPLv3 text, not a statement
  of "or later".

**Direction:** Stop tracking release binaries. Move research/legacy scripts to
a clearly labelled archive with a warning, or delete them. Add source headers
or a `NOTICE`. Add a `release/` entry to `.gitignore` (except a small checksum
manifest if desired).

---

## 7. Compatibility findings

### 7.1 Windows and process model

- x64 only. The bridge is compiled `/MT` for x64 and injects into an x64 agent.
  There is no ARM64 story. That is acceptable if documented, but the README
  only says "Windows 11 x64".
- Application Verifier's verifier-provider interface is undocumented. The code
  defines its own `RTL_VERIFIER_PROVIDER_DESCRIPTOR` with a `Length` of its own
  struct (`src/verifier_shim.c:32-46`, `src/verifier_shim.c:264-271`). A Windows
  update could change the required length or the callback semantics. There is
  no fallback if the descriptor is rejected.
- `StartPrestart` creates a thread inside `DllMain` under the loader lock
  (`src/verifier_shim.c:253-289`). This is a well-known unsafe pattern. On a
  slow or instrumented system, the new thread can run before the loader is
  ready and block or deadlock.
- The shim relies on a fixed `Sleep(100)` before checking the process name
  (`src/verifier_shim.c:241`). It is a race, not a synchronization point. If
  the agent initializes CoreAudio sooner or later than expected, the bridge may
  miss the first audio client.
- The shim's package-family constant is hard-coded
  (`src/verifier_shim.c:48`). If Apple changes the package identity, the shim
  silently skips. That is safe, but the user sees no bridge and no UI warning.

### 7.2 Apple Music and CoreAudio

- No version check for Apple Music, `CoreAudioToolbox.dll`, `AMPLibraryAgent.exe`
  or the package. The code assumes a specific export set and internal formats.
  The README says "test after each app update", but the product does not detect
  an unsupported build or explain the failure.
- The four-character codes `qlac`/`qaac` and the compressed-to-float converter
  heuristic are empirical. The capture path trusts them.
- The tap callback assumes `AudioBufferList` layout and 2-channel float32. It
  validates byte counts, not channel counts or sample format. A non-stereo or
  integer tap would be interpreted incorrectly.
- `AudioUnitSetProperty` wraps any input render callback on any AudioUnit, not
  just the main output unit. `SetUnitFormat` updates every bound tap's format
  from whichever unit set its stream format last. With more than one unit, the
  capture format can be wrong.
- The code suppresses all endpoint notifications in the agent
  (`src/hooks.c:517-548`). Apple therefore cannot react to device changes. If
  the default device is removed or changed while the app is running, the bridge
  may keep a stale endpoint and clock.
- The bridge tracks only one active stream and one capture stream. Multiple
  simultaneous `IAudioClient` streams (crossfade, preview, secondary audio)
  are not handled coherently.

### 7.3 ASIO

- 32-bit-only drivers are listed by setup but cannot load in the 64-bit agent.
- `init(NULL)` and no message pump break some drivers.
- Driver `reset`/`resync` and sample-rate change are ignored (H11).
- The ASIO driver object and buffers stay open for the process lifetime (H10).
- `CtlCall` has no timeout; a hung driver freezes initialization.
- The ASIO control thread never calls `CoUninitialize`; it never exits.
- Mixed sample types on output channels are rejected, which is correct, but
  the error is only logged.

### 7.4 WASAPI

- The selected endpoint is opened by ID, but the format negotiation uses the
  app's format, not the endpoint's mix format (H9).
- If the dedicated client cannot be created, the code silently uses the app's
  default endpoint client.
- Runtime device invalidation is ignored by the feeder.
- `Wasapi_PickExclusive` misses some candidates: packed 24-bit is only tried at
  44.1 kHz, and 32-bit PCM is not tried at 44.1 kHz. See
  `src/sink_wasapi.c:53-85`.
- `WasapiSink_Open` calls `WasapiSink_ClosePrevious`, which can stop the
  previous stream and wait up to 3 seconds on the app's initialization thread.
  A device transition can therefore stall `IAudioClient::Initialize`.

### 7.5 Installer and filesystem

- `CreateHardLinkW` requires System32 and the install directory to be on the
  same volume. If Program Files is redirected to another volume, installation
  fails with no fallback.
- The junction creation assumes `%APPDATA%` and the package LocalCache are on
  different volumes; on the same volume it returns "no junction needed". This
  is intentional, but the message is only logged.
- `CopyTree` follows reparse points (C3) and has no depth limit.
- Many paths are `MAX_PATH`-sized. Long user names or redirected profiles can
  truncate the log path, INI path, install path or device IDs.
- The setup UI uses `SetProcessDPIAware` and fixed pixel coordinates
  (`src/setup.c:380-435`, `src/setup.c:521-524`). On high-DPI or non-100 percent
  scaling, controls can be clipped or too small. There is no scrollbar or
  resize handling.
- `EnumerateOutputs` runs synchronously in `WM_CREATE` (`src/setup.c:410`). It
  probes every active endpoint with `IsFormatSupported(EXCLUSIVE)`, which can
  block the UI for seconds on a slow driver.
- `GetPrivateProfileStringW` is used for hot reload. Windows caches INI files;
  an external edit may not be visible until the profile cache is flushed.
  `Config_ReloadIfChanged` detects the timestamp but re-reads through the same
  cached API. This should be verified and, if necessary, replaced with a
  custom parser or a `WritePrivateProfileStringW(NULL, ...)` flush.
- The INI lives in Program Files and is ACL-protected. A standard user cannot
  edit `FollowSourceRate`, `LogLevel`, `VolumeControl` or the ASIO settings
  without elevation. The README does not mention this.

### 7.6 Internationalization

- `Log_Write` uses narrow `vsnprintf` with `%ls` (`src/log.c:110-116`). Runtime
  paths and driver names with non-ASCII characters can be dropped or
  misrepresented.
- `ShimLog` writes wide characters directly; the `.log` file is not UTF-8.
- The source and release text are ASCII, which is good for the build, but the
  runtime must still handle non-ASCII user and device names.

---

## 8. Additional correctness and quality issues

These are lower impact but should be cleaned up in the same pass.

1. **`Format_AllocCo` can return an invalid `WAVEFORMATEXTENSIBLE` for a PCM
   format.** It copies a zeroed/`WAVE_FORMAT_PCM` `wfx` and then sets
   `cbSize = 22` without setting `SubFormat` (`src/format.c:140-147`).
   `Hook_GetCurrentSharedModeEnginePeriod` returns that pointer to the app
   (`src/hooks.c:1114-1117`). Return an extensible format with a valid subtype,
   or return a plain `WAVEFORMATEX` with `cbSize = 0`.
2. **`GetCurrentSharedModeEnginePeriod` returns `S_OK` with `*format = NULL` on
   allocation failure.** Return `E_OUTOFMEMORY`.
3. **`StreamVolume_SetAllVolumes`/`GetAllVolumes` silently truncate at
   `AMB_MAX_CHANNELS`.** Return `E_INVALIDARG` if `count` does not match the
   channel count, or copy only the requested count with a clear contract.
4. **`IsFormatSupported` for a fake stream ignores `share`.** If the app probes
   exclusive mode, the hook can report success for a format the sink may not be
   able to open exclusively. The later failure is silent.
5. **`Hook_Initialize` ignores `share`, `flags` and loopback.** It treats any
   parseable format as a render stream. A loopback capture client would be
   hijacked and given a fake render client. Check
   `AUDCLNT_STREAMFLAGS_LOOPBACK` and `AUDCLNT_SHAREMODE_EXCLUSIVE` explicitly.
6. **`Hook_GetService` returns `E_NOINTERFACE` for unsupported services without
   a fallback.** Some apps require `IAudioClock2`; see M2.
7. **`Asio_BufferSwitch` assumes `app_bytes = frame_bytes / channels` and
   copies `app_bytes` bytes per sample.** If the app format is not float32 and
   the sink is created only when the format matches, this is usually fine, but
   it is not validated. Add explicit format checks.
8. **`Asio_BufferSwitch` increments `frames_played` for every callback once a
   consumer is attached, even before the app has submitted its first buffer.**
   This is the ASIO half of H5; the app clock should not advance until the
   first render.
9. **`Asio_BufferSwitch` uses `memset` on driver buffers from the control
   thread.** `ZeroAsioOutputs` is called from `SilenceTask`, `StopTask` and
   `CloseStreamTask`, not from the buffer-switch callback
   (`src/asio_host.c:477-519`). The ASIO model expects buffer memory to be
   touched only by the callback. Use the gate and let the callback zero the
   next buffer.
10. **`Stream_WriteCapture` counts `capture_frames` by the requested frames,
    not by the frames actually written** (`src/stream.c:1153`). The meter and
    logs overstate throughput on overflow.
11. **`CapturePcmBuffer` planar path does not check that the two buffers have
    the same size, and does not cap `frames` to the buffer size**
    (`src/app_hooks.c:612-635`). A malformed or unexpected converter output can
    cause an out-of-bounds read. `CaptureOutput` does this check; make them
    consistent.
12. **`Hooks_CaptureAudioUnit` uses a shared static scratch buffer** and does
    not validate channel count/sample format (`src/hooks.c:161-188`). It is not
    thread-safe if two capture callbacks run concurrently.
13. **`SourceInputCallback` uses shared static arrays without a lock**
    (`src/app_hooks.c:1042-1071`). This is logging-only but still a data race.
14. **`MaybeCreateProcessingTap` allocates a `TapCtx` per queue and never frees
    it.** The contexts are intentionally leaked so the active-tap selection can
    dereference them. That is a memory leak per track/queue. If the lifetime
    model is "never free", document it; otherwise use a generation/refcount.
15. **`MaybeCreateProcessingTap` sets `g_tap_active = 1` even if tap creation
    fails.** The caller also sets it before trying. That disables the
    converter/unit capture alternatives without a working tap.
16. **`Hook_AudioQueueNewOutput` sets `g_tap_active` before `g_queue_new`
    succeeds.** A failed queue creation leaves the alternative paths disabled.
17. **`Hook_AudioQueueStart` can miss the first tap because the tap context
    table is full or because the tap context is registered after the queue
    start.** Log and disable capture explicitly instead of silently dropping.
18. **`Hooks_Install` creates a COM object and initializes COM on the bridge
    thread only.** Later `CoCreateInstance` calls (for WASAPI sinks) can run on
    the app's audio thread or the CoreAudio callback thread. MMDevApi objects
    are usually free-threaded, but this is an undocumented assumption. Use a
    dedicated COM thread for bridge-owned COM objects, or initialize/verify the
    calling apartment.
19. **`Config_Load` uses a positional initializer for `g_cfg`**
    (`src/config.c:4-17`). Adding or reordering a field silently changes the
    defaults. Use designated initializers (C11) or a named assignment function.
20. **`Log_Init` leaves `g_log_dir` at `"."` if the module path cannot be
    resolved.** Config and logs then come from/go to the current directory.
21. **`LoadPersistHelper` uses `wcscat_s` without checking the result**
    (`src/bridge.c:30-42`). A path near `MAX_PATH` can produce a truncated DLL
    path.
22. **`setup.c` ignores `Setup_SetDevice`'s return value in `InstallBridge`**
    (`src/setup.c:351-357`). The UI can report "Installed" without a saved
    device.
23. **`CreateDesktopShortcut` and `WriteRegString(InstallDir)` results are
    ignored** (`src/setup_common.c:606`, `src/setup_common.c:629`). Low impact,
    but the status message is not truthful.
24. **`RefreshStatus` selects the first device when the saved device is not in
    the list.** Pressing Apply can silently switch the user to a different
    device. Show a "saved device unavailable" state instead.
25. **The installer logs "Uninstalled" while leaving the setup, README, LICENSE
    and public shortcut behind.** This is documented as intentional, but the
    message is misleading.

---

## 9. Build, test and repository observations

### 9.1 Build result

A clean build with the project script succeeded:

```text
powershell -ExecutionPolicy Bypass -File .\build.ps1 -OutputDir bin\x64\Release\review
ASCII clean; static runtime; built ...\bin\x64\Release\review
```

All targets built: bridge, probe, asio tool, CoreAudio probe, prefs probe,
prefs persist, verifier shim and setup.

### 9.2 Warnings

The build script uses `/W3` and does not fail on warnings. A `/W4` compile of
the first-party sources reports:

```text
src\asio_host.c(314): warning C4456: declaration of 'hr' hides previous local declaration
src\stream.c(142): warning C4057: 'function': 'volatile long *' differs in indirection to slightly different base types from 'ULONG *'
src\app_hooks.c(472): warning C4013: 'fabs' undefined; assuming extern returning int
src\app_hooks.c(1116): warning C4389: '==': signed/unsigned mismatch
src\verifier_install.c(612): warning C4100: 'machine': unreferenced formal parameter
src\app_hooks.c(235): warning C4701: potentially uninitialized local variable 'info' used
src\app_hooks.c(585): warning C4701: potentially uninitialized local variable 'entry' used
src\app_hooks.c(931): warning C4701: potentially uninitialized local variable 'fmt' used
src\app_hooks.c(442): warning C4701: potentially uninitialized local variable 'format' used
src\hooks.c(606): warning C4701: potentially uninitialized local variable 'capture_fmt' used
```

The `fabs` warning is a real bug (H12). The C4701 warnings are mostly benign
because the variables are used only when a `found`/`have` flag is true, but
they are a sign that the control flow is hard for the compiler (and a reader)
to follow. Fix them or restructure the code.

### 9.3 Tests and CI

There are no automated tests. The `tools/` directory contains manual probes and
test programs for WASAPI buffers, capture, exclusive mode, float conversion,
COM proxying and junction handling, but they are not built by `build.ps1` and
there is no test runner. There is no CI configuration, no static analysis job,
and no compatibility matrix.

**Direction:** Add at least:
- a build job that runs `/W4 /WX` and `/analyze`;
- a unit-test target for `format.c`, `ring.c`, `config.c` parsing and the
  installer decision logic (no audio hardware required);
- a loopback or synthetic test for the ring/consumer lifetime;
- a smoke test on a machine with one ASIO driver and one WASAPI exclusive
  endpoint, with a checklist of expected logs.

### 9.4 Repository hygiene

- `release/` contains tracked binary releases for 0.2.0 through 0.6.1. The
  working tree total is about 14 MB including the untracked 0.7.0 folder and
  zips. This makes the repository a binary distribution channel and makes
  code review noisy.
- `bridge.exp` and `bridge.lib` are tracked build artifacts.
- The root contains `AMAudioBridgePreferences.log`, `*.obj` files,
  `Apple Music ASIO.cmd`, `watch-bridge.ps1`, `early-inject*.ps1`,
  `install-autostart.ps1` and `fix-preferences-junction.ps1`. The `.cmd` and
  watcher scripts implement the old injection workflow and are not compatible
  with the current security model.
- `AppleMusicASIO-RE` (about 1.8 GB) contains IDA databases and dump CSV files.
  It is ignored by git but should be kept outside the project tree or in a
  clearly labelled archive, both for disk hygiene and for legal clarity.
- `.gitignore` ignores build output, logs and `AppleMusicASIO-RE`, but not
  `release/` or the root `.exp`/`.lib` files.

---

## 10. Documentation vs. code

The README is generally good, but several statements no longer match the code:

| README statement | Reality |
|------------------|---------|
| "Source sample rate following: 44.1, 48, 96 and 192 kHz." | The code accepts any rate in 8k-768k; the setup probes only 44.1/48/96/192. |
| "FollowSourceRate=1 ... by faking the device format rate." | `Hook_GetMixFormat` no longer rewrites the endpoint format; the capture path instead forces the source rate onto the capture format. |
| "Mode ... also accepts auto, monitor, off for manual troubleshooting." | `Device` overrides `Mode` after install (H8). |
| "Setup lists every render device that supports ASIO or WASAPI exclusive." | ASIO entries are registry keys, not tested drivers; WASAPI is probed at a few formats/rates, and the bridge later negotiates only the app's current format. |
| "VolumeControl=unity leaves software gain alone." | ASIO mute still applies; WASAPI mute is ignored in unity mode on the common float32 path (see the `ApplyVolume` early return). |
| "The bridge never resamples." | The bridge does not resample, but it can force a mismatched source rate onto the capture format, which produces a pitch/speed error rather than a resample. |
| "No COM hijack, no remote thread injection." | True for the installed product, but the repository still contains the old COM forwarder, injector and early-proxy code. |
| "Verifies hashes during uninstall." | Only the shim hash is verified; the bridge and persistence DLL are deleted without verification (or left behind). |
| "The setup program remains ... for repair or reinstall." | True, but the uninstall message does not explain that the folder and shortcut remain. |
| "Bridge logs are written to %LOCALAPPDATA%...bridge.log." | The Program Files attempt uses `AMAudioBridge.log`; the fallback uses `bridge.log`. The INI is always read from the module directory. |

The README should also document:
- that the INI is in a protected directory and needs elevation to edit;
- that `Device` takes precedence over `Mode`;
- that ASIO keeps the device open even when paused;
- that the selected WASAPI device must support the app's current format/rate;
- that the bridge is x64-only and tied to a specific Apple Music package family.

---

## 11. Recommended remediation plan

### P0 - before the next release

1. **Make audio object lifetime safe (C1, C2).** Introduce an immutable
   consumer generation or a real reader lock; never free a ring or sink while
   the persistent ASIO callback or a WASAPI feeder can still use it. Do not
   free a sink after a 3-second timeout; leak or retire it until the thread
   confirms exit.
2. **Remove real-time logging and locks (H2).** Delete the per-enqueue log,
   rate-limit diagnostics to at most one line per second, remove
   `NoteConverterCall`'s exclusive lock and per-buffer `GetProperty`, and set a
   production default log level.
3. **Make capture initialization transactional (H3, H4).** Do not return
   success unless a sink exists and can start. On failure, restore the previous
   fake stream or fall back to the normal path. Never leave the client
   uninitialized after a failed capture switch.
4. **Fix the capture clock base (H5).** Record a sink clock base at the first
   app render and rebase on resume. Add a diagnostic for negative pending
   frames.
5. **Fix the installer lifecycle (C3, H7, H13).** Do not copy through reparse
   points; check `CopyTree`; handle the System32 hard link on uninstall and
   reinstall; split elevated machine setup from per-user settings.
6. **Replace or remove `AMPrefsPersist.dll` (H1).** Do not ship a diagnostic
   probe that dumps preferences and permanently hooks every write.
7. **Fix the configuration precedence (H8).** Make monitor/off authoritative,
   then `Device`, then `auto`. Apply the same logic at load and reload.
8. **Fix the selected WASAPI device negotiation (H9).** Query the selected
   endpoint's mix format, or fail with a visible error. Do not silently use the
   default device.

### P1 - next iteration

- Fix ASIO rate change/reset handling and add a timeout to `CtlCall` (H11, M3).
- Decide whether ASIO is persistent; if so, document the device-hold and add
  an idle release policy (H10).
- Reduce the capture ring/staging to a documented latency budget (H6).
- Fix the `fabs` include, the 15 percent tolerance, stale qlac rate and forced
  format assumptions (H12).
- Add `IAudioClock2` and decide the supported service set (M2).
- Add installer staging and a release hash cross-check (M4).
- Remove no-op configuration or implement it (M5).
- Add log rotation, UTF-8 logging and a non-ASCII path test (M6).
- Add a persist-DLL hash check or remove the DLL (M7).
- Add an Apple version/module compatibility gate (M8).

### P2 - quality and hygiene

- Delete or archive legacy injector/COM-hijack code and old release binaries.
- Add `/W4 /WX`, `/analyze`, unit tests and CI.
- Replace positional `g_cfg` initialization with designated initializers.
- Add version resources to the EXE/DLLs and code signing.
- Add a DPI-aware layout or a resizable installer window.
- Add long-path and non-ASCII user-profile tests.
- Add GPL source headers/NOTICE.

---

## 12. Positive notes and conclusion

The project has real strengths: the bridge is small, the build is
reproducible, the normal path fails open, the installer refuses to clobber
other verifier providers, and the README is candid about the risk. The
format conversion code shows care, and the separation between `hooks.c`
(WASAPI hooking), `app_hooks.c` (CoreAudio hooking), `stream.c` (the fake
client), `sink_asio.c`/`sink_wasapi.c` and the installer is sensible.

The current release is best described as a **single-machine, single-Apple-
version proof of concept with a good installer**. It is not yet safe as a
general-purpose product because of the audio-thread lifetime issues, the
silent capture fallbacks, the shipped diagnostic code, and the installer/user
identity assumptions.

The good news is that the highest-risk items are concentrated in a few files
(`stream.c`, `asio_host.c`, `sink_wasapi.c`, `app_hooks.c`) and can be fixed
without redesigning the whole architecture. The recommended order is:
lifetime and real-time safety first, then capture correctness, then installer
and configuration lifecycle, then compatibility and cleanup.
