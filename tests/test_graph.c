/*
 * test_graph.c — юнит-тесты исправленных путей src/graph.c (HEAD 70731a6)
 * с подменой HTTP: graph.c компилируется с
 *   -Dod_http=test_od_http -Dod_http_stream=test_od_http_stream
 * (см. tests/build_tests.sh), поэтому все запросы Graph приходят в
 * реализованные ниже тестовые функции. util.c остаётся со своими
 * od_http/od_http_stream (WinHTTP) — они в тестах не вызываются.
 *
 * Покрываемые сценарии (по заданию):
 *  1. Resume: 206/Content-Range в od_dl_sink (206 ok / 200 truncate /
 *     206 с чужим началом = ошибка по спецификации).
 *  2. Финальная сверка размера (тело короче Content-Length).
 *  3. 416 при resume => FS_FILE_OK.
 *  4. 308 обрабатывается как редирект на pre-auth URL.
 *  5. Копирование внутри облака: monitor-URL failed/completed.
 *  6. Upload abort rule (один ноль — продолжаем, два подряд — USERABORT
 *     + отмена сессии; финальный progress(100)==0 не портит результат).
 *  7. ChunkSize=1000000 => чанки кратны 327680, последний — остаток.
 *
 * Формат вывода: PASS/FAIL <name>, итог RESULT: N passed, M failed,
 * код возврата = M.
 */
#include "od.h"
#include "cJSON.h"

#include <stdarg.h>
#include <stdint.h>

/* ------------------------------------------------------------------ */
/* Заглушки символов из auth.c (не линкуем auth.c)                     */
/* ------------------------------------------------------------------ */
WCHAR* od_auth_access_token(void)
{
    return (WCHAR*)malloc(2 * sizeof(WCHAR)) /* L"t" */;
}
void od_auth_invalidate(void) {}
int  od_auth_login(void) { return 0; }

/* ------------------------------------------------------------------ */
/* Фреймворк                                                            */
/* ------------------------------------------------------------------ */
static int g_pass = 0;
static int g_fail = 0;

#define TEST(name, cond)                                                \
    do {                                                                \
        if (cond) { printf("PASS %s\n", name); g_pass++; }             \
        else      { printf("FAIL %s\n", name); g_fail++; }             \
    } while (0)

static WCHAR g_dir[MAX_PATH];   /* %TEMP%\odgraph */

/* ------------------------------------------------------------------ */
/* Состояние HTTP-мока                                                  */
/* ------------------------------------------------------------------ */
enum {
    DL_OFF = 0,
    DL_206_OK,          /* 206 bytes N-.../total, данные дописываются   */
    DL_200_FULL,        /* 200: полное тело, truncate                   */
    DL_206_MISMATCH,    /* 206, но Content-Range начинается не с N      */
    DL_TRUNCATED,       /* 200, тело короче Content-Length              */
    DL_416,             /* 416 при resume                               */
    DL_200_PLAIN        /* 200 (для сценария 308 -> 200)                */
};

static int      g_dl_mode          = DL_OFF;
static int      g_redirect_status  = 302;   /* статус первого /content   */
static int      g_first_status     = 0;     /* зафиксированный 1-й хоп    */
static char     g_dl_body[128 * 1024];
static DWORD    g_dl_body_len      = 0;
static WCHAR    g_dl_cr[128];               /* Content-Range ответа      */
static ULONGLONG g_dl_cl           = 0;     /* Content-Length ответа     */

static int      g_monitor_failed   = 0;     /* monitor {"status":...}    */

static int      g_put_count        = 0;     /* PUT-чанков upload         */
static int      g_delete_count     = 0;     /* DELETE uploadUrl (отмена) */

#define MAX_PUTS 32
static ULONGLONG g_put_start[MAX_PUTS];
static ULONGLONG g_put_end[MAX_PUTS];
static ULONGLONG g_put_total[MAX_PUTS];
static DWORD     g_put_len[MAX_PUTS];
static ULONGLONG g_put_sum[MAX_PUTS];   /* сумма байтов тела PUT */

