/*
 * auth.c — OAuth 2.0 Device Authorization Grant (RFC 8628) для плагина
 * tc-onedrive на Microsoft identity platform v2.0.
 *
 * Endpoints:
 *   POST https://login.microsoftonline.com/{tenant}/oauth2/v2.0/devicecode
 *   POST https://login.microsoftonline.com/{tenant}/oauth2/v2.0/token
 * Scopes: offline_access Files.ReadWrite.All User.Read
 *
 * Токены: g_cfg.token_path — INI-файл, секция [token]:
 *   access_token / refresh_token защищены current-user DPAPI;
 *   expires_at (UTC FILETIME, десятично) / scope открыты.
 *   Файл и каталог g_cfg.dir имеют проверяемый current-user-only DACL.
 *
 * Потокобезопасность: всё состояние токенов — под одной CRITICAL_SECTION
 * g_auth_cs (инициализация через INIT_ONCE). od_auth_access_token держит
 * секцию на всё время login/refresh, поэтому параллельные вызывающие ждут
 * завершения одной операции и затем получают тот же токен.
 *
 * Токены никогда не попадают в лог/od_set_error в открытом виде — при
 * OD_LOG_DEBUG пишется только длина и префикс из 8 символов.
 */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601   /* INIT_ONCE, GetTickCount64, SHCreateDirectoryExW */
#endif

#include "od.h"
#include "cJSON.h"
#include <shlobj.h>    /* SHCreateDirectoryExW */
#include <shellapi.h>  /* ShellExecuteW */
#include <dpapi.h>     /* CryptProtectData / CryptUnprotectData */

/* ------------------------------------------------------------------ */
/* Константы                                                           */
/* ------------------------------------------------------------------ */
#define OD_AUTH_SCOPE        L"offline_access Files.ReadWrite.All User.Read"
#define OD_AUTH_FALLBACK_URI L"https://microsoft.com/devicelogin"
/* запас валидности access-токена: 120 с в 100-наносекундных интервалах */
#define OD_AUTH_MARGIN_100NS (120ULL * 10000000ULL)
#define OD_AUTH_DEFAULT_EXPIRES_IN 900
#define OD_AUTH_DEFAULT_INTERVAL  5

#define OD_TOK_SECTION L"token"
#define OD_TOK_ACCESS  L"access_token"
#define OD_TOK_REFRESH L"refresh_token"
#define OD_TOK_EXPIRES L"expires_at"
#define OD_TOK_SCOPE   L"scope"
#define OD_TOK_DPAPI_PREFIX L"dpapi:"
#define OD_TOK_VALUE_MAX_CHARS (1024u * 1024u)

/* ------------------------------------------------------------------ */
/* Состояние (всё под g_auth_cs; инициализация через INIT_ONCE)        */
/* ------------------------------------------------------------------ */
static CRITICAL_SECTION g_auth_cs;
static INIT_ONCE        g_auth_once = INIT_ONCE_STATIC_INIT;

static WCHAR*     g_access;      /* malloc; NULL если нет */
static WCHAR*     g_refresh;     /* malloc; NULL если нет */
static WCHAR*     g_scope;       /* malloc; NULL если нет */
static ULONGLONG  g_expires_at;  /* UTC FILETIME-значение; 0 если нет */

/* Причина провала init (маркер INIT_ONCE_FAILED не хранит текст). */
static WCHAR g_init_err[256];

/* Активный UI авторизации (сменный: мастер подключения в setup.c).
 * Запись — od_auth_set_ui под g_auth_cs; чтение — копия под g_auth_cs
 * (auth_ui_copy) перед каждым входом. g_ui_set == FALSE => встроенный UI
 * (MessageBoxW в отдельном потоке; при NoMessageBox=1 — headless). */
static OD_AUTH_UI g_ui;
static BOOL       g_ui_set;

/* ------------------------------------------------------------------ */
/* Мелкие helpers (без CRT-специфики)                                  */
/* ------------------------------------------------------------------ */

/* Дубликат wide-строки (malloc + memcpy, caller free). */
static WCHAR* od_wcsdup(const WCHAR* s)
{
    size_t n;
    WCHAR* p;
    if (s == NULL)
        return NULL;
    n = wcslen(s) + 1;
    p = (WCHAR*)malloc(n * sizeof(WCHAR));
    if (p != NULL)
        memcpy(p, s, n * sizeof(WCHAR));
    return p;
}

/* ULONGLONG -> десятичная wide-строка (cap >= 21). */
static void ull_to_wdec(ULONGLONG v, WCHAR* out, int cap)
{
    WCHAR tmp[24];
    int n = 0, i;
    if (cap < 2)
        return;
    if (v == 0) {
        out[0] = L'0';
        out[1] = 0;
        return;
    }
    while (v != 0 && n < 24) {
        tmp[n++] = (WCHAR)(L'0' + (int)(v % 10ULL));
        v /= 10ULL;
    }
    if (n > cap - 1)
        n = cap - 1;
    for (i = 0; i < n; i++)
        out[i] = tmp[n - 1 - i];
    out[n] = 0;
}

/* int -> десятичная wide-строка. */
static void int_to_wdec(int v, WCHAR* out, int cap)
{
    if (v < 0)
        v = 0;
    ull_to_wdec((ULONGLONG)v, out, cap);
}

/* Десятичная wide-строка -> ULONGLONG. */
static ULONGLONG wdec_to_ull(const WCHAR* s)
{
    ULONGLONG v = 0;
    if (s == NULL)
        return 0;
    while (*s >= L'0' && *s <= L'9') {
        v = v * 10ULL + (ULONGLONG)(*s - L'0');
        s++;
    }
    return v;
}

/* Текущее время как UTC FILETIME-значение. */
static ULONGLONG od_now_100ns(void)
{
    FILETIME ft;
    ULONGLONG v;
    GetSystemTimeAsFileTime(&ft);
    v = (ULONGLONG)ft.dwHighDateTime << 32;
    v |= (ULONGLONG)ft.dwLowDateTime;
    return v;
}

/* Ограниченное сложение к wide-строке (cap — общий размер буфера). */
static BOOL wcat(WCHAR* dst, int cap, const WCHAR* s)
{
    int dl, sl;
    if (dst == NULL || s == NULL || cap <= 0)
        return FALSE;
    dl = lstrlenW(dst);
    sl = lstrlenW(s);
    if (dl + sl + 1 > cap)
        return FALSE;
    memcpy(dst + dl, s, (size_t)(sl + 1) * sizeof(WCHAR));
    return TRUE;
}

/* https://login.microsoftonline.com/{tenant}{suffix} */
static BOOL auth_endpoint(WCHAR* out, int cap, const WCHAR* suffix)
{
    if (out == NULL || cap <= 0 || suffix == NULL)
        return FALSE;
    lstrcpynW(out, L"https://login.microsoftonline.com/", cap);
    if (!wcat(out, cap, g_cfg.tenant))
        return FALSE;
    return wcat(out, cap, suffix);
}

/* ------------------------------------------------------------------ */
/* Растущий wide-буфер + сборка application/x-www-form-urlencoded      */
/* ------------------------------------------------------------------ */
typedef struct {
    WCHAR* p;
    size_t len;   /* длина без NUL */
    size_t cap;   /* ёмкость в WCHAR, включая место под NUL */
} WBUF;

static BOOL wbuf_init(WBUF* b)
{
    b->p = (WCHAR*)malloc(64 * sizeof(WCHAR));
    if (b->p == NULL)
        return FALSE;
    b->p[0] = 0;
    b->len = 0;
    b->cap = 64;
    return TRUE;
}

static void wbuf_free(WBUF* b)
{
    free(b->p);
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
}

static BOOL wbuf_reserve(WBUF* b, size_t extra)
{
    size_t need = b->len + extra + 1;
    size_t ncap;
    WCHAR* np;
    if (need <= b->cap)
        return TRUE;
    ncap = (b->cap != 0) ? b->cap : 64;
    while (ncap < need)
        ncap *= 2;
    np = (WCHAR*)realloc(b->p, ncap * sizeof(WCHAR));
    if (np == NULL)
        return FALSE;
    b->p = np;
    b->cap = ncap;
    return TRUE;
}

