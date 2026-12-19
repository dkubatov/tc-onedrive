/*
 * od.h — внутренний контракт модулей плагина tc-onedrive.
 * Архитектура: main.c (WFX) -> graph.c -> auth.c / util.c (HTTP, config).
 *
 * ВСЕ строки внутри — UTF-16 (WCHAR). cJSON работает в UTF-8: конвертация
 * на границе graph.c/auth.c через od_*_alloc helpers.
 *
 * Правила для всех модулей:
 *  - Thread-safe: TC вызывает FsGetFile/FsPutFile/FsFind* из фоновых потоков.
 *    Глобальное состояние только под критической секцией.
 *  - Любая ошибка сопровождается od_set_error(...) — её покажет TC (FsLastError).
 *  - Никаких модальных окон кроме od_auth device-code login.
 *  - Компилируется чистым C (mingw-w64 gcc, -Wall), без C++ и без CRT-расширений.
 */
#ifndef OD_H
#define OD_H

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* fsplugin.h объявляет ANSI-функции через WIN32_FIND_DATA (без суффикса).
 * При -DUNICODE windows.h делает typedef WIN32_FIND_DATA = WIN32_FIND_DATAW, и
 * ANSI-функции получили бы неверный тип. На время включения заголовка подменяем
 * имя на WIN32_FIND_DATAA; W-функции заголовка явно используют WIN32_FIND_DATAW. */
#include "fsplugin_h_guard_begin.h"
#include "fsplugin.h"

#ifndef OD_VERSION
#define OD_VERSION L"dev"
#endif
#include "fsplugin_h_guard_end.h"
/* MSCRT-semantics: %ls в wide-printf корректно при любой семантике mingw. */

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Конфигурация (util.c)                                               */
/* ------------------------------------------------------------------ */
/* Client_id приложения, зарегистрированного владельцем проекта как public client
 * (Accounts in any directory + personal, device code flow, Files.ReadWrite.All).
 * Это НЕ секрет: одна регистрация обслуживает всех пользователей, каждый даёт своё
 * согласие. Пользователь может указать собственный ClientId в config.ini или мастере
 * (Settings), если его тенант блокирует чужие приложения. */
#define OD_DEFAULT_CLIENT_ID  L"a4b780fd-2872-46a5-86ce-6a00a13c8264"
#define OD_DEFAULT_TENANT     L"common"
#define OD_DEFAULT_CHUNK_SIZE (5u * 1024u * 1024u)       /* 5 MiB                   */
#define OD_SIMPLE_UPLOAD_MAX  (4u * 1024u * 1024u)       /* PUT /content <= 4 MiB   */

typedef struct {
    WCHAR  client_id[128];
    WCHAR  tenant[64];
    WCHAR  drive_id[128];      /* пусто => использовать /me/drive         */
    DWORD  chunk_size;         /* размер чанка upload-сессии              */
    DWORD  log_level;          /* 0 off, 1 errors, 2 info, 3 debug         */
    BOOL   no_msgbox;         /* NoMessageBox=1: device-code без окна (headless) */
    WCHAR  mirror_dir[MAX_PATH]; /* MirrorDir: локальное зеркало скачанных файлов (пусто = выкл) */
    WCHAR  dir[MAX_PATH];      /* %APPDATA%\TCOneDrive                     */
    WCHAR  ini_path[MAX_PATH]; /* dir\config.ini                           */
    WCHAR  log_path[MAX_PATH]; /* dir\plugin.log                           */
    WCHAR  token_path[MAX_PATH]; /* dir\tokens.dat                         */
} OD_CONFIG;

extern OD_CONFIG g_cfg;

/* Потокобезопасный снимок строковых полей конфига (писатели — мастер/auth —
 * меняют g_cfg без блокировки; читатели в фоновых потоках берут копию). */
void od_config_snapshot(WCHAR* client_id, int cid_cap, WCHAR* tenant, int tenant_cap,
                        WCHAR* mirror_dir, int mirror_cap);

/* Загружает конфиг (создаёт dir при необходимости, читает ini, применяет
 * дефолты). Идемпотентно, потокобезопасно. Вызывается из FsInit и лениво. */
void od_config_load(void);

/* ------------------------------------------------------------------ */
/* Логирование и ошибки (util.c)                                       */
/* ------------------------------------------------------------------ */
enum { OD_LOG_ERROR = 1, OD_LOG_INFO = 2, OD_LOG_DEBUG = 3 };

void od_log(int level, const WCHAR* fmt, ...);

/* Thread-local текст последней ошибки (TlsAlloc). Показывается TC в FsLastError.
 * Должна быть заполнена при любом возврате ошибки/NULL/FALSE. */
