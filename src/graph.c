/*
 * graph.c — Microsoft Graph v1.0 (driveItem) для плагина tc-onedrive.
 *
 * Все HTTP — строго через od_http / od_http_stream (util.c).
 * Все строки к пользователю — UTF-16 (WCHAR), JSON — UTF-8 (cJSON).
 * Никаких глобальных переменных; thread-safe по контракту od.h
 * (состояние только на стеке / в локальных структурах).
 *
 * Ошибки Graph: od_set_error_http(status, body) + спец. сообщения для
 * 404 / 401 / 403. Коды возврата — FS_FILE_* (fsplugin.h).
 */
#include "od.h"
#include "cJSON.h"

/* ------------------------------------------------------------------ */
/* OD_LIST — непрозрачный результат листинга (см. od.h)                */
/* ------------------------------------------------------------------ */
#define OD_LIST_PAGE_ITEM_LIMIT       200
#define OD_LIST_REQUEST_LIMIT          64
#define OD_LIST_TOTAL_ITEM_LIMIT    (OD_LIST_PAGE_ITEM_LIMIT * OD_LIST_REQUEST_LIMIT)
#define OD_LIST_RETAINED_BYTES_LIMIT ((size_t)2u * 1024u * 1024u)
#define OD_LIST_RESPONSE_BYTES_LIMIT (2u * 1024u * 1024u)
#define OD_LIST_REQUEST_TIME_LIMIT_MS ((ULONGLONG)120000u)
#define OD_LIST_HTTP_TIMEOUT_MS        15000u
#define OD_LIST_HTTP_ATTEMPTS              2u

struct OD_LIST {
    int       count;
    int       cap;
    OD_ITEM*  items;
    WCHAR*    gpath;
    WCHAR     next_url[OD_URL_MAX];
    WCHAR*    seen_urls[OD_LIST_REQUEST_LIMIT];
    unsigned  seen_count;
    unsigned  request_count;
    unsigned  total_items;
    ULONGLONG request_time_ms;
    size_t    retained_bytes;
    BOOL      failed;
};

/* ------------------------------------------------------------------ */
/* Внутренние хелперы                                                  */
/* ------------------------------------------------------------------ */

/* %ls в широком printf = широкая строка (MS CRT семантика, mingw-w64). */

/* Ошибка Graph -> od_set_error_http + специфичные сообщения 404/401/403. */
static void od_graph_http_error(int status, const char* body, const WCHAR* gpath)
{
    od_set_error_http(status, body);
    if (status == 404) {
        od_set_error(L"Не найдено: %ls", gpath);
    } else if (status == 401 || status == 403) {
        cJSON* j = (body != NULL) ? cJSON_Parse(body) : NULL;
        if (j != NULL) {
            cJSON* e = cJSON_GetObjectItem(j, "error");
            cJSON* m = (e != NULL) ? cJSON_GetObjectItem(e, "message") : NULL;
            if (cJSON_IsString(m) && m->valuestring != NULL) {
                WCHAR* w = od_utf8_to_wide_alloc(m->valuestring);
                if (w != NULL) {
                    od_set_error(L"Нет доступа (проверьте права приложения / client_id): %ls", w);
                    free(w);
                    cJSON_Delete(j);
                    return;
                }
            }
            cJSON_Delete(j);
        }
        od_set_error(L"Нет доступа (проверьте права приложения / client_id)");
    }
}

/* Имя для progress-колбэка TC: "\Dir\file.txt" из Graph-пути. malloc, caller free. */
static WCHAR* od_remote_name_alloc(const WCHAR* gpath)
{
    size_t n = wcslen(gpath);
    size_t i;
    WCHAR* s = (WCHAR*)malloc((n + 2) * sizeof(WCHAR));
    if (s == NULL)
        return NULL;
    s[0] = L'\\';
    for (i = 0; i < n; i++)
        s[i + 1] = (gpath[i] == L'/') ? L'\\' : gpath[i];
    s[n + 1] = 0;
    return s;
}

/* "bytes 0-99/12345" -> 12345 (0 = неизвестно). */
/* "bytes <start>-<end>/<total>": начальное смещение (0 при отсутствии). */
#define OD_UPLOAD_CHUNK_UNIT (320ULL * 1024ULL)   /* Graph: fragment multiple */

static ULONGLONG od_parse_cr_start(const WCHAR* cr)
{
    const WCHAR* p;
    ULONGLONG v = 0;
    if (cr == NULL)
        return 0;
    /* RFC 9110: "bytes <start>-<end>/<total>" (пробел после bytes). Принимаем и
     * нестандартное "bytes=<...>" на случай прокси. */
    p = wcsstr(cr, L"bytes ");
    if (p != NULL)
        p += 6;
    else {
        p = wcsstr(cr, L"bytes=");
        if (p == NULL)
            return 0;
        p += 6;
    }
    while (*p == L' ') p++;
    while (*p >= L'0' && *p <= L'9') { v = v * 10 + (ULONGLONG)(*p - L'0'); p++; }
    return v;
}

static ULONGLONG od_parse_cr_total(const WCHAR* cr)
{
    const WCHAR* p;
    if (cr == NULL || !cr[0])
        return 0;
    p = wcsrchr(cr, L'/');
    if (p == NULL)
        return 0;
    p++;
    if (!p[0])
        return 0;
    return (ULONGLONG)_wcstoui64(p, NULL, 10);
}

static BOOL od_list_can_retain(const OD_LIST* list, size_t bytes)
{
    if (bytes > OD_LIST_RETAINED_BYTES_LIMIT ||
        list->retained_bytes > OD_LIST_RETAINED_BYTES_LIMIT - bytes) {
        od_set_error(L"Превышен лимит памяти листинга (%lu байт)",
                     (unsigned long)OD_LIST_RETAINED_BYTES_LIMIT);
        return FALSE;
    }
    return TRUE;
}

static WCHAR* od_list_wcsdup(OD_LIST* list, const WCHAR* value)
{
    size_t len;
    size_t bytes;
    WCHAR* copy;

    if (value == NULL)
        return NULL;
    len = wcslen(value);
    if (len >= ((size_t)-1) / sizeof(WCHAR)) {
        od_set_error(L"Слишком длинная строка листинга");
        return NULL;
    }
    bytes = (len + 1) * sizeof(WCHAR);
    if (!od_list_can_retain(list, bytes))
        return NULL;
    copy = (WCHAR*)malloc(bytes);
    if (copy == NULL) {
        od_set_error(L"Недостаточно памяти");
        return NULL;
    }
    memcpy(copy, value, bytes);
    list->retained_bytes += bytes;
    return copy;
}

static BOOL od_list_url_seen(const OD_LIST* list, const WCHAR* url)
{
    unsigned i;

    for (i = 0; i < list->seen_count; i++) {
        if (wcscmp(list->seen_urls[i], url) == 0)
            return TRUE;
    }
    return FALSE;
}

static BOOL od_list_remember_url(OD_LIST* list, const WCHAR* url)
{
    WCHAR* copy;

    if (od_list_url_seen(list, url)) {
        od_set_error(L"Graph повторил URL продолжения листинга");
        return FALSE;
    }
    if (list->seen_count >= OD_LIST_REQUEST_LIMIT) {
        od_set_error(L"Превышен лимит запросов листинга (%u)",
                     (unsigned)OD_LIST_REQUEST_LIMIT);
        return FALSE;
    }
    copy = od_list_wcsdup(list, url);
    if (copy == NULL)
        return FALSE;
    list->seen_urls[list->seen_count++] = copy;
    return TRUE;
}

