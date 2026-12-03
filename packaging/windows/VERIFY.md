# Windows release verification

The phase-one restore safety gate also registers
`minebackup.windows.failure_propagation` (when PowerShell 7 is available) and
`minebackup.cli.restore_safety` (when Python 3 is available). The latter uses
disposable profiles, real ZIP archives and a separate lock-owning process.
`minebackup.data_core` covers staged commit/rollback failures, and
`minebackup.runtime.archive_integration` covers real 7z/ZIP legacy selections,
Full/Smart chains and preservation. Run CMake build/CTest with the desktop
and CLI-only presets. These checks do not replace native dialog and
tray acceptance. UI automation was explicitly skipped for the 2026-11-12 local
implementation; see `docs/phase-one-implementation-report-2026-11-12.md`.

Run the automated gate from a Developer PowerShell:

```powershell
cmake --preset windows-msvc-x64
cmake --build --preset windows-msvc-x64-release
ctest --preset windows-msvc-x64-release --output-on-failure
cmake --preset windows-msvc-x64-cli-only
cmake --build --preset windows-msvc-x64-cli-only-release
ctest --preset windows-msvc-x64-cli-only-release --output-on-failure
cmake --build --preset windows-msvc-x64-release --target check_msbuild_source_parity
msbuild .\MineBackup.sln /p:Configuration=Release /p:Platform=x64 /m

.\cmake\VerifyWindowsArtifact.ps1 -Executable .\x64\Release\MineBackup.exe
.\cmake\SmokeTestWindowsArtifact.ps1 -Executable .\x64\Release\MineBackup.exe
```

Repeat the artifact scripts against the SignPath result. They verify 1.17.0
VERSIONINFO, x64 GUI subsystem, both icons, the embedded font and 7-Zip,
absence of dynamic VC/UCRT imports, startup survival and immediate refusal of
the deprecated `--service` mode.

Complete the following on Windows 10 22H2 x64 and Windows 11:

1. Exercise open/save/folder dialogs, tray Open/Exit, a notification and both
   global hotkeys. A conflicting hotkey must retain successful peers and display
   only bindings actually registered; recovery of an old binding can also fail.
2. Enable current-user autostart and confirm there is exactly one `MineBackup`
   value under `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`, containing
   only the quoted current executable and `--autostart`. Move the executable,
   start normally and confirm MineBackup repairs the path and reports it.
3. Start two copies with one profile and confirm the second activates the first;
   two different `--data-dir` profiles must run independently.
4. Confirm there is no UI or API for installing/starting Service Mode. For an
   actual old MineBackup service, inspect the shown ImagePath, approve removal
   and UAC, and confirm the service is removed. Point a disposable test service
   at another executable and confirm MineBackup refuses to modify it.
5. Create and restore LZMA2/zstd Full, Smart and Clean Restore chains, then run
   the cross-platform fixture matrix from `docs/release-process.md`.

## Phase-two lifecycle gate

The desktop CTest suite includes `minebackup.desktop_lifecycle`, which uses
isolated profiles and non-GUI processes to test restart gating, save failures,
bounded handshakes, quoting, Profile identity and parent-exit ownership,
plus tray and authorization models.

Manual acceptance remains required for Explorer recovery, all hide entrances,
three-second passive window recovery and cold recreation, actual hotkey
conflicts, and visible/hidden restarts in installed, portable and explicit
Profile modes. No UI automation was executed for phase two; see
`docs/phase-two-implementation-report-2026-11-13.md`.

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

Verify both GUI and CLI with `cmake/VerifyWindowsManifest.ps1`; it reads the host
RT_MANIFEST/1 resource, not an embedded tool manifest. CTest product restore uses
a path deeper than 323 characters and runs the real tool/CLI. Repeat against the
extracted CLI ZIP. Also exercise an actual UNC share and separate source/backup
volumes. Long local tool cwd needs a short writable temporary directory; long
UNC cwd needs permission to create a temporary directory symbolic link. Do not
change global LongPathsEnabled to make the test pass. If per-directory case
sensitivity cannot be enabled by the test host, record that case as skipped.