void od_set_error(const WCHAR* fmt, ...);

/* Извлекает человекочитаемое сообщение из тела ошибки Graph
 * {"error":{"code":"...","message":"..."}} и пишет в od_set_error:
 * L"HTTP %d: <message> (code)". */
void od_set_error_http(int status, const char* body_utf8);

const WCHAR* od_get_error(void);   /* никогда не NULL; потокобезопасно */

/* ------------------------------------------------------------------ */
/* Кодировки / время / пути (util.c)                                   */
/* ------------------------------------------------------------------ */
int    od_wide_to_utf8(const WCHAR* in, char* out, int out_cap);   /* байт или 0 */
int    od_utf8_to_wide(const char* in, WCHAR* out, int out_cap);   /* символов или 0 */
char*  od_wide_to_utf8_alloc(const WCHAR* in);   /* malloc, caller frees; NULL при ошибке */
WCHAR* od_utf8_to_wide_alloc(const char* in);    /* malloc, caller frees; NULL при ошибке */

/* ISO-8601 Graph ("2024-01-02T03:04:05.123Z", допускает смещение +hh:mm) -> FILETIME UTC.
 * При неудаче обнуляет. */
void od_iso8601_to_filetime(const char* iso, FILETIME* ft);

/* RFC 3986 percent-encoding UTF-8 строки; unreserved = A-Za-z0-9 - . _ ~.
 * out — широкие символы (для подстановки в URL). Возвращает TRUE при успехе. */
BOOL od_url_encode_utf8(const char* in, WCHAR* out, int out_cap);

/* Путь TC:  L"\\Dir1\\Dir2"  (корень L"\\")
 * Путь Graph: "Dir1/Dir2"   (корень L"")
 * Убирает ведущий '\', заменяет '\' на '/', без хвостового '/'. */
BOOL od_tc_to_graph_path(const WCHAR* tc_path, WCHAR* out, int cap);

/* https://graph.microsoft.com/v1.0/me/drive  или  .../drives/{DriveId} */
void od_graph_base(WCHAR* out, int cap);

/* URL элемента:
 *   gpath L""            + suffix L"/children"   -> {base}/root/children
 *   gpath L"Docs/a.txt"  + suffix L"/content"    -> {base}/root:/Docs/a.txt:/content
 *   suffix NULL/пусто                                  -> {base}/root:/Docs/a.txt:/
 * Каждый сегмент gpath percent-encoded. */
BOOL od_item_url(const WCHAR* gpath, const WCHAR* suffix, WCHAR* out, int cap);

/* Разделяет Graph-путь на родителя и имя: "A/B/c.txt" -> parent "A/B", name "c.txt";
 * "c.txt" -> parent "", name "c.txt". */
void od_path_split(const WCHAR* gpath, WCHAR* parent, int pcap, WCHAR* name, int ncap);

/* ------------------------------------------------------------------ */
/* HTTP поверх WinHTTP (util.c)                                        */
/* ------------------------------------------------------------------ */
#define OD_URL_MAX 4096

typedef struct {
    int    status;              /* HTTP status; 0 = транспортная ошибка           */
    char*  body;                /* malloc, NUL-terminated; NULL если нет; caller od_http_free */
    DWORD  body_len;
    WCHAR  location[OD_URL_MAX];/* заголовок Location (для 302 download)          */
    WCHAR  content_range[128];  /* ответный Content-Range (для resume)            */
    WCHAR  retry_after[32];     /* заголовок Retry-After                          */
    ULONGLONG content_length;   /* Content-Length ответа (0 = неизвестен)         */
} OD_HTTP_RESPONSE;

typedef struct {
    const WCHAR* method;        /* L"GET", L"POST", L"PUT", L"PATCH", L"DELETE"    */
    const WCHAR* url;
    const char*  body;          /* NULL если нет                                   */
    DWORD        body_len;
    const char*  content_type;  /* NULL => без заголовка; иначе напр. "application/json" */
    const WCHAR* extra_headers; /* L"Range: bytes=10-\r\nName: v\r\n" или NULL      */
    BOOL         with_auth;     /* добавить Bearer; при 401 — refresh и 1 повтор   */
    BOOL         follow_redirects; /* FALSE: вернуть 3xx с location, тело не читать */
    DWORD        timeout_ms;    /* 0 => 60000                                     */
    DWORD        max_attempts;  /* 0 => стандартный retry; иначе максимум запросов */
    DWORD        max_response_body; /* 0 => 64 MiB; иначе меньший лимит тела       */
} OD_HTTP_REQUEST;