static BOOL od_graph_continuation_valid(const WCHAR* url)
{
    static const WCHAR prefix[] = L"https://graph.microsoft.com/v1.0/";
    size_t prefix_len = (sizeof(prefix) / sizeof(prefix[0])) - 1;

    return url != NULL &&
           _wcsnicmp(url, prefix, prefix_len) == 0 &&
           url[prefix_len] != L'\0';
}

/* Растущий массив одной страницы: добавить элемент в пределах byte/item budget. */
static BOOL od_list_push(OD_LIST* list, const OD_ITEM* it)
{
    if (list->count >= OD_LIST_PAGE_ITEM_LIMIT ||
        list->total_items >= OD_LIST_TOTAL_ITEM_LIMIT) {
        od_set_error(L"Превышен лимит элементов листинга (%u)",
                     (unsigned)OD_LIST_TOTAL_ITEM_LIMIT);
        return FALSE;
    }
    if (list->count >= list->cap) {
        int ncap = (list->cap > 0) ? list->cap * 2 : 32;
        size_t old_bytes;
        size_t new_bytes;
        size_t added_bytes;

        if (ncap > OD_LIST_PAGE_ITEM_LIMIT)
            ncap = OD_LIST_PAGE_ITEM_LIMIT;
        if ((size_t)ncap > OD_LIST_RETAINED_BYTES_LIMIT / sizeof(OD_ITEM)) {
            od_set_error(L"Превышен лимит памяти листинга");
            return FALSE;
        }
        old_bytes = (size_t)list->cap * sizeof(OD_ITEM);
        new_bytes = (size_t)ncap * sizeof(OD_ITEM);
        added_bytes = new_bytes - old_bytes;
        if (!od_list_can_retain(list, added_bytes))
            return FALSE;
        OD_ITEM* ni = (OD_ITEM*)realloc(list->items, (size_t)ncap * sizeof(OD_ITEM));
        if (ni == NULL) {
            od_set_error(L"Недостаточно памяти");
            return FALSE;
        }
        list->items = ni;
        list->cap = ncap;
        list->retained_bytes += added_bytes;
    }
    list->items[list->count] = *it;
    list->count++;
    list->total_items++;
    return TRUE;
}

/* Заполнить OD_ITEM из JSON-объекта driveItem. */
static void od_fill_item(OD_ITEM* it, const cJSON* obj)
{
    const cJSON* t;
    memset(it, 0, sizeof(*it));
    t = cJSON_GetObjectItem(obj, "name");
    if (cJSON_IsString(t) && t->valuestring != NULL && t->valuestring[0] != '\0') {
        WCHAR* w = od_utf8_to_wide_alloc(t->valuestring);
        if (w != NULL) {
            lstrcpynW(it->name, w, (int)(sizeof(it->name) / sizeof(WCHAR)));
            free(w);
        }
    }
    t = cJSON_GetObjectItem(obj, "id");
    if (cJSON_IsString(t) && t->valuestring != NULL) {
        WCHAR* w = od_utf8_to_wide_alloc(t->valuestring);
        if (w != NULL) {
            lstrcpynW(it->id, w, (int)(sizeof(it->id) / sizeof(WCHAR)));
            free(w);
        }
    }
    t = cJSON_GetObjectItem(obj, "size");
    if (cJSON_IsNumber(t) && t->valuedouble > 0.0)
        it->size = (ULONGLONG)(t->valuedouble + 0.5);
    t = cJSON_GetObjectItem(obj, "lastModifiedDateTime");
    if (cJSON_IsString(t) && t->valuestring != NULL)
        od_iso8601_to_filetime(t->valuestring, &it->mtime);
    t = cJSON_GetObjectItem(obj, "createdDateTime");
    if (cJSON_IsString(t) && t->valuestring != NULL)
        od_iso8601_to_filetime(t->valuestring, &it->ctime);
    it->is_dir = cJSON_IsObject(cJSON_GetObjectItem(obj, "folder")) ? TRUE : FALSE;
}

/* id элемента по Graph-пути. 0 = FS_FILE_OK (id в id_out), иначе FS_FILE_*. */
static int od_graph_get_id(const WCHAR* gpath, WCHAR* id_out, int cap)
{
    WCHAR url[OD_URL_MAX];
    OD_HTTP_RESPONSE resp;
    OD_HTTP_REQUEST req;
    int st;

    id_out[0] = 0;
    if (!od_item_url(gpath, L"", url, OD_URL_MAX)) {
        od_set_error(L"Слишком длинный путь: %ls", gpath);
        return FS_FILE_WRITEERROR;
    }
    memset(&resp, 0, sizeof(resp));
    memset(&req, 0, sizeof(req));
    req.method = L"GET";
    req.url = url;
    req.with_auth = TRUE;
    req.follow_redirects = TRUE;
    if (!od_http(&req, &resp)) {          /* транспортная ошибка, od_set_error уже заполнена */
        od_http_free(&resp);
        return FS_FILE_WRITEERROR;
    }
    st = resp.status;
    if (st == 200) {
        cJSON* j = (resp.body != NULL) ? cJSON_Parse(resp.body) : NULL;
        if (j != NULL) {
            cJSON* t = cJSON_GetObjectItem(j, "id");
            if (cJSON_IsString(t) && t->valuestring != NULL) {
                WCHAR* w = od_utf8_to_wide_alloc(t->valuestring);
                if (w != NULL) {
                    lstrcpynW(id_out, w, cap);
                    free(w);
                    cJSON_Delete(j);
                    od_http_free(&resp);
                    return FS_FILE_OK;
                }
            }
            cJSON_Delete(j);
        }
        od_http_free(&resp);
        od_set_error(L"Некорректный ответ Graph (нет поля id) для: %ls", gpath);
        return FS_FILE_WRITEERROR;
    }
    od_graph_http_error(st, resp.body, gpath);
    od_http_free(&resp);
    if (st == 404)
        return FS_FILE_NOTFOUND;
    return FS_FILE_WRITEERROR;
}

/* Отмена upload-сессии (после прерывания пользователем). */
static void od_upload_session_cancel(const WCHAR* url)
{
    OD_HTTP_RESPONSE resp;
    OD_HTTP_REQUEST req;

    memset(&resp, 0, sizeof(resp));
    memset(&req, 0, sizeof(req));
    req.method = L"DELETE";
    req.url = url;
    req.with_auth = FALSE;      /* uploadUrl pre-auth */
    req.follow_redirects = TRUE;
    if (!od_http(&req, &resp))
        od_log(OD_LOG_ERROR, L"Не удалось отменить upload-сессию (HTTP-ошибка)");
    od_http_free(&resp);
}

/* ------------------------------------------------------------------ */
/* Листинг                                                             */
/* ------------------------------------------------------------------ */

