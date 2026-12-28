"""Bind the SDK build on the dev-launchers prerelease to its Xbox sources.

After build.ps1, run python tools/dev_bundle.py prepare build. The dev
Docker workflow checks both assets before extracting the Xbox files.
"""
import hashlib
import json
from pathlib import Path
import subprocess
import sys

import exe_files


ROOT = Path(__file__).resolve().parents[1]
INPUTS = ["plugin", "shared", "launcher", "party", "third_party/imgui", "third_party/fonts",
          "server/version.h", "build.ps1", "tools/sysdll.py", "tools/make_version.py"]


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def bundle(folder, prepare):
    # Git blobs are independent of Windows line endings and work in a shallow checkout.
    sources = sha(git("ls-tree", "-r", "-z", "HEAD", "--", *INPUTS))
    exe = (folder / "NetDisc360.exe").read_bytes()
    files = exe_files.rcdata(exe)
    for key, name in exe_files.FILES.items():
        if not files.get(key, b"").startswith(b"XEX2"):
            sys.exit("Missing or invalid Xbox file: " + name)
    manifest = folder / "dev-launchers.json"
    if prepare:
        commit = git("rev-parse", "HEAD").decode().strip()
        stamp = (ROOT / "shared/build_id.h").read_text()
        if git("status", "--porcelain", "--", *INPUTS) or f'NETDISC_COMMIT "{commit[:7]}"' not in stamp:
            sys.exit("Run build.ps1 from the clean dev commit first.")
        if files[113] != (folder / "NetDisc360.xex").read_bytes():
            sys.exit("The plugin inside NetDisc360.exe differs from the SDK output.")
        manifest.write_text(json.dumps({"commit": commit, "sources": sources, "sha256": sha(exe)}, indent=2) + "\n")
    info = json.loads(manifest.read_text())
    if info["sha256"] != sha(exe):
        sys.exit("NetDisc360.exe does not match dev-launchers.json. Check both release assets.")
    if info["sources"] != sources:
        sys.exit("Xbox sources changed. Rebuild and refresh dev-launchers as described in RELEASING.md.")
    print("Verified Xbox bundle from", info["commit"])
    print("NetDisc360.xex SHA-256", sha(files[113]))


if __name__ == "__main__":
    if len(sys.argv) != 3 or sys.argv[1] not in ("prepare", "verify"):
        sys.exit("Usage: python tools/dev_bundle.py prepare|verify <folder>")
    bundle(Path(sys.argv[2]), sys.argv[1] == "prepare")
