# AppleMusicASIO

ASIO or WASAPI-exclusive audio output for Apple Music on Windows 11 x64.

The bridge runs inside `AMPLibraryAgent.exe`, the process that owns Apple Music's
audio session. It replaces the app's shared-mode WASAPI render stream with an
ASIO or WASAPI-exclusive sink, bypassing Windows shared-mode mixing, resampling
and audio processing objects (APOs). Apple's decoder and processing before the
render stream remain in the path. DRM is not bypassed.

## Features

- ASIO or WASAPI exclusive output.
- Source sample rate following: 44.1, 48, 96 and 192 kHz.
- Automatic start with the normal Apple Music shortcut; no service, scheduled
  task, watcher or launcher process.
- One elevated installer. It installs the Application Verifier shim and the
  audio bridge; no separate verifier helper program.
- The verifier shim loads the bridge only in `AMPLibraryAgent.exe`; no verifier
  is attached to the UI process.
- No COM hijack. The bridge is loaded only by the verifier shim inside the
  Apple Music package.
- The bridge is installed in protected `%ProgramFiles%\AppleMusicASIO`; its
  SHA-256 is compiled into the shim and checked before loading.
- Static C runtime and no Visual C++ redistributable.
- Setup lists every render device that supports ASIO or WASAPI exclusive,
  labels the supported backend, and remembers the selected device.

Tested with Windows 11 x64, Apple Music `1.1540.23042.0`, a MiniFuse ASIO driver
and both output modes. Other drivers and Apple Music versions are untested.

## Install

The installer is machine-wide and requires administrator approval.

1. Close Apple Music.
2. Run `AMAudioBridgeSetup.exe` from the release folder. Approve the UAC prompt.
3. Select an output device from the list, click `Install`, then start Apple Music.

The installer:

- Probes active render endpoints for WASAPI exclusive support and registered
  ASIO drivers for ASIO support. The list contains only supported combinations;
  devices with both backends appear as separate ASIO and WASAPI entries.
- Copies `AMVerifierShim.dll`, `AMAudioBridge.dll`, `AMAudioBridge.ini` and
  the setup program itself to `%ProgramFiles%\AppleMusicASIO`.
- Creates `Apple Music ASIO.lnk` on the public desktop, pointing at the copied
  setup program, so the same program handles later settings, repair and
  uninstall.
- Creates a hard link to the shim in `System32` and configures the Application
  Verifier IFEO entry for `AMPLibraryAgent.exe` only.
- Protects the Program Files directory with an administrator-only write ACL.
- Removes old `AppleMusic.exe` verifier, per-user early proxy and
  `MMDeviceEnumerator` COM registrations during migration.
- Stores the selected backend in `HKCU\Software\AppleMusicASIO\Mode` and the
  selected device in `HKCU\Software\AppleMusicASIO\Device`.

`Apply` saves an output-device change and closes the window. `Close` discards
the change. Restart Apple Music after changing the device.

To uninstall, close Apple Music, run `AMAudioBridgeSetup.exe` (normally from the
public desktop shortcut) and click `Uninstall`. The preferences junction, if
created, is kept because it also fixes Apple Music's settings persistence. The
setup program remains in `%ProgramFiles%\AppleMusicASIO` for repair or reinstall.

## Security model

`AMVerifierShim.dll` is intentionally small:

- It verifies the current package family and does nothing outside the Apple
  Music package. The IFEO key is name-based, so a fake `AMPLibraryAgent.exe` is
  rejected by the package check.
- It loads `AMAudioBridge.dll` in `AMPLibraryAgent.exe` only after checking the
  file's compile-time SHA-256. There is no UI-process verifier, no COM
  registration, no remote thread injection and no process-name injection.
- The bridge and shim live in an administrator-protected directory. The
  System32 entry is a hard link, not a symlink to a user-writable path. The
  directory ACL grants users read/execute only.
- The installer backs up the original IFEO values, refuses to overwrite another
  `VerifierDlls` provider, protects the install directory before copying,
  verifies its own executable and the bridge hash before installation, removes
  the recorded System32 link during uninstall, and restores the original
  values.