static BOOL od_graph_list_fetch_page(OD_LIST* list, const WCHAR* url)
{
    WCHAR parsed_next[OD_URL_MAX];
    OD_HTTP_RESPONSE resp;
    OD_HTTP_REQUEST req;
    cJSON* j = NULL;
    const cJSON* value;
    const cJSON* el;
    const cJSON* nl;
    DWORD started;
    DWORD elapsed;
    BOOL ok = TRUE;

    if (list->request_count >= OD_LIST_REQUEST_LIMIT) {
        od_set_error(L"Превышен лимит запросов листинга (%u)",
                     (unsigned)OD_LIST_REQUEST_LIMIT);
        return FALSE;
    }
    if (list->total_items >= OD_LIST_TOTAL_ITEM_LIMIT) {
        od_set_error(L"Превышен лимит элементов листинга (%u)",
                     (unsigned)OD_LIST_TOTAL_ITEM_LIMIT);
        return FALSE;
    }
    if (list->request_time_ms >= OD_LIST_REQUEST_TIME_LIMIT_MS) {
        od_set_error(L"Превышен лимит времени запросов листинга (%lu мс)",
                     (unsigned long)OD_LIST_REQUEST_TIME_LIMIT_MS);
        return FALSE;
    }
    if (!od_list_remember_url(list, url))
        return FALSE;

    list->request_count++;
    memset(&resp, 0, sizeof(resp));
    memset(&req, 0, sizeof(req));
    req.method = L"GET";
    req.url = url;
    req.with_auth = TRUE;
    req.follow_redirects = TRUE;
    req.timeout_ms = OD_LIST_HTTP_TIMEOUT_MS;
    req.max_attempts = OD_LIST_HTTP_ATTEMPTS;
    req.max_response_body = OD_LIST_RESPONSE_BYTES_LIMIT;
    started = GetTickCount();
    if (!od_http(&req, &resp)) {
        elapsed = GetTickCount() - started;
        if (list->request_time_ms > (ULONGLONG)-1 - (ULONGLONG)elapsed)
            list->request_time_ms = (ULONGLONG)-1;
        else
            list->request_time_ms += (ULONGLONG)elapsed;
        od_http_free(&resp);
        return FALSE;
    }
    elapsed = GetTickCount() - started;
    if (list->request_time_ms > (ULONGLONG)-1 - (ULONGLONG)elapsed)
        list->request_time_ms = (ULONGLONG)-1;
    else
        list->request_time_ms += (ULONGLONG)elapsed;

    if (resp.status >= 400) {
        od_graph_http_error(resp.status, resp.body, list->gpath);
        od_http_free(&resp);
        return FALSE;
    }
    if (resp.body != NULL)
        j = cJSON_Parse(resp.body);
    if (j == NULL) {
        od_set_error(L"Некорректный ответ Graph при листинге: пустой или битый JSON");
        od_http_free(&resp);
        return FALSE;
    }

    value = cJSON_GetObjectItem(j, "value");
    if (!cJSON_IsArray(value)) {
        od_set_error(L"Некорректный ответ Graph при листинге: нет массива value");
        ok = FALSE;
    } else if (cJSON_GetArraySize(value) > OD_LIST_PAGE_ITEM_LIMIT) {
        od_set_error(L"Graph вернул больше %u элементов на странице",
                     (unsigned)OD_LIST_PAGE_ITEM_LIMIT);
        ok = FALSE;
    }

    list->count = 0;
    if (ok) {
        cJSON_ArrayForEach(el, value) {
            OD_ITEM it;
            if (!cJSON_IsObject(el))
                continue;
            od_fill_item(&it, el);
            if (!it.name[0]) {
                const cJSON* jn = cJSON_GetObjectItem(el, "name");
                od_log(OD_LOG_DEBUG, L"list: item without name skipped (id=%ls, name=%.40hs)",
                       it.id, (jn && cJSON_IsString(jn) && jn->valuestring) ? jn->valuestring : "(none)");
                continue;
            }
            if (!od_list_push(list, &it)) {
                ok = FALSE;
                break;
            }
        }
    }

    parsed_next[0] = 0;
    nl = cJSON_GetObjectItem(j, "@odata.nextLink");
    if (ok && cJSON_IsString(nl) && nl->valuestring != NULL &&
        nl->valuestring[0] != '\0') {
        WCHAR* w = od_utf8_to_wide_alloc(nl->valuestring);
        if (w == NULL) {
            od_set_error(L"Недостаточно памяти");
            ok = FALSE;
        } else if (wcslen(w) >= (size_t)OD_URL_MAX) {
            od_set_error(L"Слишком длинный URL пейджинга");
            ok = FALSE;
        } else if (!od_graph_continuation_valid(w)) {
            od_set_error(L"Graph вернул недопустимый URL продолжения листинга");
            ok = FALSE;
        } else if (od_list_url_seen(list, w)) {
            od_set_error(L"Graph повторил URL продолжения листинга");
            ok = FALSE;
        } else {
            lstrcpynW(parsed_next, w, OD_URL_MAX);
        }
        free(w);
    }

    if (ok && list->count == 0 && parsed_next[0]) {
        od_set_error(L"Graph вернул пустую страницу с продолжением листинга");
        ok = FALSE;
    }
    if (ok)
        lstrcpynW(list->next_url, parsed_next, OD_URL_MAX);

    cJSON_Delete(j);
    od_http_free(&resp);
    return ok;
}

OD_LIST* od_graph_list(const WCHAR* gpath)
{
    WCHAR url[OD_URL_MAX];
    OD_LIST* list;

    if (!od_item_url(gpath,
            L"/children?$top=200&$select=id,name,size,lastModifiedDateTime,createdDateTime,file,folder",
            url, OD_URL_MAX)) {
        od_set_error(L"Слишком длинный путь: %ls", gpath);
        return NULL;
    }
    list = (OD_LIST*)calloc(1, sizeof(OD_LIST));
    if (list == NULL) {
        od_set_error(L"Недостаточно памяти");
        return NULL;
    }
    list->retained_bytes = sizeof(OD_LIST);
    list->gpath = od_list_wcsdup(list, gpath);
    if (list->gpath == NULL)
        goto fail;
    if (!od_graph_list_fetch_page(list, url))
        goto fail;
    return list;

fail:
    od_graph_list_free(list);
    return NULL;
}

int od_graph_list_next_page(OD_LIST* list)
{
    WCHAR url[OD_URL_MAX];

    if (list == NULL || list->failed) {
        od_set_error(L"Недействительное состояние листинга");
        return -1;
    }
    if (!list->next_url[0])
        return 0;
    lstrcpynW(url, list->next_url, OD_URL_MAX);
    list->next_url[0] = 0;
    if (!od_graph_list_fetch_page(list, url)) {
        list->failed = TRUE;
        return -1;
    }
    return 1;
}

int od_graph_list_count(OD_LIST* list)
{
    return (list != NULL) ? list->count : 0;
}

const OD_ITEM* od_graph_list_item(OD_LIST* list, int idx)
{
    if (list == NULL || idx < 0 || idx >= list->count)
        return NULL;
    return &list->items[idx];
}

void od_graph_list_free(OD_LIST* list)
{
    unsigned i;

    if (list == NULL)
        return;
    for (i = 0; i < list->seen_count; i++)
        free(list->seen_urls[i]);
    free(list->gpath);
    free(list->items);
    free(list);
}

/* ------------------------------------------------------------------ */
/* Существование элемента                                              */
/* ------------------------------------------------------------------ */

int od_graph_item_exists(const WCHAR* gpath)
{
    WCHAR url[OD_URL_MAX];
    OD_HTTP_RESPONSE resp;
    OD_HTTP_REQUEST req;
    int st;

    if (!od_item_url(gpath, L"", url, OD_URL_MAX)) {
        od_set_error(L"Слишком длинный путь: %ls", gpath);
        return -1;
    }
    memset(&resp, 0, sizeof(resp));
    memset(&req, 0, sizeof(req));
    req.method = L"GET";
    req.url = url;
    req.with_auth = TRUE;
    req.follow_redirects = TRUE;
    if (!od_http(&req, &resp)) {
        od_http_free(&resp);
        return -1;
    }
    st = resp.status;
    if (st == 200) {
        od_http_free(&resp);
        return 1;
    }
    if (st == 404) {
        od_http_free(&resp);
        return 0;
    }
    od_graph_http_error(st, resp.body, gpath);
    od_http_free(&resp);
    return -1;
}

