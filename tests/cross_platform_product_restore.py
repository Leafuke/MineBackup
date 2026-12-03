"""Consume product-generated chains through the receiving platform's packaged CLI."""
import argparse
from pathlib import Path
import os
import subprocess
import tarfile
import uuid
import zipfile

parser = argparse.ArgumentParser()
parser.add_argument("--fixtures", type=Path, required=True)
parser.add_argument("--platform", choices=("windows", "linux", "macos"), required=True)
parser.add_argument("--work-root", type=Path, required=True)
args = parser.parse_args()
root = args.work_root.resolve() / ("minebackup-product-" + uuid.uuid4().hex)
root.mkdir(parents=True)
own = args.fixtures.resolve() / args.platform
driver = own / ("restore-driver.exe" if args.platform == "windows" else "restore-driver")
tool = own / ("7za.exe" if args.platform == "windows" else "7zz")
package = root / "package"
package.mkdir()
if args.platform == "windows":
    with zipfile.ZipFile(own / "cli-package.zip") as archive:
        for item in archive.infolist():
            if not (package / item.filename).resolve().is_relative_to(package):
                raise SystemExit("Unsafe package member")
        archive.extractall(package)
    candidates = list(package.rglob("minebackup-cli.exe"))
elif args.platform == "linux":
    with tarfile.open(own / "cli-package.tar.gz") as archive:
        archive.extractall(package, filter="data")
    candidates = list(package.rglob("minebackup-cli"))
else:
    # macOS has no formal server asset: validate the same-commit internal CLI.
    candidates = [own / "minebackup-cli"]
if len(candidates) != 1:
    raise SystemExit("Expected exactly one receiving CLI")
cli = candidates[0]
if os.name != "nt":
    for binary in (driver, tool, cli):
        binary.chmod(binary.stat().st_mode | 0o111)
for source in ("windows", "linux", "macos"):
    for method in ("LZMA2", "zstd"):
        fixture = args.fixtures.resolve() / source / ("product-" + method)
        subprocess.run([str(driver), "consume", str(fixture), str(root / (source + "-" + method)), str(cli), str(tool)],
                       check=True, timeout=180)
print(f"Six product-chain migrations passed; evidence retained at {root}")