static void mock_reset(void)
{
    g_dl_mode = DL_OFF;
    g_redirect_status = 302;
    g_first_status = 0;
    g_dl_body_len = 0;
    g_dl_body[0] = 0;
    g_dl_cr[0] = 0;
    g_dl_cl = 0;
    g_monitor_failed = 0;
    g_put_count = 0;
    g_delete_count = 0;
}

static void set_body(const char* s)
{
    g_dl_body_len = (DWORD)strlen(s);
    memcpy(g_dl_body, s, g_dl_body_len + 1);
}

/* malloc-строка для resp->body (освобождается od_http_free из util.c) */
static char* dup_body(const char* s)
{
    size_t n = strlen(s);
    char* p = (char*)malloc(n + 1);
    if (p != NULL)
        memcpy(p, s, n + 1);
    return p;
}

static void parse_cr_hdr(const WCHAR* hdr, ULONGLONG* s, ULONGLONG* e,
                         ULONGLONG* t)
{
    const WCHAR* p;
    const WCHAR* m;
    const WCHAR* sl;

    *s = *e = *t = 0;
    if (hdr == NULL)
        return;
    p = wcsstr(hdr, L"bytes ");
    if (p == NULL)
        return;
    p += 6;
    *s = _wcstoui64(p, NULL, 10);
    m = wcschr(p, L'-');
    if (m != NULL)
        *e = _wcstoui64(m + 1, NULL, 10);
    sl = wcschr(p, L'/');
    if (sl != NULL)
        *t = _wcstoui64(sl + 1, NULL, 10);
}

/* ------------------------------------------------------------------ */
/* od_http (не-стриминговые запросы): createUploadSession, PUT-чанки,  */
/* DELETE uploadUrl, /copy, monitor-URL, GET item/exists               */
/* ------------------------------------------------------------------ */
int test_od_http(const OD_HTTP_REQUEST* req, OD_HTTP_RESPONSE* resp)
{
    const WCHAR* url = req->url;

    if (wcsstr(url, L"upload.test/s") != NULL) {
        if (wcscmp(req->method, L"DELETE") == 0) {
            g_delete_count++;
            resp->status = 204;
            resp->body = NULL;
            return 1;
        }
        if (wcscmp(req->method, L"PUT") == 0) {
            if (g_put_count < MAX_PUTS) {
                if (req->extra_headers != NULL)
                    parse_cr_hdr(req->extra_headers, &g_put_start[g_put_count],
                                 &g_put_end[g_put_count], &g_put_total[g_put_count]);
                g_put_len[g_put_count] = req->body_len;
                {
                    ULONGLONG s = 0;
                    DWORD i;
                    for (i = 0; req->body != NULL && i < req->body_len; i++)
                        s += (unsigned char)req->body[i];
                    g_put_sum[g_put_count] = s;
                }
            }
            g_put_count++;
            resp->status = 202;
            resp->body = dup_body("{\"nextExpectedRanges\":[\"next\"]}");
            resp->body_len = (DWORD)strlen(resp->body);
            return 1;
        }
    }

    if (wcsstr(url, L"createUploadSession") != NULL) {
        resp->status = 200;
        resp->body = dup_body("{\"uploadUrl\":\"https://upload.test/s\"}");
        resp->body_len = (DWORD)strlen(resp->body);
        return 1;
    }

    if (wcsstr(url, L"/copy?") != NULL) {
        resp->status = 202;
        lstrcpynW(resp->location, L"https://monitor.test/m", OD_URL_MAX);
        resp->body = NULL;
        return 1;
    }

    if (wcsstr(url, L"monitor.test") != NULL) {
        resp->status = 200;
        if (g_monitor_failed)
            resp->body = dup_body(
                "{\"status\":\"failed\",\"error\":{\"message\":\"quota exceeded\"}}");
        else
            resp->body = dup_body("{\"status\":\"completed\"}");
        resp->body_len = (DWORD)strlen(resp->body);
        return 1;
    }

    if (wcscmp(req->method, L"GET") == 0 &&
        wcsstr(url, L"graph.microsoft.com") != NULL) {
        if (wcsstr(url, L"root:/dst:/") != NULL) {
            /* id родителя цели (od_graph_get_id) */
            resp->status = 200;
            resp->body = dup_body("{\"id\":\"pid1\",\"name\":\"dst\"}");
            resp->body_len = (DWORD)strlen(resp->body);
            return 1;
        }
        /* od_graph_item_exists и прочие GET элементов: не существует */
        resp->status = 404;
        resp->body = dup_body("{\"error\":{\"code\":\"itemNotFound\",\"message\":\"no\"}}");
        resp->body_len = (DWORD)strlen(resp->body);
        return 1;
    }

    resp->status = 500;
    resp->body = dup_body("{\"error\":{\"message\":\"mock: unexpected request\"}}");
    resp->body_len = (DWORD)strlen(resp->body);
    return 1;
}