/* ------------------------------------------------------------------ */
/* Download (FsGetFile)                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    HANDLE            hfile;
    ULONGLONG         offset;          /* resume-смещение */
    ULONGLONG         written;
    ULONGLONG         total;           /* 0 = неизвестен */
    BOOL              total_set;
    BOOL              range_checked;   /* статус/Content-Range проверены до первой записи */
    ULONGLONG         range_start;     /* ожидаемое начало (offset) при resume */
    OD_HTTP_RESPONSE* resp;            /* для чтения Content-Range по ходу */
    const WCHAR*      local;
    WCHAR*            remote;          /* malloc-имя для progress */
    tProgressProcW    progress;
    int               plugin_nr;
    ULONGLONG         last_bytes;      /* байт на момент последнего progress */
    int               zero_progress;   /* подряд нулевых ответов ProgressProc */
    int               abort;           /* пользователь прервал */
    int               werr;            /* ошибка WriteFile */
} OD_DL_CTX;

static int od_dl_sink(void* vctx, const char* data, DWORD len)
{
    OD_DL_CTX* c = (OD_DL_CTX*)vctx;
    DWORD written = 0;

    if (c->abort || c->werr)
        return 0;

    /* total: из Content-Range (206/resume) либо из Content-Length (200).
     * Без размера percent всегда 0, и TC может принять это за отсутствие
     * прогресса и прервать передачу. */
    if (!c->total_set && c->resp != NULL) {
        if (c->resp->content_range[0]) {
            c->total = od_parse_cr_total(c->resp->content_range);
        }
        if (c->total == 0 && c->resp->content_length > 0)
            c->total = c->resp->content_length + c->offset;
        c->total_set = TRUE;
        od_log(OD_LOG_DEBUG, L"download: total=%I64u (offset=%I64u)",
               (unsigned long long)c->total, (unsigned long long)c->offset);
    }

    /* Resume: сервер обязан ответить 206 с Content-Range "bytes <offset>-...".
     * Ответ 200 (Range проигнорирован) означает полное тело: дописывать его в
     * конец нельзя (файл был бы испорчен) — перезаписываем с нуля. */
    if (!c->range_checked && c->resp != NULL) {
        c->range_checked = TRUE;
        if (c->range_start > 0) {
            int st = c->resp->status;
            ULONGLONG cs = (c->resp->content_range[0]) ? od_parse_cr_start(c->resp->content_range) : 0;
            if (st == 206 && cs == c->range_start) {
                od_log(OD_LOG_INFO, L"download: resume confirmed at %I64u",
                       (unsigned long long)c->range_start);
            } else if (st == 200) {
                LARGE_INTEGER zero;
                od_log(OD_LOG_INFO, L"download: server ignored Range (status %d, start %I64u) - restarting from 0",
                       st, (unsigned long long)cs);
                zero.QuadPart = 0;
                if (!SetFilePointerEx(c->hfile, zero, NULL, FILE_BEGIN) ||
                    !SetEndOfFile(c->hfile)) {
                    od_set_error(L"Не удалось перезапустить локальный файл (Win32 %lu)", GetLastError());
                    c->werr = 1;
                    return 0;
                }
                c->offset = 0;
                c->written = 0;
                c->range_start = 0;
                if (c->resp->content_length > 0) {
                    c->total = c->resp->content_length;
                    c->total_set = TRUE;
                }
            } else {
                od_set_error(L"Некорректный ответ на Range-запрос (HTTP %d)", st);
                c->werr = 1;
                return 0;
            }
        }
    }

    if (!WriteFile(c->hfile, data, len, &written, NULL) || written != len) {
        od_set_error(L"Ошибка записи в локальный файл (Win32 %lu)", GetLastError());
        c->werr = 1;
        return 0;
    }
    c->written += (ULONGLONG)len;

    /* progress не чаще 1 раза на 256 KiB; percent=0 если total неизвестен.
     * TC возвращает 0 не только при отмене (наблюдалось на первом вызове в
     * фоновом режиме), поэтому отмена принимается только при ДВУХ нулях подряд:
     * настоящая отмена подтвердится на следующей проверке через 256 KiB. */
    if (c->progress != NULL && (c->written - c->last_bytes) >= (ULONGLONG)256 * 1024) {
        int percent = 0;
        int r;
        if (c->total > 0) {
            ULONGLONG p = ((c->offset + c->written) * 100) / c->total;
            percent = (p > 100) ? 100 : (int)p;
        }
        c->last_bytes = c->written;
        r = c->progress(c->plugin_nr, c->remote, (WCHAR*)c->local, percent);
        od_log(OD_LOG_INFO, L"download: progress %d%% (%I64u of %I64u) -> %d",
               percent, (unsigned long long)(c->offset + c->written),
               (unsigned long long)c->total, r);
        if (r == 0 && c->total == 0) {
            /* Размер неизвестен: TC мог ответить 0 из-за «0%»; отменой считаем
             * только устойчивую серию нулей (>=3 подряд = >=768 КиБ). */
            c->zero_progress++;
            if (c->zero_progress >= 3) {
                c->abort = 1;
                return 0;
            }
        } else if (r == 0) {
            if (c->zero_progress >= 1) {
                c->abort = 1;
                return 0;
            }
            c->zero_progress++;
        } else {
            c->zero_progress = 0;
        }
    }
    return 1;
}