static BOOL wbuf_appendn(WBUF* b, const WCHAR* s, size_t n)
{
    if (!wbuf_reserve(b, n))
        return FALSE;
    memcpy(b->p + b->len, s, n * sizeof(WCHAR));
    b->len += n;
    b->p[b->len] = 0;
    return TRUE;
}

static BOOL wbuf_appends(WBUF* b, const WCHAR* s)
{
    return (s != NULL) ? wbuf_appendn(b, s, wcslen(s)) : TRUE;
}

/* Значение percent-кодируется по RFC 3986 (od_url_encode_utf8). */
static BOOL wbuf_append_encoded(WBUF* b, const WCHAR* value)
{
    char* utf8;
    size_t need;
    WCHAR* enc;
    BOOL ok;
    if (value == NULL)
        return FALSE;
    utf8 = od_wide_to_utf8_alloc(value);
    if (utf8 == NULL)
        return FALSE;
    need = strlen(utf8) * 3 + 1;   /* worst case: %XX на байт + NUL */
    enc = (WCHAR*)malloc(need * sizeof(WCHAR));
    if (enc == NULL) {
        free(utf8);
        return FALSE;
    }
    ok = od_url_encode_utf8(utf8, enc, (int)need);
    free(utf8);
    if (!ok) {
        free(enc);
        return FALSE;
    }
    ok = wbuf_appends(b, enc);
    free(enc);
    return ok;
}

typedef struct {
    WBUF b;
    int  count;
} FORM;

static BOOL form_init(FORM* f)
{
    f->count = 0;
    return wbuf_init(&f->b);
}

static void form_free(FORM* f)
{
    wbuf_free(&f->b);
    f->count = 0;
}

/* Добавляет "name=<percent-encoded value>" (первое поле без '&'). */
static BOOL form_add(FORM* f, const WCHAR* name, const WCHAR* value)
{
    BOOL ok = TRUE;
    if (name == NULL || value == NULL)
        return FALSE;
    if (f->count > 0)
        ok = wbuf_appends(&f->b, L"&");
    if (ok)
        ok = wbuf_appends(&f->b, name);
    if (ok)
        ok = wbuf_appends(&f->b, L"=");
    if (ok)
        ok = wbuf_append_encoded(&f->b, value);
    if (ok)
        f->count++;
    return ok;
}

/* Готовый UTF-8 body (malloc, caller free). */
static char* form_body(const FORM* f)
{
    return od_wide_to_utf8_alloc(f->b.p);
}

/* ------------------------------------------------------------------ */
/* Разбор ответов                                                      */
/* ------------------------------------------------------------------ */

/* od_set_error из {"error": "...", "error_description": "..."}.
 * Токенов в сообщении не бывает — только код/описание ошибки. */
/* Человеческая подсказка по известным кодам AADSTS (ищем код в описании). */
static const WCHAR* aadsts_hint(const char* desc)
{
    char text[2048];
    if (desc == NULL)
        return NULL;
    lstrcpynA(text, desc, (int)sizeof(text) - 1);
    CharLowerBuffA(text, (DWORD)strlen(text));
    if (strstr(text, "aadsts70002") || strstr(text, "aadsts7000218") ||
        strstr(text, "must be marked as 'mobile'"))
        return L"\n\nFix: Azure portal > App registrations > your app > Authentication > "
               L"Advanced settings > 'Allow public client flows' = Yes > Save. "
               L"Also add the platform 'Mobile and desktop applications'.";
    if (strstr(text, "aadsts700016") || strstr(text, "aadsts7000222"))
        return L"\n\nFix: the Client ID was not found. Copy 'Application (client) ID' "
               L"from the app's Overview page (a GUID).";
    if (strstr(text, "aadsts65001") || strstr(text, "consent"))
        return L"\n\nFix: consent is missing. On a work/school tenant an administrator must "
               L"click 'Grant admin consent' in API permissions; for personal accounts "
               L"add Files.ReadWrite.All and User.Read as Delegated permissions.";
    if (strstr(text, "aadsts700003") || strstr(text, "aadsts50076") || strstr(text, "mfa"))
        return L"\n\nFix: your tenant requires multi-factor authentication or conditional "
               L"access; complete MFA in the browser during sign-in.";
    if (strstr(text, "aadsts9002346") ||
        strstr(text, "aadsts900233"))
        return L"\n\nFix: check the app's 'Supported account types' (Authentication / "
               L"Manifest signInAudience). 'AzureADandPersonalMicrosoftAccount' is recommended.";
    return NULL;
}

static void set_token_error(int status, const cJSON* root)
{
    const cJSON* je = (root != NULL) ? cJSON_GetObjectItem(root, "error") : NULL;
    const cJSON* jd = (root != NULL) ? cJSON_GetObjectItem(root, "error_description") : NULL;
    WCHAR* wcode = ((je != NULL) && cJSON_IsString(je)) ? od_utf8_to_wide_alloc(je->valuestring) : NULL;
    WCHAR* wdesc = ((jd != NULL) && cJSON_IsString(jd)) ? od_utf8_to_wide_alloc(jd->valuestring) : NULL;
    {
        const char* desc = ((jd != NULL) && cJSON_IsString(jd)) ? jd->valuestring : NULL;
        const WCHAR* hint = aadsts_hint(desc);
        if (hint != NULL) {
            if (wdesc != NULL)
                od_set_error(L"Authorization error (HTTP %d): %ls%ls", status, wdesc, hint);
            else
                od_set_error(L"Authorization error (HTTP %d)%ls", status, hint);
        }
        else if ((wcode != NULL) && (wdesc != NULL))
            od_set_error(L"Authorization error (HTTP %d, %ls): %ls", status, wcode, wdesc);
        else if (wdesc != NULL)
            od_set_error(L"Authorization error (HTTP %d): %ls", status, wdesc);
        else if (wcode != NULL)
            od_set_error(L"Authorization error (HTTP %d, %ls)", status, wcode);
        else
            od_set_error(L"Authorization error (HTTP %d)", status);
    }
    free(wcode);
    free(wdesc);
}

/* Отладочный лог токена: только длина и префикс 8 символов, только при
 * уровне лога OD_LOG_DEBUG. */
static void log_token_debug(const WCHAR* tag, const WCHAR* tok)
{
    WCHAR pref[9];
    int i;
    if ((tok == NULL) || (g_cfg.log_level < OD_LOG_DEBUG))
        return;
    for (i = 0; (i < 8) && (tok[i] != 0); i++)
        pref[i] = tok[i];
    pref[i] = 0;
    od_log(OD_LOG_DEBUG, L"%ls: длина=%d, префикс=%ls", tag, lstrlenW(tok), pref);
}

static int hex_value(WCHAR c)
{
    if (c >= L'0' && c <= L'9')
        return (int)(c - L'0');
    if (c >= L'a' && c <= L'f')
        return (int)(c - L'a') + 10;
    if (c >= L'A' && c <= L'F')
        return (int)(c - L'A') + 10;
    return -1;
}