/* Выполняет запрос. Повторяет 429/503/504 по Retry-After (до 5 раз, пауза <= 30 с;
 * max_attempts может задать меньший общий предел попыток).
 * Возвращает 1 = получен HTTP-ответ (любой статус), 0 = транспортная ошибка
 * (od_set_error заполнена). Тело ограничено 64 MiB или max_response_body. */
int  od_http(const OD_HTTP_REQUEST* req, OD_HTTP_RESPONSE* resp);
void od_http_free(OD_HTTP_RESPONSE* resp);

/* Потоковое получение тела: callback sink вызывается кусками; вернуть 0 = прервать
 * (после этого функция возвращает 1, resp.status уже известен).
 * Если status >= 400 — тело читается в resp.body (<= 1 MiB), sink НЕ вызывается.
 * Если status 3xx и follow_redirects=FALSE — возвращается сразу с location, тело NULL.
 * Возвращает 1 = ответ получен (и тело доставлено/прервано), 0 = транспортная ошибка. */
typedef int (*OD_SINK)(void* ctx, const char* data, DWORD len);
int od_http_stream(const OD_HTTP_REQUEST* req, OD_HTTP_RESPONSE* resp, OD_SINK sink, void* ctx);

/* ------------------------------------------------------------------ */
/* Авторизация OAuth2 device code (auth.c)                             */
/* ------------------------------------------------------------------ */
/* Инициализация: od_config_load(), загрузка токенов из файла, создание dir
 * с ACL только текущего пользователя. Возвращает 1 ok / 0 fail (ошибка в od_set_error). */
int  od_auth_init(void);

/* (util.c) Ставит на файл/каталог DACL «только текущий пользователь, Full Control»,
 * с защитой от наследования. Работает и для ещё не существующего пути? Нет — путь
 * должен существовать. После установки проверяет effective DACL. 1 ok / 0 fail. */
BOOL od_restrict_acl(const WCHAR* path);

/* Валидный access token (malloc, caller free) — при необходимости обновляет
 * refresh-токеном; если его нет/протух — интерактивный device-code вход
 * (MessageBox с кодом + открытие браузера, polling). NULL при отказе/ошибке/
 * таймауте (od_set_error заполнена). Потокобезопасно: параллельные вызывающие
 * ждут один login/refresh (критическая секция), затем получают тот же токен. */
WCHAR* od_auth_access_token(void);

/* ---- Сменный UI авторизации (мастер подключения в setup.c) ---- */
typedef struct OD_AUTH_UI OD_AUTH_UI;
struct OD_AUTH_UI {
    void* ctx;
    /* Показать код устройства (вызывается ровно один раз на попытку входа,
     * из потока, выполняющего od_auth_login). Вернуть 0 = пользователь отменил. */
    int  (*show_code)(void* ctx, const WCHAR* user_code,
                      const WCHAR* verification_uri, int expires_min);
    /* Подождать ms (при необходимости — порциями, качая сообщения своего окна).
     * Вернуть 1 = продолжать ожидание, 0 = отмена. */
    int  (*wait)(void* ctx, DWORD ms);
    /* Уведомление о завершении попытки (может быть NULL). success: 1/0. */
    void (*done)(void* ctx, int success);
};
/* Установить UI-бэкенд. Вызывается в FsInit из main.c. Копия структуры хранится
 * в auth.c (указатель можно не сохранять). od_auth_set_ui(NULL) возвращает
 * встроенный UI (MessageBoxW; при NoMessageBox=1 — headless-ожидание). */
void od_auth_set_ui(const OD_AUTH_UI* ui);

/* Интерактивный вход (device code) в вызывающем потоке: получает код, показывает
 * его через активный UI, поллит token endpoint до успеха/отмены/таймаута.
 * 1 = токен получен и сохранён (если хранилище доступно), 0 = ошибка/отмена
 * (od_set_error заполнена). Потокобезопасно (внутри — g_auth_cs). */
int  od_auth_login(void);

/* Мастер подключения (setup.c): 1 = вход выполнен/настройки сохранены. */
int  od_setup_run(HWND parent);
/* Только настройки (без входа): зеркало, свой ClientId/тенант. */
int  od_setup_run_settings(HWND parent);

/* Записать строковое значение в [onedrive] config.ini. 1 = ok. */
int od_config_save_value(const WCHAR* key, const WCHAR* value);

/* Сохранить ClientId/Tenant в config.ini и обновить g_cfg. Пустой client_id
 * допустим (сброс). 1 = ok. */
int  od_auth_save_client(const WCHAR* client_id, const WCHAR* tenant);

/* Сбрасывает access-токен в памяти (refresh-токен сохраняется): следующий
 * od_auth_access_token() сделает refresh. Вызывается util.c при HTTP 401. */
void od_auth_invalidate(void);

