#!/usr/bin/env bash
# Полный прогон перед релизом: сборка (0 предупреждений) -> экспорты == .def ->
# юнит-тесты -> harness x64/x86. Код возврата 0 = релиз разрешён.
set -uo pipefail
cd "$(dirname "$0")/.."
export TC_ONEDRIVE_TOOLCHAIN=${TC_ONEDRIVE_TOOLCHAIN:-/srv/work/tc_onedrive/toolchain/root}
WINE=${WINE:-/srv/work/tc_onedrive/wine/wine-run.sh}   # пустая строка = нативная Windows
fail=0
step() { echo; echo "=== $1"; }
run() { # $1 = exe (linux path)
  local exe="$1" win; win="Z:$(echo "$exe" | sed 's#/#\\#g')"
  if [ -n "$WINE" ]; then timeout ${TMO:-300} "$WINE" "$win" "${@:2}" || fail=$((fail+1))
  else "$exe" "${@:2}" || fail=$((fail+1)); fi
}

step "build (both arch, 0 warnings)"
./build.sh > build/build.log 2>&1 || { echo "BUILD FAILED"; tail -20 build/build.log; fail=$((fail+1)); }
w=$(grep -cE "warning|error" build/build.log); echo "warnings/errors: $w"; [ "$w" = 0 ] || fail=$((fail+1))

step "exports == src/onedrive.def"
OD=$TC_ONEDRIVE_TOOLCHAIN/usr/bin/x86_64-w64-mingw32-objdump
for t in wfx64 wfx; do
  n=$("$OD" -p build/onedrive.$t | sed -n '/\[Ordinal\/Name Pointer\] Table/,/^$/p' | grep -E '^Fs' | awk '{print $NF}' | sort | wc -l)
  "$OD" -p build/onedrive.$t | sed -n '/\[Ordinal\/Name Pointer\] Table/,/^$/p' | grep -E '^Fs' | awk '{print $NF}' | sort | diff -q - <(grep -vE '^;|^EXPORTS|^\s*$' src/onedrive.def | sed 's/^\s*//' | sort) >/dev/null \
    && echo "onedrive.$t: $n exports OK" || { echo "onedrive.$t: EXPORTS MISMATCH"; fail=$((fail+1)); }
done

step "unit tests"
bash tests/build_tests.sh >/dev/null 2>&1 || { echo "unit build failed"; fail=$((fail+1)); }
run "$PWD/build/test_unit.exe" | grep -E "FAIL|RESULT|page fault"

step "harness (plugin API) x64 + x86"
T=$TC_ONEDRIVE_TOOLCHAIN; export LD_LIBRARY_PATH=/srv/work/tc_onedrive/toolchain/hostlibs/usr/lib/x86_64-linux-gnu
"$T/usr/bin/x86_64-w64-mingw32-gcc" --sysroot="$T" -B"$T/usr/lib/gcc/x86_64-w64-mingw32/14-win32/" -O2 -w -Iinc -Isrc -o build/harness.exe tests/harness.c || fail=$((fail+1))
for p in onedrive.wfx64 onedrive.wfx; do
  echo "--- $p"; run "$PWD/build/harness.exe" "Z:$(echo "$PWD/build/$p" | sed 's#/#\\#g')" | grep -E "FAIL|RESULT|page fault"
done

echo; if [ "$fail" = 0 ]; then echo "ALL CHECKS PASSED — release allowed"; else echo "$fail CHECK GROUP(S) FAILED — release blocked"; fi
exit $fail
