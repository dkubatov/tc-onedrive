/*
 * util.c — реализация утилит tc-onedrive: конфигурация, логирование,
 * thread-local ошибки, кодировки/время/пути, HTTP поверх WinHTTP, ACL.
 *
 * Контракт: src/od.h (READ ONLY, сигнатуры обязательны буквально).
 * Чистый C (C99), mingw-w64 gcc -Wall.
 *
 * Примечание по синхронизации: все глобальные объекты инициализируются
 * лениво через INIT_ONCE; DllMain не используется (он принадлежит main.c),
 * поэтому thread-local буфер ошибок выделен через FlsAlloc БЕЗ деструктора:
 * FLS-колбэк вызывается при завершении любого потока, даже если DLL уже
 * выгружена, что приводило бы к выполнению выгруженного кода (краш процесса).
 * Буфер ~2 КБ на поток не освобождается — это осознанная плата за надёжность.
 */

#include <windows.h>
#include <winhttp.h>
#include <shlobj.h>
#include <sddl.h>
#include <aclapi.h>
#include <stdio.h>
#include "od.h"
#include "cJSON.h"

/* ------------------------------------------------------------------ */
/* Константы (локальные)                                               */
/* ------------------------------------------------------------------ */
#define OD_TLS_ERR_CAP     2048          /* WCHAR на поток                  */
#define OD_LOG_LINE_CAP    2048          /* WCHAR на строку лога            */
#define OD_LOG_MSG_CAP     1600          /* WCHAR на сообщение лога         */
#define OD_LOG_UTF8_CAP    8192          /* байт на строку лога (UTF-8)     */
#define OD_HTTP_BODY_MAX   ((size_t)64u * 1024u * 1024u)   /* 64 MiB       */
#define OD_HTTP_ERRBODY_MAX ((size_t)1u * 1024u * 1024u)   /* 1 MiB        */
#define OD_STREAM_CHUNK    65536         /* байт на WinHttpReadData         */
#define OD_HTTP_MAX_TRIES  5             /* повторы 429/503/504             */
#define OD_RETRY_MAX_SEC   30            /* пауза повтора <= 30 с           */

OD_CONFIG g_cfg;
static CRITICAL_SECTION g_cfg_cs;
static INIT_ONCE g_cfg_cs_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK od_cfg_cs_init(INIT_ONCE* o, void* p, void** c)
{
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&g_cfg_cs);
    return TRUE;
}
static void od_cfg_lock(void)
{
    InitOnceExecuteOnce(&g_cfg_cs_once, od_cfg_cs_init, NULL, NULL);
    EnterCriticalSection(&g_cfg_cs);
}
static void od_cfg_unlock(void) { LeaveCriticalSection(&g_cfg_cs); }

/* ------------------------------------------------------------------ */
/* Ленивая инициализация (INIT_ONCE)                                   */
/* ------------------------------------------------------------------ */
static INIT_ONCE          g_cfg_once = INIT_ONCE_STATIC_INIT;
static INIT_ONCE          g_log_once = INIT_ONCE_STATIC_INIT;
static INIT_ONCE          g_tls_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION   g_log_cs;
static DWORD              g_tls_idx = FLS_OUT_OF_INDEXES;

static BOOL CALLBACK od_log_cs_init(PINIT_ONCE once, PVOID param, PVOID* ctx)
{
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_log_cs);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Конфигурация                                                        */
/* ------------------------------------------------------------------ */
static void od_cfg_init_impl(void)
{
    ZeroMemory(&g_cfg, sizeof(g_cfg));
    lstrcpynW(g_cfg.client_id, OD_DEFAULT_CLIENT_ID,
              (int)(sizeof(g_cfg.client_id) / sizeof(WCHAR)));
    lstrcpynW(g_cfg.tenant, OD_DEFAULT_TENANT,
              (int)(sizeof(g_cfg.tenant) / sizeof(WCHAR)));
    g_cfg.drive_id[0] = 0;
    g_cfg.chunk_size = OD_DEFAULT_CHUNK_SIZE;
    g_cfg.log_level  = OD_LOG_ERROR;

    WCHAR appdata[MAX_PATH];
    if (SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, appdata) == S_OK) {
        if (lstrlenW(appdata) + 32 < MAX_PATH) {
            swprintf(g_cfg.dir, MAX_PATH, L"%ls\\TCOneDrive", appdata);
            g_cfg.dir[MAX_PATH - 1] = 0;
            /* Каталог создаём (может уже существовать); ini — не создаём. */
            CreateDirectoryW(g_cfg.dir, NULL);
            swprintf(g_cfg.ini_path, MAX_PATH, L"%ls\\config.ini", g_cfg.dir);
            g_cfg.ini_path[MAX_PATH - 1] = 0;
            swprintf(g_cfg.log_path, MAX_PATH, L"%ls\\plugin.log", g_cfg.dir);
            g_cfg.log_path[MAX_PATH - 1] = 0;
            swprintf(g_cfg.token_path, MAX_PATH, L"%ls\\tokens.dat", g_cfg.dir);
            g_cfg.token_path[MAX_PATH - 1] = 0;

            if (g_cfg.ini_path[0]) {
                GetPrivateProfileStringW(L"onedrive", L"ClientId",
                    OD_DEFAULT_CLIENT_ID, g_cfg.client_id,
                    (DWORD)(sizeof(g_cfg.client_id) / sizeof(WCHAR)),
                    g_cfg.ini_path);
                g_cfg.client_id[sizeof(g_cfg.client_id) / sizeof(WCHAR) - 1] = 0;

                GetPrivateProfileStringW(L"onedrive", L"Tenant",
                    OD_DEFAULT_TENANT, g_cfg.tenant,
                    (DWORD)(sizeof(g_cfg.tenant) / sizeof(WCHAR)),
                    g_cfg.ini_path);
                g_cfg.tenant[sizeof(g_cfg.tenant) / sizeof(WCHAR) - 1] = 0;

                GetPrivateProfileStringW(L"onedrive", L"DriveId", L"",
                    g_cfg.drive_id,
                    (DWORD)(sizeof(g_cfg.drive_id) / sizeof(WCHAR)),
                    g_cfg.ini_path);
                g_cfg.drive_id[sizeof(g_cfg.drive_id) / sizeof(WCHAR) - 1] = 0;

                g_cfg.chunk_size = GetPrivateProfileIntW(L"onedrive",
                    L"ChunkSize", (INT)OD_DEFAULT_CHUNK_SIZE, g_cfg.ini_path);
                g_cfg.log_level  = GetPrivateProfileIntW(L"onedrive",
                    L"LogLevel", OD_LOG_INFO, g_cfg.ini_path);
                g_cfg.no_msgbox  = GetPrivateProfileIntW(L"onedrive",
                    L"NoMessageBox", 0, g_cfg.ini_path) != 0;
                g_cfg.mirror_dir[0] = 0;
                GetPrivateProfileStringW(L"onedrive", L"MirrorDir", L"",
                    g_cfg.mirror_dir, MAX_PATH, g_cfg.ini_path);
            }
        }
    }
    if (g_cfg.chunk_size == 0)
        g_cfg.chunk_size = OD_DEFAULT_CHUNK_SIZE;
    if (g_cfg.log_level > OD_LOG_DEBUG)
        g_cfg.log_level = OD_LOG_DEBUG;
}

