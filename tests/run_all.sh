#!/usr/bin/env bash
# Полный прогон перед релизом: сборка (0 предупреждений) -> экспорты == .def ->
# юнит-тесты -> harness x64/x86. Код возврата 0 = релиз разрешён.
set -uo pipefail
cd "$(dirname "$0")/.."
export TC_ONEDRIVE_TOOLCHAIN=${TC_ONEDRIVE_TOOLCHAIN:-/srv/work/tc_onedrive/toolchain/root}
WINE=${WINE:-/srv/work/tc_onedrive/wine/wine-run.sh}   # пустая строка = нативная Windows
fail=0
winpath() { local w="${1//\//\\}"; echo "Z:$w"; }
step() { echo; echo "=== $1"; }
winpath() { local w="${1//\//\\}"; echo "Z:$w"; }
run() { # $1 = exe (linux path), остальные — аргументы; вывод в build/last_run.log; код возврата — программы
  local exe="$1" win rc; win=$(winpath "$exe")
  if [ -n "$WINE" ]; then pkill -x wineserver >/dev/null 2>&1; sleep 1   # зависший wineserver от прошлого шага вешает старт
  timeout ${TMO:-300} "$WINE" "$win" "${@:2}" > build/last_run.log 2>&1; rc=$?
  else "$exe" "${@:2}" > build/last_run.log 2>&1; rc=$?; fi
  grep -E "FAIL|RESULT|page fault|PASS" build/last_run.log | grep -vE "^PASS" || true
  [ $rc -eq 0 ] || { echo "exit code $rc"; fail=$((fail+1)); }
  grep -q "FAIL\|page fault" build/last_run.log && { echo "FAIL/page fault in log"; fail=$((fail+1)); }
  return 0
}

step "build (both arch, 0 warnings)"
./build.sh > build/build.log 2>&1 || { echo "BUILD FAILED"; tail -20 build/build.log; fail=$((fail+1)); }
w=$(grep -cE "warning|error" build/build.log); echo "warnings/errors: $w"; [ "$w" = 0 ] || fail=$((fail+1))

step "exports == src/onedrive.def"
OD=$TC_ONEDRIVE_TOOLCHAIN/usr/bin/x86_64-w64-mingw32-objdump
for t in wfx64 wfx; do
  n=$("$OD" -p build/onedrive.$t | sed -n '/\[Ordinal\/Name Pointer\] Table/,/^$/p' | grep -E 'Fs[A-Za-z]+$' | awk '{print $NF}' | sort | wc -l)
  "$OD" -p build/onedrive.$t | sed -n '/\[Ordinal\/Name Pointer\] Table/,/^$/p' | grep -E 'Fs[A-Za-z]+$' | awk '{print $NF}' | sort | diff -q - <(grep -vE '^;|^EXPORTS|^\s*$' src/onedrive.def | sed 's/^\s*//' | sort) >/dev/null \
    && echo "onedrive.$t: $n exports OK" || { echo "onedrive.$t: EXPORTS MISMATCH"; fail=$((fail+1)); }
done

step "lint: no unbounded string concat (lstrcat/wcscat/strcat caused TC crash in rc5-rc10)"
if grep -nE "\b(lstrcatW|lstrcatA|lstrcat|wcscat|strcat|lstrcpyW|lstrcpyA|wcscpy|strcpy)\(" src/main.c src/setup.c src/graph.c src/auth.c src/util.c | grep -v "^\s*/\*" ; then
  echo "UNBOUNDED STRING OPS FOUND (use lstrcpynW / _snwprintf with size)"; fail=$((fail+1))
else echo "ok"; fi

step "unit tests"
bash tests/build_tests.sh >/dev/null 2>&1 || { echo "unit build failed"; fail=$((fail+1)); }
run "$PWD/build/test_unit.exe"
echo "--- graph (HTTP stubbed: resume/copy/upload)"
run "$PWD/build/test_graph.exe"

step "harness (plugin API) x64 + x86"
# Чистое состояние профиля: без сохранённых настроек/токенов тест не ждёт входа.
rm -rf "$HOME/.wine/drive_c/users/"*/AppData/Roaming/TCOneDrive 2>/dev/null || true
rm -rf /srv/work/tc_onedrive/wine/prefix/drive_c/users/*/AppData/Roaming/TCOneDrive 2>/dev/null || true
T=$TC_ONEDRIVE_TOOLCHAIN; export LD_LIBRARY_PATH=/srv/work/tc_onedrive/toolchain/hostlibs/usr/lib/x86_64-linux-gnu
"$T/usr/bin/x86_64-w64-mingw32-gcc" --sysroot="$T" -B"$T/usr/lib/gcc/x86_64-w64-mingw32/14-win32/" -O2 -w -Iinc -Isrc -o build/harness.exe tests/harness.c || fail=$((fail+1))
"$T/usr/bin/i686-w64-mingw32-gcc" --sysroot="$T" -B"$T/usr/lib/gcc/i686-w64-mingw32/14-win32/" -O2 -w -Iinc -Isrc -o build/harness32.exe tests/harness.c || fail=$((fail+1))
echo "--- onedrive.wfx64 (harness x64)"; run "$PWD/build/harness.exe" "$(winpath "$PWD/build/onedrive.wfx64")"
if [ -z "$WINE" ]; then   # нативная Windows: 32-битный harness тоже запускается
  echo "--- onedrive.wfx (harness x86)"; run "$PWD/build/harness32.exe" "$(winpath "$PWD/build/onedrive.wfx")"
else                       # Wine без wine32: x86-плагин проверяем загрузкой из x64-процесса нельзя — проверяем PE-заголовок
  file build/onedrive.wfx | grep -q "PE32 executable" && echo "onedrive.wfx: PE32 (x86) header OK" || { echo "onedrive.wfx: wrong PE"; fail=$((fail+1)); }
fi

echo; if [ "$fail" = 0 ]; then echo "ALL CHECKS PASSED — release allowed"; else echo "$fail CHECK GROUP(S) FAILED — release blocked"; fi
exit $fail
