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

# --- test_graph.exe: юнит-тесты src/graph.c с подменой HTTP -------------
# graph.c компилируется ОТДЕЛЬНО с -Dod_http=test_od_http
# -Dod_http_stream=test_od_http_stream: все его HTTP-вызовы идут в
# тестовые реализации из tests/test_graph.c. util.c компилируется без
# этих флагов и сохраняет собственные od_http/od_http_stream (WinHTTP),
# но в тестах они не вызываются. Символы auth.c (od_auth_access_token,
# od_auth_invalidate, od_auth_login) закрыты заглушками в test_graph.c.
"$CC" --sysroot="$T" -B"$B" \
    -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0602 -DCJSON_HIDE_SYMBOLS \
    -Iinc -Isrc -Itests -Wall -O2 -c src/graph.c \
    -Dod_http=test_od_http -Dod_http_stream=test_od_http_stream \
    -o build/graph_test.o

"$CC" --sysroot="$T" -B"$B" \
    -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0602 -DCJSON_HIDE_SYMBOLS \
    -Iinc -Isrc -Itests -Wall -O2 -mconsole -Wno-unused-function \
    tests/test_graph.c build/graph_test.o src/util.c src/cJSON.c \
    -o build/test_graph.exe \
    -lwinhttp -lshell32 -ladvapi32 -lcrypt32 -luser32 -lgdi32 -lole32

echo "OK: build/test_graph.exe"