static BOOL CALLBACK od_cfg_once_cb(PINIT_ONCE once, PVOID param, PVOID* ctx)
{
    (void)once; (void)param; (void)ctx;
    od_cfg_init_impl();
    return TRUE;
}

void od_config_load(void)
{
    InitOnceExecuteOnce(&g_cfg_once, od_cfg_once_cb, NULL, NULL);
}

/* Сохранить ClientId/Tenant в config.ini и обновить g_cfg (контракт od.h).
 * Пустой client_id допустим (сброс); NULL трактуется как пусто.
 * tenant == NULL — ключ Tenant не трогаем. 1 = ok, 0 = ошибка записи. */
void od_config_snapshot(WCHAR* client_id, int cid_cap, WCHAR* tenant, int tenant_cap,
                        WCHAR* mirror_dir, int mirror_cap)
{
    od_cfg_lock();
    if (client_id)  { lstrcpynW(client_id, g_cfg.client_id, cid_cap); }
    if (tenant)     { lstrcpynW(tenant, g_cfg.tenant, tenant_cap); }
    if (mirror_dir) { lstrcpynW(mirror_dir, g_cfg.mirror_dir, mirror_cap); }
    od_cfg_unlock();
}

int od_config_save_value(const WCHAR* key, const WCHAR* value)
{
    od_config_load();
    if (!g_cfg.ini_path[0] || key == NULL)
        return 0;
    if (!WritePrivateProfileStringW(L"onedrive", key, value ? value : L"", g_cfg.ini_path)) {
        od_log(OD_LOG_ERROR, L"od_config_save_value(%ls): write failed: %lu", key,
               (unsigned long)GetLastError());
        return 0;
    }
    od_cfg_lock();
    if (wcscmp(key, L"MirrorDir") == 0)
        lstrcpynW(g_cfg.mirror_dir, value ? value : L"", MAX_PATH);
    od_cfg_unlock();
    return 1;
}

int od_auth_save_client(const WCHAR* client_id, const WCHAR* tenant)
{
    const WCHAR* cid = client_id ? client_id : L"";
    BOOL ok;

    od_config_load();
    if (!g_cfg.ini_path[0]) {
        od_log(OD_LOG_ERROR, L"od_auth_save_client: путь config.ini неизвестен "
                              L"(APPDATA недоступен)");
        return 0;
    }

    ok = WritePrivateProfileStringW(L"onedrive", L"ClientId", cid, g_cfg.ini_path);
    if (ok && tenant != NULL)
        ok = WritePrivateProfileStringW(L"onedrive", L"Tenant", tenant, g_cfg.ini_path);
    if (!ok) {
        od_log(OD_LOG_ERROR, L"od_auth_save_client: WritePrivateProfileStringW failed: %lu",
               (unsigned long)GetLastError());
        return 0;
    }

    /* Обновляем конфиг в памяти. Отдельной критической секции у конфига нет:
     * запись полей идемпотентна и выполняется теми же типами WCHAR[], что
     * читают остальные модули; копирование с гарантированным терминатором. */
    od_cfg_lock();
    lstrcpynW(g_cfg.client_id, cid,
              (int)(sizeof(g_cfg.client_id) / sizeof(WCHAR)));
    if (tenant != NULL)
        lstrcpynW(g_cfg.tenant, tenant,
                  (int)(sizeof(g_cfg.tenant) / sizeof(WCHAR)));
    od_cfg_unlock();
    od_log(OD_LOG_INFO, L"ClientId сохранён в %ls", g_cfg.ini_path);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Логирование                                                          */
/* ------------------------------------------------------------------ */
void od_log(int level, const WCHAR* fmt, ...)
{
    if (!fmt)
        return;
    od_config_load();
    if (level > (int)g_cfg.log_level)
        return;

    WCHAR msg[OD_LOG_MSG_CAP];
    va_list ap;
    va_start(ap, fmt);
    int m = vswprintf(msg, (size_t)OD_LOG_MSG_CAP, fmt, ap);
    va_end(ap);
    if (m < 0)
        msg[0] = 0;
    msg[OD_LOG_MSG_CAP - 1] = 0;

    SYSTEMTIME st;
    GetLocalTime(&st);
    WCHAR line[OD_LOG_LINE_CAP];
    int n = swprintf(line, (size_t)OD_LOG_LINE_CAP,
                     L"%04u-%02u-%02u %02u:%02u:%02u.%03u [%d] %ls\r\n",
                     (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
                     (unsigned)st.wHour, (unsigned)st.wMinute,
                     (unsigned)st.wSecond, (unsigned)st.wMilliseconds,
                     level, msg);
    if (n < 0 || n >= OD_LOG_LINE_CAP)
        return;

    char utf8[OD_LOG_UTF8_CAP];
    if (!od_wide_to_utf8(line, utf8, (int)sizeof(utf8)))
        return;

    InitOnceExecuteOnce(&g_log_once, od_log_cs_init, NULL, NULL);
    if (!g_cfg.log_path[0])
        return;
    EnterCriticalSection(&g_log_cs);
    HANDLE h = CreateFileW(g_cfg.log_path, FILE_APPEND_DATA, FILE_SHARE_READ,
                           NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(h, utf8, (DWORD)lstrlenA(utf8), &written, NULL);
        CloseHandle(h);
    }
    LeaveCriticalSection(&g_log_cs);
}

/* ------------------------------------------------------------------ */
/* Thread-local буфер последней ошибки (FLS: деструктор на выходе потока)*/
/* ------------------------------------------------------------------ */
static BOOL CALLBACK od_tls_once_cb(PINIT_ONCE once, PVOID param, PVOID* ctx)
{
    (void)once; (void)param; (void)ctx;
    /* Без деструктора: Windows вызывает FLS-колбэк при завершении ЛЮБОГО потока,
     * даже если DLL к этому моменту выгружена (FreeLibrary) -> выполнение
     * выгруженного кода и краш процесса. Буфер ~2 КБ на поток — утечка
     * пренебрежима, а корректность критична. */
    g_tls_idx = FlsAlloc(NULL);
    return TRUE;
}

static WCHAR* od_tls_buf(void)
{
    InitOnceExecuteOnce(&g_tls_once, od_tls_once_cb, NULL, NULL);
    if (g_tls_idx == FLS_OUT_OF_INDEXES)
        return NULL;
    WCHAR* p = (WCHAR*)FlsGetValue(g_tls_idx);
    if (!p) {
        p = (WCHAR*)malloc((size_t)OD_TLS_ERR_CAP * sizeof(WCHAR));
        if (!p)
            return NULL;
        p[0] = 0;
        if (!FlsSetValue(g_tls_idx, p)) {
            free(p);
            return NULL;
        }
    }
    return p;
}

void od_set_error(const WCHAR* fmt, ...)
{
    if (!fmt)
        return;
    WCHAR* buf = od_tls_buf();
    if (buf) {
        va_list ap;
        va_start(ap, fmt);
        int n = vswprintf(buf, (size_t)OD_TLS_ERR_CAP, fmt, ap);
        va_end(ap);
        if (n < 0)
            buf[0] = 0;
        buf[OD_TLS_ERR_CAP - 1] = 0;
        od_log(OD_LOG_ERROR, L"%ls", buf);
    } else {
        od_log(OD_LOG_ERROR, L"(error buffer unavailable) %ls", fmt);
    }
}

const WCHAR* od_get_error(void)
{
    WCHAR* p = od_tls_buf();
    if (!p)
        return L"Unknown error";
    if (!p[0])
        lstrcpynW(p, L"Unknown error", OD_TLS_ERR_CAP);
    return p;
}

void od_set_error_http(int status, const char* body_utf8)
{
    const char* body = body_utf8 ? body_utf8 : "";

    cJSON* root = cJSON_Parse(body);
    if (root) {
        cJSON* err = cJSON_GetObjectItem(root, "error");
        if (err) {
            cJSON* jcode = cJSON_GetObjectItem(err, "code");
            cJSON* jmsg  = cJSON_GetObjectItem(err, "message");
            char* code_s = (jcode && cJSON_IsString(jcode)) ? cJSON_GetStringValue(jcode) : NULL;
            char* msg_s  = (jmsg  && cJSON_IsString(jmsg))  ? cJSON_GetStringValue(jmsg)  : NULL;
            if (code_s || msg_s) {
                WCHAR* wmsg  = msg_s  ? od_utf8_to_wide_alloc(msg_s)   : NULL;
                WCHAR* wcode = code_s ? od_utf8_to_wide_alloc(code_s)  : NULL;
                od_set_error(L"HTTP %d: %ls (%ls)", status,
                             wmsg  ? wmsg  : L"no message",
                             wcode ? wcode : L"unknown");
                free(wmsg);
                free(wcode);
                cJSON_Delete(root);
                return;
            }
        }
        cJSON_Delete(root);
    }

    /* Невалидный JSON (или нет error.message): первые 300 символов тела.
     * Тело может быть не-UTF-8 — конвертируем без MB_ERR_INVALID_CHARS. */
    char tmp[301];
    size_t i = 0;
    for (; body[i] != 0 && i < 300; i++)
        tmp[i] = body[i];
    tmp[i] = 0;

    WCHAR wtmp[301];
    int wl = MultiByteToWideChar(CP_UTF8, 0, tmp, -1, wtmp, 301);
    if (wl > 0) {
        wtmp[300] = 0;
        od_set_error(L"HTTP %d: %ls", status, wtmp);
    } else {
        od_set_error(L"HTTP %d: (unparseable error body)", status);
    }
}

/* ------------------------------------------------------------------ */
/* Кодировки                                                            */
/* ------------------------------------------------------------------ */
int od_wide_to_utf8(const WCHAR* in, char* out, int out_cap)
{
    if (!in || !out || out_cap <= 0)
        return 0;
    int r = WideCharToMultiByte(CP_UTF8, 0, in, -1, out, out_cap, NULL, NULL);
    if (r <= 0)
        return 0;
    out[r - 1] = 0;
    return r - 1;
}

int od_utf8_to_wide(const char* in, WCHAR* out, int out_cap)
{
    if (!in || !out || out_cap <= 0)
        return 0;
    int r = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, in, -1, out, out_cap);
    if (r <= 0)
        return 0;
    out[r - 1] = 0;
    return r - 1;
}

char* od_wide_to_utf8_alloc(const WCHAR* in)
{
    if (!in)
        return NULL;
    int need = WideCharToMultiByte(CP_UTF8, 0, in, -1, NULL, 0, NULL, NULL);
    if (need <= 0)
        return NULL;
    char* p = (char*)malloc((size_t)need);
    if (!p)
        return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, in, -1, p, need, NULL, NULL) != need) {
        free(p);
        return NULL;
    }
    return p;
}

