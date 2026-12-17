# Deploying Vivora

For administrators putting Vivora on many Windows machines with Group Policy,
Intune, PDQ Deploy, SCCM or a script.

There are two Windows installers:

| File | For | Installs to | Needs admin |
|---|---|---|---|
| `Vivora-<ver>-windows-x64.msi` | one person trying Vivora | `%LOCALAPPDATA%\Programs\Vivora` | no |
| `Vivora-<ver>-windows-x64-machine.msi` | machines you manage | `C:\Program Files\Vivora` | yes |

The rest of this page is about the second one.

## What the machine installer does

- Installs `vivora.exe` into `C:\Program Files\Vivora`, with one Start menu
  entry for every user.
- Installs and starts the **Vivora Host** service. It runs as SYSTEM and
  shares whichever session is on the console, including the sign-in screen,
  the lock screen, UAC prompts and administrator windows. It restarts itself
  if it crashes.
- Writes the settings you pass on the command line (below) as machine policy.
- Removes the per-user install of Vivora for each person the first time they
  open Vivora afterwards. Windows Installer keeps per-user installs private to
  each user, so the machine installer can't remove them itself.

While the service is installed, the Vivora app on that machine does not share
the screen itself. It shows the machine's code, labelled "Shared by the Vivora
service", and is still a full viewer for connecting to other computers.

## Silent install

```bat
msiexec /i Vivora-0.1.2-windows-x64-machine.msi /qn ^
    RENDEZVOUS=rdv.example.com:7000 RELAY=relay.example.com:7100 ^
    ACCESSPASSWORD="correct horse battery staple" LOCKSETTINGS=1 UPDATECHECK=0
```

`/qn` shows no UI and asks no questions. Add `/l*v install.log` for a log.

### Properties

All are optional.

| Property | Example | Effect |
|---|---|---|
| `RENDEZVOUS` | `rdv.example.com:7000` | Your own rendezvous server. Default: `rdv.vivora.dev:7000`. |
| `RELAY` | `relay.example.com:7100` | Your own relay. Default: `relay.vivora.dev:7100`. |
| `ACCESSPASSWORD` | 8 characters or more | Unattended-access password. A viewer who knows it is let in without anyone at the machine clicking Accept. |
| `LOCKSETTINGS` | `1` | Makes Settings read-only for every user ("managed by your administrator"). |
| `UPDATECHECK` | `0` | Vivora never contacts vivora.dev to look for a newer version. Use this when updates come through your own tooling. |
| `CRASHREPORTS` | `0` or `1` | Forces crash reports off or on, with no question on first run. See [crash-reports.md](crash-reports.md). |
| `STARTATLOGIN` | `1` | Starts the tray app when anyone signs in. The service shares the machine either way. The tray app is how the person at the machine sees the code and who is connected. |

`RENDEZVOUS`, `RELAY`, `LOCKSETTINGS`, `UPDATECHECK`, `CRASHREPORTS` and
`STARTATLOGIN` are kept across upgrades. Running a newer MSI without them
keeps what the first install set. To change one, run the installer again with
the new value.

### The access password

`ACCESSPASSWORD` is the only way into a managed machine that needs nobody at
the keyboard: the service refuses every viewer that does not know the password
and is not listed as trusted (see below). Choose a long one.