/* 1 = есть сохранённые токены (без сети), 0 = нет. */
BOOL od_auth_logged_in(void);

/* Удаляет токены (FsDisconnect = «выйти»). 1 ok. */
BOOL od_auth_logout(void);

/* ------------------------------------------------------------------ */
/* Microsoft Graph (graph.c)                                           */
/* ------------------------------------------------------------------ */
typedef struct {
    WCHAR      id[256];
    WCHAR      name[256];
    ULONGLONG  size;
    FILETIME   mtime;
    FILETIME   ctime;
    BOOL       is_dir;
} OD_ITEM;

typedef struct OD_LIST OD_LIST;   /* непрозрачный результат листинга */

/* Открывает листинг и загружает только первую страницу Graph. Следующие страницы
 * загружаются по одной через od_graph_list_next_page; предыдущая страница при
 * этом переиспользуется, поэтому память search-handle ограничена. Пустая папка
 * => валидный список с 0 элементов. NULL = ошибка (od_set_error заполнена). */
OD_LIST*        od_graph_list(const WCHAR* gpath);
/* 1 = следующая страница загружена, 0 = страниц больше нет, -1 = ошибка/лимит. */
int             od_graph_list_next_page(OD_LIST* list);
int             od_graph_list_count(OD_LIST* list);
const OD_ITEM*  od_graph_list_item(OD_LIST* list, int idx);
void            od_graph_list_free(OD_LIST* list);

/* Существует ли элемент: 1 да, 0 нет (404), -1 ошибка (od_set_error). */
int od_graph_item_exists(const WCHAR* gpath);

/* Download в local_path. Правила FsGetFile:
 *   локальный существует и нет OVERWRITE/RESUME -> FS_FILE_EXISTSRESUMEALLOWED
 *   RESUME -> Range: bytes=<size>- , дописывать в конец
 *   OVERWRITE -> перезаписать
 *   MOVE -> после успеха удалить удалённый файл
 *   progress(PluginNr, RemoteName(UTF-16 путь TC), LocalName, percent) == 0 -> FS_FILE_USERABORT
 * Реализация: GET .../content без following redirects -> Location (pre-auth URL) ->
 * второй запрос БЕЗ Authorization. Возвращает FS_FILE_*. */
int od_graph_get_file(const WCHAR* gpath, const WCHAR* local_path, int copy_flags,
                      tProgressProcW progress, int plugin_nr);

/* Upload из local_path в gpath. Правила FsPutFile:
 *   нет OVERWRITE и удалённый существует -> FS_FILE_EXISTS
 *   <= 4 MiB -> PUT /root:/{gpath}:/content (conflictBehavior=replace при OVERWRITE)
 *   > 4 MiB -> createUploadSession (replace при OVERWRITE, иначе fail) + чанки chunk_size
 *              с Content-Range, при 429/5xx повтор чанка, при 4xx -> ошибка
 *   MOVE -> после успеха удалить локальный файл
 * Возвращает FS_FILE_*. */
int od_graph_put_file(const WCHAR* local_path, const WCHAR* gpath, int copy_flags,
                      tProgressProcW progress, int plugin_nr);

/* Создать папку: parent = od_path_split(gpath). Возвращает FS_FILE_OK /
 * FS_FILE_EXISTS (409) / FS_FILE_WRITEERROR / FS_FILE_NOTFOUND (нет родителя). */
int  od_graph_mkdir(const WCHAR* gpath);

/* DELETE элемента. 1 ok / 0 fail. */
BOOL od_graph_delete(const WCHAR* gpath);

/* Переименовать/переместить/копировать внутри облака:
 *   move=TRUE  -> PATCH {name} и/или {parentReference:{id}} (id родителя цели — через GET)
 *   move=FALSE -> POST /copy + polling Location до 200 (progress = стадии)
 *   overwrite=FALSE и цель существует -> FS_FILE_EXISTS
 * Возвращает FS_FILE_*. */
int  od_graph_renmov(const WCHAR* old_gpath, const WCHAR* new_gpath, BOOL move,
                     BOOL overwrite, tProgressProcW progress, int plugin_nr);

/* ------------------------------------------------------------------ */
/* main.c: колбэки TC, установленные в FsInit/FsInitW                    */
/* ------------------------------------------------------------------ */
extern int            g_plugin_nr;
extern tProgressProcW g_progress_w;
extern tLogProcW      g_log_w;
extern tRequestProcW  g_request_w;
extern BOOL           g_unicode;      /* TRUE если TC вызвал FsInitW */

/* Лог в окно TC (LogProc) — безопасно при NULL колбэке. */
void od_tc_log(int msg_type, const WCHAR* msg);

#ifdef __cplusplus
}
#endif
#endif /* OD_H */