int od_graph_get_file(const WCHAR* gpath, const WCHAR* local_path, int copy_flags,
                      tProgressProcW progress, int plugin_nr)
{
    WCHAR url[OD_URL_MAX];
    WCHAR range_hdr[64];
    WCHAR* remote = NULL;
    HANDLE h = INVALID_HANDLE_VALUE;
    OD_HTTP_RESPONSE resp;
    OD_HTTP_REQUEST req;
    OD_DL_CTX ctx;
    int rc = FS_FILE_OK;
    int st;
    BOOL resume = (copy_flags & FS_COPYFLAGS_RESUME) ? TRUE : FALSE;
    BOOL use_range;
    ULONGLONG offset = 0;
    DWORD attrs;

    /* (a) локальный файл существует и нет OVERWRITE/RESUME.
     * TC предсоздаёт целевой файл (0 байт): такой файл не требует resume —
     * просто перезаписываем; иначе просим TC решить resume/overwrite. */
    attrs = GetFileAttributesW(local_path);
    if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY) &&
        !(copy_flags & FS_COPYFLAGS_OVERWRITE) && !resume) {
        HANDLE hf = CreateFileW(local_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_EXISTING, 0, NULL);
        LARGE_INTEGER sz;
        sz.QuadPart = 0;
        if (hf == INVALID_HANDLE_VALUE || !GetFileSizeEx(hf, &sz) || sz.QuadPart > 0) {
            if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf);
            return FS_FILE_EXISTSRESUMEALLOWED;
        }
        if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf);
        copy_flags |= FS_COPYFLAGS_OVERWRITE;   /* пустой предсозданный файл */
    }

    /* (b) открыть локальный файл */
    if (resume && attrs != INVALID_FILE_ATTRIBUTES) {
        LARGE_INTEGER sz;
        h = CreateFileW(local_path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE && GetFileSizeEx(h, &sz)) {
            offset = (ULONGLONG)sz.QuadPart;
            SetFilePointer(h, 0, NULL, FILE_END);
        } else {
            if (h != INVALID_HANDLE_VALUE)
                CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
        }
    }
    if (h == INVALID_HANDLE_VALUE) {
        offset = 0;
        h = CreateFileW(local_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            od_set_error(L"Не удалось открыть локальный файл (Win32 %lu): %ls",
                         GetLastError(), local_path);
            return FS_FILE_WRITEERROR;
        }
    }

    remote = od_remote_name_alloc(gpath);
    if (remote == NULL) {
        od_set_error(L"Недостаточно памяти");
        rc = FS_FILE_WRITEERROR;
        goto done;
    }

    use_range = (resume && offset > 0) ? TRUE : FALSE;
    if (use_range)
        _snwprintf(range_hdr, 64, L"Range: bytes=%I64u-\r\n", offset);

    memset(&ctx, 0, sizeof(ctx));
    ctx.hfile = h;
    ctx.offset = offset;
    ctx.local = local_path;
    ctx.remote = remote;
    ctx.progress = progress;
    ctx.plugin_nr = plugin_nr;
    ctx.range_start = use_range ? offset : 0;

    /* первый progress — до старта: результат ИГНОРИРУЕМ (TC возвращает 0 на
     * нулевом прогрессе при F3/копировании — это не отмена пользователя). */
    if (progress != NULL)
        (void)progress(plugin_nr, remote, (WCHAR*)local_path, 0);

    /* (c) GET /content без следования за редиректом */
    if (!od_item_url(gpath, L"/content", url, OD_URL_MAX)) {
        od_set_error(L"Слишком длинный путь: %ls", gpath);
        rc = FS_FILE_READERROR;
        goto done;
    }
    memset(&resp, 0, sizeof(resp));
    memset(&req, 0, sizeof(req));
    req.method = L"GET";
    req.url = url;
    req.extra_headers = use_range ? range_hdr : NULL;
    req.with_auth = TRUE;
    req.follow_redirects = FALSE;
    ctx.resp = &resp;
    if (!od_http_stream(&req, &resp, od_dl_sink, &ctx)) {
        od_http_free(&resp);
        rc = FS_FILE_READERROR;
        goto done;
    }
    st = resp.status;
    od_log(OD_LOG_INFO, L"download: /content status=%d location=%ls", st,
           resp.location[0] ? L"(present)" : L"(none)");

    /* редирект -> pre-auth Location, второй запрос БЕЗ Authorization */
    if (st == 302 || st == 303 || st == 307 || st == 308) {
        WCHAR loc[OD_URL_MAX];
        if (!resp.location[0]) {
            od_set_error(L"Redirect без заголовка Location от Graph");
            od_http_free(&resp);
            rc = FS_FILE_READERROR;
            goto done;
        }
        lstrcpynW(loc, resp.location, OD_URL_MAX);
        od_http_free(&resp);

        memset(&resp, 0, sizeof(resp));
        memset(&req, 0, sizeof(req));
        req.method = L"GET";
        req.url = loc;
        req.extra_headers = use_range ? range_hdr : NULL;
        req.with_auth = FALSE;
        req.follow_redirects = TRUE;
        ctx.resp = &resp;
        if (!od_http_stream(&req, &resp, od_dl_sink, &ctx)) {
            od_http_free(&resp);
            rc = FS_FILE_READERROR;
            goto done;
        }
        st = resp.status;
        od_log(OD_LOG_INFO, L"download: pre-auth request status=%d written=%I64u", st,
               (unsigned long long)ctx.written);
    }

    if (st == 416 && use_range) {
        /* Диапазон за пределами файла: локальная копия уже не меньше удалённой. */
        od_log(OD_LOG_INFO, L"download: 416 on resume - local file already complete");
        od_http_free(&resp);
        rc = FS_FILE_OK;
        goto done;
    }
    if (st >= 400) {
        od_graph_http_error(st, resp.body, gpath);
        od_http_free(&resp);
        rc = (st == 404) ? FS_FILE_NOTFOUND : FS_FILE_READERROR;
        goto done;
    }
    if (st >= 300) {   /* неожиданный редирект, который не отработали выше */
        od_set_error(L"Неожиданный редирект при скачивании (HTTP %d)", st);
        od_http_free(&resp);
        rc = FS_FILE_READERROR;
        goto done;
    }
    od_http_free(&resp);

    if (ctx.abort) {   /* пользователь прервал — файл оставляем для resume */
        rc = FS_FILE_USERABORT;
        goto done;
    }
    if (ctx.werr) {
        rc = FS_FILE_WRITEERROR;
        goto done;
    }
    /* Сверка размера: "чистый" обрыв раньше Content-Length иначе остался бы
     * незамеченным (урезанный файл как FS_FILE_OK). Файл оставляем для resume. */
    if (ctx.total_set && ctx.total > 0 && ctx.offset + ctx.written != ctx.total) {
        od_log(OD_LOG_ERROR, L"download: truncated - got %I64u of %I64u",
               (unsigned long long)(ctx.offset + ctx.written), (unsigned long long)ctx.total);
        od_set_error(L"Файл получен не полностью (%I64u из %I64u байт)",
                     (unsigned long long)(ctx.offset + ctx.written), (unsigned long long)ctx.total);
        rc = FS_FILE_READERROR;
        goto done;
    }

    /* последний progress — файл уже записан, отмену не применяем */
    if (progress != NULL)
        (void)progress(plugin_nr, remote, (WCHAR*)local_path, 100);

    /* (e) MOVE -> удалить удалённый файл (ошибка только в лог) */
    if (copy_flags & FS_COPYFLAGS_MOVE) {
        if (!od_graph_delete(gpath))
            od_log(OD_LOG_ERROR, L"Не удалось удалить исходный файл после MOVE: %ls", gpath);
    }

done:
    if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    free(remote);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Upload (FsPutFile)                                                  */
/* ------------------------------------------------------------------ */

