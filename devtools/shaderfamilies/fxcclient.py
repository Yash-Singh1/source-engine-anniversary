"""Drive fxcserver.exe (d3dx9_42 under Wine, headless) from Python."""
import os
import struct
import subprocess
from pathlib import Path

WORK = Path(os.environ["FXC_WORK"]).resolve()
WINE = os.environ.get("WINE64", "wine64")
# No display, audio or desktop integration drivers: nothing can open a window or take focus.
OVERRIDES = "winemac.drv=d;winex11.drv=d;wineandroid.drv=d;winecoreaudio.drv=d;winepulse.drv=d;" \
            "mscoree=d;mshtml=d;winemenubuilder.exe=d;explorer.exe=d;d3dx9_42=n;d3dcompiler_42=n;d3dcompiler_47=n"


def wine_env():
    env = dict(os.environ)
    env.update(WINEPREFIX=str(WORK / "prefix"), WINEDEBUG="-all", WINEDLLOVERRIDES=OVERRIDES,
               DISPLAY="", WINEARCH="win64")
    return env


def winpath(path):
    return "Z:" + str(Path(path).resolve()).replace("/", "\\")


def _s(text):
    data = text.encode("latin-1")
    return struct.pack("<I", len(data)) + data


class Server:
    def __init__(self):
        self.dll = WORK / "bin" / "d3dx9_42.dll"
        self.start()

    def start(self):
        self.proc = subprocess.Popen([str(WINE), str(WORK / "bin/fxcserver.exe"), winpath(self.dll)],
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=wine_env(),
                                     stderr=subprocess.DEVNULL)

    def _read(self, n):
        data = self.proc.stdout.read(n)
        if len(data) != n:
            raise RuntimeError("fxcserver exited")
        return data

    def request(self, op, directory, source, profile, defines):
        msg = struct.pack("<I", op) + _s(winpath(directory)) + _s(source) + _s(profile)
        msg += struct.pack("<I", len(defines)) + b"".join(_s(k) + _s(str(v)) for k, v in defines)
        try:
            return self._exchange(msg)
        except (OSError, RuntimeError):
            # The compiler crashed on this input: report it and continue with a fresh process.
            self.proc.kill()
            self.proc.wait()
            self.start()
            return 0x80004005, b"", "fxcserver crashed"

    def _exchange(self, msg):
        self.proc.stdin.write(msg)
        self.proc.stdin.flush()
        hr, = struct.unpack("<I", self._read(4))
        n, = struct.unpack("<I", self._read(4))
        out = self._read(n)
        n, = struct.unpack("<I", self._read(4))
        errors = self._read(n)
        return hr, out, errors.rstrip(b"\0").decode("latin-1")

    def compile(self, directory, source, profile, defines):
        return self.request(1, directory, source, profile, defines)

    def literal(self, directory, source, profile, defines, reference):
        op = 4 if b"D3DX9 Shader Compiler" in reference else 2
        return self.request(op, directory, source, profile, defines)

    def disassemble(self, code):
        self.proc.stdin.write(struct.pack("<II", 3, len(code)) + code)
        self.proc.stdin.flush()
        hr, = struct.unpack("<I", self._read(4))
        n, = struct.unpack("<I", self._read(4))
        listing = self._read(n)
        self._read(4)
        return listing.rstrip(b"\0").decode("latin-1")

    def close(self):
        self.proc.stdin.close()
        self.proc.wait()


class Pool:
    """N compile servers fed from a thread pool: pool.map(fn, items) where fn(server, item)."""

    def __init__(self, size):
        import queue
        self.free = queue.Queue()
        self.servers = [Server() for _ in range(size)]
        for server in self.servers:
            self.free.put(server)
        from concurrent.futures import ThreadPoolExecutor
        self.executor = ThreadPoolExecutor(size)

    def _run(self, fn, item):
        server = self.free.get()
        try:
            return fn(server, item)
        finally:
            self.free.put(server)

    def map(self, fn, items):
        return self.executor.map(lambda item: self._run(fn, item), items)

    def close(self):
        self.executor.shutdown()
        for server in self.servers:
            server.close()