/* ------------------------------------------------------------------ */
/* od_http_stream: скачивание (первый хоп /content -> redirect,        */
/* второй хоп dl.test/f -> сценарий)                                   */
/* ------------------------------------------------------------------ */
int test_od_http_stream(const OD_HTTP_REQUEST* req, OD_HTTP_RESPONSE* resp,
                        OD_SINK sink, void* ctx)
{
    const WCHAR* url = req->url;

    /* Первый хоп: GET .../content без следования за редиректом. */
    if (wcsstr(url, L"graph.microsoft.com") != NULL &&
        wcsstr(url, L"/content") != NULL) {
        g_first_status = g_redirect_status;
        resp->status = g_redirect_status;
        lstrcpynW(resp->location, L"https://dl.test/f", OD_URL_MAX);
        return 1;   /* тело не читаем, sink не вызываем */
    }

    if (wcsstr(url, L"dl.test/f") == NULL)
        return 0;

    switch (g_dl_mode) {
    case DL_206_OK:
        resp->status = 206;
        lstrcpynW(resp->content_range, g_dl_cr, 128);
        resp->content_length = g_dl_cl;
        break;
    case DL_200_FULL:
    case DL_200_PLAIN:
        resp->status = 200;
        resp->content_length = g_dl_cl;
        break;
    case DL_206_MISMATCH:
        resp->status = 206;
        lstrcpynW(resp->content_range, g_dl_cr, 128);
        resp->content_length = g_dl_cl;
        break;
    case DL_TRUNCATED:
        resp->status = 200;
        resp->content_length = g_dl_cl;   /* больше фактического тела */
        break;
    case DL_416:
        resp->status = 416;
        resp->body = dup_body("{\"error\":{\"code\":\"itemNotFound\",\"message\":\"range\"}}");
        resp->body_len = (DWORD)strlen(resp->body);
        return 1;   /* >=400: sink не вызывается */
    default:
        return 0;
    }

    /* доставляем тело кусками по 64 КиБ */
    {
        DWORD off = 0;
        while (off < g_dl_body_len) {
            DWORD n = g_dl_body_len - off;
            if (n > 64u * 1024u)
                n = 64u * 1024u;
            if (!sink(ctx, g_dl_body + off, n))
                break;   /* sink прервал */
            off += n;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* ProgressProc-колбэки                                                 */
/* ------------------------------------------------------------------ */
static int __stdcall prog_ok(int nr, WCHAR* s, WCHAR* t, int pct)
{
    (void)nr; (void)s; (void)t; (void)pct;
    return 1;   /* никогда не прерывать (скачивания) */
}

/* upload: percent==0 (стартовый, игнорируется) -> 1;
 * 0<percent<100 (после чанка): первые up_zeros_left раз 0, затем 1;
 * percent==100 (последний чанк или финал): up_final_ret. */
static int up_zeros_left = 0;
static int up_final_ret  = 1;
static int __stdcall prog_upload(int nr, WCHAR* s, WCHAR* t, int pct)
{
    (void)nr; (void)s; (void)t;
    if (pct == 0)
        return 1;
    if (pct == 100)
        return up_final_ret;
    if (up_zeros_left > 0) {
        up_zeros_left--;
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Локальные файлы                                                      */
/* ------------------------------------------------------------------ */
static void path_in_dir(WCHAR* out, int cap, const WCHAR* name)
{
    _snwprintf(out, cap, L"%ls\\%ls", g_dir, name);
    out[cap - 1] = 0;
}

static BOOL make_file(const WCHAR* path, ULONGLONG size, unsigned char seed)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    char buf[64 * 1024];
    ULONGLONG left = size;
    unsigned long i;

    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    for (i = 0; i < sizeof(buf); i++)
        buf[i] = (char)(seed + i);
    while (left > 0) {
        DWORD n = (left > sizeof(buf)) ? (DWORD)sizeof(buf) : (DWORD)left;
        DWORD w = 0;
        if (!WriteFile(h, buf, n, &w, NULL) || w != n) {
            CloseHandle(h);
            return FALSE;
        }
        left -= n;
    }
    CloseHandle(h);
    return TRUE;
}

static BOOL make_file_bytes(const WCHAR* path, const char* data, DWORD len)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD w = 0;
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    if (!WriteFile(h, data, len, &w, NULL) || w != len) {
        CloseHandle(h);
        return FALSE;
    }
    CloseHandle(h);
    return TRUE;
}

static ULONGLONG file_size(const WCHAR* path)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER sz;
    ULONGLONG r;
    if (h == INVALID_HANDLE_VALUE)
        return (ULONGLONG)-1;
    sz.QuadPart = 0;
    if (!GetFileSizeEx(h, &sz))
        r = (ULONGLONG)-1;
    else
        r = (ULONGLONG)sz.QuadPart;
    CloseHandle(h);
    return r;
}

#define MAX_READ (16u * 1024u * 1024u)
static char g_readbuf[MAX_READ];

static BOOL read_file(const WCHAR* path, char* buf, DWORD cap, DWORD* out_len)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, 0, NULL);
    DWORD total = 0;
    if (h == INVALID_HANDLE_VALUE)
        return FALSE;
    for (;;) {
        DWORD n = 0;
        if (!ReadFile(h, buf + total, cap - total, &n, NULL) || n == 0)
            break;
        total += n;
        if (total >= cap)
            break;
    }
    CloseHandle(h);
    *out_len = total;
    return TRUE;
}