int od_graph_put_file(const WCHAR* local_path, const WCHAR* gpath, int copy_flags,
                      tProgressProcW progress, int plugin_nr)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    WCHAR url[OD_URL_MAX];
    WCHAR upl[OD_URL_MAX];      /* uploadUrl сессии */
    WCHAR range_hdr[128];
    WCHAR* remote = NULL;
    OD_HTTP_RESPONSE resp;
    OD_HTTP_REQUEST req;
    LARGE_INTEGER sz;
    ULONGLONG total;
    ULONGLONG start;
    DWORD chunk;
    char* buf = NULL;
    int rc = FS_FILE_OK;
    int zero_progress = 0;   /* подряд нулей ProgressProc (upload), между чанками */
    const WCHAR* conflict_w;
    const char* conflict_a;
    int st;

    /* открыть локальный файл и узнать размер */
    h = CreateFileW(local_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        od_set_error(L"Не удалось открыть локальный файл (Win32 %lu): %ls",
                     GetLastError(), local_path);
        return FS_FILE_READERROR;
    }
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0) {
        od_set_error(L"Не удалось получить размер локального файла: %ls", local_path);
        CloseHandle(h);
        return FS_FILE_READERROR;
    }
    total = (ULONGLONG)sz.QuadPart;

    remote = od_remote_name_alloc(gpath);
    if (remote == NULL) {
        od_set_error(L"Недостаточно памяти");
        CloseHandle(h);
        return FS_FILE_WRITEERROR;
    }

    /* первый progress — результат игнорируем (см. download) */
    if (progress != NULL)
        (void)progress(plugin_nr, (WCHAR*)local_path, remote, 0);

    /* (a) существование, если нет ни OVERWRITE, ни RESUME */
    if (!(copy_flags & FS_COPYFLAGS_OVERWRITE) && !(copy_flags & FS_COPYFLAGS_RESUME)) {
        int e = od_graph_item_exists(gpath);
        if (e == 1) {
            rc = FS_FILE_EXISTS;
            goto done;
        }
        if (e < 0) {
            rc = FS_FILE_WRITEERROR;
            goto done;
        }
    }
    conflict_w = (copy_flags & FS_COPYFLAGS_OVERWRITE) ? L"replace" : L"fail";
    conflict_a = (copy_flags & FS_COPYFLAGS_OVERWRITE) ? "replace" : "fail";

    if (total <= (ULONGLONG)OD_SIMPLE_UPLOAD_MAX) {
        /* (c) простой PUT /content */
        DWORD need = (DWORD)total;
        DWORD got = 0;
        char* body;
        WCHAR suffix[96];

        body = (char*)malloc(need > 0 ? (size_t)need : 1);
        if (body == NULL) {
            od_set_error(L"Недостаточно памяти");
            rc = FS_FILE_WRITEERROR;
            goto done;
        }
        while (got < need) {
            DWORD n = 0;
            if (!ReadFile(h, body + got, need - got, &n, NULL) || n == 0) {
                od_set_error(L"Ошибка чтения локального файла: %ls", local_path);
                free(body);
                rc = FS_FILE_READERROR;
                goto done;
            }
            got += n;
        }
        _snwprintf(suffix, 96, L"/content?@microsoft.graph.conflictBehavior=%ls", conflict_w);
        if (!od_item_url(gpath, suffix, url, OD_URL_MAX)) {
            od_set_error(L"Слишком длинный путь: %ls", gpath);
            free(body);
            rc = FS_FILE_WRITEERROR;
            goto done;
        }
        memset(&resp, 0, sizeof(resp));
        memset(&req, 0, sizeof(req));
        req.method = L"PUT";
        req.url = url;
        req.body = body;
        req.body_len = need;
        req.content_type = "application/octet-stream";
        req.with_auth = TRUE;
        req.follow_redirects = TRUE;
        if (!od_http(&req, &resp)) {
            free(body);
            od_http_free(&resp);
            rc = FS_FILE_WRITEERROR;
            goto done;
        }
        free(body);   /* буфер нужен только на время od_http */
        st = resp.status;
        if (st == 200 || st == 201) {
            od_http_free(&resp);
            rc = FS_FILE_OK;
        } else {
            od_graph_http_error(st, resp.body, gpath);
            od_http_free(&resp);
            rc = (st == 404) ? FS_FILE_NOTFOUND :
                 (st == 409) ? FS_FILE_EXISTS : FS_FILE_WRITEERROR;
        }
    } else {
        /* (d) upload session + чанки */
        char* sbody = NULL;
        WCHAR* upload_url_w = NULL;
        cJSON* root = cJSON_CreateObject();
        cJSON* item = (root != NULL) ? cJSON_AddObjectToObject(root, "item") : NULL;

        if (item != NULL)
            cJSON_AddStringToObject(item, "@microsoft.graph.conflictBehavior", conflict_a);
        if (root != NULL && item != NULL)
            sbody = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (sbody == NULL) {
            od_set_error(L"Недостаточно памяти");
            rc = FS_FILE_WRITEERROR;
            goto done;
        }
        if (!od_item_url(gpath, L"/createUploadSession", url, OD_URL_MAX)) {
            od_set_error(L"Слишком длинный путь: %ls", gpath);
            free(sbody);
            rc = FS_FILE_WRITEERROR;
            goto done;
        }
        memset(&resp, 0, sizeof(resp));
        memset(&req, 0, sizeof(req));
        req.method = L"POST";
        req.url = url;
        req.body = sbody;
        req.body_len = (DWORD)strlen(sbody);
        req.content_type = "application/json";
        req.with_auth = TRUE;
        req.follow_redirects = TRUE;
        if (!od_http(&req, &resp)) {
            free(sbody);
            od_http_free(&resp);
            rc = FS_FILE_WRITEERROR;
            goto done;
        }
        free(sbody);
        st = resp.status;
        if (st >= 400) {
            od_graph_http_error(st, resp.body, gpath);
            od_http_free(&resp);
            rc = (st == 404) ? FS_FILE_NOTFOUND :
                 (st == 409) ? FS_FILE_EXISTS : FS_FILE_WRITEERROR;
            goto done;
        }
        if (resp.body != NULL) {
            cJSON* j = cJSON_Parse(resp.body);
            if (j != NULL) {
                cJSON* u = cJSON_GetObjectItem(j, "uploadUrl");
                if (cJSON_IsString(u) && u->valuestring != NULL && u->valuestring[0] != '\0')
                    upload_url_w = od_utf8_to_wide_alloc(u->valuestring);
                cJSON_Delete(j);
            }
        }
        od_http_free(&resp);
        if (upload_url_w == NULL || wcslen(upload_url_w) >= (size_t)(OD_URL_MAX - 1)) {
            od_set_error(L"Graph не вернул корректный uploadUrl для: %ls", gpath);
            free(upload_url_w);
            rc = FS_FILE_WRITEERROR;
            goto done;
        }
        lstrcpynW(upl, upload_url_w, OD_URL_MAX);
        free(upload_url_w);

        /* Graph требует фрагменты >= 320 KiB */
        /* Graph требует, чтобы каждый фрагмент кроме последнего был кратен
         * 320 КиБ; округляем вниз, иначе каждый чанк отклоняется с 400. */
        chunk = (g_cfg.chunk_size / OD_UPLOAD_CHUNK_UNIT) * OD_UPLOAD_CHUNK_UNIT;
        if (chunk < 320u * 1024u)
            chunk = OD_DEFAULT_CHUNK_SIZE;

        buf = (char*)malloc((size_t)chunk);
        if (buf == NULL) {
            od_set_error(L"Недостаточно памяти");
            rc = FS_FILE_WRITEERROR;
            goto done;
        }

        start = 0;
        while (start < total) {
            DWORD to_read = (DWORD)((total - start > (ULONGLONG)chunk)
                                    ? chunk : (total - start));
            DWORD got = 0;
            int st2;

            while (got < to_read) {
                DWORD n = 0;
                if (!ReadFile(h, buf + got, to_read - got, &n, NULL) || n == 0) {
                    od_set_error(L"Ошибка чтения локального файла: %ls", local_path);
                    free(buf);
                    rc = FS_FILE_READERROR;
                    goto done;
                }
                got += n;
            }

            _snwprintf(range_hdr, 128, L"Content-Range: bytes %I64u-%I64u/%I64u\r\n",
                       start, start + (ULONGLONG)got - 1, total);
            memset(&resp, 0, sizeof(resp));
            memset(&req, 0, sizeof(req));
            req.method = L"PUT";
            req.url = upl;             /* pre-auth URL: без Authorization */
            req.body = buf;
            req.body_len = got;
            req.content_type = "application/octet-stream";
            req.extra_headers = range_hdr;
            req.with_auth = FALSE;
            req.follow_redirects = TRUE;
            if (!od_http(&req, &resp)) {
                od_http_free(&resp);
                free(buf);
                rc = FS_FILE_WRITEERROR;
                goto done;
            }
            st2 = resp.status;
            if (st2 >= 400) {
                od_graph_http_error(st2, resp.body, gpath);
                od_http_free(&resp);
                free(buf);
                rc = (st2 == 404) ? FS_FILE_NOTFOUND : FS_FILE_WRITEERROR;
                goto done;
            }
            od_http_free(&resp);
            if (st2 != 202 && st2 != 200 && st2 != 201) {
                od_set_error(L"Неожиданный ответ Graph на чанк upload (HTTP %d)", st2);
                free(buf);
                rc = FS_FILE_WRITEERROR;
                goto done;
            }

            start += (ULONGLONG)got;

            /* progress после каждого чанка: отмена — только два нуля подряд
             * (TC возвращает 0 и вне отмены; см. download). */
            if (progress != NULL) {
                ULONGLONG p = (total > 0) ? (start * 100) / total : 100;
                int percent = (p > 100) ? 100 : (int)p;
                if (progress(plugin_nr, (WCHAR*)local_path, remote, percent) == 0)
                    zero_progress++;
                else
                    zero_progress = 0;
                if (zero_progress >= 2) {
                    od_upload_session_cancel(upl);
                    free(buf);
                    rc = FS_FILE_USERABORT;
                    goto done;
                }
            }
        }
        free(buf);
        rc = FS_FILE_OK;
    }

    if (rc != FS_FILE_OK)
        goto done;

    /* последний progress: файл уже в облаке, результат колбэка не важен */
    if (progress != NULL)
        (void)progress(plugin_nr, (WCHAR*)local_path, remote, 100);

    /* MOVE -> удалить локальный файл. Хэндл чтения закрыт заранее: без
     * FILE_SHARE_DELETE удаление при открытом хэндле даёт sharing violation. */
    if (copy_flags & FS_COPYFLAGS_MOVE) {
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
        }
        if (!DeleteFileW(local_path))
            od_log(OD_LOG_ERROR, L"Не удалось удалить локальный файл после MOVE (Win32 %lu): %ls",
                   GetLastError(), local_path);
    }

