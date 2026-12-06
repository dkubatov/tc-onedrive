# tc-onedrive — файловый плагин Total Commander для OneDrive

WFX-плагин, который показывает ваш OneDrive (личный или Microsoft 365 / рабочий
аккаунт) в «Сетевом окружении» Total Commander как обычный каталог с полным
набором операций: просмотр, скачивание, загрузка, создание/удаление папок,
удаление и переименование/перемещение.

## Возможности

- Просмотр дерева OneDrive через Microsoft Graph API v1.0
- Скачивание любых файлов (прогресс через Total Commander)
- Загрузка: простое `PUT /content` до 4 МБ, resumable-загрузка чанками по 5 МБ
  (`createUploadSession`) для больших файлов
- Создание папок, удаление файлов и папок, переименование и перемещение
- Фоновые передачи (BG_DOWNLOAD / BG_UPLOAD)
- OAuth 2.0 Device Code Flow (RFC 8628): tenant `common`, то есть и личный
  аккаунт Microsoft, и рабочие/школьные; refresh-токен хранится локально
- 32- и 64-битные сборки (`onedrive-x86.wfx`, `onedrive-x64.wfx`)

## Установка

Готовые сборки: [GitHub Releases](https://github.com/dkubatov/tc-onedrive/releases)
(`onedrive_wfx.zip`: x64 + x86 .wfx). Собрать самостоятельно — `./build.sh`
(Linux, mingw-w64; можно без root — см. скилл сборки).

1. Total Commander → Configuration → **File system plugins (FS)** → **Add**.
2. Выберите `onedrive-x64.wfx` (или `onedrive-x86.wfx` для 32-битного TC).
3. Откройте «Сетевое окружение» → **OneDrive**. При первом входе появится
   окно с кодом устройства: откройте https://microsoft.com/devicelogin,
   введите код и подтвердите вход.

## Конфигурация

Файл `%APPDATA%\TCOneDrive\config.ini` (создаётся автоматически):

| Ключ        | По умолчанию                  | Описание                                    |
|-------------|-------------------------------|---------------------------------------------|
| `ClientId`  | встроенный публичный          | Application (client) ID из Azure Portal     |
| `Tenant`    | `common`                      | `common`, `consumers`, `organizations`, id  |
| `DriveId`   | *(пусто)*                     | id конкретного drive (пусто = default)      |
| `ChunkSize` | `5242880`                     | размер чанка upload-сессии, байт            |

Если корпоративная политика заблокировала встроенный client_id — зарегистрируйте
приложение в Azure Portal («Mobile and desktop applications» platform,
public client), включите delegated permissions `Files.ReadWrite.All`,
`User.Read`, `offline_access` и впишите `ClientId` в ini.

## Хранимые данные

Токены лежат в `%APPDATA%\TCOneDrive\tokens.dat`, защищены current-user DPAPI
и ограниченным ACL (только текущий пользователь). Плагин НЕ отправляет токены
куда-либо, кроме `login.microsoftonline.com` и `graph.microsoft.com`.

## Сборка

См. [skills/onedrive-wfx-build/SKILL.md](skills/onedrive-wfx-build/SKILL.md):
Linux (mingw-w64 кросс-компиляция) или Windows (MinGW / MSVC).

## Установка и тест в Total Commander

См. [skills/onedrive-wfx-install-test/SKILL.md](skills/onedrive-wfx-install-test/SKILL.md).

## Структура репозитория

```
inc/fsplugin.h                    — официальный заголовок WFX SDK (ghisler/WFX-SDK)
inc/fsplugin_h_guard_*.h          — WIN32_FIND_DATA -> A для ANSI-прототипов при -DUNICODE
src/od.h                          — внутренний контракт модулей (util/auth/graph/main)
src/onedrive.def                  — список экспортов (28 имён, единственный источник)
src/main.c                        — entry points WFX, маппинг путей
src/auth.c                        — OAuth2 device code flow, хранение токенов
src/graph.c                       — HTTP-клиент Microsoft Graph
src/util.c                        — utf8<->utf16, ini, кэш path->item
src/json.c, src/json.h            — cJSON (vendored, MIT)
build.sh, Makefile                — кросс-сборка x64/x86
skills/                           — инструкции по сборке/тестированию
AGENTS.md                         — контекст проекта для AI-агентов
```

## Лицензия

MIT — см. [LICENSE](LICENSE).
