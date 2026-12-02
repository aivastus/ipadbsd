#!/usr/bin/env python3
"""Verify the A5 port snapshot against a NetBSD tree or this repository.

The port lives here as data: new files in tools/ are copied into a NetBSD tree
by build-a5-ramdisk.sh, and tools/patch-apple-a5-net.py applies the changes to
upstream files.  tools/netbsd-a5-port.manifest records the upstream commit and
the sha256 of every file that results, so a build host that has drifted (a
hand edit on d13, a half-applied patch, a stale copy in tools/) is caught
instead of quietly producing a different kernel.

    tools/verify-a5-port.py --src /usr/src/netbsd   # check a build-host tree
    tools/verify-a5-port.py --repo                  # check tools/ copies
    tools/verify-a5-port.py --write --src TREE      # refresh the hashes

--src also checks that the tree is checked out at the recorded upstream commit
(use --allow-other-base to only warn) and reports A5 source files that the
manifest does not know about, i.e. work that was never captured here.
"""

import argparse
import hashlib
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
MANIFEST = pathlib.Path(__file__).resolve().parent / "netbsd-a5-port.manifest"

# Where build-a5-ramdisk.sh sends each tree path from this repository.
SHIPPED = (
    ("sys/arch/arm/apple/", "tools/"),
    ("sys/arch/evbarm/conf/", "tools/conf/"),
    ("sys/arch/evbarm/dts/", "tools/dts/"),
)


def sha256(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_manifest(path):
    upstream = None
    entries = []
    for line in path.read_text().splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("upstream "):
            upstream = line.split(None, 1)[1]
            continue
        digest, name = line.split(None, 1)
        entries.append((name, digest))
    return upstream, entries


def repo_path(tree_path):
    for prefix, dest in SHIPPED:
        if tree_path.startswith(prefix):
            return ROOT / dest / tree_path[len(prefix) :]
    return None


def git_head(src):
    try:
        out = subprocess.run(
            ["git", "-C", str(src), "rev-parse", "HEAD"],
            capture_output=True,
            text=True,
            check=True,
        )
        return out.stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return None


def check_tree(src, upstream, entries, allow_other_base):
    failures = 0
    head = git_head(src)
    if head is None:
        print(f"note: {src} is not a git checkout; commit not checked")
    elif head != upstream:
        msg = f"tree is at {head}, manifest records {upstream}"
        if allow_other_base:
            print(f"WARN  {msg}")
        else:
            print(f"FAIL  {msg}")
            failures += 1

    for name, digest in entries:
        path = src / name
        if not path.is_file():
            print(f"MISSING  {name}")
            failures += 1
        elif sha256(path) != digest:
            print(f"DIFF     {name}")
            failures += 1

    known = {name for name, _ in entries}
    apple = src / "sys/arch/arm/apple"
    if apple.is_dir():
        for path in sorted(apple.iterdir()):
            if not path.is_file():
                continue
            if path.name.startswith(("apple_a5_", "apple_clcd")):
                rel = f"sys/arch/arm/apple/{path.name}"
                if rel not in known:
                    print(f"UNRECORDED  {rel}")
                    failures += 1

    print(
        f"{len(entries)} recorded files under {src}: "
        f"{len(entries) - failures if failures <= len(entries) else 0} ok, "
        f"{failures} problem(s)"
    )
    return failures


def check_repo(entries):
    failures = 0
    shipped = patched = 0
    for name, digest in entries:
        path = repo_path(name)
        if path is None:
            patched += 1
            continue
        shipped += 1
        if not path.is_file():
            print(f"MISSING  {path.relative_to(ROOT)} (for {name})")
            failures += 1
        elif sha256(path) != digest:
            print(f"DIFF     {path.relative_to(ROOT)} (for {name})")
            failures += 1

    print(
        f"{shipped} shipped file(s) checked, {patched} patched upstream "
        f"file(s) covered by tools/patch-apple-a5-net.py: "
        f"{failures} problem(s)"
    )
    return failures


def write_hashes(src, entries, manifest):
    text = manifest.read_text()
    out = []
    updated = 0
    for line in text.splitlines(keepends=True):
        stripped = line.strip()
        if (
            stripped
            and not stripped.startswith("#")
            and not stripped.startswith("upstream ")
        ):
            name = stripped.split(None, 1)[1]
            path = src / name
            if not path.is_file():
                raise SystemExit(f"{path}: not found; cannot record")
            digest = sha256(path)
            out.append(f"{digest}  {name}\n")
            updated += 1
        else:
            out.append(line)
    manifest.write_text("".join(out))
    print(f"recorded {updated} hash(es) from {src}")
    return 0


def main():
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument(
        "--src",
        default="/usr/src/netbsd",
        help="NetBSD source tree (default /usr/src/netbsd)",
    )
    ap.add_argument(
        "--repo",
        action="store_true",
        help="check the tools/ copies here instead of a tree",
    )
    ap.add_argument(
        "--write", action="store_true", help="rewrite the manifest hashes from --src"
    )
    ap.add_argument(
        "--allow-other-base",
        action="store_true",
        help="warn instead of failing when the tree is at another commit",
    )
    ap.add_argument(
        "--manifest",
        type=pathlib.Path,
        default=MANIFEST,
        help="manifest to read or write (default: next to this script)",
    )
    args = ap.parse_args()

    upstream, entries = parse_manifest(args.manifest)
    if not entries:
        raise SystemExit(f"{args.manifest}: no entries")

    if args.write:
        return write_hashes(pathlib.Path(args.src), entries, args.manifest)

    if args.repo:
        failures = check_repo(entries)
    else:
        failures = check_tree(
            pathlib.Path(args.src), upstream, entries, args.allow_other_base
        )
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
