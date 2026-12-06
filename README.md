# Source Engine - HL2 Anniversary Edition (bytematch)

This branch is the HL2 Anniversary Edition decomp kept byte-identical to Valve's retail build (Steam build 19307283, macOS i386, with Windows and Linux 32-bit tracked too). It only builds with the retail toolchains and isn't meant for playing; the playable macOS port is on [`main`](https://github.com/Yash-Singh1/source-engine-anniversary/tree/main).

## Verifying

Set up the toolchain and retail depot per [devtools/bytematch/toolchain/README.md](devtools/bytematch/toolchain/README.md), then rebuild the matched modules and compare them with retail:

```sh
devtools/bytematch/identity/ci.sh
```
