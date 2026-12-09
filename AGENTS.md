# AGENTS.md — контекст проекта tc-onedrive

Плагин Total Commander (WFX, файловая система) для OneDrive через Microsoft
Graph API v1.0. Язык: чистый C, Win32 API, без внешних зависимостей кроме
vendored cJSON. Сборка: mingw-w64 кросс-компиляция (Linux) или MinGW/MSVC
(Windows), цели i686 и x86_64 → `onedrive.wfx` и `onedrive.wfx64` (TC определяет разрядность
по расширению, WFX SDK 64_bit_support).

## Архитектура

- `src/main.c` — все экспорты WFX (`FsInit`, `FsFindFirst`, …) и их Unicode
  варианты (`FsInitW`, `FsFindFirstW`, …). TC использует W-варианты, если они
  есть, поэтому ANSI-варианты могут быть тонкими обёртками.
- `src/auth.c` — OAuth 2.0 Device Code Flow (RFC 8628) на
  `login.microsoftonline.com/{Tenant}/oauth2/v2.0`. Scopes:
  `offline_access Files.ReadWrite.All User.Read`. Токены в
  `%APPDATA%\TCOneDrive\tokens.dat` (DPAPI + защищённый DACL; собственный
  текстовый формат `key=DPAPI-hex`, не INI).
  Auto-refresh при 401 или истечении; при ошибке refresh — повторный device code.
- `src/graph.c` — WinHTTP-клиент Graph. Листинг:
  `GET /v1.0/drives/{id}/root:/path:/children?$top=200` с пейджингом по
  `@odata.nextLink`. Download: `GET /items/{id}/content` (стриминг в файл).
  Upload: ≤4 МБ — `PUT /content`; больше — `POST .../createUploadSession` и
  чанки 5 МБ с `Content-Range`. Mkdir: `POST .../children` c `folder:{}`.
  Delete: `DELETE /items/{id}`. Rename/move: `PATCH /items/{id}` (name /
  parentReference, `@microsoft.graph.conflictBehavior=fail`).
- Кэш `path→driveItem(id)` — глобальный, под критической секцией; все операции
  принимают путь и резолвят id через кэш или `GET root:/path:`.

## Жёсткие правила WFX SDK (нарушение = краш TC)

1. **Не экспортировать пустые заглушки** опциональных функций — если функция
   не реализована, её не должно быть в таблице экспорта; TC грузит плагин и
   только потом находит адреса.
2. Обязательные: `FsInit`, `FsFindFirst`, `FsFindNext`, `FsFindClose` (+ W).
   Без них плагин не загрузится.
3. Все состояния поиска — ТОЛЬКО в структуре search-handle, создаваемой в
   `FsFindFirst` и удалённой в `FsFindClose`. Возможны параллельные FNC-циклы
   (рекурсивное копирование, background-потоки). `FsGetBackgroundFlags`
   возвращает `BG_DOWNLOAD|BG_UPLOAD` — значит функции должны быть thread-safe.
4. `FsStatusInfo` НЕ вызывается из background-потоков — не полагаться на него.
5. `FsGetDefRootName` вызывается ДО `FsInit` (без инициализации) — не трогать
   глобальное состояние в нём.
6. Пути TC: `\path\to\dir` от корня плагина. `\` = корень плагина (возвращает
   запись «OneDrive»). В Graph это `/drives/{id}/root:/path/to/dir`.

## Ошибки Graph → WFX

- 429/503: retry с `Retry-After` (лимит попыток, затем ошибка).
- 401: один refresh + повтор запроса, иначе — ошибка авторизации.
- 404 → `FS_FILE_NOTFOUND`; 409 → `FS_FILE_EXISTS` (для rename с fail);
  прочее → `FS_FILE_WRITEERROR` / `FS_FILE_READERROR`.

## Релизы (жёсткое правило)

Публиковать GitHub Releases и повышать версию до стабильной можно ТОЛЬКО с явного
разрешения владельца проекта.

Схема версий: `vMAJOR.MINOR.PATCH` — **каждая новая сборка увеличивает PATCH на 1**
(`v0.5.5`, `v0.5.6`, …). Суффиксы `-rcN` НЕ используются: принадлежность к
предрелизам выражается флагом GitHub `--prerelease`, а не именем тега.
Удаление/переименование релизов и снятие флага «Latest» — только по просьбе.
## Сборка и приёмка

- Сборка: `skills/onedrive-wfx-build/SKILL.md`.
- Установка/тест в TC: `skills/onedrive-wfx-install-test/SKILL.md`.
- В этой Linux-среде TC недоступен: проверка = успешная компиляция обеих
  архитектур + `objdump -p` (экспорты, отсутствие заглушек) + `peldd`/анализ
  импортов при наличии. Финальная приёмка — на Windows-машине пользователя.

## Конфиг

`%APPDATA%\TCOneDrive\config.ini` (секция `[onedrive]`): `ClientId` (вшит общий
публичный, заменяемый), `Tenant` (common/consumers/organizations; авто-переключение
по подсказке Microsoft), `DriveId`, `ChunkSize`, `LogLevel` (1 по умолчанию, 2 —
вкл. INFO), `NoMessageBox` (headless), `MirrorDir` (локальное зеркало скачанных
файлов, пусто = выкл).

## Тесты

`tests/run_all.sh` — обязательный гейт перед любой сборкой для пользователя:
0 предупреждений, экспорты == `src/onedrive.def` (30), lint запрета
`lstrcat/wcscat/strcpy`, юнит-тесты (`tests/test_unit.c`), harness (`tests/harness.c`).
E2E (`TC_E2E=1`) гоняется на реальном OneDrive: папка, upload 12 КБ и 600 КБ
(upload session), download со сверкой, rename, удаление, `tokens.dat`, повторный
вход без кода.
