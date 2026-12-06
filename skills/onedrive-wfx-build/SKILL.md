# Скилл: сборка tc-onedrive (onedrive.wfx)

Кросс-компиляция WFX-плагина из Linux или нативная сборка на Windows.
Результат: `build/onedrive.wfx64` и `build/onedrive.wfx`.

## Именование (критично)

Total Commander определяет разрядность WFX-плагина **по расширению** (WFX SDK,
64_bit_support.htm): `.wfx` — 32-битный, `.wfx64` — 64-битный; одно имя, один
каталог. 64-битная DLL с именем `*.wfx` получает от TC ошибку «этот плагин только
32-битный» — это не дефект DLL (LoadLibraryEx в PowerShell грузит её нормально).

## Linux (mingw-w64, основной путь)

1. Установить тулчейн (нужен root):

   ```bash
   sudo apt-get update && sudo apt-get install -y mingw-w64
   ```

1-б. **Без root** (контейнер/CI): распаковать .deb в каталог рядом с репо:

   ```bash
   mkdir -p ../toolchain/debs ../toolchain/hostlibs && cd ../toolchain/debs
   apt-get download gcc-mingw-w64-x86-64-win32 gcc-mingw-w64-i686-win32 \
     mingw-w64-x86-64-dev mingw-w64-i686-dev binutils-mingw-w64-x86-64 \
     binutils-mingw-w64-i686 gcc-mingw-w64-base mingw-w64-common
   for d in *.deb; do dpkg-deb -x "$d" ../root/; done
   apt-get download libisl23 libmpc3 libmpfr6          # рантайм cc1
   for d in lib*.deb; do dpkg-deb -x "$d" ../hostlibs/; done
   ```

2. Собрать обе архитектуры (скрипт сам находит тулчейн — системный или
   `../toolchain/root`; можно задать `TC_ONEDRIVE_TOOLCHAIN=/path/to/root`):

   ```bash
   ./build.sh
   ```

   Эквивалентные команды (важные флаги):

   ```bash
   x86_64-w64-mingw32-gcc -O2 -Wall -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0602 \
     -Iinc -Isrc -Wl,--kill-at,--enable-stdcall-fixup,--exclude-all-symbols \
     -shared -static-libgcc -s -o build/onedrive.wfx64 \
     src/main.c src/graph.c src/auth.c src/util.c src/cJSON.c src/onedrive.def \
     -lwinhttp -lshell32 -ladvapi32 -lcrypt32 -luser32 -lole32
   i686-w64-mingw32-gcc ... -o build/onedrive.wfx ...
   ```

   - `--kill-at` — имена экспортов без декорации `@N` (так ищет TC);
   - `--exclude-all-symbols` — экспортируется ТОЛЬКО список из `src/onedrive.def`
     (иначе mingw автоматически экспортирует все символы cJSON);
   - `src/onedrive.def` — единый источник правды по экспортам (28 имён).

## Windows (нативно)

- **MinGW-w64**: те же команды без кросс-префиксов, `gcc -shared ... -o plugin.wfx`.
- **MSVC**: `cl /LD /O2 /DUNICODE /D_UNICODE src\*.c /Fe:onedrive.wfx
  winhttp.lib shell32.lib advapi32.lib user32.lib /link /DEF:wfx.def`,
  где `wfx.def` перечисляет экспортируемые имена.

## Проверка результата

```bash
./build.sh                                   # в конце печатает тип и экспорты
OD=$(command -v x86_64-w64-mingw32-objdump || echo ../toolchain/root/usr/bin/x86_64-w64-mingw32-objdump)
$OD -p build/onedrive.wfx64 | sed -n '/\[Ordinal\/Name Pointer\] Table/,/^$/p' | awk '{print $NF}' | grep -E '^Fs' | sort
```

Критерии готовности сборки:
1. Обе DLL собираются БЕЗ предупреждений `-Wall` (`./build.sh 2>&1 | grep -c warning` = 0).
2. Множество экспортов = содержимому `src/onedrive.def` (ровно 28, без
   `cJSON_*`, без пустых заглушек). Обязательны `FsInit(W)`, `FsFindFirst(W)`,
   `FsFindNext(W)`, `FsFindClose`, `FsGetDefRootName(W)`.
3. `file build/onedrive.wfx64` → `PE32+ ... x86-64`; `file build/onedrive.wfx` → `PE32 ... Intel i386`.
6. Имена файлов: `onedrive.wfx` (PE32) и `onedrive.wfx64` (PE32+) — не наоборот.
4. Импорты — только системные DLL: `KERNEL32 msvcrt ADVAPI32 SHELL32 USER32
   WINHTTP` (никаких libgcc/libwinpthread — они статичны).
5. Ни одна W-функция не передаёт `WIN32_FIND_DATA` (typedef) в ANSI-прототип —
   в ANSI-определениях явно `WIN32_FIND_DATAA` (см. `inc/fsplugin_h_guard_*.h`).

## Тесты

В репо нет юнит-тестов (код — Win32/WFX); проверка — динамическим harnessем:

```bash
x86_64-w64-mingw32-gcc -O2 -Iinc -Isrc -o build/harness.exe tests/harness.c
build/harness.exe build/onedrive.wfx64        # Windows: напрямую
```

`tests/harness.c` грузит .wfx как Total Commander и проверяет: 28 экспортов, отсутствие
заглушек, `FsGetDefRootNameW`, `FsInitW`, флаги background, устойчивость к NULL-хэндлам,
отклонение `..`, аккуратный отказ операций без входа, `FsDisconnectW`. Ожидаемый
результат: **16 passed, 0 failed**, код выхода 0, без page fault.

- **Linux без Windows**: Wine, распакованный из .deb без root — скрипт
  `wine/wine-run.sh` (вне репо, `/srv/work/tc_onedrive/wine/`), требует `TC_E2E` и т.п.
  Запуск: `wine-run.sh 'Z:\...\build\harness.exe' 'Z:\...\build\onedrive.wfx64'`.
- **E2E (реальный OneDrive)**: `TC_E2E=1` + `config.ini` с `ClientId`, `NoMessageBox=1`,
  `LogLevel=3`. Код устройства появляется в `plugin.log`; после входа harness создаёт
  `\tc_onedrive_harness_test`, гоняет файлы 12 КБ и 600 КБ (upload session), rename,
  всё удаляет.

Что harness уже ловил (регрессии стоит проверять после изменений в util/auth):
`GetTokenInformation` size-вызов (ошибка 122 = норма), FLS-деструктор после
`FreeLibrary` (краш на execute), `WinHttpCrackUrl.lpszHostName` без NUL (12007),
fail-fast при неверифицируемом ACL.

## Упаковка релиза

```bash
cd build
zip ../onedrive_wfx.zip onedrive.wfx64 onedrive.wfx ../README.md
```

## Типичные проблемы сборки

- `wchar.h not found` — mingw-w64 установлен не полностью: нужен пакет
  `mingw-w64` (оба профиля), а не только `gcc-mingw-w64-base`.
- Ошибки линковки WinHTTP — проверить `-lwinhttp` стоит ПОСЛЕ `src/*.c`.
- 32-битная сборка требует `-m32` у `i686-w64-mingw32-gcc` не нужен
  (он уже 32-битный таргет); `-m32` нужен только gcc из мультилиба.
