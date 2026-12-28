# Crash reports

Vivora can send a report when it crashes. It is **off until someone says yes**:
the app asks once on first run, and the answer can be changed any time in
Settings → Security. Administrators can decide for the whole machine (see
[Policy](#policy-for-administrators)).

## What a report contains

- The call stack and processor state of each thread at the moment of the
  crash: a *minidump* of type `MiniDumpNormal`. It holds thread stacks and the
  list of loaded modules, and **no heap**, so no video frames, clipboard
  contents or file data.
- The Vivora version, the operating system and its version.
- Two tags: the GPU name and the video encoder in use (for example
  `AMD Radeon(TM) Graphics`, `amf`).

## What it leaves out

- Peer codes, IP addresses, keys, clipboard, files, screen contents.
- No user or installation identifier. The SDK adds a random per-install id;
  Vivora strips it before the report is written.
- Module paths are cut down to file names (`vivora.exe`, not
  `C:\Users\<name>\...\vivora.exe`).
- No log lines, no breadcrumbs, no release-health sessions. Nothing at all is
  sent while the app runs normally: no usage statistics, no "app started"
  pings.

A minidump's thread stacks are raw memory, so a value that happened to be on a
stack at the moment of the crash travels with it. That is why the endpoint is
configured as described below, and why the minidump is discarded once the
stack has been extracted.

## How it works

- [sentry-native](https://github.com/getsentry/sentry-native) with the
  in-process **breakpad** backend. Vivora stays one executable; there is no
  separate handler process.
- When the app crashes, the report is written to
  `<app data>/crash-reports` and sent the **next time Vivora starts**.
  If the upload fails (offline, server error) it is retried on the start
  after that; at most five reports are kept.
- Uploads go through Qt Network, with the same TLS and proxy settings as
  the rest of the app.
- Turning reports off removes the crash handler and deletes
  `<app data>/crash-reports`, including reports that had not been sent yet.
- When reports are off nothing is installed and nothing is sent.

`<app data>` is `%LOCALAPPDATA%\Vivora\Vivora` on Windows,
`~/Library/Application Support/Vivora` on macOS and `~/.local/share/Vivora/Vivora`
on Linux.

## Policy (for administrators)

Two settings, read from the first of these that exists (Group Policy wins
over the file on Windows):

| Platform | Location |
|---|---|
| Windows | `HKLM\SOFTWARE\Policies\Vivora` (registry, Group Policy) |
| Windows | `%ProgramData%\Vivora\policy.ini` |
| macOS | `/Library/Application Support/Vivora/policy.ini` |
| Linux | `/etc/vivora/policy.ini` |

| Key | Value | Effect |
|---|---|---|
| `CrashReports` | `0` or `1` | Forces reports off or on. The Settings switch is locked and says "Set by your administrator". The first-run question is not asked. |
| `CrashReportsDsn` | a Sentry DSN | Sends reports to your own Sentry (or GlitchTip, or anything that accepts Sentry envelopes) instead of ours. |
| `CrashReportsDsn` | empty | Switches crash reporting off completely, whatever the user chooses. |

Example `policy.ini`:

```ini
[General]
CrashReports=0
```

In the registry, `CrashReports` is a `REG_DWORD` and `CrashReportsDsn` a
`REG_SZ`.

## For developers

- `VIVORA_CRASH_REPORTING=OFF` (CMake) builds without sentry; the switch then
  says "Not available in this build".
- The build fetches sentry-native 0.17.6 at configure time, pinned by SHA-256.
  Offline: unpack the same release archive somewhere and configure with
  `-DFETCHCONTENT_SOURCE_DIR_SENTRY=<dir>`.
- `VIVORA_CRASH_DSN` (CMake cache) is the endpoint a build ships with. Empty
  means the build has no endpoint and never asks.
- Environment variables, for testing:
  - `VIVORA_CRASH_DSN` — override the endpoint (a policy DSN still wins).
  - `VIVORA_TEST_CRASH=<seconds>` — crash on purpose that long after start.
  - `VIVORA_POLICY_FILE` — read policy from this ini instead.
  - `VIVORA_CRASH_DEBUG=1` — sentry's own debug logging.
  - `VIVORA_CRASH_ENVIRONMENT` — report environment (default `production`).
- Anything recorded with `crash_tags::set()` (`src/common/utils/crash_tags.h`)
  ends up in every report. Only ever hardware or backend names.

## Release steps

The release endpoint is not in the repository, so builds from source send
nothing to us. A release build passes it in at configure time:
`-DVIVORA_CRASH_DSN=<dsn>` for the Windows and macOS build directories, and
the `VIVORA_CRASH_DSN` environment variable for
`scripts/package-linux-appimage.sh`, which configures its own build and warns
when the variable is missing.

Each packaging script leaves the symbols for that build in `dist/symbols/`,
outside the artefacts:

- Windows: `vivora.exe` + `vivora.pdb`
- macOS: `Vivora.dSYM`
- Linux: `vivora.debug` (the AppImage binary is stripped, matched by build id)

Upload them once per release, from the machine that built it:

```sh
# Windows
$env:SENTRY_AUTH_TOKEN = "..."; pwsh -File scripts/upload-symbols.ps1 -Org <org> -Project <project>
# macOS / Linux
SENTRY_AUTH_TOKEN=... scripts/upload-symbols.sh <org> <project>
```

Symbols are never attached to a GitHub release. They must come from the exact
build that was shipped: rebuilding changes the debug id.

## Endpoint setup (sentry.io)

One-time, in the Sentry project that receives the reports:

1. Organization in the **EU region** (data stays in Frankfurt).
2. Project settings → Security & Privacy:
   - **Prevent Storing of IP Addresses**: on.
   - **Data Scrubber** and **Use Default Scrubbers**: on.
   - **Store Native Crash Reports**: **off**. The minidump is processed for
     the stack trace and then deleted.
   - Advanced data scrubbing: add `[Replace] [@userpath] from [**]`, so a
     user name in a module path inside the minidump is replaced too.
3. Organization settings → Security & Privacy: **Require Data Scrubber** and
   **Require Using Default Scrubbers**.
