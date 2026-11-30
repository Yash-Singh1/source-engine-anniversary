"""Compare each RTBR import with the actual export directory of the guest build."""
from collections import defaultdict
import csv
import os
from pathlib import Path
import re
import subprocess

here = Path(__file__).resolve().parent
default_mod = here.parents[2] / "mods/rtbr/RaisingTheBarRedux_Release/bin"
mod = Path(os.environ.get("RTBR_BIN", default_mod))
llvm = Path(os.environ.get("LLVM_BIN", "/opt/homebrew/opt/llvm/bin"))
legacy = Path(os.environ.get("SOURCE_WIN32_BUILD", here.parents[2] / "win32-games2-build"))
libraries = ("tier0", "vstdlib")
images = ("client", "server", "gamepadui", "game_shader_dx6", "game_shader_dx9", "shadereditor_2013")

def readobj(mode, image):
    return subprocess.check_output([llvm / "llvm-readobj", mode, image], text=True)

def imports(image):
    names = defaultdict(set)
    for group in re.findall(r"^Import \{\n(.*?)^\}", readobj("--coff-imports", image), re.M | re.S):
        dll = re.search(r"^  Name: (.*)$", group, re.M)[1].lower()
        for symbol in re.findall(r"^  Symbol: (.*?) \((\d+)\)$", group, re.M):
            name, ordinal = symbol
            names[dll].add(name or "#" + ordinal)
    return names

def exports(image):
    output = readobj("--coff-exports", image)
    return set(re.findall(r"^  Name: (\S+)$", output, re.M))

def run():
    targets = {}
    for dll in libraries:
        current = here / "out/dll" / dll / (dll + ".dll")
        existing = legacy / dll / (dll + ".dll")
        names = exports(current)
        targets[dll + ".dll"] = (names, exports(existing) if existing.is_file() else set())
        sdk_path = here.parent / "docs" / f"sdk-{dll}-imports.tsv"
        with sdk_path.open() as sdk_file:
            sdk = {row["export"] for row in csv.DictReader(sdk_file, delimiter="\t")}
        print(f"  SDK {len(names & sdk)}/{len(sdk)}, missing {sorted(sdk - names)}, extra {sorted(names - sdk)}")
        os_imports = imports(current)
        print(dll, "exports =", len(names), "imports =", sorted((d, len(v)) for d, v in os_imports.items()))
        (here / "out" / (dll + "-imports.txt")).write_text(readobj("--coff-imports", current))
    with (here / "out/import-crosscheck.tsv").open("w") as output:
        rows = csv.writer(output, delimiter="\t", lineterminator="\n")
        rows.writerow(("image", "library", "import", "Clang G1", "earlier MSVC build"))
        union = {dll: set() for dll in targets}
        for image in images:
            for dll, names in imports(mod / (image + ".dll")).items():
                if dll not in targets:
                    continue
                current, existing = targets[dll]
                union[dll].update(names)
                print(image, dll, f"{len(names & current)}/{len(names)}", "missing", sorted(names - current))
                for name in sorted(names):
                    rows.writerow((image, dll, name, name in current, name in existing))
        for dll, names in union.items():
            current, existing = targets[dll]
            print(dll, f"all: {len(names & current)}/{len(names)} Clang, {len(names & existing)}/{len(names)} MSVC")

if __name__ == "__main__":
    run()
