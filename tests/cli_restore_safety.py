"""Real CLI/archive safety checks, confined to disposable synthetic profiles."""
from __future__ import annotations

import argparse
import contextlib
import ctypes
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import uuid
import warnings
import zipfile


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--work-root", required=True, type=Path)
    args = parser.parse_args()
    parent = args.work_root.resolve()
    parent.mkdir(parents=True, exist_ok=True)
    root = parent / ("restore-safety-" + uuid.uuid4().hex)
    root.mkdir()
    results: list[dict] = []

    def fixture(name: str, members: list[tuple[str, bytes]]):
        profile = root / name
        world = profile / "saves" / "world"
        world.mkdir(parents=True)
        (profile / "config").mkdir()
        backups = profile / "backups" / "world"
        backups.mkdir(parents=True)
        (world / "sentinel").write_bytes(b"original live tree")
        (profile / "config" / "config.ini").write_text(
            "[Config1]\nConfigId=safety\nConfigName=Safety\n"
            f"SavePath={(profile / 'saves').as_posix()}\n"
            "WorldData=\nworld\nSynthetic world\n*\n"
            f"BackupPath={(profile / 'backups').as_posix()}\n"
            "ZipFormat=7z\nZipMethod=LZMA2\nZipLevel=1\nCpuThreads=1\n"
            "SmartBackup=2\nKeepCount=0\nCloudSyncEnabled=0\nRestoreBeforeBackup=0\n",
            encoding="utf-8",
        )
        archive = backups / "[Full]safety.zip"
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", UserWarning)
            with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as output:
                for name, content in members:
                    entry = zipfile.ZipInfo(name)
                    entry.create_system = 3
                    entry.external_attr = 0o600 << 16
                    output.writestr(entry, content, compress_type=zipfile.ZIP_DEFLATED)
        return profile, world, archive

    def run(profile: Path, archive: Path, command: str, *options: str):
        argv = [str(args.cli.resolve()), "--data-dir", str(profile), "--json", "--no-network",
                command, "--config", "safety", "--world", "world", "--backup", str(archive), *options]
        completed = subprocess.run(argv, capture_output=True, text=True, encoding="utf-8", timeout=45)
        payload = json.loads(completed.stdout)
        results.append({"command": argv, "exit": completed.returncode, "result": payload, "stderr": completed.stderr})
        return payload

    @contextlib.contextmanager
    def held(path: Path, mechanism: str):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"synthetic lock")
        if os.name == "nt":
            from ctypes import wintypes
            kernel = ctypes.WinDLL("kernel32", use_last_error=True)
            kernel.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                                          ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
            kernel.CreateFileW.restype = wintypes.HANDLE
            kernel.CloseHandle.argtypes = [wintypes.HANDLE]
            handle = kernel.CreateFileW(str(path), 0xC0000000, 0, None, 3, 0x80, None)
            if handle == wintypes.HANDLE(-1).value:
                raise ctypes.WinError(ctypes.get_last_error())
            try:
                yield
            finally:
                kernel.CloseHandle(handle)
        else:
            import fcntl
            with path.open("r+b") as lock:
                operation = fcntl.flock if mechanism == "flock" else fcntl.lockf
                operation(lock.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                try:
                    yield
                finally:
                    operation(lock.fileno(), fcntl.LOCK_UN)

    try:
        invalid = [
            ("duplicate", [("same", b"first"), ("same", b"second")]),
            ("ancestor", [("item", b"file"), ("item/child", b"child")]),
        ]
        if os.name == "nt":
            invalid += [("case", [("A.txt", b"upper"), ("a.txt", b"lower")]),
                        ("trailing-dot", [("file.txt.", b"must not be renamed")]),
                        ("device", [("NUL.txt", b"must not be a device")])]
        else:
            # Determine case behavior from this actual test volume.
            (root / "CaseProbe").write_bytes(b"probe")
            if (root / "caseprobe").exists():
                invalid += [("case", [("A.txt", b"upper"), ("a.txt", b"lower")])]
        nfc, nfd = "\u00e9.txt", "e\u0301.txt"
        (root / nfc).write_bytes(b"Unicode normalization probe")
        unicode_alias = (root / nfd).exists()
        if unicode_alias:
            invalid += [("unicode-alias", [(nfc, b"composed"), (nfd, b"decomposed")])]
        for name, members in invalid:
            profile, world, archive = fixture(name, members)
            assert run(profile, archive, "verify")["ok"] is False, name
            assert run(profile, archive, "restore", "--confirm")["ok"] is False, name
            assert (world / "sentinel").read_bytes() == b"original live tree", name
            assert sorted(p.name for p in world.iterdir()) == ["sentinel"], name

        profile, world, archive = fixture("valid", [("level.dat", b"restored"), ("region/r.0.0.mca", b"region")])
        preview = run(profile, archive, "restore", "--dry-run")
        assert preview["ok"] is True, preview
        assert (world / "sentinel").exists()
        if os.name == "nt":
            (world / "REGION").mkdir()
            (world / "REGION" / "existing").write_bytes(b"keep case-aliased directory contents")
        assert run(profile, archive, "restore", "--mode", "overwrite", "--confirm")["ok"] is True
        assert (world / "sentinel").read_bytes() == b"original live tree"
        assert (world / "region/r.0.0.mca").read_bytes() == b"region"
        if os.name == "nt":
            assert (world / "region/existing").read_bytes() == b"keep case-aliased directory contents"
        assert run(profile, archive, "restore", "--mode", "clean", "--confirm")["ok"] is True
        assert not (world / "sentinel").exists()
        assert (world / "level.dat").read_bytes() == b"restored"
        assert not list(world.parent.glob(".minebackup-restore-stage-*"))
        assert not list(world.parent.glob("*-MineBackup-Restore-Snapshot-*"))

        if not unicode_alias:
            profile, world, archive = fixture("unicode-distinct", [(nfc, b"composed"), (nfd, b"decomposed")])
            assert run(profile, archive, "restore", "--confirm")["ok"] is True
            assert (world / nfc).read_bytes() == b"composed"
            assert (world / nfd).read_bytes() == b"decomposed"

        for mechanism in (["windows"] if os.name == "nt" else ["fcntl", "flock"]):
            for nested in (False, True):
                profile, world, archive = fixture(f"occupied-{mechanism}-{nested}", [("level.dat", b"snapshot")])
                level = world / "nested" if nested else world
                level.mkdir(exist_ok=True)
                (level / "level.dat").write_bytes(b"live")
                with held(level / "session.lock", mechanism):
                    payload = run(profile, archive, "restore", "--dry-run")
                    assert payload["ok"] is False
                    assert any(d["eventId"] == "restore.world.occupied" for d in payload["diagnostics"]), payload
                assert (world / "sentinel").read_bytes() == b"original live tree"
                assert run(profile, archive, "restore", "--dry-run")["ok"] is True

        profile, world, archive = fixture("readonly", [("level.dat", b"snapshot")])
        lock = world / "session.lock"
        lock.write_bytes(b"unlocked readonly file")
        lock.chmod(stat.S_IREAD)
        try:
            assert run(profile, archive, "restore", "--dry-run")["ok"] is True
        finally:
            lock.chmod(stat.S_IREAD | stat.S_IWRITE)
        print(f"Restore safety CLI contracts passed ({len(results)} invocations).")
    except BaseException:
        (root / "results.json").write_text(json.dumps(results, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Failed synthetic fixtures retained: {root}")
        raise
    else:
        if root.parent.resolve() != parent or not root.name.startswith("restore-safety-"):
            raise RuntimeError("Refusing unsafe synthetic-fixture cleanup")
        shutil.rmtree(root)


if __name__ == "__main__":
    main()
