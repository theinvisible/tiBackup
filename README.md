# tiBackup

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg?style=flat-square)](LICENSE)
[![build-check](https://github.com/theinvisible/tiBackup/actions/workflows/build.yml/badge.svg)](https://github.com/theinvisible/tiBackup/actions/workflows/build.yml)

**tiBackup** — an intelligent, disk-based backup system for Linux desktops and
servers, shipping as a background **daemon** (`tibackupd`) with a **built-in,
browser-based web UI** to manage everything (no separate client to install). Plug
in a USB disk and a predefined backup job runs automatically, or schedule jobs
daily/weekly/monthly — with rsync, optional LUKS encryption, pre/post scripts,
e-mail notifications and Proxmox Backup Server integration.

<p align="center">
  <img src="docs/screenshots/dashboard.png" alt="tiBackup web UI — dashboard" width="900">
</p>

> **This repository** contains `tiBackup`, the background **daemon** (`tibackupd`).
> It runs as **root**, listens for udev/hotplug and scheduled events, performs the
> actual privileged work (mount, rsync, LUKS). It also ships **`tibackup-web`**, a
> separate **unprivileged** process that serves the built-in web UI (HTTPS +
> WebSocket) to manage everything from the browser. See
> [Architecture](#architecture).

## Architecture

tiBackup consists of two parts:

| Component | Role |
|-----------|------|
| **[tiBackupLib](https://github.com/theinvisible/tiBackupLib)** | Shared core library (config, device/partition handling, backup engine). |
| **[tiBackup](https://github.com/theinvisible/tiBackup)** — `tibackupd` | Background daemon, runs as **root**, performs the actual backups and implements the API. Opens **no network port**. |
| **[tiBackup](https://github.com/theinvisible/tiBackup)** — `tibackup-web` | Serves the web UI on the network, runs as the unprivileged user **`tibackup-web`**. |

```
browser ──HTTPS/WSS──> tibackup-web (user tibackup-web)
                         TLS, HTTP, static files, WebSocket
                            │  /run/tibackup/web.sock (root:tibackup-web, 0660)
                            ▼
                       tibackupd (root)
                         login, sessions, CSRF, validation, backups
```

`tibackup-web` (Qt `QHttpServer` + `QWebSockets`) relays API calls to the daemon over a
local socket that only its own user may use. It cannot read `/etc/tibackup`; the daemon
hands it the listen address and TLS certificate when it connects. Passwords, sessions
and permissions are checked **by the daemon**, so a flaw in the network-facing part does
not by itself give access to backups or to root. What it cannot protect against: whoever
controls `tibackup-web` while an administrator is logged in can use that session.

> The former Qt Widgets desktop client (`tiBackupUi`) has been **replaced** by
> this built-in web UI.

## Features

- **Hotplug backups** — connect a disk and the matching job starts automatically
- **Scheduled backups** — daily, weekly or monthly
- **rsync-based** incremental file backups, with optional checksum comparison
- **LUKS encryption** support for backup targets
- **Proxmox Backup Server (PBS)** integration — compatible with **PBS 3.x and 4.x**
- **E-mail notifications** when a job finishes (SMTP), with `[OK]`, `[WARNING]` or `[FAILED]`
  in the subject
- **Pre/post-backup scripts** with dynamic tiBackup variables
- **Privilege-separated web UI** — everything that talks to the network runs as its own
  unprivileged user; the root daemon opens no network port
- **Built-in web UI** — a modern, browser-based admin interface to manage jobs,
  devices, PBS servers and settings, with **live job status over WebSocket** and a
  native-style file browser; no desktop client required
- **Login-protected** with **HTTPS out of the box** — a self-signed certificate is
  generated on install and the UI is served over TLS on all interfaces (drop in your
  own certificate anytime)
- Simple **INI configuration** under `/etc/tibackup` — usable on headless servers

## Installation

Pre-built `.deb` packages are published to the **iteas APT repository** for
**Debian 13 (trixie)**, **Ubuntu 24.04 (noble)** and **Ubuntu 26.04**. Follow the
repository setup instructions at **[apt.iteas.at](https://apt.iteas.at/)**, then:

```bash
sudo apt update
sudo apt install tibackup
```

The packages are also attached to each
[GitHub release](https://github.com/theinvisible/tiBackup/releases).

This installs the `tibackupd` and `tibackup-web` systemd services and **enables and
starts them automatically**. A **self-signed TLS certificate is generated on install**,
so the web UI comes up over **HTTPS on all interfaces** (port 8877). The installation ends
with the address and a one-time setup code: open the page, enter the code and choose an
admin password. On the command line:

```bash
sudo tiBackup --setup-code                # show the address and the setup code again
sudo tiBackup --set-web-password          # or set the admin password right here
xdg-open https://localhost:8877           # or https://<server-ip>:8877 from the LAN
```

Your browser will warn about the self-signed certificate on first visit — that is
expected; accept it, or drop in your own certificate (see below).

Check the services any time with `systemctl status tibackupd tibackup-web`.

## Configuration & running

- The daemon runs as **root** via the `tibackupd` systemd service, the web UI as user
  `tibackup-web` via `tibackup-web`. Restarting `tibackupd` restarts both; restarting only
  `tibackup-web` leaves running backups alone. If the UI is unreachable, look at
  `journalctl -u tibackup-web`. To run without a web UI:
  `systemctl disable --now tibackup-web`.
- Configuration lives under **`/etc/tibackup/`** (plain INI files); it is created
  on first start. You normally configure everything through the **web UI**, but the
  files can also be edited by hand on headless servers.
- **Web UI access** is gated by a login session. Set/reset the admin password with
  `sudo tiBackup --set-web-password`; while no password is set the browser shows a
  setup page instead. That asks for a one-time code which only root can read: it is shown at
  the end of the installation and by `sudo tiBackup --setup-code`.
- **HTTPS by default.** On install the package generates a self-signed certificate at
  **`/etc/tibackup/pki/tibackup-web.{pem,key}`** and the UI is served over TLS
  on **all interfaces, port 8877** (`web/bind = 0.0.0.0`). Regenerate it (e.g. after a
  hostname change) with `sudo tiBackup --regenerate-web-cert`, then
  `sudo systemctl restart tibackup-web`.
- **Use your own certificate** by setting `web/tls_cert` and `web/tls_key` (PEM paths)
  in the **`[web]`** section of `/etc/tibackup/main.conf`; these take precedence over the
  generated pair and may stay readable by root only. `web/bind` and `web/port` control the
  listen address and port. A custom `web/docroot` must be readable for user `tibackup-web`
  and cannot be below `/home`; otherwise the packaged files are used. Restart `tibackup-web` after changing any of these.
- **PBS and SSH servers** are only trusted once you confirm their identity: "Test
  connection" shows the certificate fingerprint or host key of an unknown or changed server.
  Compare it with the one on the server, confirm, and save. Until then no login is attempted.
- **Several jobs, one drive:** backups to the same physical drive run one after the other,
  different drives in parallel. A queued job is shown as `waiting` and can be cancelled. The
  notification mails say when the drive can be detached, i.e. after the last one.
- **Job status:** `finished` = everything is backed up; `warning` = the data is complete, but
  something needs attention (a script failed, the drive is still in use, files vanished during
  the run, a guest has no backup, the mail could not be sent); `failed` = the backup did not
  run or is incomplete.
- Upgrades of existing installs keep their previous `web/bind` (only fresh installs
  default to `0.0.0.0`). Serving the UI over the network **without TLS is not
  recommended**, since credentials and LUKS material would travel in clear text.

## Building from source

Requirements (Debian/Ubuntu):

```bash
sudo apt install build-essential cmake qt6-base-dev \
    qt6-httpserver-dev qt6-websockets-dev \
    libpoco-dev libudev-dev libblkid-dev uuid-dev rsync cryptsetup
```

Build `tiBackupLib` first (or check it out next to this repository so it is built
automatically), then:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
```

The web UI is served by Qt's first-party **`QHttpServer`** + **`QWebSockets`**; the
static frontend assets ship under `var/www/` and are installed to
`/var/lib/tibackup/www`. There is no build step or Node toolchain for the
frontend — it is plain HTML/CSS/JS (Alpine.js + Open Props, vendored).

## Releasing

The version is maintained in **one place**: the top entry of `debian/changelog`
(e.g. `dch -v 0.9.4`). CMake, the UI, and the dependency on `tibackuplib` (the
version built against) follow from it. `tiBackupLib` does the same in its own repository;
release tags (`v*`) must exist in both.

## License

Licensed under the **GNU General Public License v3.0 or later** (`GPL-3.0-or-later`).
See [LICENSE](LICENSE).

## Packages

Release `.deb` packages are hosted in the **iteas APT repository**
([apt.iteas.at](https://apt.iteas.at/)) and attached to each
[GitHub release](https://github.com/theinvisible/tiBackup/releases).