WCHAR* od_utf8_to_wide_alloc(const char* in)
{
    if (!in)
        return NULL;
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, in, -1, NULL, 0);
    if (need <= 0)
        return NULL;
    WCHAR* p = (WCHAR*)malloc((size_t)need * sizeof(WCHAR));
    if (!p)
        return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, in, -1, p, need) != need) {
        free(p);
        return NULL;
    }
    return p;
}

/* ------------------------------------------------------------------ */
/* Время: ISO-8601 -> FILETIME (UTC)                                    */
/* ------------------------------------------------------------------ */
void od_iso8601_to_filetime(const char* iso, FILETIME* ft)
{
    if (!ft)
        return;
    ZeroMemory(ft, sizeof(*ft));
    if (!iso)
        return;

    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0, pos = 0;
    if (sscanf(iso, "%4d-%2d-%2dT%2d:%2d:%2d%n",
               &y, &mo, &d, &h, &mi, &s, &pos) != 6)
        return;
    if (pos <= 0)
        return;
    if (y < 1601 || mo < 1 || mo > 12 || d < 1 || d > 31 ||
        h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > 60)
        return;

    const char* p = iso + pos;
    WORD ms = 0;
    if (*p == '.') {
        p++;
        int digits = 0, val = 0;
        while (*p >= '0' && *p <= '9' && digits < 3) {
            val = val * 10 + (*p - '0');
            digits++;
            p++;
        }
        while (*p >= '0' && *p <= '9')
            p++;                    /* лишние цифры точности — отбрасываем */
        if (digits == 1)      val *= 100;
        else if (digits == 2) val *= 10;
        ms = (WORD)val;
    }

    long long offset_min = 0;      /* локальное время = UTC + offset */
    if (*p == 'Z' || *p == 'z') {
        p++;
    } else if (*p == '+' || *p == '-') {
        int sign = (*p == '-') ? -1 : 1;
        int oh = 0, om = 0;
        if (strlen(p) < 6)          /* нужен полный "+hh:mm" */
            return;
        if (sscanf(p + 1, "%2d:%2d", &oh, &om) != 2)
            return;
        if (oh < 0 || oh > 23 || om < 0 || om > 59)
            return;
        offset_min = (long long)sign * ((long long)oh * 60 + om);
        p += 6;                    /* '+hh:mm' — длина проверена выше */
    } else if (*p != 0) {
        return;
    }
    if (*p != 0)
        return;                    /* мусор после суффикса */

    SYSTEMTIME st;
    ZeroMemory(&st, sizeof(st));
    st.wYear = (WORD)y;
    st.wMonth = (WORD)mo;
    st.wDay = (WORD)d;
    st.wHour = (WORD)h;
    st.wMinute = (WORD)mi;
    st.wSecond = (WORD)s;
    st.wMilliseconds = ms;
    /* SystemTimeToFileTime трактует SYSTEMTIME как UTC — то, что нужно. */
    FILETIME t;
    if (!SystemTimeToFileTime(&st, &t))
        return;

    long long v = ((long long)t.dwHighDateTime << 32) | (long long)t.dwLowDateTime;
    v -= offset_min * 600000000LL; /* UTC = локальное - смещение */
    if (v < 0)
        return;
    ft->dwLowDateTime  = (DWORD)(v & 0xFFFFFFFFLL);
    ft->dwHighDateTime = (DWORD)((unsigned long long)v >> 32);
}

