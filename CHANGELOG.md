# Changelog

## 0.8.1

- Restored the bare System32 shim name for the Application Verifier IFEO entry.
  A full path prevents the shim from loading, which stops the audio agent from
  starting.
- Kept full-path acceptance for repair and uninstall compatibility.
- Installer package files are replaced through rename-then-copy, so reinstall
  works while Apple Music is running. Failures now ask the user to close Apple
  Music.
- Reinitialize the capture path when a new track changes the source sample rate
  while the previous queue is still active. Format switches are serialized and
  the previous tap is detached before the new stream starts.
- Updated release defaults and packaging for 0.8.1.

## 0.8.0

- Hardened the elevated installer against destination reparse points and removed the elevated preferences copy.
- Made the fake render staging buffer reference-counted across render-client handoff.
- Serialized render Start/Stop/Reset with sink teardown and generation-checked capture sink attachment.
- Treat capture sink start failures as terminal device errors instead of leaving the app pacing a dead sink.
- Made explicit output-device failures visible instead of silently falling back to the default shared endpoint.
- Used the tap format rate as the capture rate and stopped relabeling samples with a guessed source rate.
- Rebuilt the ASIO stream on driver rate-change and reset notifications, with bounded control calls.
- Closed WASAPI error-path handles and released ASIO drivers after failed opens.
- Reclaimed AudioQueue tap contexts and made log rotation happen at write time.
- Protected the install directory and package files before copying, and verified the setup executable at install time.
- Made System32 shim-link cleanup recoverable after a locked uninstall.
- Published configuration as immutable snapshots and added config precedence unit tests.
- Bumped the release version to 0.8.0.

## 0.7.0

- Added output-device selection for ASIO and WASAPI exclusive endpoints.
- Added the installer copy, public desktop shortcut, and per-user settings registry values.
