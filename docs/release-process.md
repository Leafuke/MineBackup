# MineBackup release process

Normal pull requests and pushes build and test Windows, Linux and macOS
candidates. A `v1.17.0` tag starts one orchestration workflow; platform jobs
upload non-public candidate artifacts and never query or mutate the "latest"
GitHub Release.

The convergence job accepts only the seven fixed asset names (four desktop
assets plus Windows ZIP, Linux tar and Linux deb server assets), checks that the
annotated tag and every candidate refer to the same commit, and generates
`release-manifest.json`, `dependency-manifest.json` and `SHA256SUMS`. The only
publishing job uses the protected `release` environment. It uploads to a draft
for that exact tag and makes the draft public only after every upload succeeds.
A rerun can resume that same draft but refuses to modify an already-published
release.

The macOS 15 job builds and tests the candidate, then creates the signed DMG.
Both macOS 15 and 26 launch that DMG from a read-only mount. Assembly checks
the verified DMG's SHA-256 before it creates the release manifest.

The Windows desktop and CLI signing jobs post their SignPath request links in
their job summaries. If approval or download exceeds the 30-minute collection
window, finish approving the requests and rerun the collection job within the
same workflow run. It uses the original request IDs and the previously built
restore driver. Build artifacts are available for 14 days. The manual SignPath
test workflow offers an `exercise_retry` input to rehearse collection failure
and recovery using the test policy.

Curated bilingual Release notes are tracked in `docs/release-notes/vX.Y.Z.md`.
The publishing job reads the notes from the exact annotated tag and appends
the audited commit and platform-gate statement. When no versioned notes exist,
it retains the generic release summary.

A security-only missing-platform release must be started manually, select the
one omitted platform, provide a reason and pass the protected-environment
approval. The omission and reason are recorded in the release manifest. Normal
tag releases cannot use the waiver. The public Release notes also identify the
omitted platform and approved reason.

Before pushing the tag, confirm that the selected commit is the candidate that
passed the complete matrix:

```powershell
git switch develop
git status --short
git log -1 --oneline
git tag -a v1.17.0 -m "MineBackup 1.17.0"
git push origin v1.17.0
```

Package and platform-specific commands are in `packaging/windows/VERIFY.md`,
`packaging/linux/VERIFY.md` and `packaging/macos/VERIFY.md`. Cross-platform
acceptance must additionally create Full, Smart and Clean Restore fixtures with
both LZMA2 and zstd on each platform and restore each fixture on the other two
platforms. KnotLink is a release gate: run the strict protocol, command,
SDK-lifecycle and server-manager CTest targets on Windows, Ubuntu 24.04 and
macOS arm64. On Windows, additionally verify that an installed KnotLinkService
older than 3.2.0.0 triggers the startup update reminder, while 3.2.0.0 or newer
can be detected and started. With the matching Fabric 26.1 candidate mod,
check the v3 handshake, world binding, hot backup, hot restore and world
reopen on the desktop and with `serve`. Repeat the connection check after
disabling and re-enabling the integration and after restarting MineBackup.
Confirm that commands sent to the historical shared v2 endpoint create no task.

The failure-path acceptance is equally important: no installed server,
unknown/old version, refused connection, remote disconnect, repeated stop and
application exit must remain bounded. A server that does not expose ports 6370
and 6378 within 10 seconds must leave MineBackup interactive and display the
failure reason.


### Product-chain migration gate (phase three)

`release.yml` retains the simple codec smoke but additionally receives real
Full→Smart fixtures, history exports, state and records from Windows, Linux and
macOS. Each receiving OS runs `tests/cross_platform_product_restore.py`: explicit
shared-service history rebinding, packaged CLI verify/restore, path/byte comparison,
importance preservation and continuation of the imported Smart chain. Both LZMA2
and zstd are required for each of the three source OSes. Windows/Linux consume
an extracted CLI package; macOS consumes its same-build internal CLI and bundled
7zz, with no new public server asset. Fixture archives below `product-*` are
consumed by this gate, not the top-level ASCII codec loop.

The complete CTest suite remains a separate gate for Partial restores,
preservation, unsupported objects, locks and rollback. Archive integration
covers protection of retained archives, and `minebackup.retention.rclone`
checks local pruning with a recoverable cloud copy when rclone is available.
The standalone retention workflow suite and its crash-injection checks have
been retired. The receiving-platform jobs and manual desktop acceptance run
separately. See [phase-three evidence](phase-three-implementation-report-2026-11-15.md).
