"""Verify that a pruned local backup is still recoverable from rclone."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


CONFIG_ID = "51111111-1111-4111-8111-111111111111"


def run_cli(cli, profile, *args, env=None):
    result = subprocess.run(
        [cli, "--data-dir", str(profile), "--json", *args],
        capture_output=True, encoding="utf-8", timeout=60, env=env,
    )
    assert result.returncode == 0, (args, result.returncode, result.stdout, result.stderr)
    return json.loads(result.stdout)["data"]


def main():
    cli, seven_zip, rclone = (Path(arg).resolve() for arg in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix="mb-retention-rclone-") as directory:
        profile = Path(directory).resolve()
        world = profile / "server" / "world"
        world.mkdir(parents=True)
        (profile / "config").mkdir()
        remote = profile / "remote"
        remote.mkdir()
        rclone_config = profile / "rclone.conf"
        rclone_config.write_text(
            f"[retentionlocal]\ntype = alias\nremote = {remote.as_posix()}\n", encoding="utf-8",
        )
        env = dict(os.environ, RCLONE_CONFIG=str(rclone_config))
        (profile / "config" / "config.ini").write_text(
            f"[Config1]\nConfigName=Retention\nConfigId={CONFIG_ID}\nSavePath={world.parent.as_posix()}\n"
            f"WorldData=\nworld\nWorld\n*\nBackupPath={(profile / 'archives').as_posix()}\n"
            f"ZipProgram={seven_zip.as_posix()}\nZipFormat=7z\nZipLevel=1\nZipMethod=LZMA2\nCpuThreads=1\n"
            "KeepCount=1\nSmartBackup=1\nMaxSmartBackups=0\nSkipIfUnchanged=1\nUseLowPriority=0\n"
            "CloudSyncEnabled=1\nCloudSyncMode=1\nCloudSyncHistoryAfterUpload=1\n"
            f"RclonePath={rclone}\nRcloneRemotePath=retentionlocal:backups\n",
            encoding="utf-8",
        )

        backup_args = ("backup", "--config", CONFIG_ID, "--world", "world", "--comment")
        world_file = world / "level.dat"
        world_file.write_bytes(b"local payload")
        old = Path(run_cli(cli, profile, *backup_args, "0", env=env)["archivePath"])
        digest = hashlib.sha256(old.read_bytes()).digest()
        world_file.write_bytes(b"local payload" * 2)
        run_cli(cli, profile, *backup_args, "1", env=env)

        rows = json.loads((profile / "data" / "history.json").read_text(encoding="utf-8"))
        row = next(entry for entry in rows if entry["FileName"] == old.name)
        assert row["IsCloudArchived"] and not old.exists(), row
        subprocess.run([rclone, "copyto", row["CloudArchiveRemotePath"], old], check=True, timeout=60, env=env)
        assert hashlib.sha256(old.read_bytes()).digest() == digest
        run_cli(cli, profile, "--no-network", "verify", "--config", CONFIG_ID, "--world", "world", "--backup", str(old))


if __name__ == "__main__":
    main()
