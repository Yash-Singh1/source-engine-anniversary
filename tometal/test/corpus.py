"""Read Source VPKs and VCS files without extracting anything into the game."""
import argparse
import bz2
import hashlib
import io
import lzma
import re
import struct
import subprocess
import tempfile
from collections import Counter
from pathlib import Path


def read(f, n):
	data = f.read(n)
	if len(data) != n:
		raise ValueError("short read")
	return data


def unpack(f, fmt):
	return struct.unpack(fmt, read(f, struct.calcsize(fmt)))


def strings(tree):
	while True:
		end = tree.getvalue().index(b"\0", tree.tell())
		name = read(tree, end - tree.tell() + 1)[:-1]
		if not name:
			return
		yield name.decode("utf-8", errors="surrogateescape")


def archive(path):
	with path.open("rb") as f:
		magic, version, size = unpack(f, "<III")
		if magic != 0x55AA1234 or version not in (1, 2):
			raise ValueError(f"{path}: unsupported VPK header")
		if version == 2:
			read(f, 16)
		tree = io.BytesIO(read(f, size))
		base = f.tell()
		for ext in strings(tree):
			for folder in strings(tree):
				for stem in strings(tree):
					_, pre, part, offset, length, end = unpack(tree, "<IHHIIH")
					if end != 65535:
						raise ValueError(f"{path}: bad VPK entry")
					head = read(tree, pre)
					name = (stem + "." + ext).lower()
					if name.endswith(".vcs") or name == "glshaders.cfg":
						if part == 0x7fff or not length:
							f.seek(base + offset)
							yield name, head + read(f, length)
						else:
							chunk = path.with_name(f"{path.stem[:-4]}_{part:03}.vpk")
							with chunk.open("rb") as data:
								data.seek(offset)
								yield name, head + read(data, length)


def sources(roots):
	for root in roots:
		if not root.exists():
			raise FileNotFoundError(root)
		for path in sorted(root.rglob("*")) if root.is_dir() else [root]:
			name = path.name.lower()
			if name.endswith(".vcs") or name == "glshaders.cfg":
				yield name, path.read_bytes()
			elif name.endswith(".vpk") and not re.search(r"_\d{3}\.vpk$", name):
				yield from archive(path)


def blocks(f):
	while True:
		size, = unpack(f, "<I")
		if size == 0xffffffff:
			return
		kind = size >> 30
		data = read(f, size & 0x3fffffff)
		if kind == 0:
			data = bz2.decompress(data)
		elif kind == 1:
			# Valve header followed by LZMA properties and raw stream.
			magic, actual, packed = struct.unpack_from("<4sII", data)
			if magic != b"LZMA" or packed != len(data) - 17:
				raise ValueError("invalid LZMA block")
			header = data[12:17] + struct.pack("<Q", actual)
			data = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE).decompress(header + data[17:])
			if len(data) != actual:
				raise ValueError("short LZMA block")
		elif kind != 2:
			raise ValueError("unknown VCS compression")
		block = io.BytesIO(data)
		while block.tell() < len(data):
			index, size = unpack(block, "<II")
			yield index, read(block, size)