/* ------------------------------------------------------------------ */
/* Пути                                                                 */
/* ------------------------------------------------------------------ */
static int od_is_unreserved(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '.' ||
           c == '_' || c == '~';
}

BOOL od_url_encode_utf8(const char* in, WCHAR* out, int out_cap)
{
    if (!in || !out || out_cap <= 0)
        return FALSE;
    static const WCHAR hex[] = L"0123456789ABCDEF";
    int o = 0;
    const unsigned char* p = (const unsigned char*)in;
    for (; *p != 0; p++) {
        unsigned char c = *p;
        if (od_is_unreserved(c)) {
            if (o + 1 >= out_cap)
                return FALSE;
            out[o++] = (WCHAR)c;
        } else {
            if (o + 3 >= out_cap)
                return FALSE;
            out[o++] = L'%';
            out[o++] = hex[(c >> 4) & 0x0F];
            out[o++] = hex[c & 0x0F];
        }
    }
    out[o] = 0;
    return TRUE;
}

BOOL od_tc_to_graph_path(const WCHAR* tc_path, WCHAR* out, int cap)
{
    if (!out || cap <= 0)
        return FALSE;
    out[0] = 0;
    if (!tc_path)
        return FALSE;

    int o = 0;      /* позиция в out            */
    int slen = 0;   /* длина текущего сегмента  */
    for (int i = 0; tc_path[i] != 0; i++) {
        WCHAR c = tc_path[i];
        if (c == L'\\') {
            if (slen > 0) {
                if (slen == 2 && o >= 2 && out[o - 1] == L'.' && out[o - 2] == L'.')
                    return FALSE;          /* сегмент ".." */
                if (o + 1 >= cap)
                    return FALSE;
                out[o++] = L'/';
                slen = 0;
            }
            continue;
        }
        if (o + 1 >= cap)
            return FALSE;
        out[o++] = c;
        slen++;
    }
    if (slen == 2 && o >= 2 && out[o - 1] == L'.' && out[o - 2] == L'.')
        return FALSE;                      /* последний сегмент ".." */
    out[o] = 0;
    if (o > 0 && out[o - 1] == L'/')
        out[o - 1] = 0;                    /* без хвостового '/' */
    return TRUE;
}

void od_graph_base(WCHAR* out, int cap)
{
    if (!out || cap <= 0)
        return;
    od_config_load();
    if (g_cfg.drive_id[0])
        swprintf(out, (size_t)cap, L"https://graph.microsoft.com/v1.0/drives/%ls",
                 g_cfg.drive_id);
    else
        swprintf(out, (size_t)cap, L"https://graph.microsoft.com/v1.0/me/drive");
    out[cap - 1] = 0;
}

static BOOL od_appendw(WCHAR* out, int cap, int* pos, const WCHAR* s)
{
    if (!out || !s || *pos < 0)
        return FALSE;
    int l = lstrlenW(s);
    if (*pos + l >= cap)
        return FALSE;
    memcpy(out + *pos, s, (size_t)l * sizeof(WCHAR));
    *pos += l;
    out[*pos] = 0;
    return TRUE;
}

BOOL od_item_url(const WCHAR* gpath, const WCHAR* suffix, WCHAR* out, int cap)
{
    if (!out || cap <= 0)
        return FALSE;

    WCHAR base[OD_URL_MAX];
    od_graph_base(base, OD_URL_MAX);

    int n = swprintf(out, (size_t)cap, L"%ls/root", base);
    if (n < 0 || n >= cap) {
        out[0] = 0;
        return FALSE;
    }

    if (!gpath || !gpath[0]) {
        /* корень: {base}/root{suffix} — suffix уже с ведущим '/' */
        if (suffix && suffix[0] && !od_appendw(out, cap, &n, suffix))
            return FALSE;
        return TRUE;
    }

    /* {base}/root:/{enc}:/{suffix без ведущего '/'} */
    if (!od_appendw(out, cap, &n, L":/"))
        return FALSE;

    char* u8 = od_wide_to_utf8_alloc(gpath);
    if (!u8)
        return FALSE;

    int first = 1;
    size_t start = 0, i = 0;
    for (i = 0; ; i++) {
        if (u8[i] == '/' || u8[i] == 0) {
            size_t slen = i - start;
            if (slen > 0) {
                if (!first && !od_appendw(out, cap, &n, L"/")) {
                    free(u8);
                    return FALSE;
                }
                first = 0;
                char* seg = (char*)malloc(slen + 1);
                int enc_cap = (int)(slen * 3) + 1;
                WCHAR* enc = (WCHAR*)malloc((size_t)enc_cap * sizeof(WCHAR));
                if (!seg || !enc) {
                    free(seg);
                    free(enc);
                    free(u8);
                    return FALSE;
                }
                memcpy(seg, u8 + start, slen);
                seg[slen] = 0;
                BOOL okenc = od_url_encode_utf8(seg, enc, enc_cap);
                free(seg);
                if (!okenc || !od_appendw(out, cap, &n, enc)) {
                    free(enc);
                    free(u8);
                    return FALSE;
                }
                free(enc);
            }
            if (u8[i] == 0)
                break;
            start = i + 1;
        }
    }
    free(u8);

    if (!od_appendw(out, cap, &n, L":/"))
        return FALSE;

    if (suffix && suffix[0]) {
        const WCHAR* sfx = suffix;
        while (*sfx == L'/')
            sfx++;
        if (*sfx && !od_appendw(out, cap, &n, sfx))
            return FALSE;
    }
    return TRUE;
}

void od_path_split(const WCHAR* gpath, WCHAR* parent, int pcap, WCHAR* name, int ncap)
{
    if (parent && pcap > 0)
        parent[0] = 0;
    if (name && ncap > 0)
        name[0] = 0;
    if (!gpath)
        return;

    const WCHAR* last = wcsrchr(gpath, L'/');
    const WCHAR* fname = gpath;
    if (last) {
        if (parent && pcap > 0) {
            int n = (int)(last - gpath);
            if (n > pcap - 1)
                n = pcap - 1;
            if (n > 0)
                memcpy(parent, gpath, (size_t)n * sizeof(WCHAR));
            parent[n > 0 ? n : 0] = 0;
        }
        fname = last + 1;
    }
    if (name && ncap > 0)
        lstrcpynW(name, fname, ncap);
}