/* DPAPI without CRYPTPROTECT_LOCAL_MACHINE binds ciphertext to this user. */
static BOOL protect_token_for_storage(const WCHAR* token, WCHAR** stored)
{
    static const WCHAR digits[] = L"0123456789abcdef";
    DATA_BLOB input;
    DATA_BLOB encrypted;
    WCHAR* encoded = NULL;
    size_t chars;
    size_t i;
    size_t out_chars;
    const size_t prefix_chars = (sizeof(OD_TOK_DPAPI_PREFIX) / sizeof(WCHAR)) - 1;

    *stored = NULL;
    if (token == NULL)
        return TRUE;
    chars = wcslen(token) + 1;
    if (chars > MAXDWORD / sizeof(WCHAR)) {
        od_log(OD_LOG_ERROR, L"DPAPI: token is too large");
        return FALSE;
    }
    input.cbData = (DWORD)(chars * sizeof(WCHAR));
    input.pbData = (BYTE*)token;
    ZeroMemory(&encrypted, sizeof(encrypted));
    if (!CryptProtectData(&input, L"TCOneDrive OAuth token", NULL, NULL, NULL,
                          CRYPTPROTECT_UI_FORBIDDEN, &encrypted)) {
        od_log(OD_LOG_ERROR, L"DPAPI: CryptProtectData failed: %lu",
               (unsigned long)GetLastError());
        return FALSE;
    }
    if ((size_t)encrypted.cbData > (((size_t)-1 - prefix_chars - 1) / 2)) {
        od_log(OD_LOG_ERROR, L"DPAPI: protected token is too large");
        goto done;
    }
    out_chars = prefix_chars + (size_t)encrypted.cbData * 2 + 1;
    if (out_chars > (size_t)-1 / sizeof(WCHAR))
        goto done;
    encoded = (WCHAR*)malloc(out_chars * sizeof(WCHAR));
    if (encoded == NULL)
        goto done;
    memcpy(encoded, OD_TOK_DPAPI_PREFIX, prefix_chars * sizeof(WCHAR));
    for (i = 0; i < encrypted.cbData; i++) {
        encoded[prefix_chars + i * 2] = digits[encrypted.pbData[i] >> 4];
        encoded[prefix_chars + i * 2 + 1] = digits[encrypted.pbData[i] & 0x0f];
    }
    encoded[out_chars - 1] = 0;
    *stored = encoded;
    encoded = NULL;

done:
    free(encoded);
    if (encrypted.pbData != NULL)
        LocalFree(encrypted.pbData);
    return (*stored != NULL) ? TRUE : FALSE;
}

static BOOL unprotect_token_from_storage(const WCHAR* stored, WCHAR** token)
{
    DATA_BLOB encrypted;
    DATA_BLOB decrypted;
    BYTE* bytes = NULL;
    WCHAR* plain = NULL;
    size_t hex_chars;
    size_t byte_count;
    size_t plain_chars;
    size_t i;
    int hi, lo;
    const size_t prefix_chars = (sizeof(OD_TOK_DPAPI_PREFIX) / sizeof(WCHAR)) - 1;

    *token = NULL;
    if (wcsncmp(stored, OD_TOK_DPAPI_PREFIX, prefix_chars) != 0) {
        /* Plaintext has no current-user integrity binding and may have been
         * planted before the state directory was secured.  Reauthenticate
         * instead of sealing an untrusted legacy credential with DPAPI. */
        od_log(OD_LOG_ERROR, L"DPAPI: незащищённый сохранённый токен отклонён");
        return FALSE;
    }

    hex_chars = wcslen(stored + prefix_chars);
    if (hex_chars == 0 || (hex_chars & 1) != 0 || hex_chars / 2 > MAXDWORD) {
        od_log(OD_LOG_ERROR, L"DPAPI: malformed protected token");
        return FALSE;
    }
    byte_count = hex_chars / 2;
    bytes = (BYTE*)malloc(byte_count);
    if (bytes == NULL)
        return FALSE;
    for (i = 0; i < byte_count; i++) {
        hi = hex_value(stored[prefix_chars + i * 2]);
        lo = hex_value(stored[prefix_chars + i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            od_log(OD_LOG_ERROR, L"DPAPI: malformed protected token");
            goto done;
        }
        bytes[i] = (BYTE)((hi << 4) | lo);
    }

    encrypted.cbData = (DWORD)byte_count;
    encrypted.pbData = bytes;
    ZeroMemory(&decrypted, sizeof(decrypted));
    if (!CryptUnprotectData(&encrypted, NULL, NULL, NULL, NULL,
                            CRYPTPROTECT_UI_FORBIDDEN, &decrypted)) {
        od_log(OD_LOG_ERROR, L"DPAPI: CryptUnprotectData failed: %lu",
               (unsigned long)GetLastError());
        goto done;
    }
    if (decrypted.cbData < sizeof(WCHAR) ||
        (decrypted.cbData % sizeof(WCHAR)) != 0) {
        od_log(OD_LOG_ERROR, L"DPAPI: protected token has an invalid payload");
        goto done_decrypted;
    }
    plain_chars = decrypted.cbData / sizeof(WCHAR);
    if (((WCHAR*)decrypted.pbData)[plain_chars - 1] != 0 ||
        wcslen((WCHAR*)decrypted.pbData) != plain_chars - 1) {
        od_log(OD_LOG_ERROR, L"DPAPI: protected token has an invalid terminator");
        goto done_decrypted;
    }
    plain = od_wcsdup((WCHAR*)decrypted.pbData);
    if (plain != NULL) {
        *token = plain;
        plain = NULL;
    }

done_decrypted:
    if (decrypted.pbData != NULL) {
        SecureZeroMemory(decrypted.pbData, decrypted.cbData);
        LocalFree(decrypted.pbData);
    }
done:
    if (bytes != NULL) {
        SecureZeroMemory(bytes, byte_count);
        free(bytes);
    }
    free(plain);
    return (*token != NULL) ? TRUE : FALSE;
}

/* Читает весь tokens.dat (UTF-8 текст "key=value" построчно) в malloc-строку WCHAR.
 * NULL = нет файла/ошибка чтения. */
static WCHAR* tokens_read_all(DWORD* out_size)
{
    HANDLE h;
    DWORD size, got = 0;
    char* raw;
    WCHAR* text;
    LARGE_INTEGER sz;
    if (out_size)
        *out_size = 0;
    h = CreateFileW(g_cfg.token_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return NULL;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 1024 * 1024) {
        CloseHandle(h);
        return NULL;
    }
    size = (DWORD)sz.QuadPart;
    raw = (char*)malloc(size + 1);
    if (raw == NULL) { CloseHandle(h); return NULL; }
    if (!ReadFile(h, raw, size, &got, NULL) || got != size) { free(raw); CloseHandle(h); return NULL; }
    CloseHandle(h);
    raw[size] = 0;
    text = od_utf8_to_wide_alloc(raw);
    SecureZeroMemory(raw, size);
    free(raw);
    if (text && out_size)
        *out_size = size;
    return text;
}

/* Значение key из текста tokens.dat (malloc). NULL = нет ключа/пусто. */
static WCHAR* tokens_lookup(const WCHAR* text, const WCHAR* key)
{
    size_t klen = wcslen(key);
    const WCHAR* p = text;
    while (p && *p) {
        const WCHAR* eol = wcschr(p, L'\n');
        size_t len = eol ? (size_t)(eol - p) : wcslen(p);
        if (len > klen && p[klen] == L'=' && wcsncmp(p, key, klen) == 0) {
            WCHAR* v = (WCHAR*)malloc((len - klen) * sizeof(WCHAR));
            if (v == NULL) return NULL;
            memcpy(v, p + klen + 1, (len - klen - 1) * sizeof(WCHAR));
            v[len - klen - 1] = 0;
            return v;
        }
        p = eol ? eol + 1 : NULL;
    }
    return NULL;
}

static WCHAR* read_token_value(const WCHAR* key)
{
    WCHAR* text = tokens_read_all(NULL);
    WCHAR* v;
    if (text == NULL)
        return NULL;
    v = tokens_lookup(text, key);
    SecureZeroMemory(text, (wcslen(text) + 1) * sizeof(WCHAR));
    free(text);
    if (v == NULL)
        return (WCHAR*)calloc(1, sizeof(WCHAR));   /* ключа нет -> пустое значение */
    return v;
}

static BOOL token_file_acl_ready(void)
{
    BOOL created = FALSE;
    DWORD attrs;
    DWORD err;
    HANDLE file;

    attrs = GetFileAttributesW(g_cfg.token_path);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND) {
            od_log(OD_LOG_ERROR, L"tokens.dat: GetFileAttributesW failed: %lu",
                   (unsigned long)err);
            return FALSE;
        }
        file = CreateFileW(g_cfg.token_path, GENERIC_READ | GENERIC_WRITE,
                           0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file == INVALID_HANDLE_VALUE) {
            err = GetLastError();
            if (err != ERROR_FILE_EXISTS && err != ERROR_ALREADY_EXISTS) {
                od_log(OD_LOG_ERROR, L"tokens.dat: secure creation failed: %lu",
                       (unsigned long)err);
                return FALSE;
            }
        } else {
            created = TRUE;
            CloseHandle(file);
        }
        attrs = GetFileAttributesW(g_cfg.token_path);
    }
    if (attrs == INVALID_FILE_ATTRIBUTES ||
        (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
        od_log(OD_LOG_ERROR, L"tokens.dat: path is not a regular file");
        return FALSE;
    }
    if (!od_restrict_acl(g_cfg.token_path)) {
        if (created)
            DeleteFileW(g_cfg.token_path);  /* empty: no credential was written */
        return FALSE;
    }
    return TRUE;
}

