# MineBackup 1.17.0 platform support

| Platform | Supported releases | Release asset | Desktop integration |
|---|---|---|---|
| Windows x64 | Windows 10 22H2, Windows 11 | `MineBackup-windows-x64.exe` | Native dialogs, tray, task notifications, login startup and global hotkeys |
| Ubuntu x86_64 | 24.04 and later | `minebackup_1.17.0_amd64.deb` or AppImage | X11/Wayland selection; portals/tray by session capability; managed XDG login startup |
| Debian x86_64 | 13 and later | `MineBackup-1.17.0-x86_64.AppImage` | Same capability-based Linux behavior |
| macOS arm64 | macOS 15 and later | `MineBackup-1.17.0-macos-arm64.dmg` | Native dialogs, menu bar, task notifications, login startup and hotkeys |

Backup, restore, history, FolderRewind metadata, rclone cloud workflows and
one-shot Jobs share the same data contracts on all three platforms. Linux
desktop features are environment-dependent: the UI reports `Available`,
`Unavailable`, `PermissionRequired` or `Failed` and explains the active reason.
Missing portals, a missing StatusNotifier host or a rejected shortcut must not
disable backup and restore or make the main window unreachable.

SpecialConfig and built-in scheduling are removed. Windows x64 publishes a
headless CLI ZIP; Ubuntu/Debian x86_64 publish a CLI tar and deb with bundled
7zz. macOS retains CLI-only build validation without a formal server asset; see
[Headless CLI](headless-cli.md). The server assets include systemd and Task
Scheduler templates for both the long-running `serve` runtime and externally
scheduled one-shot Jobs.

## Logging verification

All platforms use the same structured record and rotation contract. Validate
the platform log root, runtime Off/Info/Debug switching, five-file maximum,
unwritable-directory degradation, forced-exit warning and clean marker removal
as described in [Logging and diagnostics](logging-and-diagnostics.md). Release
dependency inspection must not report a spdlog or fmt runtime library: both are
statically linked from the pinned source.

Linux release binaries use the Ubuntu 24.04 toolchain baseline and require
glibc 2.39 or later. Ubuntu 22.04 and Debian 12 are not supported.

## Minecraft game link

MineBackup 1.17 uses Minecraft interop v3 on the desktop and in `serve`.
The matching Fabric 26.1 candidate mod binds a game session to a configured
world. To check the connection, choose **Check game link** in Settings or
run `serve status` for the server profile. Mods that only implement the
historical v2 protocol cannot bind a world. [Protocol notes](knotlink-v2.md)

Windows x64 expects a locally installed
KnotLinkService 3.2.0.0 or newer. MineBackup discovers it through App Paths and
the 32/64-bit uninstall registry views, falls back to the executable file
version, and requires loopback ports 6370 and 6378 before connecting. An
installed unknown or older version is treated as incompatible and produces a
dismissible reminder on every startup. A compatible stopped
service can be started automatically (enabled by default) or from Settings;
startup times out after 10 seconds without blocking the main UI.

Linux reads the installed `knotlinkservice` version through dpkg and macOS reads
the `com.knotlink.service` Installer receipt. Their packages are managed by
systemd and launchd respectively. On all supported platforms the first-run
wizard and Settings may download KnotLinkService 3.2.0.0 from the official
release URL, retry through `gh-proxy.org`, and open the native system installer.
The user completes installation there.

## macOS distribution status

The macOS DMG is arm64-only and ad-hoc signed, but not Apple-notarized. After
copying MineBackup to Applications, macOS may require **System Settings →
Privacy & Security → Open Anyway** on first launch. Do not disable Gatekeeper
and do not remove quarantine metadata with `xattr`.

## Filesystem and desktop contracts

Windows GUI and CLI host manifests enable long paths. GUI path editors retain
long UTF-8 values instead of using the old 260-byte fields. Native filesystem and
stream calls use extended absolute/UNC paths at the I/O boundary; configuration,
history and Profile/IPC identity retain logical paths. Tool launches from long
local directories use an exclusive temporary junction, removed after the call.
A short writable system temporary directory is required. A long UNC working
directory additionally requires permission to create a temporary directory
symbolic link; failure is reported before the tool runs. This does not enable
Windows long paths through a global registry change.

Existing path aliases are compared by filesystem identity. Explicit readiness
and storage collision checks probe prospective names on the actual destination
volume, including directory-local Windows case sensitivity. Inability to inspect
the namespace blocks ambiguous shared storage. Probe files are scoped to the
check and removed afterwards; capability polling does not run these probes.

Configuration export requires `.ini`; history export requires `.json`. A missing
extension is completed, an explicit wrong extension is rejected, and overwrite
confirmation refers to the final destination. History import groups original
source identities, requires an explicit configured local world for every selected
group, previews additions/duplicates/skips and warns about missing archives.
Conflicting records are rejected. Import changes local identity fields only;
comments, importance and cloud references survive, and the source export is
preserved. This does not download archives or repair an incomplete chain.

Task notifications default to enabled and are delivered once per outer backup or
restore while the window is hidden or minimized. A visible unfocused window is
foreground for this policy. No-change results, cancellation, diagnostic fixtures
and internal safety backups are quiet. OS denial does not change task success.

Linux login startup writes an owned Desktop Entry under `$XDG_CONFIG_HOME`
(or `$HOME/.config`)/autostart. Default and portable Profiles are eligible;
explicit `--data-dir` Profiles are ineligible. AppImages retain the stable
`APPIMAGE` path. Passive startup may repair a moved executable but preserves
external Hidden/disabled state, a removed entry and foreign entries. Explicit
Enable again is required to register or re-enable startup.

## Validation scope

The release gate now carries product-generated Full→Smart chains, exported
history and FolderRewind metadata from all three producer platforms. Each
receiver rebinds history, invokes its CLI to verify/restore, compares paths and
bytes, then continues the incremental chain. Windows/Linux use their CLI package;
macOS uses the same-build internal CLI because no public server asset is offered.
Existing Partial, preservation, unsupported-object and rollback regressions remain
required alongside this migration matrix.

Local Windows results and pending native acceptance are recorded in
[the phase-three implementation report](phase-three-implementation-report-2026-11-15.md).
The CI matrix being configured does not mean Linux/macOS or interactive desktop
acceptance has run. Windows network shares, APFS variants, Linux case-folding
volumes and native save panels/notifications still require their own environments.
F14 (content changes with equal size and modification time) remains deferred.
Full ACL/xattr/resource-fork fidelity, new architectures, notarization and
performance benchmarks are outside this change.