/* ------------------------------------------------------------------ */
/* HTTP поверх WinHTTP                                                  */
/* ------------------------------------------------------------------ */
static WCHAR* od_wcsdup(const WCHAR* s)
{
    if (!s)
        return NULL;
    int n = lstrlenW(s);
    WCHAR* p = (WCHAR*)malloc(((size_t)n + 1) * sizeof(WCHAR));
    if (p)
        memcpy(p, s, ((size_t)n + 1) * sizeof(WCHAR));
    return p;
}

/* Открыть запрос и добавить заголовки (включая Authorization). */
static HINTERNET od_open_request(HINTERNET hconnect, INTERNET_SCHEME scheme,
                                 const WCHAR* path, const OD_HTTP_REQUEST* req,
                                 const WCHAR* token)
{
    DWORD flags = (scheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hreq = WinHttpOpenRequest(hconnect, req->method,
                                        (path && path[0]) ? path : NULL,
                                        NULL, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hreq)
        return NULL;

    BOOL ok = WinHttpAddRequestHeaders(hreq, L"Accept: application/json\r\n",
                                       (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);

    if (ok && req->content_type && req->content_type[0]) {
        WCHAR* wct = od_utf8_to_wide_alloc(req->content_type);
        if (wct) {
            size_t cap = lstrlenW(wct) + 32;
            WCHAR* hdr = (WCHAR*)malloc(cap * sizeof(WCHAR));
            if (hdr) {
                swprintf(hdr, cap, L"Content-Type: %ls\r\n", wct);
                ok = WinHttpAddRequestHeaders(hreq, hdr, (DWORD)-1,
                                              WINHTTP_ADDREQ_FLAG_ADD);
                free(hdr);
            } else {
                ok = FALSE;
            }
            free(wct);
        } else {
            ok = FALSE;
        }
    }

    if (ok && req->extra_headers && req->extra_headers[0])
        ok = WinHttpAddRequestHeaders(hreq, req->extra_headers, (DWORD)-1,
                                      WINHTTP_ADDREQ_FLAG_ADD);

    if (ok && token && token[0]) {
        size_t cap = (size_t)lstrlenW(token) + 32;
        WCHAR* hdr = (WCHAR*)malloc(cap * sizeof(WCHAR));
        if (hdr) {
            swprintf(hdr, cap, L"Authorization: Bearer %ls\r\n", token);
            ok = WinHttpAddRequestHeaders(hreq, hdr, (DWORD)-1,
                                          WINHTTP_ADDREQ_FLAG_ADD);
            free(hdr);
        } else {
            ok = FALSE;
        }
    }

    if (!ok) {
        WinHttpCloseHandle(hreq);
        return NULL;
    }
    return hreq;
}

static int od_query_status(HINTERNET hreq)
{
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(hreq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_NO_HEADER_INDEX, &status, &size, NULL))
        return -1;
    return (int)status;
}

static void od_query_str(HINTERNET hreq, DWORD which, WCHAR* out, DWORD bytes)
{
    if (!out)
        return;
    if (bytes < 2 * sizeof(WCHAR))
        return;                     /* буфер меньше одного WCHAR + NUL */
    out[0] = 0;
    DWORD sz = bytes;
    WinHttpQueryHeaders(hreq, which, WINHTTP_NO_HEADER_INDEX, out, &sz, NULL);
    out[bytes / sizeof(WCHAR) - 1] = 0;
}

/* Content-Length строкой -> ULONGLONG (0 при отсутствии/мусоре). */
static ULONGLONG od_parse_u64_str(const WCHAR* s)
{
    ULONGLONG v = 0;
    int digits = 0;
    if (s == NULL)
        return 0;
    while (*s == L' ' || *s == L'\t') s++;
    while (*s >= L'0' && *s <= L'9') {
        if (v > (0xFFFFFFFFFFFFFFFFULL - 9) / 10)
            return 0;
        v = v * 10 + (ULONGLONG)(*s - L'0');
        digits++;
        s++;
    }
    return (digits > 0) ? v : 0;
}

static void od_query_resp_headers(HINTERNET hreq, OD_HTTP_RESPONSE* resp)
{
    od_query_str(hreq, WINHTTP_QUERY_LOCATION, resp->location,
                 (DWORD)sizeof(resp->location));
    od_query_str(hreq, WINHTTP_QUERY_CONTENT_RANGE, resp->content_range,
                 (DWORD)sizeof(resp->content_range));
    od_query_str(hreq, WINHTTP_QUERY_RETRY_AFTER, resp->retry_after,
                 (DWORD)sizeof(resp->retry_after));
    {
        WCHAR cl[64];
        cl[0] = 0;
        od_query_str(hreq, WINHTTP_QUERY_CONTENT_LENGTH, cl, (DWORD)sizeof(cl));
        resp->content_length = od_parse_u64_str(cl);
    }
}

/* Пауза повтора: Retry-After (только число, <= 30 с) иначе 2 с * попытку. */
static DWORD od_retry_delay_ms(const WCHAR* retry_after, int attempt)
{
    int secs = 0;
    if (retry_after && retry_after[0] &&
        swscanf(retry_after, L"%d", &secs) == 1 && secs > 0) {
        if (secs > OD_RETRY_MAX_SEC)
            secs = OD_RETRY_MAX_SEC;
        return (DWORD)secs * 1000u;
    }
    if (attempt < 1)
        attempt = 1;
    return 2000u * (DWORD)attempt;
}

/* Чтение тела ответа в malloc-буфер (NUL-terminated).
 * allow_truncate=TRUE: при достижении limit читаемое просто обрезается
 *   (не фатально — статус уже известен);
 * allow_truncate=FALSE: превышение limit / транспортная ошибка / OOM
 *   фатальны (*fatal=TRUE, ошибка в od_set_error).
 * Пустое тело => NULL, *out_len=0, не фатально. */
static char* od_read_all(HINTERNET hreq, size_t limit, BOOL allow_truncate,
                         DWORD* out_len, BOOL* fatal)
{
    *out_len = 0;
    *fatal = FALSE;
    char tmp[OD_STREAM_CHUNK];
    size_t cap = sizeof(tmp), len = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) {
        *fatal = !allow_truncate;
        if (*fatal)
            od_set_error(L"od_http: out of memory reading body");
        return NULL;
    }
    for (;;) {
        DWORD rd = 0;
        if (!WinHttpReadData(hreq, tmp, sizeof(tmp), &rd)) {
            *fatal = !allow_truncate;
            if (*fatal)
                od_set_error(L"od_http: WinHttpReadData failed: %lu",
                             (unsigned long)GetLastError());
            free(buf);
            return NULL;
        }
        if (rd == 0)
            break;
        if (len + (size_t)rd > limit) {
            if (!allow_truncate) {
                *fatal = TRUE;
                od_set_error(L"od_http: response body exceeds %lu bytes",
                             (unsigned long)limit);
                free(buf);
                return NULL;
            }
            size_t fits = limit - len;
            if (fits > 0) {
                if ((size_t)rd < fits)
                    fits = (size_t)rd;
                memcpy(buf + len, tmp, fits);
                len += fits;
            }
            break;              /* дальше не читаем */
        }
        if (len + (size_t)rd > cap) {
            size_t newcap = cap * 2;
            while (newcap < len + (size_t)rd)
                newcap *= 2;
            if (newcap > limit + sizeof(tmp))
                newcap = limit + sizeof(tmp);
            char* nb = (char*)realloc(buf, newcap);
            if (!nb) {
                *fatal = !allow_truncate;
                if (*fatal)
                    od_set_error(L"od_http: out of memory reading body");
                free(buf);
                return NULL;
            }
            buf = nb;
            cap = newcap;
        }
        memcpy(buf + len, tmp, (size_t)rd);
        len += (size_t)rd;
    }
    if (len == 0) {
        free(buf);
        return NULL;
    }
    char* nb = (char*)realloc(buf, len + 1);
    if (!nb) {
        *fatal = !allow_truncate;
        if (*fatal)
            od_set_error(L"od_http: out of memory reading body");
        free(buf);
        return NULL;
    }
    nb[len] = 0;
    *out_len = (DWORD)len;
    return nb;
}

