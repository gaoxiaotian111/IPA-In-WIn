"""Check the files eligible for publication without reading local app data."""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SKIP = {".git", ".build", ".venv", ".archive", "app", "build", "dist", "__pycache__", ".vs", ".idea"}
FORBIDDEN = {
    ".ipa", ".ipsw", ".dmg", ".img4", ".im4p", ".trustcache", ".dylib", ".dll",
    ".exe", ".pdb", ".obj", ".o", ".so", ".a", ".lib", ".ttc", ".ttf", ".otf",
    ".sqlite", ".sqlite3", ".db", ".p12", ".pfx", ".pem", ".key", ".mobileprovision",
    ".zip", ".7z", ".tar", ".gz", ".pyc", ".log",
}
SECRETS = (
    re.compile(r"(?:gh[pousr]_|github_pat_)[A-Za-z0-9_]{20,}"),
    re.compile(r"(?<![A-Za-z0-9_-])sk-(?:proj-)?[A-Za-z0-9_-]{24,}"),
    re.compile(r"AKIA[0-9A-Z]{16}"),
    re.compile(r"-----BEGIN (?:RSA |EC |OPENSSH )?PRIVATE KEY-----"),
)
PERSONAL_PATH = re.compile(r"[A-Za-z]:[\\/]Users[\\/](?!Public[\\/]|<|USERNAME[\\/])[^\\/\s\"']+[\\/]")
MANIFEST = "SOURCE_MANIFEST.json"


def publication_files() -> list[Path]:
    # Only use this checkout's own Git metadata; never inherit a parent repo.
    if (ROOT / ".git").exists():
        result = subprocess.run(
            ["git", "-C", str(ROOT), "ls-files", "--cached", "--others", "--exclude-standard", "-z"],
            capture_output=True, check=True)
        return sorted({ROOT / p.decode("utf-8") for p in result.stdout.split(b"\0") if p})
    return sorted(p for p in ROOT.rglob("*")
                  if p.is_file() and not any(part in SKIP for part in p.relative_to(ROOT).parts))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verify-manifest", action="store_true")
    args = parser.parse_args()
    files = publication_files()
    errors = []
    for path in files:
        relative = path.relative_to(ROOT)
        if (any(part in SKIP or part.endswith((".app", ".framework", ".xcframework")) for part in relative.parts)
                or path.suffix.lower() in FORBIDDEN or path.name.startswith(("dyld_shared_cache", ".env"))
                or path.name in ("rootfs.tar", "rootfs.index")):
            errors.append(f"local or binary file: {relative}")
            continue
        if path.is_symlink():
            errors.append(f"symbolic link: {relative}")
            continue
        data = path.read_bytes()
        try:
            text = data.decode("utf-8")
        except UnicodeDecodeError:
            errors.append(f"non-text file: {relative}")
            continue
        if b"\0" in data or data[:4] in (b"\x7fELF", b"\xcf\xfa\xed\xfe", b"\xfe\xed\xfa\xcf") or data[:2] == b"MZ":
            errors.append(f"binary signature: {relative}")
        for number, line in enumerate(text.splitlines(), 1):
            if PERSONAL_PATH.search(line) or any(pattern.search(line) for pattern in SECRETS):
                # Report location only; never print the matched value.
                errors.append(f"review personal path or credential: {relative}:{number}")
    if args.verify_manifest:
        expected = json.loads((ROOT / MANIFEST).read_text("utf-8"))["files"]
        actual = {p.relative_to(ROOT).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
                  for p in files if p.name != MANIFEST}
        if actual != expected:
            errors.append("source manifest differs; regenerate it after intentional edits")
    for error in errors:
        print("FAIL", error)
    print(f"{'PASS' if not errors else 'FAIL'}: checked {len(files)} publication files")
    return bool(errors)


if __name__ == "__main__":
    raise SystemExit(main())