/* Persist only after the file has a verified allowlist, and only as DPAPI blobs. */
static BOOL save_tokens_locked(void)
{
    BOOL ok = FALSE;
    WCHAR num[32];
    WCHAR* access = NULL;
    WCHAR* refresh = NULL;

    if (g_cfg.token_path[0] == 0)
        return TRUE;
    if (!protect_token_for_storage(g_access, &access) ||
        !protect_token_for_storage(g_refresh, &refresh))
        goto done;
    if (!token_file_acl_ready())
        goto done;

    ull_to_wdec(g_expires_at, num, 32);
    /* Собственный текстовый формат: значения DPAPI-hex, ключи в открытом виде.
     * Пишем через WriteFile (profile API не подходит: длинные значения). */
    {
        WCHAR* body;
        size_t need = 0;
        WCHAR* strings[4];
        const WCHAR* keys[4] = { OD_TOK_ACCESS, OD_TOK_REFRESH, OD_TOK_EXPIRES, OD_TOK_SCOPE };
        int i;
        HANDLE h;
        DWORD written = 0;
        char* utf8;
        int bytes;

        strings[0] = access; strings[1] = refresh; strings[2] = num;
        strings[3] = (g_scope != NULL) ? g_scope : (WCHAR*)L"";
        for (i = 0; i < 4; i++)
            need += wcslen(keys[i]) + 1 + wcslen(strings[i] ? strings[i] : L"") + 1;
        need += 1;
        body = (WCHAR*)malloc(need * sizeof(WCHAR));
        if (body == NULL) {
            od_log(OD_LOG_ERROR, L"tokens.dat: out of memory");
            goto done;
        }
        {
            WCHAR* pos = body;
            size_t left = need;
            body[0] = 0;
            for (i = 0; i < 4; i++) {
                int n = _snwprintf(pos, left, L"%ls=%ls\n", keys[i],
                                   (strings[i] != NULL) ? strings[i] : L"");
                if (n < 0 || (size_t)n >= left) {
                    SecureZeroMemory(body, need * sizeof(WCHAR));
                    free(body);
                    od_log(OD_LOG_ERROR, L"tokens.dat: buffer overflow guard");
                    goto done;
                }
                pos += n;
                left -= (size_t)n;
            }
        }
        bytes = WideCharToMultiByte(CP_UTF8, 0, body, -1, NULL, 0, NULL, NULL);
        utf8 = (bytes > 0) ? (char*)malloc((size_t)bytes) : NULL;
        if (utf8 == NULL || od_wide_to_utf8(body, utf8, bytes) <= 0) {
            free(utf8);
            SecureZeroMemory(body, need * sizeof(WCHAR));
            free(body);
            od_log(OD_LOG_ERROR, L"tokens.dat: UTF-8 conversion failed");
            goto done;
        }
        SecureZeroMemory(body, need * sizeof(WCHAR));
        free(body);

        h = CreateFileW(g_cfg.token_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE ||
            !WriteFile(h, utf8, (DWORD)(bytes - 1), &written, NULL) ||
            written != (DWORD)(bytes - 1)) {
            od_log(OD_LOG_ERROR, L"tokens.dat: write failed: %lu (wrote %lu of %d)",
                   (unsigned long)GetLastError(), (unsigned long)written, bytes - 1);
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            SecureZeroMemory(utf8, (size_t)bytes);
            free(utf8);
            goto done;
        }
        FlushFileBuffers(h);
        CloseHandle(h);
        od_log(OD_LOG_INFO, L"tokens.dat saved: %lu bytes, access=%ls refresh=%ls",
               (unsigned long)(bytes - 1),
               (g_access != NULL) ? L"yes" : L"no",
               (g_refresh != NULL) ? L"yes" : L"no");
        SecureZeroMemory(utf8, (size_t)bytes);
        free(utf8);
    }
    ok = TRUE;

done:
    free(access);
    free(refresh);
    return ok;
}

/* Применить JSON успешного token-ответа к глобальному состоянию и файлу.
 * root: {"access_token": "...", "refresh_token"?: "...", "expires_in": n, "scope"?}.
 * Возвращает TRUE при успехе (ошибка уже в od_set_error при FALSE). */
