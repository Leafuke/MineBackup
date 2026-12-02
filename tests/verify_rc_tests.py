"""Fail CI when required RC contracts were silently omitted by configuration."""
import argparse
import json
import os
import sys
import subprocess

parser = argparse.ArgumentParser()
parser.add_argument("--build", required=True)
parser.add_argument("--config", default="Release")
args = parser.parse_args()
result = subprocess.run(
    ["ctest", "--test-dir", args.build, "-C", args.config, "--show-only=json-v1"],
    capture_output=True, text=True, check=True,
)
tests = {test["name"] for test in json.loads(result.stdout)["tests"]}
required = {"minebackup.data_core", "minebackup.i18n", "minebackup.cli.process_contract", "minebackup.cli.serve_contract",
            "minebackup.cli.restore_safety", "minebackup.phase_three.core", "minebackup.product_restore", "minebackup.runtime.archive_integration",
            "minebackup.retention.workflows"}
if os.name == "nt":
    required.add("minebackup.windows.failure_propagation")
if os.name != "nt":
    required.add("minebackup.process_lifecycle")
cache_path = os.path.join(args.build, "CMakeCache.txt")
with open(cache_path, encoding="utf-8") as cache_file:
    gui_enabled = "MINEBACKUP_BUILD_GUI:BOOL=ON" in cache_file.read()
if gui_enabled:
    required.add("minebackup.desktop_lifecycle")
    required.add("minebackup.phase_three.desktop")
    if sys.platform.startswith("linux"):
        required.add("minebackup.desktop_portal")
    elif sys.platform == "darwin":
        required.add("minebackup.mac_desktop_bridge")
missing = required - tests
if missing:
    raise SystemExit(f"Required RC contracts are missing (check Python/7-Zip): {sorted(missing)}")
print(f"Required RC contracts registered: {sorted(required)}")
