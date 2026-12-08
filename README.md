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
- OAuth 2.0 Device Code Flow (RFC 8628): tenant `common` — и личный аккаунт
  Microsoft, и рабочие/школьные (нужна собственная регистрация приложения, см. ниже)
- Токены на диске защищены DPAPI (привязка к пользователю Windows) и лежат в файле
  с ACL «только текущий пользователь»; если ACL нельзя подтвердить — токены
  хранятся только в памяти
- 32- и 64-битные сборки в одной паре файлов: `onedrive.wfx` (32-бит) и `onedrive.wfx64`
  (64-бит) — именно так Total Commander различает разрядность плагина

## Установка и подключение

Готовые сборки: [GitHub Releases](https://github.com/dkubatov/tc-onedrive/releases)
(`onedrive_wfx.zip`: `onedrive.wfx` + `onedrive.wfx64` + `config.ini.example`).
Собрать самостоятельно — `./build.sh`
(Linux, mingw-w64; можно без root — см. скилл сборки).

1. Распакуйте архив в постоянный каталог: `onedrive.wfx` (32-бит) и `onedrive.wfx64`
   (64-бит) должны лежать **рядом с одним именем** — так TC подбирает нужный
   автоматически для 32- и 64-битной версии.
2. Total Commander → Configuration → **File system plugins (FS)** → **Add** →
   выберите `onedrive.wfx` (TC 64-bit сам возьмёт `onedrive.wfx64`).
3. Откройте «Сетевое окружение» → **OneDrive**. При первом входе откроется
   **мастер подключения** — одно окно, три шага:
   - **Шаг 1.** Кнопка «Открыть портал регистрации» (один раз, ~5 минут, в браузере
     Microsoft). Кнопка «Показать инструкцию» раскрывает 5 коротких пунктов.
   - **Шаг 2.** Вставьте **Application (client) ID** в поле, выберите тип аккаунта
     (личный и рабочий / только личный / только рабочий) → «Подключить».
   - **Шаг 3.** В этом же окне появится код устройства: нажмите «Открыть страницу
     входа», введите код в браузере, войдите. Окно само закроется с «Готово».
4. ClientId сохраняется в `config.ini`; повторный вход не нужен (refresh-токен).
   Смена аккаунта: TC → «Отключить» (FsDisconnect) сбрасывает токены.

## Конфигурация

Файл `%APPDATA%\TCOneDrive\config.ini` (создаётся автоматически), секция `[onedrive]`:

| Ключ            | По умолчанию | Описание                                          |
|-----------------|--------------|---------------------------------------------------|
| `ClientId`      | *(пусто)*    | задаётся мастером; можно вписать вручную |
| `Tenant`        | `common`     | `common`, `consumers`, `organizations` или id тенанта |
| `DriveId`      | *(пусто)*    | id конкретного drive (пусто = default)            |
| `ChunkSize`    | `5242880`    | размер чанка upload-сессии, байт                  |
| `LogLevel`     | `1`          | 0 вык, 1 ошибки, 2 инфо, 3 отладка (`plugin.log`) |
| `NoMessageBox` | `0`          | `1` — вход по коду без диалогового окна (headless; код пишется в `plugin.log`) |

### Регистрация приложения (ClientId) — 5 минут, бесплатно

Публичного client_id, пригодного для стороннего приложения (device code flow +
`Files.ReadWrite.All`), не существует: first-party приложения Microsoft не
позволяют пользователю дать согласие на такие права. Поэтому нужен свой:

1. Откройте https://aka.ms/msalappregistration → **New registration**.
2. Name: `TC OneDrive`. **Supported account types** — важный пункт:
   - *«Accounts in any organizational directory and personal Microsoft accounts»* —
     **рекомендуется**: одно приложение подходит и для личного OneDrive, и для рабочего;
   - *«Personal Microsoft accounts only»* — только личный OneDrive (плагин сам
     переключится на endpoint `consumers`);
   - *«My organization only»* (Single tenant) — один рабочий тенант (endpoint
     `organizations`, id тенанта можно вписать в `Tenant`).

   Redirect URI: оставьте пустым → **Register**.
3. Скопируйте **Application (client) ID** → это `ClientId`.
4. **Authentication** → **Add a platform** → *Mobile and desktop applications* →
   отметьте `https://login.microsoftonline.com/common/oauth2/nativeclient` → **Add**.
   Затем **обязательно** на той же странице внизу: **Allow public client flows → Yes** →
   **Save**. Без этого вход невозможен (`AADSTS70002: must be marked as 'mobile'`) —
   самая частая ошибка, переключатель легко пропустить.
5. **API permissions** → **Add a permission** → Microsoft Graph → *Delegated* →
   добавьте `Files.ReadWrite.All`, `User.Read` (`offline_access` уже есть) → **Add**.
   Для рабочего тенанта без пользовательского согласия администратор нажимает
   **Grant admin consent**.
6. Впишите `ClientId` в `config.ini` (или создайте файл заранее):
   ```ini
   [onedrive]
   ClientId=xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx
   ```

Мастер делает эти шаги внутри себя; раздел ниже — для ручной настройки.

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
src/setup.c                       — мастер подключения (Win32-диалог, UI device-code)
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