- Windows Installer keeps the password out of its log.
- The installer hands the password to the service through a registry key
  that only SYSTEM and Administrators can read. On its first start the service
  stretches the password into a key bound to that machine (Argon2id, salted
  with the machine's own public key), stores the key, and **deletes the
  password**.
- You can't pre-compute a hash and deploy that instead. Each machine's key
  depends on that machine's identity, which is created on the machine itself.
- An upgrade without `ACCESSPASSWORD` keeps the current password. Pass it again
  only to change it.
- The `msiexec` command line can be seen by other administrators while the
  install runs. If that matters, put the property in a transform
  (`msiexec /i ... TRANSFORMS=vivora.mst`) instead.

To change the password on one machine later, from an elevated prompt:

```bat
"C:\Program Files\Vivora\vivora.exe" --set-access-password --machine
```

It reads the new password from the keyboard (or from stdin), and the running
service picks it up within two seconds. `--clear-access-password --machine`
turns password access off.

## Finding a machine's code

The service creates its identity on its first start and publishes the code:

```bat
reg query HKLM\SOFTWARE\Vivora\Machine /v PeerCode
```

Any user can read this value, so an inventory tool, Intune or a remote
`reg query` can collect the codes of every machine. The app shows the same
code on the machine itself.

The identity survives uninstall and reinstall: it stays in
`%ProgramData%\Vivora`, which only SYSTEM and Administrators can read. Delete
that folder to give a machine a new code.

## Trusted viewers

`%ProgramData%\Vivora\trusted_peers.txt` lists viewers let in **without** the
password: one public key (64 hex characters) per line, `#` for comments. The
service re-reads the file on every connection. A viewer's public key is shown
under Settings → Security → "Your key fingerprint" on the viewer. Copy the
full key from the viewer's log or from the host's log (`agent.log`) after a
refused attempt.

A viewer that connects with the access password is remembered in
`%ProgramData%\Vivora\remembered_peers.txt` and skips the password from then
on. Changing the password clears that list, so every device has to enter the
new one. To make one device ask again, delete its line; to turn remembering
off, set the `RememberPasswordDevices` policy to `0`. The service never writes
to `trusted_peers.txt`.

## Policy without the MSI

The MSI properties above end up as ordinary policy values, which you can also
set yourself through Group Policy Preferences, a script, or a file:

| Registry (`HKLM\SOFTWARE\Policies\Vivora`) | Type | Same as |
|---|---|---|
| `RendezvousServer` | REG_SZ | `RENDEZVOUS` |
| `RelayServer` | REG_SZ | `RELAY` |
| `LockSettings` | REG_DWORD or REG_SZ | `LOCKSETTINGS` |
| `UpdateCheck` | REG_DWORD or REG_SZ | `UPDATECHECK` |
| `CrashReports` | REG_DWORD or REG_SZ | `CRASHREPORTS` |
| `CrashReportsDsn` | REG_SZ | see [crash-reports.md](crash-reports.md) |
| `RememberPasswordDevices` | REG_DWORD or REG_SZ | `0` = the service never remembers password devices (default `1`) |

The same keys can go in `%ProgramData%\Vivora\policy.ini` (on macOS
`/Library/Application Support/Vivora/policy.ini`, on Linux
`/etc/vivora/policy.ini`):

```ini
[General]
RendezvousServer=rdv.example.com:7000
LockSettings=1
```

The registry wins over the file when both set a key. The app reads policy
when it starts; the service reads it when it starts.

## Upgrades

Run the newer machine MSI the same way. It replaces the old version in place,
restarts the service, and keeps the settings described above.

Moving from the per-user install (0.1.x) is the same command. Each user's old
copy disappears the first time they open Vivora from the new Start menu
entry. Until then, the Start menu shows Vivora twice for that user. Their
address book, settings and their own viewer identity carry over, because both
installs keep them in the same per-user location.

## Uninstall

```bat
msiexec /x Vivora-0.1.2-windows-x64-machine.msi /qn
```

Or use Apps & features. Uninstalling stops and removes the service and
deletes the program files, the policy values the MSI wrote, and the Start menu
entry. It leaves `%ProgramData%\Vivora` alone (machine identity, access
password, trusted viewers, logs) so a reinstall keeps the same code. Delete
that folder by hand for a clean slate.

The CLI's `--install-service` and `--uninstall-service` refuse to touch a
service the MSI installed, so that Windows Installer stays in charge of what
it put there.

## Logs

- Service: `%ProgramData%\Vivora\service.log` and `agent.log`.
- App, per user: `%LOCALAPPDATA%\Vivora\Vivora\vivora.log`.