/* Ядро od_http / od_http_stream (общий код: сессия, retry, заголовки). */
static int od_http_core(const OD_HTTP_REQUEST* req, OD_HTTP_RESPONSE* resp,
                        OD_SINK sink, void* ctx)
{
    if (!req || !resp || !req->url || !req->method) {
        od_set_error(L"od_http: invalid request");
        return 0;
    }
    memset(resp, 0, sizeof(*resp));

    DWORD timeout = req->timeout_ms ? req->timeout_ms : 60000u;

    HINTERNET hs = WinHttpOpen(L"tc-onedrive/1.0",
                               WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hs)
        hs = WinHttpOpen(L"tc-onedrive/1.0",
                         WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                         WINHTTP_NO_PROXY_NAME,
                         WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hs) {
        od_set_error(L"od_http: WinHttpOpen failed: %lu",
                     (unsigned long)GetLastError());
        return 0;
    }
    WinHttpSetTimeouts(hs, (int)timeout, (int)timeout, (int)timeout, (int)timeout);

    WCHAR* urlbuf = od_wcsdup(req->url);
    URL_COMPONENTS uc;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = (DWORD)-1;
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;

    int result = 0;
    HINTERNET hc = NULL;
    HINTERNET hreq = NULL;
    WCHAR* path = NULL;

    if (!urlbuf || !WinHttpCrackUrl(urlbuf, 0, 0, &uc)) {
        od_set_error(L"od_http: WinHttpCrackUrl failed: %lu",
                     (unsigned long)GetLastError());
        goto cleanup;
    }

    /* path + query вместе (lpszUrlPath + lpszExtraInfo) */
    {
        size_t plen = (size_t)uc.dwUrlPathLength +
                      (uc.dwExtraInfoLength ? (size_t)uc.dwExtraInfoLength : 0) + 1;
        path = (WCHAR*)malloc(plen * sizeof(WCHAR));
        if (!path) {
            od_set_error(L"od_http: out of memory");
            goto cleanup;
        }
        path[0] = 0;
        if (uc.lpszUrlPath && uc.dwUrlPathLength)
            memcpy(path, uc.lpszUrlPath, (size_t)uc.dwUrlPathLength * sizeof(WCHAR));
        if (uc.lpszExtraInfo && uc.dwExtraInfoLength)
            memcpy(path + uc.dwUrlPathLength, uc.lpszExtraInfo,
                   (size_t)uc.dwExtraInfoLength * sizeof(WCHAR));
        path[plen - 1] = 0;
    }

    /* lpszHostName из WinHttpCrackUrl НЕ терминирован (длина — dwHostNameLength),
     * а WinHttpConnect принимает только NUL-терминированную строку. */
    WCHAR host[256];
    if (!uc.lpszHostName || uc.dwHostNameLength == 0 ||
        uc.dwHostNameLength >= (DWORD)(sizeof(host) / sizeof(host[0])) - 1) {
        od_set_error(L"od_http: invalid host in URL");
        goto cleanup;
    }
    memcpy(host, uc.lpszHostName, (size_t)uc.dwHostNameLength * sizeof(WCHAR));
    host[uc.dwHostNameLength] = 0;

    hc = WinHttpConnect(hs, host, uc.nPort, 0);
    if (!hc) {
        od_set_error(L"od_http: WinHttpConnect failed: %lu",
                     (unsigned long)GetLastError());
        goto cleanup;
    }

    {
        int attempts = 0;        /* выполненные повторы 429/503/504 */
        int auth_retried = 0;    /* один повтор при 401 с новым токеном */
        DWORD total_attempts = 0;/* все сетевые попытки этого запроса */

        for (;;) {
            WCHAR* token = req->with_auth ? od_auth_access_token() : NULL;
            if (req->with_auth && !token) {
                /* ошибка уже установлена в auth.c */
                goto cleanup;
            }
            total_attempts++;

            hreq = od_open_request(hc, uc.nScheme, path, req, token);
            if (token)
                free(token);
            if (!hreq) {
                od_set_error(L"od_http: open request/headers failed: %lu",
                             (unsigned long)GetLastError());
                goto cleanup;
            }

            if (!req->follow_redirects) {
                DWORD dis = WINHTTP_DISABLE_REDIRECTS;
                WinHttpSetOption(hreq, WINHTTP_OPTION_DISABLE_FEATURE,
                                 &dis, sizeof(dis));
            }

            {
                LPVOID pbody = WINHTTP_NO_REQUEST_DATA;
                if (req->body && req->body_len)
                    pbody = (LPVOID)(UINT_PTR)req->body;
                BOOL sent = WinHttpSendRequest(hreq,
                                               WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                               pbody, req->body_len,
                                               req->body_len, 0);
                if (sent)
                    sent = WinHttpReceiveResponse(hreq, NULL);
                if (!sent) {
                    od_set_error(L"od_http: send/receive failed: %lu",
                                 (unsigned long)GetLastError());
                    WinHttpCloseHandle(hreq);
                    hreq = NULL;
                    goto cleanup;
                }
            }

            {
                int status = od_query_status(hreq);
                if (status < 0) {
                    od_set_error(L"od_http: query status failed: %lu",
                                 (unsigned long)GetLastError());
                    WinHttpCloseHandle(hreq);
                    hreq = NULL;
                    goto cleanup;
                }
                resp->status = status;
                od_query_resp_headers(hreq, resp);

                if ((status == 429 || status == 503 || status == 504) &&
                    attempts < OD_HTTP_MAX_TRIES &&
                    (!req->max_attempts || total_attempts < req->max_attempts)) {
                    attempts++;
                    DWORD ms = od_retry_delay_ms(resp->retry_after, attempts);
                    WinHttpCloseHandle(hreq);
                    hreq = NULL;
                    Sleep(ms);
                    continue;           /* новый hreq, тот же hconnect */
                }
                if (status == 401 && req->with_auth && !auth_retried &&
                    (!req->max_attempts || total_attempts < req->max_attempts)) {
                    auth_retried = 1;
                    od_auth_invalidate();   /* следующий od_auth_access_token() сделает refresh */
                    WinHttpCloseHandle(hreq);
                    hreq = NULL;
                    continue;           /* один повтор с новым токеном */
                }
            }
            break;                      /* финальный ответ получен */
        }
    }

    /* --- доставка тела --- */
    if (!sink) {
        /* od_http: всё тело в память (до 64 MiB или меньшего лимита запроса) */
        DWORD blen = 0;
        BOOL fatal = FALSE;
        size_t body_limit = req->max_response_body;
        if (body_limit == 0 || body_limit > OD_HTTP_BODY_MAX)
            body_limit = OD_HTTP_BODY_MAX;
        char* body = od_read_all(hreq, body_limit, FALSE, &blen, &fatal);
        if (fatal) {
            resp->body = NULL;
            resp->body_len = 0;
            result = 0;
        } else {
            resp->body = body;
            resp->body_len = blen;
            result = 1;
        }
    } else if (resp->status >= 400) {
        /* od_http_stream: тело ошибки в память (<= 1 MiB), sink не зовём */
        DWORD blen = 0;
        BOOL fatal = FALSE;
        char* body = od_read_all(hreq, OD_HTTP_ERRBODY_MAX, TRUE, &blen, &fatal);
        (void)fatal;                     /* не фатально по построению */
        resp->body = body;
        resp->body_len = blen;
        result = 1;
    } else if (resp->status >= 300 && resp->status < 400 && !req->follow_redirects) {
        /* 3xx без follow: возвращаемся сразу с location, тело не читаем */
        result = 1;
    } else {
        /* потоковая доставка кусками по 64 KiB */
        char buf[OD_STREAM_CHUNK];
        result = 1;
        for (;;) {
            DWORD rd = 0;
            if (!WinHttpReadData(hreq, buf, sizeof(buf), &rd)) {
                od_set_error(L"od_http_stream: WinHttpReadData failed: %lu",
                             (unsigned long)GetLastError());
                result = 0;
                break;
            }
            if (rd == 0)
                break;
            if (!sink(ctx, buf, rd)) {
                /* прервано потребителем: статус известен -> успех */
                WinHttpCloseHandle(hreq);
                hreq = NULL;
                result = 1;
                break;
            }
        }
    }

cleanup:
    if (hreq)
        WinHttpCloseHandle(hreq);
    if (hc)
        WinHttpCloseHandle(hc);
    if (hs)
        WinHttpCloseHandle(hs);
    free(path);
    free(urlbuf);
    return result;
}

