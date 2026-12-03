# Linux desktop verification

Run these checks on a real Linux host; they are intentionally not simulated on
the Windows development machine.

## Phase-two noninteractive gate

Install `dbus-daemon`, then run the full CTest suite. The required
`minebackup.desktop_portal` uses a private D-Bus with DISPLAY and WAYLAND_DISPLAY
empty, exercising asynchronous responses, cancellation, partial bindings,
owner/session changes and a Watcher without a Host; it does not initialize GTK.
`minebackup.desktop_lifecycle` covers the shared policy and recovery models.
Also configure/build without GTK/AppIndicator development packages (GIO remains
required) to verify event pumping is independent. Neither test establishes real Wayland authorization, actual
hotkey/tray behavior or native file-panel acceptance. Those remain manual gates.
See `docs/phase-two-implementation-report-2026-11-13.md` for pending acceptance.

## Build and data tests

Install the packages listed in `DEPENDENCIES.md`, plus `xvfb`, `weston`,
`dbus-x11`, `xdg-desktop-portal` and the portal backend for the desktop under
test. Then run:

```bash
cmake --preset linux-x64 -DBUILD_TESTING=ON
cmake --build build/linux-x64 --parallel
ctest --preset linux-x64 --output-on-failure
ldd build/linux-x64/bin/MineBackup | tee build/linux-x64/ldd.txt
! grep -F 'not found' build/linux-x64/ldd.txt
```

For phase-one restore safety, install Python 3 and a verified 7z/7zz so that
`minebackup.cli.restore_safety` is registered. It checks root and nested-world
locks held by a separate process, independently exercising `fcntl` and `flock`,
plus real ZIP restoration and names on the current filesystem. Run
`minebackup.data_core` and `minebackup.runtime.archive_integration` as well;
the latter covers actual 7z/ZIP custom and reverse selections. A Windows test
pass is not evidence that the POSIX branches or Linux ACL copying passed.

Place the packaged read-only resources beside the executable using the final
package layout before desktop smoke testing. During an unpackaged developer
build, at minimum copy the icon font into
`build/linux-x64/bin/Resources/Assets/fontawesome-sp.otf` and ensure a capable
`7z`/`7zz` is installed.

## Automatic GLFW backend smoke

Do not pass MineBackup a backend-selection option. The helper changes only the
session environment and verifies that GLFW itself automatically selected the
expected compiled backend:

```bash
chmod +x packaging/linux/verify-desktop.sh
packaging/linux/verify-desktop.sh build/linux-x64/bin/MineBackup all
```

The expected output captured by the helper is `X11` under Xvfb and `Wayland`
under headless Weston.

## Package build and install

The release workflow downloads the pinned 7-Zip ZS and linuxdeploy inputs and
runs:

```bash
bash packaging/linux/build-packages.sh \
  build/linux-x64/bin/MineBackup build/release \
  build/package-inputs/linux-gcc-x64.zip \
  build/package-inputs/linuxdeploy-x86_64.AppImage \
  1.17.0

sudo apt install ./build/release/minebackup_1.17.0_amd64.deb
MineBackup --data-dir "$(mktemp -d)/profile"

build/release/MineBackup-1.17.0-x86_64.AppImage \
  --data-dir "$(mktemp -d)/profile"
```

Inspect `dpkg-deb --contents` and `dpkg-deb --field ... Depends`, then run
`ldd /usr/bin/MineBackup` and reject every `not found`. Extract the AppImage and
confirm it contains the binary, desktop entry, icon, licenses, font and pinned
`Resources/tools/7zip/26.05-zs-v1.5.7-r1/7zz` equivalent under
`usr/share/MineBackup`. Move the AppImage and verify a previously enabled
autostart path is repaired on the next normal launch. Place `portable.flag`
beside it and confirm only that case uses adjacent `MineBackupData`.

## Manual capability checks

1. In an X11 session, bind both hotkeys and verify backup and restore fire. Lock
   modifiers must not change the result.
2. In a Wayland session with a GlobalShortcuts portal, bind both shortcuts in a
   single permission dialog. Confirm the settings diagnostic displays the
   portal-returned trigger descriptions, then activate both shortcuts.
3. Deny the shortcut request, and repeat with no GlobalShortcuts portal. The UI
   must report `PermissionRequired` or `Unavailable`; it must never fall back to
   XGrabKey on Wayland.
4. Exercise open-file, open-folder, save-file, OpenURI and notification through
   the native GTK chooser and the active desktop portal as appropriate.
5. Run without a StatusNotifier host and start with `--silent-startup`. The main
   window must remain visible and the diagnostic must explain that the tray host
   is unavailable. The saved hide-to-tray preference must remain unchanged.
6. Run with an Ayatana-compatible tray host. Confirm Open and Exit work and that
   no second GLib main loop or tray thread remains after exit.

Repeat the packaged smoke on Ubuntu 24.04 and 26.04. Repeat the AppImage smoke
on those releases and Debian 13. Ubuntu 22.04 and Debian 12 are unsupported.

## Phase-three filesystem and product gate

Run the complete CTest suite and `tests/verify_rc_tests.py`, including
`minebackup.phase_three.core`, `minebackup.phase_three.desktop` and
`minebackup.product_restore`. The core test covers actual atomic long-path I/O,
logical/native aliases, prospective name semantics, explicit history mappings,
idempotence, stale-preview rejection, conflicts and commit/durability failures.
The desktop test covers save suffixes, managed XDG entries and once-per-task
notification policy without opening a window. Linux additionally uses GIO to
launch an isolated script through its generated Desktop Entry and checks argv.

Release fixture producers emit `product-LZMA2` and `product-zstd` using the real
runtime. The receiver runs `tests/cross_platform_product_restore.py` against all
three producers using its packaged CLI (same-build internal CLI on macOS),
rebinds exported history, verifies/restores and compares bytes, then creates
another backup. A same-host run validates the harness only; it is not evidence
of a three-OS migration. Keep the existing Partial/preservation, lock,
unsupported-object, failure and rollback tests as separate required coverage.

Manual acceptance: config/history export with missing or wrong suffix, cancel,
existing final destination, hidden/minimized/visible notification behavior,
permissions denied, and the history mapping preview/confirmation. These checks
must be recorded separately from the non-UI model tests. See
`docs/phase-three-implementation-report-2026-11-15.md` for local evidence and
remaining platform acceptance. F14 remains deferred.

On X11 and Wayland, explicitly enable login startup for default and portable
Profiles, restart and move the AppImage. Disable/remove the entry externally and
confirm passive launch does not re-enable it; use Enable again to restore it.
Test spaces, Unicode, percent, dollar, quote and backslash in executable names.
Preserve an unrelated same-name entry. Explicit `--data-dir` Profiles must not
register login startup. Repeat filesystem name checks on a case-sensitive volume
and an available case-folding volume; record unavailable volume types as pending.