static BOOL apply_token_json(const cJSON* root)
{
    const cJSON* ja = cJSON_GetObjectItem(root, "access_token");
    const cJSON* jr = cJSON_GetObjectItem(root, "refresh_token");
    const cJSON* je = cJSON_GetObjectItem(root, "expires_in");
    const cJSON* js = cJSON_GetObjectItem(root, "scope");
    WCHAR* acc;
    WCHAR* ref = NULL;
    int expires_in;

    if (!cJSON_IsString(ja) || !cJSON_IsNumber(je)) {
        od_set_error(L"Authorization response without access_token/expires_in");
        return FALSE;
    }
    acc = od_utf8_to_wide_alloc(ja->valuestring);
    if (acc == NULL) {
        od_set_error(L"Out of memory for token");
        return FALSE;
    }
    if (cJSON_IsString(jr)) {
        ref = od_utf8_to_wide_alloc(jr->valuestring);
        if (ref == NULL) {
            free(acc);
            od_set_error(L"Out of memory for token");
            return FALSE;
        }
    }

    free(g_access);
    g_access = acc;
    if (ref != NULL) {          /* refresh_token может отсутствовать — оставляем старый */
        free(g_refresh);
        g_refresh = ref;
    }

    free(g_scope);
    g_scope = ((js != NULL) && cJSON_IsString(js) && (js->valuestring[0] != 0))
                  ? od_utf8_to_wide_alloc(js->valuestring)
                  : od_wcsdup(OD_AUTH_SCOPE);
    if (g_scope == NULL)
        g_scope = od_wcsdup(OD_AUTH_SCOPE);  /* на NULL-строке wcsdup безопасен */

    expires_in = (int)je->valuedouble;
    if (expires_in <= 0)
        expires_in = 3600;
    g_expires_at = od_now_100ns() + (ULONGLONG)expires_in * 10000000ULL;

    if (!save_tokens_locked())
        od_log(OD_LOG_ERROR, L"Токены не сохранены: текущая сессия остаётся в памяти");
    log_token_debug(L"access_token", g_access);
    log_token_debug(L"refresh_token", g_refresh);
    od_log(OD_LOG_DEBUG, L"токен применён, expires_in=%d c, refresh%ls",
           expires_in, (g_refresh != NULL) ? L" есть" : L" отсутствует");
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Встроенный UI входа (используется, когда внешний UI не установлен).  */
/* MessageBox показывается в отдельном потоке (не блокирует polling);   */
/* при NoMessageBox=1, либо если окно создать/показать не удалось, —    */
/* headless-режим: код входа только в лог, ожидание через Sleep.        */
/* Функции вызываются только из device_login_locked под g_auth_cs.      */
/* ------------------------------------------------------------------ */
typedef struct {
    WCHAR*       text;     /* владелец: поток (освобождает после MessageBox) */
    volatile LONG closing; /* TRUE = закрываем сами (не считать за Cancel)   */
    int          result;   /* результат MessageBoxW (от потока)              */
} MSGCTX;

/* Состояние одной попытки входа со встроенным UI (malloc на попытку). */
typedef struct {
    MSGCTX msg;
    HANDLE hthread;        /* поток MessageBox; NULL = headless */
    DWORD  tid;
    BOOL   headless;       /* окна нет: NoMessageBox=1 либо окно не удалось показать */
} BUILTIN_CTX;

static DWORD WINAPI msgbox_thread(LPVOID param)
{
    MSGCTX* ctx = (MSGCTX*)param;
    int r = MessageBoxW(NULL, ctx->text, L"Total Commander - OneDrive",
                        MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND | MB_TOPMOST);
    ctx->result = r;
    free(ctx->text);
    ctx->text = NULL;
    return 0;
}

static BOOL CALLBACK msgbox_enum_cb(HWND hwnd, LPARAM lParam)
{
    WCHAR cls[16];
    (void)lParam;
    if (IsWindowVisible(hwnd) &&
        (GetClassNameW(hwnd, cls, 16) > 0) &&
        (wcscmp(cls, L"#32770") == 0)) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    return TRUE;   /* перечисляем все окна потока (окно у него одно) */
}

static void close_msgbox(DWORD tid)
{
    if (tid != 0)
        EnumThreadWindows(tid, msgbox_enum_cb, 0);
}

/* Ждёт ms с шагами по 250 мс, проверяя жив ли поток MessageBox.
 * TRUE  — время вышло, окно ещё открыто;
 * FALSE — поток завершился (пользователь закрыл окно). */
static BOOL wait_msgbox_alive(HANDLE hthread, DWORD ms)
{
    ULONGLONG deadline = GetTickCount64() + (ULONGLONG)ms;
    for (;;) {
        ULONGLONG now = GetTickCount64();
        DWORD remain;
        if (now >= deadline)
            return TRUE;
        remain = (DWORD)(deadline - now);
        if (remain > 250)
            remain = 250;
        if (WaitForSingleObject(hthread, remain) == WAIT_OBJECT_0)
            return FALSE;
    }
}

/* OD_AUTH_UI.show_code встроенного UI: собрать текст, показать окно в
 * отдельном потоке, открыть браузер (в обоих режимах). Код входа не секрет
 * (действует минуты и требует действия пользователя) — логируем для
 * headless-сценариев и диагностики. Встроенный UI здесь не отменяет вход;
 * при невозможности показать окно уходим в headless (код уже в логе). */
static int builtin_show_code(void* vctx, const WCHAR* user_code,
                             const WCHAR* verification_uri, int expires_min)
{
    BUILTIN_CTX* c = (BUILTIN_CTX*)vctx;
    WBUF t;
    WCHAR mins[16];
    BOOL ok;

    c->headless = g_cfg.no_msgbox;
    od_log(OD_LOG_INFO, L"Device code: %ls (введите на %ls)", user_code, verification_uri);

    if (!c->headless) {
        int_to_wdec(expires_min, mins, 16);
        ok = wbuf_init(&t) &&
             wbuf_appends(&t, L"Sign in to OneDrive\n\nYour browser should open automatically. If it does not:\n") &&
             wbuf_appends(&t, L"1. Open in your browser: ") &&
             wbuf_appends(&t, verification_uri) &&
             wbuf_appends(&t, L"\n2. Enter the code: ") &&
             wbuf_appends(&t, user_code) &&
             wbuf_appends(&t, L"\n\n(The code is valid for ") &&
             wbuf_appends(&t, mins) &&
             wbuf_appends(&t, L" min)\n\nThis window closes automatically after sign-in.\nClick OK to cancel.");
        if (!ok) {
            wbuf_free(&t);
            od_log(OD_LOG_ERROR, L"Не хватает памяти для текста окна входа; продолжаем headless");
            c->headless = TRUE;
        } else {
            c->msg.text = t.p;   /* владение переходит потоку */
            c->hthread = CreateThread(NULL, 0, msgbox_thread, &c->msg, 0, &c->tid);
            if (c->hthread == NULL) {
                od_log(OD_LOG_ERROR, L"Не удалось создать окно входа (CreateThread): продолжаем headless");
                free(c->msg.text);
                c->msg.text = NULL;
                c->headless = TRUE;
            }
        }
    }

    /* Сразу открываем браузер; результат игнорируем. */
    ShellExecuteW(NULL, L"open", verification_uri, NULL, NULL, SW_SHOWNORMAL);
    return 1;
}

/* OD_AUTH_UI.wait встроенного UI: подождать ms (порциями по 250 мс, следя
 * за потоком окна — быстрый отклик на OK). 1 = продолжать ожидание,
 * 0 = пользователь отказался (OK в окне входа). */
static int builtin_wait(void* vctx, DWORD ms)
{
    BUILTIN_CTX* c = (BUILTIN_CTX*)vctx;

    if (c->hthread == NULL) {            /* headless: просто ждём интервал */
        Sleep(ms);
        return 1;
    }
    if (wait_msgbox_alive(c->hthread, ms))
        return 1;                        /* время вышло, окно ещё открыто */
    /* Поток окна завершился. result==0 — окно вообще не было показано
     * (нет десктопа/дисплея): это не отмена, продолжаем ждать ввод кода.
     * IDOK — пользователь явно отказался. */
    if (c->msg.result == 0) {
        if (!c->headless) {
            c->headless = TRUE;
            od_log(OD_LOG_INFO, L"Окно входа не показано; ждём ввод кода (см. plugin.log)");
        }
        Sleep(ms);
        return 1;
    }
    return 0;
}

/* OD_AUTH_UI.done встроенного UI: закрыть окно (если живо), дождаться
 * потока (<= 2 с), закрыть handle, освободить контекст. BUILTIN_CTX
 * освобождается только если поток завершился (иначе осознанно остаётся
 * ему — поток пишет msg.result и освобождает msg.text). */
static void builtin_done(void* vctx, int success)
{
    BUILTIN_CTX* c = (BUILTIN_CTX*)vctx;
    (void)success;
    if (c == NULL)
        return;
    InterlockedExchange(&c->msg.closing, 1);
    close_msgbox(c->tid);
    if (c->hthread != NULL) {
        DWORD wr = WaitForSingleObject(c->hthread, 2000);
        CloseHandle(c->hthread);
        c->hthread = NULL;
        if (wr == WAIT_OBJECT_0)
            free(c);
        else
            od_log(OD_LOG_ERROR, L"Поток окна входа не завершился за 2 с");
    } else {
        free(c);
    }
}

/* Копия активного UI для одной попытки входа. Вызывать ТОЛЬКО под g_auth_cs.
 * Для внешнего UI возвращается копия g_ui; для встроенного — свежий
 * BUILTIN_CTX (освобождается в builtin_done). 0 = не хватает памяти. */
static BOOL auth_ui_copy(OD_AUTH_UI* out)
{
    if (g_ui_set) {
        *out = g_ui;
        return TRUE;
    }
    out->ctx = malloc(sizeof(BUILTIN_CTX));
    if (out->ctx == NULL)
        return FALSE;
    {
        BUILTIN_CTX* c = (BUILTIN_CTX*)out->ctx;
        c->msg.text    = NULL;
        c->msg.closing = 0;
        c->msg.result  = 0;
        c->hthread     = NULL;
        c->tid         = 0;
        c->headless    = FALSE;
    }
    out->show_code = builtin_show_code;
    out->wait      = builtin_wait;
    out->done      = builtin_done;
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Refresh flow (вызывается под g_auth_cs)                             */
/* ------------------------------------------------------------------ */
/* 1 — токен применён; 0 — ошибка (od_set_error заполнена); -1 — нужен
 * интерактивный вход (400 invalid_grant). */
static int try_refresh_locked(void)
{
    WCHAR url[192];
    FORM f;
    char* body = NULL;
    OD_HTTP_REQUEST req;
    OD_HTTP_RESPONSE resp;
    cJSON* root = NULL;
    int rc = 0;

    if (!auth_endpoint(url, 192, L"/oauth2/v2.0/token")) {
        od_set_error(L"Out of memory for URL token endpoint");
        return 0;
    }
    if (!form_init(&f) ||
        !form_add(&f, L"grant_type", L"refresh_token") ||
        !form_add(&f, L"client_id", g_cfg.client_id) ||
        !form_add(&f, L"refresh_token", g_refresh) ||
        !form_add(&f, L"scope", OD_AUTH_SCOPE)) {
        form_free(&f);
        od_set_error(L"Out of memory for token refresh request");
        return 0;
    }
    body = form_body(&f);
    form_free(&f);
    if (body == NULL) {
        od_set_error(L"Out of memory for token refresh request");
        return 0;
    }

    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.method = L"POST";
    req.url = url;
    req.body = body;
    req.body_len = (DWORD)strlen(body);
    req.content_type = "application/x-www-form-urlencoded";
    req.extra_headers = NULL;
    req.with_auth = FALSE;
    req.follow_redirects = TRUE;
    req.timeout_ms = 30000;

    if (!od_http(&req, &resp)) {   /* транспортная ошибка; od_set_error заполнена */
        free(body);
        return 0;
    }
    free(body);
    body = NULL;

    if (resp.status == 200) {
        root = (resp.body != NULL) ? cJSON_Parse(resp.body) : NULL;
        if (root != NULL) {
            if (apply_token_json(root))
                rc = 1;            /* иначе ошибка уже установлена в apply_token_json */
        } else {
            od_set_error(L"Invalid JSON in response from token endpoint");
        }
    } else {
        const cJSON* je;
        root = (resp.body != NULL) ? cJSON_Parse(resp.body) : NULL;
        je = (root != NULL) ? cJSON_GetObjectItem(root, "error") : NULL;
        if ((resp.status == 400) && cJSON_IsString(je) &&
            (strcmp(je->valuestring, "invalid_grant") == 0)) {
            rc = -1;               /* refresh протух — интерактивный вход */
            od_log(OD_LOG_INFO, L"refresh_token отклонён (invalid_grant), нужен вход");
        } else {
            set_token_error(resp.status, root);
            rc = 0;
        }
    }
    if (root != NULL)
        cJSON_Delete(root);
    od_http_free(&resp);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Device code flow (вызывается под g_auth_cs; UI передаётся копией)   */
/* ------------------------------------------------------------------ */
/* Microsoft сообщает, что приложение зарегистрировано только для личных или только
 * для рабочих аккаунтов и требует другой endpoint ("Please use the /consumers
 * endpoint"). Возвращаем подсказанный tenant или NULL. */
static const WCHAR* auth_tenant_hint(cJSON* root)
{
    const cJSON* je = (root != NULL) ? cJSON_GetObjectItem(root, "error") : NULL;
    const cJSON* jd = (root != NULL) ? cJSON_GetObjectItem(root, "error_description") : NULL;
    char text[2048];
    if (jd == NULL || !cJSON_IsString(jd) || jd->valuestring == NULL)
        return NULL;
    (void)je;
    lstrcpynA(text, jd->valuestring, (int)sizeof(text) - 1);
    CharLowerBuffA(text, (DWORD)strlen(text));
    if (strstr(text, "/consumers endpoint") != NULL ||
        strstr(text, "microsoft account users only") != NULL)
        return L"consumers";
    if (strstr(text, "/organizations endpoint") != NULL ||
        strstr(text, "work or school accounts only") != NULL)
        return L"organizations";
    return NULL;
}

static WCHAR* device_login_locked(const OD_AUTH_UI* ui)
{
    WCHAR url[192];
    FORM f;
    char* body = NULL;
    OD_HTTP_REQUEST req;
    OD_HTTP_RESPONSE resp;
    cJSON* root = NULL;
    const cJSON* j;
    WCHAR* device_code = NULL;
    WCHAR* user_code = NULL;
    WCHAR* ver_uri = NULL;
    int expires_in = OD_AUTH_DEFAULT_EXPIRES_IN;
    int interval = OD_AUTH_DEFAULT_INTERVAL;
    WCHAR* result = NULL;
    int rc;

    /* Контракт требует show_code/wait (done может быть NULL); защитимся
     * от некорректного внешнего UI — ошибка вместо краха в TC. */
    if ((ui->show_code == NULL) || (ui->wait == NULL)) {
        od_set_error(L"Auth UI is misconfigured (no show_code/wait)");
        goto cleanup;
    }

    /* --- 1. POST /devicecode (до 2 попыток: смена tenant по подсказке Microsoft) --- */
    {
        int attempt;
        for (attempt = 0; ; attempt++) {
            if (!auth_endpoint(url, 192, L"/oauth2/v2.0/devicecode")) {
                od_set_error(L"Out of memory for URL devicecode endpoint");
                goto cleanup;
            }
            if (!form_init(&f) ||
                !form_add(&f, L"client_id", g_cfg.client_id) ||
                !form_add(&f, L"scope", OD_AUTH_SCOPE)) {
                form_free(&f);
                od_set_error(L"Out of memory for device code request");
                goto cleanup;
            }
            body = form_body(&f);
            form_free(&f);
            if (body == NULL) {
                od_set_error(L"Out of memory for device code request");
                goto cleanup;
            }

            memset(&req, 0, sizeof(req));
            memset(&resp, 0, sizeof(resp));
            req.method = L"POST";
            req.url = url;
            req.body = body;
            req.body_len = (DWORD)strlen(body);
            req.content_type = "application/x-www-form-urlencoded";
            req.extra_headers = NULL;
            req.with_auth = FALSE;
            req.follow_redirects = TRUE;
            req.timeout_ms = 30000;

            rc = od_http(&req, &resp);
            free(body);
            body = NULL;
            if (!rc)                   /* od_set_error заполнена util.c */
                goto cleanup;
            if (resp.status == 200)
                break;

            root = (resp.body != NULL) ? cJSON_Parse(resp.body) : NULL;
            {
                const WCHAR* hint = auth_tenant_hint(root);
                if (attempt == 0 && hint != NULL && wcscmp(hint, g_cfg.tenant) != 0) {
                    WCHAR old[64];
                    lstrcpynW(old, g_cfg.tenant, 64);
                    od_auth_save_client(g_cfg.client_id, hint);   /* обновит g_cfg.tenant и config.ini */
                    od_log(OD_LOG_INFO, L"tenant switched by Microsoft hint: %ls -> %ls", old, g_cfg.tenant);
                    if (root != NULL) { cJSON_Delete(root); root = NULL; }
                    od_http_free(&resp);
                    memset(&resp, 0, sizeof(resp));
                    continue;
                }
            }
            set_token_error(resp.status, root);
            if (root != NULL) {
                cJSON_Delete(root);
                root = NULL;
            }
            od_http_free(&resp);
            goto cleanup;
        }
    }
    root = (resp.body != NULL) ? cJSON_Parse(resp.body) : NULL;
    if (root == NULL) {
        od_set_error(L"Invalid JSON in response from devicecode endpoint");
        od_http_free(&resp);
        goto cleanup;
    }

    j = cJSON_GetObjectItem(root, "device_code");
    if (cJSON_IsString(j))
        device_code = od_utf8_to_wide_alloc(j->valuestring);
    j = cJSON_GetObjectItem(root, "user_code");
    if (cJSON_IsString(j))
        user_code = od_utf8_to_wide_alloc(j->valuestring);
    j = cJSON_GetObjectItem(root, "verification_uri");
    if (cJSON_IsString(j))
        ver_uri = od_utf8_to_wide_alloc(j->valuestring);
    j = cJSON_GetObjectItem(root, "expires_in");
    if (cJSON_IsNumber(j) && (j->valuedouble > 0.0))
        expires_in = (int)j->valuedouble;
    j = cJSON_GetObjectItem(root, "interval");
    if (cJSON_IsNumber(j) && (j->valuedouble >= 1.0))
        interval = (int)j->valuedouble;
    cJSON_Delete(root);
    root = NULL;
    od_http_free(&resp);
    memset(&resp, 0, sizeof(resp));

    if ((device_code == NULL) || (device_code[0] == 0) ||
        (user_code == NULL) || (user_code[0] == 0)) {
        od_set_error(L"Devicecode endpoint response without device_code/user_code");
        goto cleanup;
    }
    if ((ver_uri == NULL) || (ver_uri[0] == 0)) {
        free(ver_uri);
        ver_uri = od_wcsdup(OD_AUTH_FALLBACK_URI);
    }
    if (interval < 1)
        interval = 1;
    if (expires_in <= 0)
        expires_in = OD_AUTH_DEFAULT_EXPIRES_IN;
    od_log(OD_LOG_INFO, L"Начат вход по device code (код действителен %d c)", expires_in);

    /* --- 2. Показ кода через активный UI (браузер открывает сам UI) --- */
    if (!ui->show_code(ui->ctx, user_code, ver_uri, expires_in / 60)) {
        od_set_error(L"Sign-in cancelled by user");
        goto cleanup;
    }

    /* --- 3. Polling token endpoint --- */
    if (!auth_endpoint(url, 192, L"/oauth2/v2.0/token")) {
        od_set_error(L"Out of memory for URL token endpoint");
        goto cleanup;
    }
    {
        ULONGLONG deadline = GetTickCount64() + (ULONGLONG)expires_in * 1000ULL;

        for (;;) {
            if (GetTickCount64() >= deadline) {
                od_set_error(L"Sign-in timed out");
                break;
            }

            if (!form_init(&f) ||
                !form_add(&f, L"grant_type", L"urn:ietf:params:oauth:grant-type:device_code") ||
                !form_add(&f, L"client_id", g_cfg.client_id) ||
                !form_add(&f, L"device_code", device_code)) {
                form_free(&f);
                od_set_error(L"Out of memory for token request");
                break;
            }
            body = form_body(&f);
            form_free(&f);
            if (body == NULL) {
                od_set_error(L"Out of memory for token request");
                break;
            }

            memset(&req, 0, sizeof(req));
            memset(&resp, 0, sizeof(resp));
            req.method = L"POST";
            req.url = url;
            req.body = body;
            req.body_len = (DWORD)strlen(body);
            req.content_type = "application/x-www-form-urlencoded";
            req.extra_headers = NULL;
            req.with_auth = FALSE;
            req.follow_redirects = TRUE;
            req.timeout_ms = 30000;

            rc = od_http(&req, &resp);
            free(body);
            body = NULL;
            if (!rc)               /* od_set_error заполнена util.c */
                break;

            if (resp.status == 200) {
                root = (resp.body != NULL) ? cJSON_Parse(resp.body) : NULL;
                if (root != NULL) {
                    if (apply_token_json(root)) {
                        result = od_wcsdup(g_access);
                        if (result == NULL)
                            od_set_error(L"Out of memory for token");
                        else
                            od_log(OD_LOG_INFO, L"Вход выполнен (device code flow)");
                    }   /* иначе ошибка уже установлена в apply_token_json */
                    cJSON_Delete(root);
                    root = NULL;
                } else {
                    od_set_error(L"Invalid JSON in response from token endpoint");
                }
                od_http_free(&resp);
                memset(&resp, 0, sizeof(resp));
                break;
            }

            root = (resp.body != NULL) ? cJSON_Parse(resp.body) : NULL;
            {
                const cJSON* je = (root != NULL) ? cJSON_GetObjectItem(root, "error") : NULL;
                const char* es = ((je != NULL) && cJSON_IsString(je)) ? je->valuestring : NULL;
                if ((es != NULL) && (strcmp(es, "authorization_pending") == 0)) {
                    /* ждём дальше */
                } else if ((es != NULL) && (strcmp(es, "slow_down") == 0)) {
                    interval += 5;
                } else {
                    /* authorization_declined / expired_token / прочее */
                    set_token_error(resp.status, root);
                    if (root != NULL) {
                        cJSON_Delete(root);
                        root = NULL;
                    }
                    od_http_free(&resp);
                    memset(&resp, 0, sizeof(resp));
                    break;
                }
            }
            if (root != NULL) {
                cJSON_Delete(root);
                root = NULL;
            }
            od_http_free(&resp);
            memset(&resp, 0, sizeof(resp));

            /* Ждём интервал через активный UI (отмена входа -> 0). */
            if (!ui->wait(ui->ctx, (DWORD)interval * 1000)) {
                od_set_error(L"Sign-in cancelled by user");
                break;
            }
        }
    }

cleanup:
    if (root != NULL)
        cJSON_Delete(root);
    od_http_free(&resp);           /* безопасно и на обнулённой структуре */
    free(body);
    if (ui->done != NULL)
        ui->done(ui->ctx, (result != NULL) ? 1 : 0);
    free(device_code);
    free(user_code);
    free(ver_uri);
    return result;
}

/* ------------------------------------------------------------------ */
/* Загрузка токенов из INI (вызывается под g_auth_cs при init)         */
/* ------------------------------------------------------------------ */
static BOOL load_token_setting(const WCHAR* key, WCHAR** token)
{
    BOOL ok;
    WCHAR* stored = read_token_value(key);

    *token = NULL;
    if (stored == NULL)
        return FALSE;
    if (stored[0] == 0) {
        free(stored);
        return TRUE;
    }
    ok = unprotect_token_from_storage(stored, token);
    SecureZeroMemory(stored, (wcslen(stored) + 1) * sizeof(WCHAR));
    free(stored);
    return ok;
}

static BOOL load_tokens_locked(void)
{
    DWORD attrs;
    DWORD err;
    WCHAR buf[4096];
    WCHAR* access = NULL;
    WCHAR* refresh = NULL;

    if (g_cfg.token_path[0] == 0)
        return TRUE;

    attrs = GetFileAttributesW(g_cfg.token_path);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            return TRUE;
        od_set_error(L"Could not verify tokens.dat (error %lu)",
                     (unsigned long)err);
        return FALSE;
    }
    if (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
        od_set_error(L"tokens.dat is not a regular file");
        return FALSE;
    }
    /* Never read credentials until retained/inherited grants are gone. */
    if (!od_restrict_acl(g_cfg.token_path)) {
        od_set_error(L"Could not restrict and verify ACL of tokens.dat");
        return FALSE;
    }

    if (!load_token_setting(OD_TOK_REFRESH, &refresh) ||
        !load_token_setting(OD_TOK_ACCESS, &access)) {
        if (access != NULL) {
            SecureZeroMemory(access, (wcslen(access) + 1) * sizeof(WCHAR));
            free(access);
        }
        if (refresh != NULL) {
            SecureZeroMemory(refresh, (wcslen(refresh) + 1) * sizeof(WCHAR));
            free(refresh);
        }
        od_log(OD_LOG_ERROR, L"Сохранённые токены недоступны; потребуется новый вход");
        return TRUE;
    }

    free(g_refresh);
    g_refresh = refresh;
    free(g_access);
    g_access = access;
    od_log(OD_LOG_INFO, L"tokens.dat loaded: access=%ls refresh=%ls expires_at=%ls",
           (g_access != NULL) ? L"yes" : L"no",
           (g_refresh != NULL) ? L"yes" : L"no",
           (g_expires_at != 0) ? L"set" : L"none");

    { WCHAR* t = tokens_read_all(NULL); WCHAR* v = t ? tokens_lookup(t, OD_TOK_SCOPE) : NULL;
      lstrcpynW(buf, v ? v : L"", 4096); free(v); if (t) { SecureZeroMemory(t, (wcslen(t)+1)*sizeof(WCHAR)); free(t); } }
    free(g_scope);
    g_scope = (buf[0] != 0) ? od_wcsdup(buf) : od_wcsdup(OD_AUTH_SCOPE);
    { WCHAR* t = tokens_read_all(NULL); WCHAR* v = t ? tokens_lookup(t, OD_TOK_EXPIRES) : NULL;
      lstrcpynW(buf, v ? v : L"", 4096); free(v); if (t) { SecureZeroMemory(t, (wcslen(t)+1)*sizeof(WCHAR)); free(t); } }
    if (buf[0] != 0)
        g_expires_at = wdec_to_ull(buf);

    log_token_debug(L"загружен access_token", g_access);
    log_token_debug(L"загружен refresh_token", g_refresh);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Публичные функции (контракты od.h)                                  */
/* ------------------------------------------------------------------ */

int od_auth_init(void)
{
    BOOL pending = FALSE;
    BOOL tokens_ok;
    int dir_err;

    if (!InitOnceBeginInitialize(&g_auth_once, 0, &pending, NULL)) {
        /* Инициализация уже завершена (ERROR_SUCCESS) либо ранее
         * провалилась (ERROR_GEN_FAILURE, текст в g_init_err). */
        DWORD gle = GetLastError();
        if ((gle == ERROR_GEN_FAILURE) && (g_init_err[0] != 0))
            od_set_error(L"%ls", g_init_err);
        return (gle == ERROR_SUCCESS) ? 1 : 0;
    }
    if (!pending)
        return 1;   /* другой поток завершил инициализацию, пока мы ждали */

    InitializeCriticalSection(&g_auth_cs);
    od_config_load();

    dir_err = SHCreateDirectoryExW(NULL, g_cfg.dir, NULL);
    if ((dir_err != ERROR_SUCCESS) && (dir_err != ERROR_ALREADY_EXISTS)) {
        od_set_error(L"Could not create directory %ls (error %d)", g_cfg.dir, dir_err);
        od_log(OD_LOG_ERROR, L"auth init: каталог %ls не создан (error %d)", g_cfg.dir, dir_err);
        lstrcpynW(g_init_err, od_get_error(), 256);
        /* Помечаем INIT_ONCE_FAILED: ожидающие потоки разблокируются,
         * последующие вызовы fail fast. Повторной попытки INIT_ONCE не даёт. */
        InitOnceComplete(&g_auth_once, INIT_ONCE_INIT_FAILED, NULL);
        return 0;
    }

    if (!od_restrict_acl(g_cfg.dir)) {
        /* Не фатально: плагин работает, но токены на диск не пишутся и с диска
         * не читаются (сессия только в памяти). Причина — например, не-NTFS или
         * окружение без полноценной поддержки ACL. Запись дополнительно
         * блокируется проверкой token_file_acl_ready() в save_tokens_locked(). */
        od_log(OD_LOG_ERROR,
               L"auth init: ACL каталога %ls не подтверждён - токены будут храниться "
               L"только в памяти до выхода", g_cfg.dir);
        InitOnceComplete(&g_auth_once, 0, NULL);
        return 1;
    }

    EnterCriticalSection(&g_auth_cs);
    tokens_ok = load_tokens_locked();
    LeaveCriticalSection(&g_auth_cs);
    if (!tokens_ok) {
        lstrcpynW(g_init_err, od_get_error(), 256);
        InitOnceComplete(&g_auth_once, INIT_ONCE_INIT_FAILED, NULL);
        return 0;
    }

    InitOnceComplete(&g_auth_once, 0, NULL);
    return 1;
}

/* Основная логика под g_auth_cs (одна операция login/refresh за раз). */
static WCHAR* access_token_locked(void)
{
    ULONGLONG now = od_now_100ns();

    if ((g_access != NULL) && (g_expires_at > now + OD_AUTH_MARGIN_100NS)) {
        WCHAR* tok = od_wcsdup(g_access);
        if (tok == NULL)
            od_set_error(L"Out of memory for token");
        else
            od_log(OD_LOG_DEBUG, L"access_token валиден (из памяти)");
        return tok;
    }

    if (g_refresh != NULL) {
        int rc = try_refresh_locked();
        if (rc == 1) {
            WCHAR* tok = od_wcsdup(g_access);
            if (tok == NULL)
                od_set_error(L"Out of memory for token");
            return tok;
        }
        if (rc == 0)
            return NULL;   /* ошибка уже в od_set_error */
        /* rc == -1 (invalid_grant) — падаем в интерактивный вход */
    }

    {
        OD_AUTH_UI ui;
        if (!auth_ui_copy(&ui)) {
            od_set_error(L"Out of memory for sign-in UI");
            return NULL;
        }
        return device_login_locked(&ui);
    }
}

WCHAR* od_auth_access_token(void)
{
    WCHAR* result;
    if (!od_auth_init())
        return NULL;   /* od_set_error заполнена */
    if (g_cfg.client_id[0] == 0) {
        od_set_error(L"Client ID is not set. Register an application in Microsoft Entra "
                     L"(aka.ms/msalappregistration: \"Accounts in any directory\", "
                     L"platform \"Mobile and desktop applications\", public client, "
                     L"Files.ReadWrite.All + User.Read) and enter its Client ID in "
                     L"%ls", g_cfg.ini_path);
        return NULL;
    }
    EnterCriticalSection(&g_auth_cs);
    result = access_token_locked();
    LeaveCriticalSection(&g_auth_cs);
    return result;
}


void od_auth_set_ui(const OD_AUTH_UI* ui)
{
    od_auth_init();    /* гарантируем инициализацию g_auth_cs */
    EnterCriticalSection(&g_auth_cs);
    if (ui == NULL) {
        g_ui_set = FALSE;   /* встроенный UI (MessageBox / headless) */
    } else {
        g_ui = *ui;         /* копия: указатель владельца можно не сохранять */
        g_ui_set = TRUE;
    }
    LeaveCriticalSection(&g_auth_cs);
}

int od_auth_login(void)
{
    OD_AUTH_UI ui;
    WCHAR* token;

    if (!od_auth_init())
        return 0;   /* od_set_error заполнена */
    if (g_cfg.client_id[0] == 0) {
        od_set_error(L"Client ID is not set. Register an application in Microsoft Entra "
                     L"(aka.ms/msalappregistration: \"Accounts in any directory\", "
                     L"platform \"Mobile and desktop applications\", public client, "
                     L"Files.ReadWrite.All + User.Read) and enter its Client ID in "
                     L"%ls", g_cfg.ini_path);
        return 0;
    }
    EnterCriticalSection(&g_auth_cs);
    if (!auth_ui_copy(&ui)) {
        LeaveCriticalSection(&g_auth_cs);
        od_set_error(L"Out of memory for sign-in UI");
        return 0;
    }
    token = device_login_locked(&ui);
    LeaveCriticalSection(&g_auth_cs);
    if (token == NULL)
        return 0;   /* od_set_error заполнена */
    free(token);
    return 1;
}

void od_auth_invalidate(void)
{
    if (!od_auth_init())
        return;
    EnterCriticalSection(&g_auth_cs);
    if (g_access) {
        SecureZeroMemory(g_access, (wcslen(g_access) + 1) * sizeof(WCHAR));
        free(g_access);
        g_access = NULL;
    }
    g_expires_at = 0;
    LeaveCriticalSection(&g_auth_cs);
}

BOOL od_auth_logged_in(void)
{
    BOOL has = FALSE;
    od_auth_init();    /* идемпотентно; результат не критичен для ответа */
    EnterCriticalSection(&g_auth_cs);
    has = ((g_refresh != NULL) && (g_refresh[0] != 0)) ? TRUE : FALSE;
    LeaveCriticalSection(&g_auth_cs);
    if (has)
        return TRUE;
    if ((g_cfg.token_path[0] != 0) &&
        (GetFileAttributesW(g_cfg.token_path) != INVALID_FILE_ATTRIBUTES))
        return TRUE;
    return FALSE;
}

BOOL od_auth_logout(void)
{
    od_auth_init();    /* гарантируем инициализацию g_auth_cs */
    EnterCriticalSection(&g_auth_cs);
    if (g_access != NULL)
        SecureZeroMemory(g_access, (wcslen(g_access) + 1) * sizeof(WCHAR));
    if (g_refresh != NULL)
        SecureZeroMemory(g_refresh, (wcslen(g_refresh) + 1) * sizeof(WCHAR));
    if (g_scope != NULL)
        SecureZeroMemory(g_scope, (wcslen(g_scope) + 1) * sizeof(WCHAR));
    free(g_access);
    g_access = NULL;
    free(g_refresh);
    g_refresh = NULL;
    free(g_scope);
    g_scope = NULL;
    g_expires_at = 0;
    LeaveCriticalSection(&g_auth_cs);
    if (g_cfg.token_path[0] != 0)
        DeleteFileW(g_cfg.token_path);   /* ошибку игнорируем (файла может не быть) */
    od_log(OD_LOG_INFO, L"Выход: токены удалены");
    return TRUE;
}