static BOOL file_equals(const WCHAR* path, const char* expect, DWORD expect_len)
{
    DWORD got = 0;
    if (!read_file(path, g_readbuf, MAX_READ, &got))
        return FALSE;
    if (got != expect_len)
        return FALSE;
    return memcmp(g_readbuf, expect, expect_len) == 0;
}

/* ------------------------------------------------------------------ */
/* Тесты                                                                */
/* ------------------------------------------------------------------ */
static const WCHAR* GP = L"Docs/a.txt";   /* graph-путь скачиваемого */

static void tests_download(void)
{
    WCHAR path[MAX_PATH];
    path_in_dir(path, MAX_PATH, L"dl.bin");

    /* --- 1a: 206 + Content-Range bytes N-...: дописывание с N --- */
    mock_reset();
    DeleteFileW(path);
    make_file_bytes(path, "0123456789", 10);          /* N = 10 */
    g_dl_mode = DL_206_OK;
    set_body("ABCDEFGHIJ");                            /* 10 байт */
    lstrcpynW(g_dl_cr, L"bytes 10-19/20", 128);
    g_dl_cl = 10;
    {
        int rc = od_graph_get_file(GP, path, FS_COPYFLAGS_RESUME, prog_ok, 1);
        TEST("resume_206_status_ok", rc == FS_FILE_OK);
        TEST("resume_206_size_20", file_size(path) == 20);
        TEST("resume_206_bytes_prefix_and_body",
             file_equals(path, "0123456789ABCDEFGHIJ", 20));
        TEST("resume_206_first_hop_was_redirect", g_first_status == 302);
    }

    /* --- 1b: 200 (Range проигнорирован): truncate, итог = тело --- */
    mock_reset();
    DeleteFileW(path);
    make_file_bytes(path, "PREFIXXXXX", 10);
    g_dl_mode = DL_200_FULL;
    set_body("FULLCONTENT1234");                       /* 15 байт */
    g_dl_cl = 15;
    {
        int rc = od_graph_get_file(GP, path, FS_COPYFLAGS_RESUME, prog_ok, 1);
        TEST("resume_200_status_ok", rc == FS_FILE_OK);
        TEST("resume_200_size_is_body_len", file_size(path) == 15);
        TEST("resume_200_bytes_exactly_body",
             file_equals(path, "FULLCONTENT1234", 15));
        /* явная проверка «нет удвоенного префикса»: первые 10 байтов НЕ
         * равны старому локальному префиксу и файл не 10+15 байт */
        {
            DWORD got = 0;
            BOOL no_dbl = FALSE;
            if (read_file(path, g_readbuf, MAX_READ, &got))
                no_dbl = (got == 15) && memcmp(g_readbuf, "PREFIXXXXX", 10) != 0;
            TEST("resume_200_no_doubled_prefix", no_dbl);
        }
    }

    /* --- 1c: 206, но Content-Range начинается не с N => ошибка, файл цел --- */
    mock_reset();
    DeleteFileW(path);
    make_file_bytes(path, "0123456789", 10);          /* N = 10 */
    g_dl_mode = DL_206_MISMATCH;
    set_body("MMMMMMMMM");                             /* 9 байт: bytes 3-11 */
    lstrcpynW(g_dl_cr, L"bytes 3-11/12", 128);
    g_dl_cl = 9;
    {
        int rc = od_graph_get_file(GP, path, FS_COPYFLAGS_RESUME, prog_ok, 1);
        TEST("resume_206_mismatch_returns_error",
             rc == FS_FILE_READERROR || rc == FS_FILE_WRITEERROR);
        TEST("resume_206_mismatch_file_not_spoiled",
             file_equals(path, "0123456789", 10));
    }

    /* --- 2: тело короче Content-Length => READERROR, файл оставлен --- */
    mock_reset();
    DeleteFileW(path);
    g_dl_mode = DL_TRUNCATED;
    set_body("TRUNCATED-50-BYTES-BODY-AAAAAAAAAAAAAAAAA");  /* 41 байт */
    g_dl_cl = 100;                                     /* обещали 100 */
    {
        int rc = od_graph_get_file(GP, path, 0, prog_ok, 1);
        DWORD expect_len = (DWORD)strlen("TRUNCATED-50-BYTES-BODY-AAAAAAAAAAAAAAAAA");
        TEST("truncated_body_readerror", rc == FS_FILE_READERROR);
        TEST("truncated_file_kept_not_deleted", file_size(path) == expect_len);
        TEST("truncated_file_bytes_match_partial_body",
             file_equals(path, "TRUNCATED-50-BYTES-BODY-AAAAAAAAAAAAAAAAA", expect_len));
    }

    /* --- 3: 416 при resume => FS_FILE_OK, файл не тронут --- */
    mock_reset();
    DeleteFileW(path);
    make_file_bytes(path, "0123456789", 10);
    g_dl_mode = DL_416;
    {
        int rc = od_graph_get_file(GP, path, FS_COPYFLAGS_RESUME, prog_ok, 1);
        TEST("resume_416_status_ok", rc == FS_FILE_OK);
        TEST("resume_416_file_unchanged", file_equals(path, "0123456789", 10));
    }

    /* --- 4: 308 обрабатывается как редирект на pre-auth URL --- */
    mock_reset();
    DeleteFileW(path);
    g_redirect_status = 308;
    g_dl_mode = DL_200_PLAIN;
    set_body("REDIRECTED-BODY");                       /* 15 байт */
    g_dl_cl = 15;
    {
        int rc = od_graph_get_file(GP, path, 0, prog_ok, 1);
        TEST("redirect_308_status_ok", rc == FS_FILE_OK);
        TEST("redirect_308_first_hop_was_308", g_first_status == 308);
        TEST("redirect_308_file_bytes",
             file_equals(path, "REDIRECTED-BODY", 15));
    }

    DeleteFileW(path);
}

