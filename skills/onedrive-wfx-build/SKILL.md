# Скилл: сборка tc-onedrive (onedrive.wfx)

Кросс-компиляция WFX-плагина из Linux или нативная сборка на Windows.
Результат: `build/onedrive-x64.wfx` и `build/onedrive-x86.wfx`.

## Linux (mingw-w64, основной путь)

1. Установить тулчейн:

   ```bash
   sudo apt-get update && sudo apt-get install -y mingw-w64
   ```

2. Собрать обе архитектуры:

   ```bash
   ./build.sh
   ```

   Скрипт вызывает:

   ```bash
   x86_64-w64-mingw32-gcc -shared -O2 -Wall -DUNICODE -D_UNICODE \
     -o build/onedrive-x64.wfx src/*.c \
     -lwinhttp -lshell32 -ladvapi32 -luser32 -static-libgcc
   i686-w64-mingw32-gcc -shared -O2 -Wall -DUNICODE -D_UNICODE -m32 \
     -o build/onedrive-x86.wfx src/*.c \
     -lwinhttp -lshell32 -ladvapi32 -luser32 -static-libgcc
   ```

   Использовать `_UCRT` / подходящие таргеты, если дистрибутив
   предоставляет только ucrt-тулчейны (`x86_64-w64-mingw32ucrt-gcc`).

## Windows (нативно)

- **MinGW-w64**: те же команды без кросс-префиксов, `gcc -shared ... -o plugin.wfx`.
- **MSVC**: `cl /LD /O2 /DUNICODE /D_UNICODE src\*.c /Fe:onedrive.wfx
  winhttp.lib shell32.lib advapi32.lib user32.lib /link /DEF:wfx.def`,
  где `wfx.def` перечисляет экспортируемые имена.

## Проверка результата

1. Экспорты (обязаны присутствовать, включая W-варианты):

   ```bash
   objdump -p build/onedrive-x64.wfx | grep -E "FsInit|FsFind"
   ```

   Обязательно: `FsInit`, `FsInitW`, `FsFindFirst`, `FsFindFirstW`,
   `FsFindNext`, `FsFindNextW`, `FsFindClose`, `FsFindCloseW`,
   `FsGetDefRootName`. Опциональные реализованные: `FsGetFile(W)`,
   `FsPutFile(W)`, `FsRenMovFile(W)`, `FsDeleteFile(W)`, `FsMkDir(W)`,
   `FsRemoveDir(W)`, `FsStatusInfo`, `FsGetBackgroundFlags`.

2. **В таблице экспортов НЕ должно быть пустых заглушек** — каждое
   экспортируемое имя имеет реальную реализацию (правило WFX SDK).
3. Тип бинарника: `file build/onedrive-x64.wfx` → PE32+ DLL для x64,
   PE32 для x86.
4. Импорты: только системные DLL (`winhttp.dll`, `shell32.dll`,
   `advapi32.dll`, `api-ms-win-crt-*`/`msvcrt.dll`). Никаких внешних
   зависимостей — пользователь ставит только .wfx.

## Упаковка релиза

```bash
cd build
zip ../onedrive_wfx.zip onedrive-x64.wfx onedrive-x86.wfx ../README.md
```

## Типичные проблемы сборки

- `wchar.h not found` — mingw-w64 установлен не полностью: нужен пакет
  `mingw-w64` (оба профиля), а не только `gcc-mingw-w64-base`.
- Ошибки линковки WinHTTP — проверить `-lwinhttp` стоит ПОСЛЕ `src/*.c`.
- 32-битная сборка требует `-m32` у `i686-w64-mingw32-gcc` не нужен
  (он уже 32-битный таргет); `-m32` нужен только gcc из мультилиба.