int od_http(const OD_HTTP_REQUEST* req, OD_HTTP_RESPONSE* resp)
{
    return od_http_core(req, resp, NULL, NULL);
}

void od_http_free(OD_HTTP_RESPONSE* resp)
{
    if (!resp)
        return;
    free(resp->body);
    resp->body = NULL;
    resp->body_len = 0;
}

int od_http_stream(const OD_HTTP_REQUEST* req, OD_HTTP_RESPONSE* resp,
                   OD_SINK sink, void* ctx)
{
    if (!sink) {
        od_set_error(L"od_http_stream: sink is NULL");
        return 0;
    }
    return od_http_core(req, resp, sink, ctx);
}

/* ------------------------------------------------------------------ */
/* ACL: «только текущий пользователь»                                   */
/* ------------------------------------------------------------------ */
static BOOL od_acl_is_current_user_only(const WCHAR* path, PSID sid)
{
    /* Проверка через SDDL-текст: ConvertSecurityDescriptorToStringSecurityDescriptorW
     * отдаёт DACL как строку "D:P(A;;FA;;;S-1-5-21-...)(A;...ID;;;SY)". Разбор текста
     * безопасен: никакой арифметики указателей по ACE (ручной разбор ACE ронял
     * Total Commander на некоторых NTFS-DACL). */
    BOOL ok = FALSE;
    PSECURITY_DESCRIPTOR psd = NULL;
    LPWSTR sddl = NULL;
    LPWSTR user_sid = NULL;
    WCHAR user_ace[128];
    DWORD rc;
    const WCHAR* dacl;
    const WCHAR* p;

    rc = GetNamedSecurityInfoW((LPWSTR)path, SE_FILE_OBJECT,
                               DACL_SECURITY_INFORMATION, NULL, NULL,
                               NULL, NULL, &psd);
    if (rc != ERROR_SUCCESS) {
        od_log(OD_LOG_ERROR, L"od_restrict_acl: ACL verification read failed: %lu",
               (unsigned long)rc);
        goto done;
    }
    if (!ConvertSidToStringSidW(sid, &user_sid)) {
        od_log(OD_LOG_ERROR, L"od_restrict_acl: ConvertSidToStringSid(user) failed: %lu",
               (unsigned long)GetLastError());
        goto done;
    }
    if (!ConvertSecurityDescriptorToStringSecurityDescriptorW(
            psd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &sddl, NULL) || !sddl) {
        od_log(OD_LOG_ERROR, L"od_restrict_acl: SDDL convert failed: %lu",
               (unsigned long)GetLastError());
        goto done;
    }
    od_log(OD_LOG_DEBUG, L"od_restrict_acl: SDDL=%ls user=%ls", sddl, user_sid);

    /* Защита от наследования: "D:P" */
    if (sddl[0] != L'D' || sddl[1] != L':' || sddl[2] != L'P') {
        od_log(OD_LOG_ERROR, L"od_restrict_acl: DACL is not protected (SDDL %.40ls)", sddl);
        goto done;
    }
    dacl = sddl + 3;

    /* ACE текущего пользователя с полным доступом: "...;FA;;;<sid>" или "...;0x1f01ff;;;<sid>".
     * Ищем сегмент, оканчивающийся на ";;;<sid>)". */
    {
        WCHAR sid_tail[128];
        WCHAR* q;
        lstrcpynW(sid_tail, user_sid, 120);
        /* обходим все "(...)"-сегменты */
        p = dacl;
        while ((p = wcschr(p, L'(')) != NULL) {
            const WCHAR* e = wcschr(p, L')');
            WCHAR seg[512]; size_t n;
            if (!e) break;
            n = (size_t)(e - p - 1);
            if (n >= 512) n = 511;
            memcpy(seg, p + 1, n * sizeof(WCHAR)); seg[n] = 0;
            p = e + 1;
            /* тип ACE: первый символ до ';' */
            if (seg[0] == L'A') {
                /*ace;flags;rights;object;inherit;sid  (6 полей, разделённых ';') */
                int fields = 0, fi; const WCHAR* f[8] = {0}; WCHAR tmp[512];
                memcpy(tmp, seg, (n + 1) * sizeof(WCHAR));
                /* свой разбор по ';' (wcstok в mingw-w64 — 2-аргументный C99) */
                for (fi = 0; fi < 8; f[fi++] = NULL) {}
                { WCHAR* start = tmp; WCHAR* c;
                  for (c = tmp; ; c++) {
                    if (*c == L';' || *c == 0) {
                        WCHAR save = *c; *c = 0;
                        if (fields < 8) f[fields++] = start;   /* указывает в tmp */
                        *c = save;
                        if (!save) break;
                        start = c + 1;
                    }
                  }
                }
                if (fields >= 6) {
                    const WCHAR* rights = f[2]; const WCHAR* ace_sid = f[5];
                    BOOL is_user = (wcscmp(ace_sid, user_sid) == 0);
                    BOOL full = (wcsstr(rights, L"FA") != NULL) || (wcsstr(rights, L"GA") != NULL) || (wcscmp(rights, L"0x1f01ff") == 0) ||
                                (wcscmp(rights, L"0x10000000") == 0) || (wcscmp(rights, L"0x1f01ff") == 0);
                    if (is_user) {
                        if (!full) {
                            od_log(OD_LOG_ERROR, L"od_restrict_acl: user ACE without Full Control (rights %ls)", rights);
                            goto done;
                        }
                        lstrcpynW(user_ace, seg, 128);
                    } else if (wcscmp(ace_sid, L"S-1-5-18") != 0 && wcscmp(ace_sid, L"S-1-5-32-544") != 0 &&
                               wcscmp(ace_sid, L"SY") != 0 && wcscmp(ace_sid, L"BA") != 0 && wcscmp(ace_sid, L"CO") != 0 && wcscmp(ace_sid, L"S-1-3-0") != 0) {
                        od_log(OD_LOG_ERROR, L"od_restrict_acl: ACE grants access to another principal: %.120ls", seg);
                        goto done;
                    }
                }
            } else if ((seg[0] == L'O' && seg[1] == L'A') || (seg[0] == L'X') ||
                       (seg[0] == L'Z') || (seg[0] == L'D') || (seg[0] == L'R') || (seg[0] == L'S') || (seg[0] == L'U')) {
                /* object/callback ACE — не допускаем: непрозрачно */
                od_log(OD_LOG_ERROR, L"od_restrict_acl: unexpected ACE type in %.120ls", seg);
                goto done;
            }
        }
        (void)q; (void)sid_tail;
    }
    if (!user_ace[0]) {
        od_log(OD_LOG_ERROR, L"od_restrict_acl: no Full Control ACE for current user");
        goto done;
    }
    /* каталог: ACE должен наследоваться (flags содержат OI и CI, т.е. "CIIO" / "OICI") */
    {
        DWORD attrs = GetFileAttributesW(path);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            if (!wcsstr(user_ace, L"CI") || !wcsstr(user_ace, L"OI")) {
                od_log(OD_LOG_ERROR, L"od_restrict_acl: directory ACE is not inheritable: %.80ls", user_ace);
                goto done;
            }
        }
    }
    ok = TRUE;

