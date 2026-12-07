#!/usr/bin/env bash
# Сборка WFX-плагина OneDrive: build/onedrive.wfx (x86) и build/onedrive.wfx64 (x64).
#
# ВАЖНО (WFX SDK, 64_bit_support.htm): Total Commander определяет разрядность плагина
# ПО РАСШИРЕНИЮ: .wfx  = 32-битный, .wfx64 = 64-битный. Оба файла должны иметь одно
# имя и лежать в одном каталоге. Файл *.wfx с 64-битным содержимым TC отвергает с
# сообщением "этот плагин только 32-битный".
#
# Варианты окружения:
#  1. системный mingw-w64 (apt install mingw-w64) — компиляторы в PATH;
#  2. распакованный без root в ../toolchain (см. skills/onedrive-wfx-build/SKILL.md):
#     build.sh сам подставит sysroot/LD_LIBRARY_PATH;
#  3. переменная TC_ONEDRIVE_TOOLCHAIN=/path/to/root — каталог распакованных .deb.
set -euo pipefail
cd "$(dirname "$0")"

CC64=x86_64-w64-mingw32-gcc
CC86=i686-w64-mingw32-gcc
SYSROOT=""
B64=""
B86=""
LDLP=""

find_toolchain() {
  # 1) системный компилятор?
  if command -v "$CC64" >/dev/null 2>&1 && echo 'int main(void){return 0;}' \
     | "$CC64" -x c -shared -o /dev/null - 2>/dev/null; then return 0; fi
  # 2) локальная распаковка
  local root="${TC_ONEDRIVE_TOOLCHAIN:-}"
  if [ -z "$root" ]; then
    for cand in ../toolchain/root ./toolchain/root "$HOME/toolchain/mingw/root"; do
      [ -x "$cand/usr/bin/x86_64-w64-mingw32-gcc-14-win32" ] || [ -x "$cand/usr/bin/x86_64-w64-mingw32-gcc" ] && root="$(cd "$cand" && pwd)" && break
    done
  fi
  [ -n "$root" ] || { echo "mingw-w64 не найден: установите пакет mingw-w64 или задайте TC_ONEDRIVE_TOOLCHAIN" >&2; exit 1; }
  root="$(cd "$root" && pwd)"
  export PATH="$root/usr/bin:$PATH"
  [ -x "$CC64" ] || ln -sf "$(basename "$(ls "$root"/usr/bin/x86_64-w64-mingw32-gcc-*-win32 | head -1)")" "$root/usr/bin/$CC64"
  [ -x "$CC86" ] || ln -sf "$(basename "$(ls "$root"/usr/bin/i686-w64-mingw32-gcc-*-win32 | head -1)")" "$root/usr/bin/$CC86"
  SYSROOT="--sysroot=$root"
  B64="-B$root/usr/lib/gcc/x86_64-w64-mingw32/14-win32/"
  B86="-B$root/usr/lib/gcc/i686-w64-mingw32/14-win32/"
  # runtime-зависимости cc1 (libisl/libmpc/libmpfr), если они не системные
  local hostlibs
  for cand in "$root/../hostlibs" "$root/hostlibs"; do
    [ -d "$cand" ] && hostlibs="$cand" && break
  done
  if [ -n "$hostlibs" ] && ldd "$root/usr/lib/gcc/x86_64-w64-mingw32/14-win32/cc1" 2>/dev/null | grep -q "not found"; then
    LDLP="$hostlibs/usr/lib/x86_64-linux-gnu:$hostlibs/lib/x86_64-linux-gnu:${LD_LIBRARY_PATH:-}"
    export LD_LIBRARY_PATH="$LDLP"
  fi
}

find_toolchain

# Версия в бинарнике (видна в plugin.log при загрузке): из тега git либо дата/коммит.
ODVER=$(git describe --tags --always --dirty 2>/dev/null || date +%Y%m%d)
CFLAGS=(-O2 -Wall -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0602 -DCJSON_HIDE_SYMBOLS -Iinc -Isrc
        -DOD_VERSION=L\"$ODVER\"
        -Wl,--kill-at,--enable-stdcall-fixup,--exclude-all-symbols -shared -static-libgcc -s)
LIBS=(-lwinhttp -lshell32 -ladvapi32 -lcrypt32 -luser32 -lgdi32 -lole32)
SRC=(src/main.c src/setup.c src/graph.c src/auth.c src/util.c src/cJSON.c)

build() { # $1=cc $2=out $3...=extra flags
  local cc="$1" out="$2"; shift 2
  mkdir -p build
  echo "CC  $out"
  "$cc" "${CFLAGS[@]}" "$@" "${SRC[@]}" src/onedrive.def -o "$out" "${LIBS[@]}"
}

build "$CC64" build/onedrive.wfx64 $SYSROOT $B64
build "$CC86" build/onedrive.wfx $SYSROOT $B86

OBJdump="${CC64%-gcc}-objdump"
for f in build/onedrive.wfx64 build/onedrive.wfx; do
  echo "== $f: $(file "$f" | cut -d: -f2 | cut -c1-60)"
  echo "   exports ($("$OBJdump" -p "$f" | sed -n '/\[Ordinal\/Name Pointer\] Table/,/^$/p' | grep -cE '^\s+\[')): $("$OBJdump" -p "$f" | sed -n '/\[Ordinal\/Name Pointer\] Table/,/^$/p' | awk '{print $NF}' | grep -E '^Fs' | sort | tr '\n' ' ')"
done
