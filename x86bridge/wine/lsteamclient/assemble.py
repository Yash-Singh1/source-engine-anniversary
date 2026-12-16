#!/usr/bin/env python3
"""Put together lsteamclient's source in Wine's dlls/lsteamclient.

    assemble.py --commit <proton commit> --digest <sha256> --cache <dir> --out <dir>

Valve's lsteamclient from Proton at the pinned commit, with notproton/ copied over it and
the patches applied, as NotProton's lsteamclient/fetch.sh does. Files whose bytes do not
change keep their mtime, so make rebuilds only what changed.
"""
import argparse
import filecmp
import hashlib
import shutil
import subprocess
import tempfile
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
NOTPROTON = HERE / "notproton"
OVERLAYS = ("steamclient_main.c", "unix_steam_input_manual.cpp", "unixlib.cpp")
SDK_HEADERS = ("steamtypes.h", "steamclientpublic.h", "steamnetworkingtypes.h", "steamuniverse.h")
PATCHES = (NOTPROTON / "serialized005.patch", HERE / "wow64-pointers.patch", HERE / "unix-libs.patch")


def tree_digest(root):
    """sha256 over the extracted files, since the tarball's bytes can change between downloads."""
    h = hashlib.sha256()
    for p in sorted(q for q in root.rglob("*") if q.is_file()):
        h.update(hashlib.sha256(str(p.relative_to(root)).encode()).digest())
        h.update(hashlib.sha256(p.read_bytes()).digest())
    return h.hexdigest()


def baseline(commit, digest, cache):
    base = cache / f"proton-{commit}"
    if not base.is_dir():
        cache.mkdir(parents=True, exist_ok=True)
        tarball = cache / f"proton-{commit}.tar.gz"
        if not tarball.is_file():
            url = f"https://codeload.github.com/ValveSoftware/Proton/tar.gz/{commit}"
            print(f"lsteamclient: fetching Proton {commit}")
            part = tarball.with_suffix(".part")
            with urllib.request.urlopen(url) as response, open(part, "wb") as out:
                shutil.copyfileobj(response, out)
            part.rename(tarball)
        staging = Path(tempfile.mkdtemp(dir=cache))
        subprocess.run(["tar", "xzf", tarball, "-C", staging, "--strip-components=1", "*/lsteamclient/"], check=True)
        (staging / "lsteamclient").rename(base)
        shutil.rmtree(staging)
    got = tree_digest(base)
    if got != digest:
        raise SystemExit(f"lsteamclient: {base} is not Proton {commit} (digest {got}, expected {digest}); "
                         "delete it to fetch again")
    return base


def sync(src, dst):
    """Make dst a copy of src, leaving files that are already identical untouched."""
    dst.mkdir(parents=True, exist_ok=True)
    for p in dst.rglob("*"):
        if p.is_file() and not (src / p.relative_to(dst)).is_file():
            p.unlink()
    for p in src.rglob("*"):
        q = dst / p.relative_to(src)
        if p.is_dir():
            q.mkdir(exist_ok=True)
        elif not q.is_file() or not filecmp.cmp(p, q, shallow=False):
            shutil.copy2(p, q)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--commit", required=True)
    parser.add_argument("--digest", required=True)
    parser.add_argument("--cache", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()

    base = baseline(args.commit, args.digest, args.cache)
    with tempfile.TemporaryDirectory(dir=args.cache) as work:
        tree = Path(work) / "lsteamclient"
        shutil.copytree(base, tree)
        for name in OVERLAYS:
            if not (tree / name).is_file():
                raise SystemExit(f"lsteamclient: {name} is not in Valve's tree, so it is not an overlay")
            shutil.copy2(NOTPROTON / name, tree / name)
        sdk = tree / "steamworks_sdk_165x"
        sdk.mkdir()
        for name in SDK_HEADERS:
            shutil.copy2(tree / "steamworks_sdk_165" / name, sdk / name)
        shutil.copy2(NOTPROTON / "steamworks_sdk_165x/isteamnetworkingsocketsserialized.h", sdk)
        for patch in PATCHES:
            subprocess.run(["patch", "-p1", "-s", "--forward", "-d", tree, "-i", patch], check=True)
        sync(tree, args.out)


if __name__ == "__main__":
    main()