static void tests_copy(void)
{
    /* --- 5: od_graph_renmov(move=FALSE), monitor-URL --- */
    mock_reset();
    g_monitor_failed = 1;   /* {"status":"failed","error":{...}} */
    {
        int rc = od_graph_renmov(L"src/old.txt", L"dst/new.txt", FALSE, FALSE,
                                 prog_ok, 1);
        TEST("copy_monitor_failed_writeerror", rc == FS_FILE_WRITEERROR);
    }

    mock_reset();
    g_monitor_failed = 0;   /* {"status":"completed"} */
    {
        int rc = od_graph_renmov(L"src/old.txt", L"dst/new.txt", FALSE, FALSE,
                                 prog_ok, 1);
        TEST("copy_monitor_completed_ok", rc == FS_FILE_OK);
    }
}

static void tests_upload(void)
{
    WCHAR path[MAX_PATH];
    path_in_dir(path, MAX_PATH, L"up.bin");
    g_cfg.chunk_size = 5u * 1024u * 1024u;

    /* 11 МиБ: 3 чанка по умолчанию (5+5+1 МиБ) */
    {
        ULONGLONG sz = (ULONGLONG)11 * 1024 * 1024;
        make_file(path, sz, 7);
    }

    /* --- 6a: один ноль ProgressProc => загрузка продолжается --- */
    mock_reset();
    up_zeros_left = 1;
    up_final_ret = 1;
    {
        int rc = od_graph_put_file(path, L"Docs/up.bin", FS_COPYFLAGS_OVERWRITE,
                                   prog_upload, 1);
        TEST("upload_single_zero_continues_ok", rc == FS_FILE_OK);
        TEST("upload_single_zero_all_chunks_sent", g_put_count == 3);
        TEST("upload_single_zero_no_session_cancel", g_delete_count == 0);
    }

    /* --- 6b: два нуля подряд => USERABORT + отмена сессии (DELETE) --- */
    mock_reset();
    up_zeros_left = 2;
    up_final_ret = 1;
    {
        int rc = od_graph_put_file(path, L"Docs/up.bin", FS_COPYFLAGS_OVERWRITE,
                                   prog_upload, 1);
        TEST("upload_double_zero_userabort", rc == FS_FILE_USERABORT);
        TEST("upload_double_zero_session_cancelled", g_delete_count == 1);
        TEST("upload_double_zero_local_file_kept",
             file_size(path) == (ULONGLONG)11 * 1024 * 1024);
        TEST("upload_double_zero_stopped_after_second_chunk", g_put_count == 2);
    }

    /* --- 6c: финальный progress(100)==0 НЕ превращает успех в USERABORT;
     * при MOVE локальный файл удаляется --- */
    mock_reset();
    up_zeros_left = 0;
    up_final_ret = 0;   /* все вызовы с percent==100 возвращают 0 */
    {
        int rc = od_graph_put_file(path, L"Docs/up.bin",
                                   FS_COPYFLAGS_OVERWRITE | FS_COPYFLAGS_MOVE,
                                   prog_upload, 1);
        TEST("upload_final_zero_not_userabort", rc == FS_FILE_OK);
        TEST("upload_move_deletes_local_file",
             file_size(path) == (ULONGLONG)-1);
        TEST("upload_final_zero_no_cancel", g_delete_count == 0);
    }

    /* --- 7: chunk_size=1000000 => чанки кратны 327680, последний остаток --- */
    mock_reset();
    up_zeros_left = 0;
    up_final_ret = 1;
    g_cfg.chunk_size = 1000000;
    {
        /* 5*983040 + 100000 = 5015200 байт (> 4 МиБ => upload session):
         * чанки 983040 x5 (кратны 327680), последний 100000 = остаток */
        ULONGLONG total = 5ULL * 983040ULL + 100000ULL;
        int rc;
        int i;
        make_file(path, total, 9);
        rc = od_graph_put_file(path, L"Docs/up.bin", FS_COPYFLAGS_OVERWRITE,
                               prog_upload, 1);
        TEST("chunksize_status_ok", rc == FS_FILE_OK);
        TEST("chunksize_six_chunks", g_put_count == 6);
        if (g_put_count == 6) {
            TEST("chunksize_first_multiple_327680",
                 g_put_len[0] == 983040 && g_put_len[0] % 327680 == 0 &&
                 g_put_start[0] == 0 && g_put_end[0] == 983039 &&
                 g_put_total[0] == total);
            TEST("chunksize_fifth_multiple_327680",
                 g_put_len[4] == 983040 && g_put_len[4] % 327680 == 0 &&
                 g_put_start[4] == 4 * 983040ULL && g_put_end[4] == 5 * 983040ULL - 1 &&
                 g_put_total[4] == total);
            TEST("chunksize_last_is_remainder",
                 g_put_len[5] == 100000 && g_put_start[5] == 5 * 983040ULL &&
                 g_put_end[5] == total - 1 && g_put_total[5] == total);
        } else {
            TEST("chunksize_first_multiple_327680", 0);
            TEST("chunksize_fifth_multiple_327680", 0);
            TEST("chunksize_last_is_remainder", 0);
        }
        /* тела PUT совпадают с соответствующими кусками локального файла
         * (сверка по сумме байтов каждого диапазона) */
        {
            DWORD got = 0;
            BOOL ok = read_file(path, g_readbuf, MAX_READ, &got) &&
                      got == (DWORD)total && g_put_count == 6;
            for (i = 0; ok && i < g_put_count; i++) {
                ULONGLONG s = 0;
                ULONGLONG j;
                for (j = g_put_start[i]; j <= g_put_end[i] && j < got; j++)
                    s += (unsigned char)g_readbuf[j];
                if (s != g_put_sum[i] ||
                    g_put_len[i] != (DWORD)(g_put_end[i] - g_put_start[i] + 1))
                    ok = FALSE;
            }
            TEST("chunksize_put_bodies_match_file_ranges", ok);
        }
    }

    DeleteFileW(path);
    g_cfg.chunk_size = 5u * 1024u * 1024u;
}

int main(void)
{
    WCHAR tmp[MAX_PATH];

    /* Инициализация конфига один раз (InitOnce), затем свои значения:
     * дальнейшие od_log -> od_config_load не перезапишут их. */
    od_config_load();
    g_cfg.log_level = 0;          /* тише под Wine */
    g_cfg.chunk_size = 5u * 1024u * 1024u;
    g_cfg.drive_id[0] = 0;

    if (GetTempPathW(MAX_PATH, tmp) == 0)
        return 99;
    _snwprintf(g_dir, MAX_PATH, L"%lsodgraph", tmp);
    g_dir[MAX_PATH - 1] = 0;
    CreateDirectoryW(g_dir, NULL);
    if (GetFileAttributesW(g_dir) == INVALID_FILE_ATTRIBUTES)
        return 98;

    tests_download();
    tests_copy();
    tests_upload();

    printf("RESULT: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail;
}