A machine-wide IFEO/verifier entry is a persistent code-loading point. Keeping
the shim minimal, protected and auditable is part of the design; there is no
claim of zero risk against a compromised administrator account.

## How it works

- Apple Music starts `AMPLibraryAgent.exe` normally.
- Windows Application Verifier loads `AMVerifierShim.dll` only for
  `AMPLibraryAgent.exe`.
- The shim verifies the bridge hash and loads `AMAudioBridge.dll` in-process.
  The bridge hooks audio client creation, `IAudioClient` and Apple's CoreAudio
  format functions.
- The UI process is not instrumented by Application Verifier; this avoids the
  startup and stability problems seen when the verifier was attached to the
  V8-based UI.
- The installer creates a junction for Apple's settings when the MSIX
  LocalCache is redirected to another volume. No diagnostic file hooks are
  loaded into the agent.

The bridge never resamples. By default it uses the endpoint mix rate; ASIO opens
the driver at that rate and channel count. WASAPI exclusive negotiates a format
the endpoint accepts; when float32 is unavailable, the bridge packs it to an
integer PCM format. `FollowSourceRate=1` is opt-in and may destabilize current
Apple Music builds by faking the device format rate.

## Configuration

The setup program stores the selected backend and device here:

```text
HKCU\Software\AppleMusicASIO\Mode
HKCU\Software\AppleMusicASIO\Device
```

`Mode` is `wasapi` or `asio` for a selected output device (and also accepts
`auto`, `monitor`, `off` for manual troubleshooting). `Device` is
`wasapi:<endpoint-id>` or `asio:<registered-driver-key>`. `monitor` and `off`
always win and ignore `Device`; otherwise `Device` selects the endpoint for the
configured backend. Other settings are read from the INI in
`%ProgramFiles%\AppleMusicASIO`:

```ini
[Bridge]
Mode=auto
LogLevel=1
VolumeControl=unity
FollowSourceRate=0

[ASIO]
Driver=auto
BufferSize=0

[WASAPI]
BufferMs=20
```

`auto` selects ASIO when a registered ASIO driver is available, otherwise
WASAPI exclusive. `unity` leaves software gain alone; Apple applies its own
volume before handing PCM to the render stream. `monitor` keeps the normal
Windows audio path for troubleshooting.

Bridge logs are written to `AMAudioBridge.log` in the install directory, or to
`%LOCALAPPDATA%\AppleMusicASIO\bridge.log` when that directory is not writable.
Logs are capped and rotated at 4 MiB.

## Limitations

- The installer needs administrator rights and writes a machine-wide IFEO entry
  for `AMPLibraryAgent.exe`. The shim's package check limits its effect to the
  real Apple Music package.
- The bridge must be updated together with the shim because its hash is compiled
  into the shim.
- WASAPI exclusive holds the device until the app releases the stream. A paused
  track can prevent another application from opening the device exclusively.
- ASIO buffers and the driver are released when the bridge stream closes; the
  driver is no longer kept prewarmed for the whole session.
- The selected WASAPI endpoint must accept the app stream's rate and channel
  count in exclusive mode. The bridge does not resample or silently switch to
  another endpoint.
- The MiniFuse WDM endpoint accepts 32-bit PCM with 24 valid bits, not float32.
  This path is transparent packing, not byte-for-byte bit-perfect output.
- Apple Music updates can change internal modules and break the hooks. Test
  after each app update.
- No warranty; use at your own risk.

## Build

From a Visual Studio x64 developer environment:

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1 -OutputDir bin\x64\Release\v081
powershell -ExecutionPolicy Bypass -File .\release.ps1 -BuildDir bin\x64\Release\v081 -Version 0.8.1
```

The release contains `AMAudioBridgeSetup.exe`, `AMAudioBridge.dll`,
`AMVerifierShim.dll`, `AMAudioBridge.ini`, `README.md` and `LICENSE`. The build
directory also contains diagnostic tools that are not packaged. Add `-Analyze`
to run Microsoft C/C++ static analysis; first-party sources build with `/W4 /WX`.

Binaries are x64, use the static C runtime (`/MT`), and depend only on standard
Windows system DLLs. Source and release text are ASCII-only.

## License

GPL-3.0-or-later. See [LICENSE](LICENSE).
