# macOS 15+ native desktop verification

These checks run on real Apple Silicon hosts. The Windows development machine
does not attempt to cross-compile or emulate AppKit.

## Phase-two noninteractive gate

The required `minebackup.mac_desktop_bridge` injects launch origin, notification
authorization callbacks and a clock; it tests revocation, queue bounds/expiry
and late callbacks without creating windows or requesting system permission.
`minebackup.desktop_lifecycle` covers shared policy and recovery models. Run
both in the full native CTest suite. Login Apple Events, normal Finder/Dock
launches, real permission changes, menu-bar reachability and native panels
remain separate manual acceptance; no phase-two UI automation was executed.
See `docs/phase-two-implementation-report-2026-11-13.md`.

## Build, architecture and bundle

```bash
brew install cmake sevenzip
cmake --preset macos-arm64 -DBUILD_TESTING=ON
cmake --build build/macos-arm64 --parallel 3
ctest --preset macos-arm64 --output-on-failure

app=build/macos-arm64/bin/MineBackup.app
plutil -lint "$app/Contents/Info.plist"
test "$(plutil -extract CFBundleIdentifier raw "$app/Contents/Info.plist")" = io.github.leafuke.MineBackup
test "$(plutil -extract CFBundleIconFile raw "$app/Contents/Info.plist")" = MineBackup.icns
test "$(plutil -extract CFBundleShortVersionString raw "$app/Contents/Info.plist")" = 1.17.0
test "$(plutil -extract LSMinimumSystemVersion raw "$app/Contents/Info.plist")" = 15.0
test -s "$app/Contents/Resources/MineBackup.icns"
test -s "$app/Contents/Resources/en.lproj/InfoPlist.strings"
test -s "$app/Contents/Resources/zh-Hans.lproj/InfoPlist.strings"
lipo -info "$app/Contents/MacOS/MineBackup"
codesign --force --sign - --timestamp=none "$app"
codesign --verify --strict --verbose=2 "$app"
```

`lipo` must report only `arm64`. The release workflow builds and runs CTest on
macOS 15. The macOS 26 SDK workflow runs the same build and tests on changes to
macOS native code, build definitions or packaging. For a manual SDK check,
run **macOS Native Desktop Validation** with `sdk_only` enabled.

For phase-one restore safety, make Python 3 and a verified 7z/7zz available and
run `minebackup.cli.restore_safety`, `minebackup.data_core` and
`minebackup.runtime.archive_integration` on both default APFS and a case-sensitive
APFS volume. The ZIP contract determines Unicode normalization and case aliases
from the actual fixture volume; root/nested locks use separate processes for
`fcntl` and `flock`. Verify directory ownership and ACL preservation on macOS.
These branches have not been executed by the Windows development host.

## Build and mount the DMG

On macOS 15 arm64, build the pinned 7-Zip ZS source and package from the inside
out:

```bash
git init build/7zip-zstd
git -C build/7zip-zstd remote add origin https://github.com/mcmilk/7-Zip-zstd.git
git -C build/7zip-zstd fetch --depth 1 origin 07f03a46ef7642bf9ace70070d8874d2b92b4e70
git -C build/7zip-zstd checkout --detach FETCH_HEAD
bash packaging/macos/build-sevenzip.sh build/7zip-zstd build/package-inputs/7zz
MINEBACKUP_CODESIGN_IDENTITY=- bash packaging/macos/build-dmg.sh \
  build/macos-arm64/bin/MineBackup.app build/package-inputs/7zz build/release 1.17.0

dmg=build/release/MineBackup-1.17.0-macos-arm64.dmg
checksum="$(shasum -a 256 "$dmg")"
bash packaging/macos/smoke-dmg.sh "$dmg" "${checksum%% *}" build/macos-arm64/smoke.log
```

Run the smoke script on macOS 15 and 26 with the same DMG and SHA-256 from the
build job. The script mounts the image read-only, verifies the signature and
launches the app with an isolated profile. Release assembly checks that hash
again before generating the release manifest.

The packaging script signs the nested `7zz`, main executable and `.app` in that
order and never uses `codesign --deep`. For manual acceptance, mount the DMG,
copy the app to `/Applications`, launch, then detach it. The package is ad-hoc
signed but not notarized: document only **Privacy & Security → Open Anyway**.
Do not disable Gatekeeper or suggest `xattr`.

## Read-only app and data locations

```bash
profile="$(mktemp -d)/MineBackupProfile"
chmod -R a-w "$app"
"$app/Contents/MacOS/MineBackup" --data-dir "$profile"
```

Confirm config, data, state, cache, runtime, tools and logs are created only in
the external profile or standard Library directories. No file inside `.app`
may be created or modified.

## Native desktop acceptance

1. Confirm Finder and the Dock show the MineBackup icon rather than the generic
   application icon. Exercise open-file, open-folder and save-file panels in
   both English and Simplified Chinese. Verify the title, prompt, buttons and
   standard sidebar locations follow the selected/system language, aliases
   resolve, and cancellation does not change the selected path.
2. Open an HTTPS URL, open a folder and reveal a backup in Finder through
   NSWorkspace.
3. Trigger a notification. Test the first authorization prompt, allowed state,
   denied state and foreground presentation; each state must be distinct in the
   capability panel.
4. Create and remove the NSStatusItem. Confirm Open activates and focuses the
   GLFW window and Exit performs the normal coordinated shutdown.
5. Bind backup and restore hotkeys, then attempt a conflicting binding. The old
   pair must remain active after the failed reconfiguration.
6. Move `MineBackup.app` outside Applications and verify launch-at-login reports
   a location requirement. Move it to `/Applications`, enable it, test
   `Enabled`, `RequiresApproval` and revoked states, and use the in-app button to
   open Login Items settings.
7. With login startup enabled, log out and back in.
   Confirm the `keyAELaunchedAsLogInItem` event follows the same login/silent
   startup policy as `--autostart` (no removed SpecialConfig execution). A normal Finder launch must not be treated as
   an autostart launch.
8. Mark the app read-only and repeat launch, tray, dialogs, notification and
   login-item status checks.

## Sanitizer pass

On a macOS 15 development host, build a separate candidate and repeat the
startup/exit, dialogs, tray and notification smoke:

```bash
cmake -S . -B build/macos-asan -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0 \
  -DCMAKE_CXX_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer' \
  -DCMAKE_OBJCXX_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=address,undefined'
cmake --build build/macos-asan --parallel
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
  build/macos-asan/bin/MineBackup.app/Contents/MacOS/MineBackup \
  --data-dir "$(mktemp -d)/profile"
```

There must be no AppKit main-thread violations, Objective-C lifetime failures,
AddressSanitizer errors or UndefinedBehaviorSanitizer errors.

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

Repeat filesystem name checks on default and case-sensitive APFS, including
case-only and NFC/NFD names and prospective storage collisions. Check save type
filters through NSSavePanel, final overwrite confirmation, hidden/minimized task
notifications and permission revocation. The DMG remains arm64/ad-hoc signed and
not notarized; this change does not provide a new CLI server distribution.