done:
    free(remote);
    if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Mkdir                                                               */
/* ------------------------------------------------------------------ */

int od_graph_mkdir(const WCHAR* gpath)
{
    WCHAR parent[1024];
    WCHAR name[256];
    WCHAR url[OD_URL_MAX];
    OD_HTTP_RESPONSE resp;
    OD_HTTP_REQUEST req;
    char* body = NULL;
    char* name_u8;
    int st;

    od_path_split(gpath, parent, 1024, name, 256);
    if (!name[0]) {
        od_set_error(L"Некорректное имя папки: %ls", gpath);
        return FS_FILE_WRITEERROR;
    }
    name_u8 = od_wide_to_utf8_alloc(name);
    if (name_u8 == NULL) {
        od_set_error(L"Недостаточно памяти");
        return FS_FILE_WRITEERROR;
    }
    {
        cJSON* root = cJSON_CreateObject();
        cJSON* folder = (root != NULL) ? cJSON_AddObjectToObject(root, "folder") : NULL;
        if (root != NULL)
            cJSON_AddStringToObject(root, "name", name_u8);
        if (root != NULL && folder != NULL)
            cJSON_AddStringToObject(root, "@microsoft.graph.conflictBehavior", "fail");
        if (root != NULL && folder != NULL)
            body = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
    }
    free(name_u8);
    if (body == NULL) {
        od_set_error(L"Недостаточно памяти");
        return FS_FILE_WRITEERROR;
    }
    if (!od_item_url(parent, L"/children", url, OD_URL_MAX)) {
        od_set_error(L"Слишком длинный путь: %ls", gpath);
        free(body);
        return FS_FILE_WRITEERROR;
    }
    memset(&resp, 0, sizeof(resp));
    memset(&req, 0, sizeof(req));
    req.method = L"POST";
    req.url = url;
    req.body = body;
    req.body_len = (DWORD)strlen(body);
    req.content_type = "application/json";
    req.with_auth = TRUE;
    req.follow_redirects = TRUE;
    if (!od_http(&req, &resp)) {
        free(body);
        od_http_free(&resp);
        return FS_FILE_WRITEERROR;
    }
    free(body);
    st = resp.status;
    if (st == 201) {
        od_http_free(&resp);
        return FS_FILE_OK;
    }
    od_graph_http_error(st, resp.body, gpath);
    od_http_free(&resp);
    if (st == 409)
        return FS_FILE_EXISTS;
    if (st == 404)
        return FS_FILE_NOTFOUND;
    return FS_FILE_WRITEERROR;
}

/* ------------------------------------------------------------------ */
/* Delete                                                              */
/* ------------------------------------------------------------------ */

