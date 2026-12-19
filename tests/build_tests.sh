#!/usr/bin/env bash
# build_tests.sh — сборка build/test_unit.exe (юнит-тесты чистой логики).
#
# Линкуются: tests/test_unit.c (внутри текстово включён src/setup.c для
# доступа к static-функциям) + src/util.c + src/cJSON.c.
# От auth.c/graph.c не зависим: нужные им символы (od_auth_access_token,
# od_auth_invalidate, od_auth_login) закрыты заглушками в test_unit.c.
set -euo pipefail
cd "$(dirname "$0")/.."

T=/srv/work/tc_onedrive/toolchain/root
export LD_LIBRARY_PATH=/srv/work/tc_onedrive/toolchain/hostlibs/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
CC=$T/usr/bin/x86_64-w64-mingw32-gcc
B=$T/usr/lib/gcc/x86_64-w64-mingw32/14-win32/

mkdir -p build

"$CC" --sysroot="$T" -B"$B" \
    -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0602 -DCJSON_HIDE_SYMBOLS \
    -Iinc -Isrc -Itests -Wall -O2 -mconsole -Wno-unused-function \
    tests/test_unit.c src/util.c src/cJSON.c \
    -o build/test_unit.exe \
    -lwinhttp -lshell32 -ladvapi32 -lcrypt32 -luser32 -lgdi32 -lole32

echo "OK: build/test_unit.exe"