def combos(data, aliases, wanted, sample):
	f = io.BytesIO(data)
	version, _, dynamic, _, _, count, _ = unpack(f, "<7I")
	if version not in (5, 6):
		raise ValueError(f"unsupported VCS version {version}")
	records = [unpack(f, "<II") for i in range(count)]
	if version == 6:
		for i in range(unpack(f, "<I")[0]):
			dst, src = unpack(f, "<II")
			aliases[dst * dynamic] = src * dynamic
	records.pop()  # sentinel
	if sample or sample is None:
		required = {aliases.get(base, base) for base in wanted}
		if sample:
			required.update(static * dynamic for static, _ in records[::max(1, len(records) // sample)][:sample])
		records = [(static, offset) for static, offset in records if static * dynamic in required]
	for static, offset in records:
		f.seek(offset)
		for index, code in blocks(f):
			yield static * dynamic + index if version == 6 else index, code


def pairs(data):
	for record in re.findall(rb"\{([^{}]+)\}", data):
		row = dict(re.findall(rb'"(\w+)"\s*"([^"]*)"', record))
		if row:
			yield tuple((row[s].decode().lower(), int(row[s+b"_static"]), int(row[s+b"_dynamic"])) for s in (b"vs", b"ps"))


def collect(args):
	files, configs, seen = [], [], set()
	versions = Counter()
	for name, data in sources(args.paths):
		if name.endswith(".cfg"):
			configs.extend(pairs(data))
			continue
		version, = struct.unpack_from("<I", data)
		versions[version] += 1
		key = (name, hashlib.sha256(data).digest())
		if version in (5, 6) and key not in seen:
			seen.add(key)
			files.append((name[:-4], data))
	return versions, files, configs


def extract(args):
	name, data, wanted, sample = args
	stride, = struct.unpack_from("<I", data, 8)
	# glshaders.cfg stores a static base, while the VCS directory uses a static ID.
	# Resolve each file independently because mounted versions may have different strides.
	bases = {(base, dyn): base // stride * stride for base, dyn in wanted if 0 <= dyn < stride}
	aliases, records = {}, {}
	try:
		for index, code in combos(data, aliases, bases.values(), sample):
			records[index] = code
	except (ValueError, OSError, lzma.LZMAError) as error:
		raise ValueError(f"{name}: {error}") from error
	refs = {}
	for (base, dynamic), aligned in bases.items():
		index = aliases.get(aligned, aligned) + dynamic
		if index in records:
			refs[base, dynamic] = index
	if sample is None:
		records = {i:records[i] for i in refs.values()}
	elif sample and records:
		indices = sorted(records)
		keep = set(refs.values())
		keep.update(indices[::max(1, len(records) // sample)][:sample])
		records = {i:records[i] for i in sorted(keep)}
	return name, struct.unpack_from("<I", data, 16)[0], records, refs


def write_jobs(args, output):
	from concurrent.futures import ProcessPoolExecutor
	import os
	versions, files, configs = collect(args)
	wanted = {}
	for pair in configs:
		for name, base, dynamic in pair:
			wanted.setdefault(name, set()).add((base, dynamic))
	print(f"VCS files by version {dict(versions)}, v5/v6 files after deduplication {len(files)}, pairs {len(configs)}", flush=True)
	total, fallback = 0, 0
	keys, lookup = {}, {}
	jobs = [(name, data, wanted.get(name, ()), args.sample) for name, data in files
			if args.sample is not None or name in wanted]
	with ProcessPoolExecutor(max_workers=max(1, os.cpu_count() - 4)) as pool:
		for mounted in (False, True):
			if mounted:
				unresolved = {name: [(base, dyn) for base, dyn in entries if (name, base, dyn) not in lookup]
							  for name, entries in wanted.items()}
				if not any(unresolved.values()):
					break
				jobs = [(n[:-4], data, unresolved[n[:-4]], None) for n, data in sources(args.mount)
						if n.endswith(".vcs") and unresolved.get(n[:-4]) and data[0] in (5, 6)]
			for name, centroid, records, refs in pool.map(extract, jobs):
				total += len(records)
				if mounted:
					fallback += len(records)
				ids = {}
				for index, code in records.items():
					mask = centroid if code[2:4] == b"\xff\xff" else 0
					digest = (hashlib.sha256(code).digest(), mask)
					if digest not in keys:
						keys[digest] = len(keys)
						label = f"{name} {index}".encode()
						output.write(struct.pack("<III", len(label), len(code), mask) + label + code)
					ids[index] = keys[digest]
				for ref, index in refs.items():
					lookup.setdefault((name, *ref), ids[index])
	output.write(bytes(12))
	missing = 0
	for pair in configs:
		if all(s in lookup for s in pair):
			output.write(struct.pack("<II", *(lookup[s] for s in pair)))
		else:
			print("Missing pair", pair)
			missing += 1
	print(f"{total} combos (including {fallback} mounted), {len(keys)} unique jobs, {missing} unresolved pairs", flush=True)
	return missing


def main():
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument("paths", nargs="+", type=Path)
	selection = parser.add_mutually_exclusive_group()
	selection.add_argument("--sample", type=int, default=0, help="combos per file plus all pairs (default all combos)")
	selection.add_argument("--pairs-only", action="store_true", help="check only programs referenced by glshaders.cfg")
	parser.add_argument("--mount", action="append", type=Path, default=[], help="fallback shader path for unresolved pairs")
	parser.add_argument("--runner", type=Path, required=True)
	parser.add_argument("--translate-only", action="store_true")
	args = parser.parse_args()
	if args.sample < 0:
		parser.error("--sample must be nonnegative")
	if args.pairs_only:
		args.sample = None
	with tempfile.TemporaryFile() as jobs:
		missing = write_jobs(args, jobs)
		jobs.seek(0)
		cmd = [args.runner.resolve()]
		if args.translate_only:
			cmd.append("--translate-only")
		return subprocess.call(cmd, stdin=jobs) or int(bool(missing))


if __name__ == "__main__":
	raise SystemExit(main())