BOOL od_graph_delete(const WCHAR* gpath)
{
    WCHAR url[OD_URL_MAX];
    OD_HTTP_RESPONSE resp;
    OD_HTTP_REQUEST req;
    int st;

    if (!od_item_url(gpath, L"", url, OD_URL_MAX)) {
        od_set_error(L"Слишком длинный путь: %ls", gpath);
        return FALSE;
    }
    memset(&resp, 0, sizeof(resp));
    memset(&req, 0, sizeof(req));
    req.method = L"DELETE";
    req.url = url;
    req.with_auth = TRUE;
    req.follow_redirects = TRUE;
    if (!od_http(&req, &resp)) {
        od_http_free(&resp);
        return FALSE;
    }
    st = resp.status;
    if (st == 200 || st == 204) {
        od_http_free(&resp);
        return TRUE;
    }
    od_graph_http_error(st, resp.body, gpath);
    od_http_free(&resp);
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* Rename / move / copy                                                */
/* ------------------------------------------------------------------ */

int od_graph_renmov(const WCHAR* old_gpath, const WCHAR* new_gpath, BOOL move,
                    BOOL overwrite, tProgressProcW progress, int plugin_nr)
{
    WCHAR old_parent[1024];
    WCHAR old_name[256];
    WCHAR new_parent[1024];
    WCHAR new_name[256];
    WCHAR url[OD_URL_MAX];
    OD_HTTP_RESPONSE resp;
    OD_HTTP_REQUEST req;
    char* body = NULL;
    int st;

    od_path_split(old_gpath, old_parent, 1024, old_name, 256);
    od_path_split(new_gpath, new_parent, 1024, new_name, 256);
    if (!old_name[0] || !new_name[0]) {
        od_set_error(L"Некорректный путь: %ls -> %ls", old_gpath, new_gpath);
        return FS_FILE_WRITEERROR;
    }

    /* перезапись запрещена и цель существует */
    if (!overwrite) {
        int e = od_graph_item_exists(new_gpath);
        if (e == 1)
            return FS_FILE_EXISTS;
        if (e < 0)
            return FS_FILE_WRITEERROR;
    }

    if (move) {
        char* name_u8 = NULL;
        char* pid_u8 = NULL;
        WCHAR pid[256];
        BOOL need_parent;
        cJSON* root;
        cJSON* pr;

        /* PATCH {name} и, при смене родителя, {parentReference:{id}} */
        need_parent = (wcscmp(old_parent, new_parent) != 0);
        if (need_parent) {
            int rc = od_graph_get_id(new_parent, pid, 256);
            if (rc != FS_FILE_OK)
                return rc;
            pid_u8 = od_wide_to_utf8_alloc(pid);
            if (pid_u8 == NULL) {
                od_set_error(L"Недостаточно памяти");
                return FS_FILE_WRITEERROR;
            }
        }
        name_u8 = od_wide_to_utf8_alloc(new_name);
        if (name_u8 == NULL) {
            free(pid_u8);
            od_set_error(L"Недостаточно памяти");
            return FS_FILE_WRITEERROR;
        }
        root = cJSON_CreateObject();
        if (root != NULL)
            cJSON_AddStringToObject(root, "name", name_u8);
        pr = (root != NULL && need_parent) ? cJSON_AddObjectToObject(root, "parentReference") : NULL;
        if (pr != NULL)
            cJSON_AddStringToObject(pr, "id", pid_u8);
        if (root != NULL && (!need_parent || pr != NULL))
            body = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        free(pid_u8);
        free(name_u8);
        if (body == NULL) {
            od_set_error(L"Недостаточно памяти");
            return FS_FILE_WRITEERROR;
        }
        if (!od_item_url(old_gpath, L"", url, OD_URL_MAX)) {
            od_set_error(L"Слишком длинный путь: %ls", old_gpath);
            free(body);
            return FS_FILE_WRITEERROR;
        }
        memset(&resp, 0, sizeof(resp));
        memset(&req, 0, sizeof(req));
        req.method = L"PATCH";
        req.url = url;
        req.body = body;
        req.body_len = (DWORD)strlen(body);
        req.content_type = "application/json";
        req.with_auth = TRUE;
        req.follow_redirects = TRUE;
        if (!od_http(&req, &resp)) {
            free(body);
            od_http_free(&resp);
            return FS_FILE_WRITEERROR;
        }
        free(body);
        st = resp.status;
        if (st == 200) {
            od_http_free(&resp);
            return FS_FILE_OK;
        }
        if (st == 403)
            od_set_error(L"Недостаточно прав для операции: %ls -> %ls", old_gpath, new_gpath);
        else
            od_graph_http_error(st, resp.body, old_gpath);
        od_http_free(&resp);
        if (st == 409)
            return FS_FILE_EXISTS;
        if (st == 404)
            return FS_FILE_NOTFOUND;
        return FS_FILE_WRITEERROR;
    }

    /* --- копирование: POST /copy + polling Location --- */
    {
        WCHAR pid[256];
        WCHAR poll_url[OD_URL_MAX];
        WCHAR* remote_old = NULL;
        WCHAR* remote_new = NULL;
        char* name_u8 = NULL;
        char* pid_u8 = NULL;
        cJSON* root;
        cJSON* pr;
        int rc;
        int iter;

        rc = od_graph_get_id(new_parent, pid, 256);
        if (rc != FS_FILE_OK)
            return rc;
        pid_u8 = od_wide_to_utf8_alloc(pid);
        name_u8 = od_wide_to_utf8_alloc(new_name);
        if (pid_u8 == NULL || name_u8 == NULL) {
            free(pid_u8);
            free(name_u8);
            od_set_error(L"Недостаточно памяти");
            return FS_FILE_WRITEERROR;
        }
        root = cJSON_CreateObject();
        pr = (root != NULL) ? cJSON_AddObjectToObject(root, "parentReference") : NULL;
        if (pr != NULL)
            cJSON_AddStringToObject(pr, "id", pid_u8);
        if (root != NULL)
            cJSON_AddStringToObject(root, "name", name_u8);
        if (root != NULL && pr != NULL)
            body = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        free(pid_u8);
        free(name_u8);
        if (body == NULL) {
            od_set_error(L"Недостаточно памяти");
            return FS_FILE_WRITEERROR;
        }
        if (!od_item_url(old_gpath, L"/copy?@microsoft.graph.conflictBehavior=fail", url, OD_URL_MAX)) {
            od_set_error(L"Слишком длинный путь: %ls", old_gpath);
            free(body);
            return FS_FILE_WRITEERROR;
        }
        memset(&resp, 0, sizeof(resp));
        memset(&req, 0, sizeof(req));
        req.method = L"POST";
        req.url = url;
        req.body = body;
        req.body_len = (DWORD)strlen(body);
        req.content_type = "application/json";
        req.extra_headers = L"Prefer: response-vigil=false\r\n";
        req.with_auth = TRUE;
        req.follow_redirects = TRUE;
        if (!od_http(&req, &resp)) {
            free(body);
            od_http_free(&resp);
            return FS_FILE_WRITEERROR;
        }
        free(body);
        st = resp.status;
        if (st == 200 || st == 201) {   /* мелкие файлы Graph копирует синхронно */
            od_http_free(&resp);
            return FS_FILE_OK;
        }
        if (st != 202 || !resp.location[0]) {
            od_graph_http_error(st, resp.body, old_gpath);
            od_http_free(&resp);
            if (st == 409)
                return FS_FILE_EXISTS;
            if (st == 404)
                return FS_FILE_NOTFOUND;
            return FS_FILE_WRITEERROR;
        }
        lstrcpynW(poll_url, resp.location, OD_URL_MAX);
        od_http_free(&resp);

        remote_old = od_remote_name_alloc(old_gpath);
        remote_new = od_remote_name_alloc(new_gpath);
        if (remote_old == NULL || remote_new == NULL) {
            free(remote_old);
            free(remote_new);
            od_set_error(L"Недостаточно памяти");
            return FS_FILE_WRITEERROR;
        }

        rc = FS_FILE_WRITEERROR;
        /* 30 мин = 900 итераций по 2 с */
        for (iter = 1; iter <= 900; iter++) {
            int percent;

            memset(&resp, 0, sizeof(resp));
            memset(&req, 0, sizeof(req));
            req.method = L"GET";
            req.url = poll_url;
            req.with_auth = TRUE;
            req.follow_redirects = TRUE;
            if (!od_http(&req, &resp)) {
                od_http_free(&resp);
                rc = FS_FILE_WRITEERROR;
                goto copy_done;
            }
            st = resp.status;
            if (st == 200) {
                /* Monitor-URL: 200 ещё не значит успех. Graph возвращает
                 * {"status":"completed"|"failed", "error":{...}}. */
                cJSON* mon = (resp.body != NULL) ? cJSON_Parse(resp.body) : NULL;
                const cJSON* js = (mon != NULL) ? cJSON_GetObjectItem(mon, "status") : NULL;
                BOOL completed = TRUE;
                if (js != NULL && cJSON_IsString(js) && js->valuestring != NULL &&
                    strcmp(js->valuestring, "completed") != 0) {
                    const cJSON* je = cJSON_GetObjectItem(mon, "error");
                    const cJSON* jm = (je != NULL) ? cJSON_GetObjectItem(je, "message") : NULL;
                    WCHAR* wm = (jm != NULL && cJSON_IsString(jm)) ? od_utf8_to_wide_alloc(jm->valuestring) : NULL;
                    od_set_error(L"Сервер не смог скопировать файл (status=%hs): %ls",
                                 js->valuestring, wm ? wm : L"(нет описания)");
                    free(wm);
                    completed = FALSE;
                }
                if (mon != NULL)
                    cJSON_Delete(mon);
                od_http_free(&resp);
                rc = completed ? FS_FILE_OK : FS_FILE_WRITEERROR;
                goto copy_done;
            }
            if (st >= 400) {
                od_graph_http_error(st, resp.body, new_gpath);
                od_http_free(&resp);
                rc = FS_FILE_WRITEERROR;
                goto copy_done;
            }
            od_http_free(&resp);

            percent = iter * 2;
            if (percent > 99)
                percent = 99;
            if (progress != NULL &&
                progress(plugin_nr, remote_old, remote_new, percent) == 0) {
                rc = FS_FILE_USERABORT;
                goto copy_done;
            }
            Sleep(2000);
        }
        od_set_error(L"Таймаут копирования (30 минут): %ls -> %ls", old_gpath, new_gpath);
        rc = FS_FILE_WRITEERROR;

copy_done:
        if (rc == FS_FILE_OK && progress != NULL)
            progress(plugin_nr, remote_old, remote_new, 100);
        free(remote_old);
        free(remote_new);
        return rc;
    }
}
