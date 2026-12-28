# Changelog

Notable changes per release. Dates are the release date, not the merge date.
This project follows [semantic versioning](https://semver.org/) loosely: until
1.0, minor versions may change the wire protocol.

## 0.2.0 — 2026-12-28

Tools for looking after other people's computers: unattended access with a
password, a Windows service that runs before anyone signs in, file transfer,
chat and view-only sessions. Also lower latency on every host.

### New

- **Unattended access.** A host can set an access password. A viewer that
  knows it connects without anyone at the host accepting the connection, and
  the host shows a banner while such a session is on. The password is part of
  the encrypted handshake and never travels in the clear.
- **Windows service and machine-wide installer.** The `.msi` can install
  Vivora for all users with a host service that runs before sign-in and on the
  lock screen. Administrators can preset the access password and lock the
  settings. Chat and received files reach whoever is signed in.
- **File transfer** in both directions: drop files on the stream window or
  pick them from the menu. Transfers pace themselves to the link, so they stay
  fast on Wi-Fi.
- **Chat** between the viewer and the person at the host, in its own window,
  with a sound for new messages.
- **View-only sessions.** The viewer can ask for one (▾ next to Connect), and
  the host shows that the viewer can only watch.
- **Wake-on-LAN** for devices on your account, sent by another of your devices
  on the same network. With Pro, also over the internet: any of your devices
  that is online on the sleeping computer's network sends it, and **Wake and
  connect** connects as soon as the computer is up. Settings shows whether a
  computer is ready to be woken.
- **Ready for the phone apps**, coming soon to Google Play and the App Store:
  touch and trackpad modes, a special-keys bar, chat and the access password.
  This computer's code shows as a QR code for the phone to scan.
- **Type in any language from a phone or an input method.** Text arrives as
  typed, whatever keyboard layout the host has, and the host switches to the
  phone keyboard's language where it can.
- **Crash reports**, off by default. When turned on in Settings, a crash sends
  a report so the bug can be fixed.
- **One Connect button.** The password prompt opens on its own when the host
  asks for one.

### Faster

- Linux host: the captured screen stays in GPU memory from capture to encode.
  At 1920x1200 the per-frame encode time drops from about 12 ms to about 7 ms.
- Every host sends a frame as soon as the encoder has it, instead of waiting
  for the next capture.
- macOS host: low-latency VideoToolbox mode, and no more keyframe pair on
  every frame of a still screen.
- H.264 streams no longer sit about 190 ms inside the Windows decoder.
- AMD hosts (HEVC) recover from packet loss with a long-term reference frame
  instead of a full keyframe.
- Windows viewer: less work per decoded frame, and no slow memory leak.

### Fixes

- Linux AppImage: hardware encoding works again with current Intel drivers.
  The AppImage used to bring its own copy of libva, which newer drivers
  refuse; it now uses the system's.
- Linux host: sharing restarts on its own when the screencast stops (after
  suspend, or when it is stopped from the GNOME indicator).
- Windows service without an access password: a viewer it doesn't know is
  now asked about on the signed-in user's screen, instead of never getting in.
- A host no longer floods its viewers with cursor-position packets (about
  7000 a second, 3.5 Mbps); it sends the position only when it moves.
- Connecting to a computer that is offline says so, instead of
  "Invalid host IP: 0.0.0.0".
- macOS viewer: the stream window closes on the first click of its close
  button.
- A host that failed to start can be started again without restarting the app.
- A held key or mouse button can no longer stay stuck when its release is lost.
- LAN connections reach the host's real address, and a reconnect no longer
  counts as a second viewer.
- The bandwidth probe is smaller and accounts for loss.
- Networks that drop full-size packets (some VPNs and mobile links) get
  smaller video packets instead of a frozen picture.
- Windows service: the clipboard works with viewers, and stays closed while
  the computer is locked.
- Renaming a device sticks and reaches the hosts it connects to.
- Signing out removes this device from your account.
- A portable copy no longer takes over start at login.
- The main window fits small and scaled screens.
- The self-hosted server's `install.sh` upgrades running servers and does
  nothing when run again.

### Compatibility

- File transfer and chat need this version on both sides. File transfer with
  a 0.1.1 peer does not work.

## 0.1.1 — 2026-11-13

Signed builds on Windows, the first macOS download, and a set of host fixes
found in daily use since 0.1.0.

### Packaging

- **macOS download.** A universal (Apple silicon and Intel) `.dmg`, signed with
  a Developer ID certificate, notarised by Apple and stapled, so Gatekeeper
  opens it without a warning. macOS 14 or newer.
- **Signed Windows builds.** `vivora.exe` and the `.msi` are signed with a code
  signing certificate and timestamped. Windows shows the publisher instead of
  "Unknown publisher"; SmartScreen may still warn until the certificate builds
  up reputation.

### Fixes

- Windows host: recovers on its own from a GPU driver reset (TDR). Before, a
  reset left the host unable to start an encoder until it was restarted — every
  connection ended in an encoder error — and a reset during a session crashed
  the host on AMD GPUs.
- Hosts notice a monitor being plugged in or out, refresh the monitor list on
  connected clients, and switch codec when a session moves onto an HDR display
  (H.264 to HEVC Main10) instead of sending a wrongly coloured picture.
- The host tells connected viewers when its codec changes mid-session, and
  viewers rebuild their decoder to match. Older viewers ignore the message.
- macOS viewer: HDR streams are presented through the extended-range path
  instead of the SDR one (flat, wrong colours).
- A viewer that had to fall back to the relay could fail to connect at all,
  most reliably on Linux.
- Pro license: a running app now notices an expired or renewed license without
  a restart, and a relay refusing the connection is reported as such instead
  of looking like a connection that hangs.
- The release's `SHA256SUMS.txt` covers every artefact.

### Known limitations

- On Windows, remote input does not reach windows running as administrator
  (an elevated terminal, Task Manager, installers) or the UAC prompt and lock
  screen. Starting Vivora as administrator fixes the first; the rest needs the
  host to run as a system service, which is planned.

## 0.1.0 — 2026-08-27

First public release. Everything below is "new" in the sense that this is the
first build anyone outside the project could download, so the list describes
what 0.1 *is* rather than what changed.

### Streaming

- GPU-to-GPU video path on every platform: DXGI Desktop Duplication, PipeWire
  via `xdg-desktop-portal`, or ScreenCaptureKit into NVENC / AMD AMF / Intel
  QSV / VAAPI / VideoToolbox, with no CPU copy between capture and encode.
- H.264 and HEVC, negotiated per connection from what the client can actually
  decode, with a live renegotiation path if the client's decoder fails at
  runtime rather than dropping the session.
- HDR passthrough (HEVC Main10) on Windows and macOS, including automatic
  promotion from H.264 when the captured surface is FP16.
- Hardware decode on all three platforms, with a silent software fallback on
  Linux and after sustained hardware failures elsewhere.
- Threaded decode pipeline: socket, decode and present run independently, so a
  slow frame stalls none of the others.
- Adaptive bitrate driven by round-trip time, loss and the client's reported
  sustainable framerate; adaptive framerate; selectable 30–144 fps cap.
- Static-screen heartbeat, so a client joining a motionless desktop still gets
  a picture.
- Lazy encoder: an idle host with no viewers keeps capture and encoder torn
  down.
- Multi-monitor: hosts advertise their displays and clients can switch between
  them (switching is implemented on Windows and macOS hosts).

### Network

- Custom UDP protocol with separate video, audio, input and control channels,
  so a video burst never delays a keystroke.
- Reed–Solomon forward error correction with an adaptive parity ratio, burst
  interleaving, extra parity on keyframe groups, and targeted NACK recovery for
  groups that are nearly complete.
- FEC overhead is carved out of the wire budget rather than added on top.
- Direct connection, or rendezvous with STUN hole punching (including a
  same-LAN short circuit), or relay fallback when hole punching cannot work.
- Automatic re-registration with the rendezvous server when the network
  changes, and auto-reconnect when a session drops.
- Relay-aware encoder profile that clamps bitrate on relayed sessions.

### Security

- `Noise_IK_25519_ChaChaPoly_BLAKE2b` on Monocypher: every channel sealed,
  audio included, with a per-channel replay window.
- A host's Curve25519 public key is its identity, pinned on first use, with a
  trust dialog on key rotation instead of a silent reconnect.
- Per-connection approval prompt with a separate audio grant, and per-lookup
  nonces binding rendezvous responses to their request.

### Application

- One binary: Qt Quick GUI by default, `--host` / `--view` for headless use.
- Peer codes (`swift-tiger-4271`) instead of typing 64 hex characters.
- Address book with pinning, recent connections, and an optional cloud-synced
  device mesh for signed-in users.
- Layout-independent keyboard: the physical key travels (PS/2 set 1) and the
  host applies its own layout, so a viewer on a Cyrillic or CJK layout types
  correctly instead of dropping every key it cannot name.
- Bidirectional text clipboard sync.
- Borderless fullscreen toggle, aspect-ratio control, an in-stream overlay
  menu, and an F9 diagnostics HUD.
- Start at login on Windows and Linux; system tray with sharing status.
- In-app update check and announcement banner, both against static endpoints
  and both switchable off.

### Servers

- `vivora-rendezvous` and `vivora-relay` as standalone Qt-free binaries with
  hardened systemd units, self-hostable from this repository under AGPL-3.0.
- Optional Ed25519 license gate on the relay for operators who want one.

### Known limitations at 0.1

- No file transfer, no gamepad forwarding, no mobile clients.
- No software encoder fallback: a host with no usable GPU encoder cannot share.
- Linux hosts advertise multiple displays but cannot switch between them yet.
- Linux HDR is an 8-bit pipeline.
- Linux relative-mouse capture works on X11 only; Wayland forbids the pointer
  warp it needs.
- macOS binaries are not published — build from source until the signing
  certificate is in place. (Published from 0.1.1.)