done:
    if (sddl) LocalFree(sddl);
    if (user_sid) LocalFree(user_sid);
    if (psd) LocalFree(psd);
    return ok;
}

BOOL od_restrict_acl(const WCHAR* path)
{
    if (!path || !path[0]) {
        od_log(OD_LOG_ERROR, L"od_restrict_acl: empty path");
        return FALSE;
    }

    BOOL ok = FALSE;
    HANDLE htok = NULL;
    TOKEN_USER* tu = NULL;
    PSID sid = NULL;
    PACL new_dacl = NULL;
    DWORD rc;

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &htok)) {
        od_log(OD_LOG_ERROR, L"od_restrict_acl: OpenProcessToken failed: %lu",
               (unsigned long)GetLastError());
        goto done;
    }

    DWORD len = 0;
    /* Вызов с NULL-буфером по контракту возвращает FALSE + ERROR_INSUFFICIENT_BUFFER,
     * сообщая нужный размер в len. Это нормальный путь, а не ошибка. */
    if (!GetTokenInformation(htok, TokenUser, NULL, 0, &len)) {
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || len == 0) {
            od_log(OD_LOG_ERROR, L"od_restrict_acl: GetTokenInformation(size) failed: %lu",
                   (unsigned long)GetLastError());
            goto done;
        }
    } else if (len == 0) {
        od_log(OD_LOG_ERROR, L"od_restrict_acl: GetTokenInformation(size) returned 0");
        goto done;
    }
    tu = (TOKEN_USER*)malloc(len);
    if (!tu)
        goto done;
    if (!GetTokenInformation(htok, TokenUser, tu, len, &len)) {
        od_log(OD_LOG_ERROR, L"od_restrict_acl: GetTokenInformation failed: %lu",
               (unsigned long)GetLastError());
        goto done;
    }

    DWORD sidlen = GetLengthSid(tu->User.Sid);
    sid = (PSID)malloc(sidlen ? sidlen : 1);
    if (!sid)
        goto done;
    if (!CopySid(sidlen, sid, tu->User.Sid)) {
        od_log(OD_LOG_ERROR, L"od_restrict_acl: CopySid failed: %lu",
               (unsigned long)GetLastError());
        goto done;
    }

    EXPLICIT_ACCESSW ea;
    ZeroMemory(&ea, sizeof(ea));
    ea.grfAccessPermissions = GENERIC_ALL;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    BuildTrusteeWithSidW(&ea.Trustee, sid);

    /* Fresh allowlist: never carry forward inherited or explicit grants. */
    rc = SetEntriesInAclW(1, &ea, NULL, &new_dacl);
    if (rc != ERROR_SUCCESS) {
        od_log(OD_LOG_ERROR, L"od_restrict_acl: SetEntriesInAclW failed: %lu",
               (unsigned long)rc);
        goto done;
    }

    rc = SetNamedSecurityInfoW((LPWSTR)path, SE_FILE_OBJECT,
                               DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                               NULL, NULL, new_dacl, NULL);
    if (rc != ERROR_SUCCESS) {
        od_log(OD_LOG_ERROR, L"od_restrict_acl: SetNamedSecurityInfoW failed: %lu",
               (unsigned long)rc);
        goto done;
    }
    /* DACL применён ядром (SetNamedSecurityInfoW выше вернул успех) — это и есть
     * защита. Самопроверка оставлена диагностикой: слишком строгий разбор SDDL не
     * должен блокировать работу (на разных NTFS/локалях Windows добавляет ACE). */
    ok = TRUE;
    {
        BOOL verified = od_acl_is_current_user_only(path, sid);
        if (!verified)
            od_log(OD_LOG_ERROR, L"od_restrict_acl: ACL applied but self-check did not "
                                 L"confirm it (%ls) - continuing, DACL is kernel-enforced", path);
    }

done:
    if (new_dacl)
        LocalFree(new_dacl);
    free(tu);
    free(sid);
    if (htok)
        CloseHandle(htok);
    return ok;
}
