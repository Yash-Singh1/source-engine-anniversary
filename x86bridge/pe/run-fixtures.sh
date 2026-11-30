#!/bin/bash
set -euo pipefail

pe="$(cd "$(dirname "$0")" && pwd)"
root="$(dirname "$pe")"
fixtures=$(mktemp -d "${TMPDIR:-/tmp}/x86bridge-pe-fixtures.XXXXXXXX")
trap 'rm -rf "$fixtures"' EXIT

llvm="${LLVM_BIN:-/opt/homebrew/opt/llvm/bin}"
link="${LLD_LINK:-/opt/homebrew/opt/lld/bin/lld-link}"
for src in pe_fixture pe_fixture_dep; do
    "$llvm/clang" --target=i686-pc-windows-msvc -c "$root/tests/$src.S" -o "$fixtures/$src.obj"
done

cat > "$fixtures/fixture_dep.def" <<'DEF'
LIBRARY fixture_dep.dll
EXPORTS
    add42 @7
DEF
"$link" /dll /noentry /machine:x86 /safeseh:no "/def:$fixtures/fixture_dep.def" \
    "/out:$fixtures/fixture_dep.dll" "$fixtures/pe_fixture_dep.obj"

cat > "$fixtures/kernel.def" <<'DEF'
LIBRARY kernel32.dll
EXPORTS
    RaiseException@16
    RtlUnwind@16
DEF
"$llvm/llvm-dlltool" -m i386 -k -d "$fixtures/kernel.def" -l "$fixtures/kernel.lib"

cat > "$fixtures/fixture.def" <<'DEF'
LIBRARY fixture.dll
EXPORTS
    raise_probe
    fault_probe
    unwind_probe
    delay_probe
    thread_probe=_thread_probe@4
    forward_name=fixture_dep.add42
    forward_ordinal=fixture_dep.#7
DEF
"$link" /dll /entry:DllMain@12 /machine:x86 /safeseh:no /delayload:fixture_dep.dll \
    "/def:$fixtures/fixture.def" "/out:$fixtures/fixture.dll" \
    "$fixtures/pe_fixture.obj" "$fixtures/fixture_dep.lib" "$fixtures/kernel.lib"

X86BP_TEST_SOURCE="$root/tests/pe_fixture_tests.cpp" "$pe/run-tests.sh" --real "$fixtures"
