/*
 * test_unit.c — юнит-тесты чистой логики tc-onedrive (без окон/сети).
 *
 * Тестирует:
 *  - src/util.c  (линкуется напрямую): пути, URL, время, кодировки, конфиг,
 *                 thread-local ошибки (в т.ч. 4 потока), od_set_error_http.
 *  - src/setup.c (включается текстово): static-функции od_valid_guid,
 *                 od_trim_w, od_is_hex_w, od_dup_w.
 *
 * Формат: TEST(name, cond) -> "PASS/FAIL name"; в конце
 * "RESULT: N passed, M failed"; код возврата = M (known bugs не считаются).
 *
 * Сборка: tests/build_tests.sh (mingw-w64), запуск под Wine headless.
 */

#define OD_UNIT_TEST 1

/* Все заголовки, которые включает setup.c, подключаем ЗАРАНЕЕ — до
 * #define static (пусто), чтобы #include "../src/setup.c" не тянул
 * системные заголовки с "static" внутри. */
#include <windows.h>
#include <shellapi.h>
#include <wchar.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "od.h"

/* --- доступ к static-функциям setup.c: #define static пусто --- */
#define static
#include "../src/setup.c"
/* main.c: доступны статические od_mirror_* (зеркало). Экспорты WFX не конфликтуют
 * (exe, не dll). Нужны прототипы функций setup.c/main.c, которые main вызывает. */
#include "../src/main.c"
#undef static

/* Заглушки символов auth.c (не линкуем auth.c/graph.c — тесты без сети):
 * требуются ссылками из util.c (od_auth_access_token/od_auth_invalidate)
 * и из включённого setup.c (od_auth_login). */
WCHAR* od_auth_access_token(void) { return NULL; }
void   od_auth_invalidate(void)    { }
int    od_auth_login(void)         { return 0; }
/* заглушки graph/auth для main.c (в тесте не вызываются) */
int    od_auth_init(void)          { return 1; }
BOOL   od_auth_logout(void)        { return TRUE; }
void   od_auth_set_ui(const OD_AUTH_UI* ui) { (void)ui; }
void   od_graph_list_free(OD_LIST* list) { (void)list; }
int    od_graph_list_count(OD_LIST* list) { (void)list; return 0; }
int    od_graph_list_next_page(OD_LIST* list) { (void)list; return 0; }
const OD_ITEM* od_graph_list_item(OD_LIST* list, int idx) { (void)list; (void)idx; return NULL; }
OD_LIST* od_graph_list(const WCHAR* gpath) { (void)gpath; return NULL; }
int    od_graph_get_file(const WCHAR* g, const WCHAR* l, int f, tProgressProcW p, int n) { (void)g;(void)l;(void)f;(void)p;(void)n; return FS_FILE_READERROR; }
int    od_graph_put_file(const WCHAR* l, const WCHAR* g, int f, tProgressProcW p, int n) { (void)g;(void)l;(void)f;(void)p;(void)n; return FS_FILE_WRITEERROR; }
int    od_graph_mkdir(const WCHAR* g) { (void)g; return FS_FILE_WRITEERROR; }
BOOL   od_graph_delete(const WCHAR* g) { (void)g; return FALSE; }
int    od_graph_renmov(const WCHAR* o, const WCHAR* n, BOOL m, BOOL w, tProgressProcW p, int nr) { (void)o;(void)n;(void)m;(void)w;(void)p;(void)nr; return FS_FILE_WRITEERROR; }

/* ------------------------------------------------------------------ */
/* Каркас тестов                                                       */
/* ------------------------------------------------------------------ */
static int g_pass = 0;
static int g_fail = 0;
static int g_known = 0;   /* known bugs: FAIL, но не портят код возврата */

static void w2a(const WCHAR* s, char* buf, int cap)
{
    if (!s) { snprintf(buf, (size_t)cap, "(null)"); return; }
    if (!od_wide_to_utf8(s, buf, cap))
        snprintf(buf, (size_t)cap, "(wide->utf8 failed)");
}

static int w_eq(const WCHAR* a, const WCHAR* b)
{
    if (a == b) return 1;
    if (!a || !b) return 0;
    return wcscmp(a, b) == 0;
}

#define TEST(name, cond)                                                   \
    do {                                                                   \
        if (cond) { g_pass++; printf("PASS %s\n", name); }                 \
        else       { g_fail++; printf("FAIL %s\n", name); }                \
    } while (0)

/* Сравнение wide-строк с печатью ожидаемого/фактического при провале. */
#define TEST_WSTR(name, actual, expected)                                  \
    do {                                                                   \
        const WCHAR* a_ = (actual);                                        \
        const WCHAR* e_ = (expected);                                      \
        if (w_eq(a_, e_)) { g_pass++; printf("PASS %s\n", name); }         \
        else {                                                             \
            char ea_[512], ee_[512];                                       \
            g_fail++;                                                      \
            w2a(a_, ea_, (int)sizeof(ea_));                                \
            w2a(e_, ee_, (int)sizeof(ee_));                                \
            printf("FAIL %s: expected=\"%s\" actual=\"%s\"\n",             \
                   name, ee_, ea_);                                        \
        }                                                                  \
    } while (0)

#define TEST_I64(name, actual, expected)                                   \
    do {                                                                   \
        long long a_ = (long long)(actual);                                \
        long long e_ = (long long)(expected);                              \
        if (a_ == e_) { g_pass++; printf("PASS %s\n", name); }             \
        else { g_fail++; printf("FAIL %s: expected=%lld actual=%lld\n",    \
                                name, e_, a_); }                           \
    } while (0)

/* Известный баг: остаётся FAIL с пометкой, но exit code не портит. */
#define TEST_KNOWN_BUG(name, cond)                                         \
    do {                                                                   \
        if (cond) { g_pass++; printf("PASS %s\n", name); }                 \
        else { g_known++;                                                  \
               printf("FAIL (KNOWN BUG) %s\n", name); }                    \
    } while (0)

#define FT64(ft) (((unsigned long long)(ft).dwHighDateTime << 32) |        \
                  (unsigned long long)(ft).dwLowDateTime)

static unsigned long long ft_of(int y, int mo, int d, int h, int mi, int s,
                                int ms)
{
    SYSTEMTIME st;
    FILETIME ft;
    ZeroMemory(&st, sizeof(st));
    st.wYear = (WORD)y; st.wMonth = (WORD)mo; st.wDay = (WORD)d;
    st.wHour = (WORD)h; st.wMinute = (WORD)mi; st.wSecond = (WORD)s;
    st.wMilliseconds = (WORD)ms;
    if (!SystemTimeToFileTime(&st, &ft))
        return 0xFFFFFFFFFFFFFFFFULL;
    return FT64(ft);
}

/* ------------------------------------------------------------------ */
/* od_tc_to_graph_path                                                  */
/* ------------------------------------------------------------------ */
static void test_tc_to_graph_path(void)
{
    WCHAR out[256];

    TEST("tc: root L\"\\\\\" -> L\"\"", od_tc_to_graph_path(L"\\", out, 256) && w_eq(out, L""));
    TEST("tc: L\"\\\\A\\\\B\" -> L\"A/B\"", od_tc_to_graph_path(L"\\A\\B", out, 256) && w_eq(out, L"A/B"));
    TEST("tc: L\"A\\\\B\\\\\" -> L\"A/B\" (no trailing /)", od_tc_to_graph_path(L"A\\B\\", out, 256) && w_eq(out, L"A/B"));
    TEST("tc: L\"\\\\..\\\\x\" -> FALSE", !od_tc_to_graph_path(L"\\..\\x", out, 256));
    TEST("tc: L\"\\\\a\\\\..\\\\b\" -> FALSE", !od_tc_to_graph_path(L"\\a\\..\\b", out, 256));
    TEST("tc: L\"\\\\..\" (last seg) -> FALSE", !od_tc_to_graph_path(L"\\..", out, 256));
    TEST("tc: L\"\\\\x\\\\..\" -> FALSE", !od_tc_to_graph_path(L"\\x\\..", out, 256));
    /* Фактическое поведение: одиночный сегмент "." НЕ отбрасывается
     * (это не path traversal: ".." — отбрасывается, "." — нет). */
    TEST_WSTR("tc: L\"\\\\.\\\\x\" -> L\"./x\" (факт: '.' сегмент сохраняется)",
              (od_tc_to_graph_path(L"\\.\\x", out, 256), out), L"./x");
    TEST("tc: NULL path -> FALSE", !od_tc_to_graph_path(NULL, out, 256));
    TEST("tc: empty L\"\" -> L\"\"", od_tc_to_graph_path(L"", out, 256) && w_eq(out, L""));
    TEST_WSTR("tc: кириллица L\"\\\\Папка\\\\Файл.txt\" -> L\"Папка/Файл.txt\"",
              (od_tc_to_graph_path(L"\\Папка\\Файл.txt", out, 256), out),
              L"Папка/Файл.txt");
    TEST("tc: NULL out -> FALSE", !od_tc_to_graph_path(L"\\A", NULL, 256));
    TEST("tc: cap<=0 -> FALSE", !od_tc_to_graph_path(L"\\A", out, 0));

    /* Малый буфер: FALSE и ни одного байта за границей cap.
     * out больше cap, хвост заполнен sentinel — проверяем, что не тронут. */
    {
        WCHAR big[16];
        int i, ok;
        for (i = 0; i < 16; i++) big[i] = 0xAAAA;
        ok = od_tc_to_graph_path(L"\\A\\B", big, 3);
        TEST("tc: cap=3, L\"\\\\A\\\\B\" -> FALSE (no overflow)", !ok);
        ok = 1;
        for (i = 3; i < 16; i++) if (big[i] != 0xAAAA) ok = 0;
        TEST("tc: cap=3 — данные за cap не тронуты", ok);
    }
}

/* ------------------------------------------------------------------ */
/* od_iso8601_to_filetime                                               */
/* ------------------------------------------------------------------ */
static void test_iso8601(void)
{
    FILETIME ft;
    const unsigned long long ANCHOR = 133486382450000000ULL; /* 2024-01-02T03:04:05Z */

    od_iso8601_to_filetime("2024-01-02T03:04:05Z", &ft);
    TEST_I64("iso: 2024-01-02T03:04:05Z (абсолютный якорь)", (long long)FT64(ft), (long long)ANCHOR);

    od_iso8601_to_filetime("2024-01-02T03:04:05.123Z", &ft);
    TEST_I64("iso: .123 мс", (long long)FT64(ft),
             (long long)(ANCHOR + 1230000ULL));

    od_iso8601_to_filetime("2024-01-02T03:04:05.5Z", &ft);
    TEST_I64("iso: .5 -> 500 мс", (long long)FT64(ft),
             (long long)(ANCHOR + 5000000ULL));

    od_iso8601_to_filetime("2024-01-02T03:04:05.123456Z", &ft); /* лишние цифры */
    TEST_I64("iso: .123456 -> 123 мс (обрезка точности)", (long long)FT64(ft),
             (long long)(ANCHOR + 1230000ULL));

    od_iso8601_to_filetime("2024-01-02T03:04:05+03:00", &ft);
    TEST_I64("iso: +03:00 -> UTC на 3 часа меньше",
             (long long)FT64(ft),
             (long long)ft_of(2024, 1, 2, 0, 4, 5, 0));

    od_iso8601_to_filetime("2024-01-02T03:04:05-05:00", &ft);
    TEST_I64("iso: -05:00 -> UTC на 5 часов больше",
             (long long)FT64(ft),
             (long long)ft_of(2024, 1, 2, 8, 4, 5, 0));

    od_iso8601_to_filetime("abc", &ft);
    TEST_I64("iso: мусор \"abc\" -> нули", (long long)FT64(ft), 0);

    od_iso8601_to_filetime(NULL, &ft);
    TEST_I64("iso: NULL -> нули (не крашится)", (long long)FT64(ft), 0);

    od_iso8601_to_filetime("2024-01-02T03:04:05Zjunk", &ft);
    TEST_I64("iso: хвостовой мусор после Z -> нули", (long long)FT64(ft), 0);

    od_iso8601_to_filetime("2024-13-02T03:04:05Z", &ft);
    TEST_I64("iso: месяц 13 -> нули", (long long)FT64(ft), 0);

    od_iso8601_to_filetime("2024-01-02T03:04:05", &ft); /* без суффикса */
    TEST_I64("iso: без суффикса трактуется как UTC",
             (long long)FT64(ft), (long long)ANCHOR);

    od_iso8601_to_filetime("2024-01-02T03:04:60Z", &ft); /* leap second */
    TEST_I64("iso: sec=60 (leap) -> нули (SystemTimeToFileTime fail)",
             (long long)FT64(ft), 0);

    od_iso8601_to_filetime(NULL, NULL);
    TEST("iso: ft==NULL -> не крашится", 1);
}

/* ------------------------------------------------------------------ */
/* od_url_encode_utf8                                                  */
/* ------------------------------------------------------------------ */
static void test_url_encode(void)
{
    WCHAR out[256];

    TEST("ue: \"a b\" -> a%20b", od_url_encode_utf8("a b", out, 256) && w_eq(out, L"a%20b"));
    TEST("ue: \"A-z_~.9\" unchanged", od_url_encode_utf8("A-z_~.9", out, 256) && w_eq(out, L"A-z_~.9"));
    TEST("ue: \"/\" -> %2F", od_url_encode_utf8("/", out, 256) && w_eq(out, L"%2F"));
    TEST("ue: кириллица \"Пап\" -> %D0%9F%D0%B0%D0%BF",
         od_url_encode_utf8("Пап", out, 256) && w_eq(out, L"%D0%9F%D0%B0%D0%BF"));
    TEST("ue: \"%\" -> %25", od_url_encode_utf8("%", out, 256) && w_eq(out, L"%25"));
    TEST("ue: NULL in -> FALSE", !od_url_encode_utf8(NULL, out, 256));
    TEST("ue: NULL out -> FALSE", !od_url_encode_utf8("a", NULL, 256));
    TEST("ue: cap<=0 -> FALSE", !od_url_encode_utf8("a", out, 0));
    TEST("ue: empty -> TRUE, \"\"", od_url_encode_utf8("", out, 256) && w_eq(out, L""));

    /* малый буфер + sentinel за границей cap */
    {
        WCHAR big[16];
        int i, ok;
        for (i = 0; i < 16; i++) big[i] = 0xBBBB;
        ok = od_url_encode_utf8("ab", big, 2);
        TEST("ue: cap=2, \"ab\" -> FALSE (no overflow)", !ok);
        ok = 1;
        for (i = 2; i < 16; i++) if (big[i] != 0xBBBB) ok = 0;
        TEST("ue: cap=2 — данные за cap не тронуты", ok);
    }
}

/* ------------------------------------------------------------------ */
/* od_graph_base / od_item_url                                          */
/* ------------------------------------------------------------------ */
static void test_item_url(void)
{
    WCHAR out[OD_URL_MAX];
    WCHAR base[OD_URL_MAX];
    WCHAR exp[OD_URL_MAX];

    od_config_load();
    od_graph_base(base, OD_URL_MAX);

    /* Корень: {base}/root/children */
    swprintf(exp, OD_URL_MAX, L"%ls/root/children", base);
    TEST_WSTR("url: (L\"\", L\"/children\") -> {base}/root/children",
              (od_item_url(L"", L"/children", out, OD_URL_MAX), out), exp);

    /* Путь с пробелом: сегмент percent-encoded */
    swprintf(exp, OD_URL_MAX, L"%ls/root:/Docs/a%%20b.txt:/content", base);
    TEST_WSTR("url: (L\"Docs/a b.txt\", L\"/content\")",
              (od_item_url(L"Docs/a b.txt", L"/content", out, OD_URL_MAX), out), exp);

    /* suffix NULL: {base}/root:/x:/ */
    swprintf(exp, OD_URL_MAX, L"%ls/root:/x:/", base);
    TEST_WSTR("url: (L\"x\", NULL) -> {base}/root:/x:/",
              (od_item_url(L"x", NULL, out, OD_URL_MAX), out), exp);

    /* многосегментный путь */
    swprintf(exp, OD_URL_MAX, L"%ls/root:/a/b/c:/", base);
    TEST_WSTR("url: (L\"a/b/c\", NULL)",
              (od_item_url(L"a/b/c", NULL, out, OD_URL_MAX), out), exp);

    /* gpath NULL ведёт себя как корень */
    swprintf(exp, OD_URL_MAX, L"%ls/root/children", base);
    TEST_WSTR("url: (NULL, L\"/children\") -> корень",
              (od_item_url(NULL, L"/children", out, OD_URL_MAX), out), exp);

    /* кириллический сегмент кодируется по UTF-8 */
    swprintf(exp, OD_URL_MAX, L"%ls/root:/%%D0%%9F%%D0%%B0%%D0%%BF%%D0%%BA%%D0%%B0:/", base);
    TEST_WSTR("url: кириллица \"Папка\" -> percent-encoded UTF-8",
              (od_item_url(L"Папка", NULL, out, OD_URL_MAX), out), exp);

    TEST("url: NULL out -> FALSE", !od_item_url(L"x", NULL, NULL, OD_URL_MAX));
    TEST("url: cap<=0 -> FALSE", !od_item_url(L"x", NULL, out, 0));
    TEST("url: малый cap=8 -> FALSE", !od_item_url(L"x", NULL, out, 8));

    /* od_graph_base: детерминизм и guard'ы */
    {
        WCHAR b2[OD_URL_MAX];
        od_graph_base(b2, OD_URL_MAX);
        TEST("base: два вызова дают одинаковое значение", w_eq(base, b2));
        TEST("base: начинается с https://graph.microsoft.com/v1.0/",
             wcsncmp(base, L"https://graph.microsoft.com/v1.0/", 33) == 0);
        if (g_cfg.drive_id[0] == 0)
            TEST_WSTR("base: drive_id пуст -> .../me/drive", base,
                      L"https://graph.microsoft.com/v1.0/me/drive");
        else {
            WCHAR expb[OD_URL_MAX];
            swprintf(expb, OD_URL_MAX, L"https://graph.microsoft.com/v1.0/drives/%ls",
                     g_cfg.drive_id);
            TEST_WSTR("base: drive_id задан -> .../drives/{id}", base, expb);
        }
        od_graph_base(out, 0);  /* guard: cap<=0 */
        TEST("base: cap=0 не крашится", 1);
        od_graph_base(out, 1);
        TEST("base: cap=1 -> пустая строка", out[0] == 0);
    }
}

/* ------------------------------------------------------------------ */
/* od_path_split                                                        */
/* ------------------------------------------------------------------ */
static void test_path_split(void)
{
    WCHAR parent[64], name[64];

    od_path_split(L"A/B/c.txt", parent, 64, name, 64);
    TEST_WSTR("ps: parent L\"A/B\"", parent, L"A/B");
    TEST_WSTR("ps: name L\"c.txt\"", name, L"c.txt");

    od_path_split(L"c.txt", parent, 64, name, 64);
    TEST_WSTR("ps: filename only -> parent L\"\"", parent, L"");
    TEST_WSTR("ps: filename only -> name L\"c.txt\"", name, L"c.txt");

    od_path_split(NULL, parent, 64, name, 64);
    TEST_WSTR("ps: NULL -> parent L\"\"", parent, L"");
    TEST_WSTR("ps: NULL -> name L\"\"", name, L"");

    od_path_split(L"A/", parent, 64, name, 64);
    TEST_WSTR("ps: L\"A/\" -> parent L\"A\"", parent, L"A");
    TEST_WSTR("ps: L\"A/\" -> name L\"\"", name, L"");

    od_path_split(L"/top/x", parent, 64, name, 64);
    TEST_WSTR("ps: L\"/top/x\" -> parent L\"/top\"", parent, L"/top");

    od_path_split(L"A/B/c.txt", parent, 2, name, 2);
    TEST_WSTR("ps: pcap=2 -> parent усечён до L\"A\"", parent, L"A");
    TEST_WSTR("ps: ncap=2 -> name усечён до L\"c\"", name, L"c");

    od_path_split(L"A/B/c.txt", NULL, 0, name, 64);
    TEST_WSTR("ps: parent=NULL не крашится, name цел", name, L"c.txt");
}

/* ------------------------------------------------------------------ */
/* Кодировки: od_utf8_to_wide / od_wide_to_utf8 / _alloc                 */
/* ------------------------------------------------------------------ */
static void test_convert(void)
{
    char a[256];
    WCHAR w[256];
    char* pa;
    WCHAR* pw;

    TEST_I64("conv: utf8->wide \"ab\" возвращает 2", od_utf8_to_wide("ab", w, 256), 2);
    TEST_WSTR("conv: utf8->wide кириллица", w, L"ab");

    TEST_I64("conv: wide->utf8 L\"Пап\" длина байт",
             od_wide_to_utf8(L"Пап", a, (int)sizeof(a)), 6);
    TEST("conv: utf8 roundtrip кириллица",
         od_utf8_to_wide("Папка и Файл", w, 256) > 0 &&
         wcscmp(w, L"Папка и Файл") == 0);
    TEST("conv: wide->utf8->wide roundtrip",
         od_wide_to_utf8(L"Тест «строки» 123", a, (int)sizeof(a)) > 0 &&
         od_utf8_to_wide(a, w, 256) > 0 &&
         wcscmp(w, L"Тест «строки» 123") == 0);

    TEST_I64("conv: utf8->wide NULL -> 0", od_utf8_to_wide(NULL, w, 256), 0);
    TEST_I64("conv: wide->utf8 NULL -> 0", od_wide_to_utf8(NULL, a, 256), 0);
    TEST_I64("conv: utf8->wide out NULL -> 0", od_utf8_to_wide("a", NULL, 256), 0);
    TEST_I64("conv: utf8->wide cap<=0 -> 0", od_utf8_to_wide("a", w, 0), 0);
    TEST_I64("conv: невалидный UTF-8 \"\\xFF\" -> 0",
             od_utf8_to_wide("\xFF", w, 256), 0);
    TEST_I64("conv: буфер впритык (\"ab\" cap=2) -> 0",
             od_utf8_to_wide("ab", w, 2), 0);
    TEST_I64("conv: буфер ровно (\"ab\" cap=3) -> 2",
             od_utf8_to_wide("ab", w, 3), 2);
    TEST_I64("conv: wide->utf8 малый cap -> 0",
             od_wide_to_utf8(L"abc", a, 2), 0);

    pw = od_utf8_to_wide_alloc("Привет");
    TEST("conv: alloc utf8->wide не NULL", pw != NULL);
    TEST_WSTR("conv: alloc utf8->wide значение", pw ? pw : L"", L"Привет");
    free(pw);

    pa = od_wide_to_utf8_alloc(L"Привет");
    TEST("conv: alloc wide->utf8 не NULL", pa != NULL);
    TEST("conv: alloc wide->utf8 roundtrip",
         pa != NULL && strcmp(pa, "Привет") == 0);
    free(pa);

    TEST("conv: alloc utf8->wide NULL -> NULL", od_utf8_to_wide_alloc(NULL) == NULL);
    TEST("conv: alloc wide->utf8 NULL -> NULL", od_wide_to_utf8_alloc(NULL) == NULL);
    pw = od_utf8_to_wide_alloc("");
    TEST("conv: alloc utf8->wide \"\" -> не NULL, пусто", pw != NULL && pw[0] == 0);
    free(pw);
}

/* ------------------------------------------------------------------ */
/* od_config_load                                                       */
/* ------------------------------------------------------------------ */
static void test_config(void)
{
    WCHAR tail[MAX_PATH];
    DWORD attrs;

    od_config_load();
    od_config_load();  /* идемпотентность */

    TEST("cfg: dir не пуст и содержит TCOneDrive",
         g_cfg.dir[0] != 0 && wcsstr(g_cfg.dir, L"TCOneDrive") != NULL);
    attrs = GetFileAttributesW(g_cfg.dir);
    TEST("cfg: каталог %APPDATA%\\TCOneDrive существует",
         attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY));

    swprintf(tail, MAX_PATH, L"%ls\\config.ini", g_cfg.dir);
    TEST_WSTR("cfg: ini_path == dir\\config.ini", g_cfg.ini_path, tail);
    swprintf(tail, MAX_PATH, L"%ls\\plugin.log", g_cfg.dir);
    TEST_WSTR("cfg: log_path == dir\\plugin.log", g_cfg.log_path, tail);
    swprintf(tail, MAX_PATH, L"%ls\\tokens.dat", g_cfg.dir);
    TEST_WSTR("cfg: token_path == dir\\tokens.dat", g_cfg.token_path, tail);

    TEST_I64("cfg: chunk_size ненулевой (>0)", (long long)g_cfg.chunk_size > 0, 1);
    TEST("cfg: log_level в диапазоне 0..3",
         g_cfg.log_level <= OD_LOG_DEBUG);
    /* Дефолты проверяем только если config.ini отсутствует (не создан нами). */
    if (GetFileAttributesW(g_cfg.ini_path) == INVALID_FILE_ATTRIBUTES) {
        TEST_WSTR("cfg: default Tenant = common (нет ini)", g_cfg.tenant, L"common");
        TEST_I64("cfg: default ChunkSize = 5242880 (нет ini)",
                 (long long)g_cfg.chunk_size, 5242880);
        TEST_WSTR("cfg: default ClientId пуст (нет ini)", g_cfg.client_id, L"");
    } else {
        TEST("cfg: config.ini присутствует — дефолты не проверяем", 1);
    }
}

/* ------------------------------------------------------------------ */
/* od_set_error / od_get_error: форматирование, FLS, потоки              */
/* ------------------------------------------------------------------ */
typedef struct {
    int  id;
    long mism;
} TH_ARG;

static DWORD WINAPI err_thread(LPVOID param)
{
    TH_ARG* a = (TH_ARG*)param;
    WCHAR exp[64];
    int i;
    for (i = 0; i < 50; i++) {
        od_set_error(L"поток %d шаг %d", a->id, i);
        swprintf(exp, 64, L"поток %d шаг %d", a->id, i);
        if (wcscmp(od_get_error(), exp) != 0)
            a->mism++;
    }
    return 0;
}

static DWORD WINAPI fresh_thread(LPVOID param)
{
    const WCHAR** out = (const WCHAR**)param;
    *out = od_get_error();     /* до od_set_error в ЭТОМ потоке */
    return 0;
}

static void test_errors(void)
{
    TH_ARG args[4];
    HANDLE th[4];
    const WCHAR* fresh = NULL;
    int i, total = 0;
    WCHAR big[5000];

    od_set_error(L"code=%d ok", 42);
    TEST_WSTR("err: форматирование %d", od_get_error(), L"code=42 ok");

    od_set_error(L"Значение: %ls!", L"тест");
    TEST_WSTR("err: форматирование %ls (кириллица)", od_get_error(), L"Значение: тест!");

    od_set_error(L"смешанный %d и %ls", 7, L"текст");
    TEST_WSTR("err: %d и %ls вместе", od_get_error(), L"смешанный 7 и текст");

    od_set_error(L"prev");
    od_set_error(NULL);   /* NULL fmt: игнор, старая ошибка сохраняется */
    TEST_WSTR("err: NULL fmt не затирает прошлую ошибку", od_get_error(), L"prev");

    for (i = 0; i < 4999; i++) big[i] = L'x';
    big[4999] = 0;
    od_set_error(L"%ls", big);
    TEST("err: очень длинный текст обрезан (<= 2047 wchar)",
         (int)lstrlenW(od_get_error()) <= 2047);
    od_set_error(L"short");
    TEST_WSTR("err: после длинного — короткий пишется целиком",
              od_get_error(), L"short");

    /* Свежий поток без ошибок видит "Unknown error" */
    th[0] = CreateThread(NULL, 0, fresh_thread, &fresh, 0, NULL);
    if (th[0]) {
        WaitForSingleObject(th[0], INFINITE);
        CloseHandle(th[0]);
    }
    TEST_WSTR("err: новый поток без ошибки -> L\"Unknown error\"",
              fresh ? fresh : L"", L"Unknown error");

    /* 4 потока с разными текстами: каждый видит свой */
    for (i = 0; i < 4; i++) {
        args[i].id = i + 1;
        args[i].mism = 0;
        th[i] = CreateThread(NULL, 0, err_thread, &args[i], 0, NULL);
    }
    for (i = 0; i < 4; i++) {
        if (th[i]) { WaitForSingleObject(th[i], INFINITE); CloseHandle(th[i]); }
        total += (int)args[i].mism;
    }
    TEST_I64("err: 4 потока параллельно, каждый видит свой текст (0 расхождений)",
             total, 0);

    /* od_set_error_http — чистая функция (cJSON, без сети) */
    od_set_error_http(404,
        "{\"error\":{\"code\":\"itemNotFound\","
        "\"message\":\"The resource could not be found.\"}}");
    TEST_WSTR("err_http: JSON error -> L\"HTTP 404: ... (itemNotFound)\"",
              od_get_error(),
              L"HTTP 404: The resource could not be found. (itemNotFound)");

    od_set_error_http(500, "plain text body");
    TEST_WSTR("err_http: не-JSON -> L\"HTTP 500: plain text body\"",
              od_get_error(), L"HTTP 500: plain text body");

    od_set_error_http(502, NULL);
    TEST_WSTR("err_http: NULL body -> L\"HTTP 502: \"",
              od_get_error(), L"HTTP 502: ");
}

/* ------------------------------------------------------------------ */
/* setup.c: od_valid_guid / od_trim_w / od_is_hex_w / od_dup_w           */
/* ------------------------------------------------------------------ */
static void test_setup_helpers(void)
{
    WCHAR buf[128];
    WCHAR* d;
    int i, ok;

    /* --- od_valid_guid --- */
    TEST("guid: валидный нижний регистр", od_valid_guid(L"04b07795-8ddb-461a-bbee-02f9e1bf7b46"));
    TEST("guid: валидный верхний регистр", od_valid_guid(L"04B07795-8DDB-461A-BBEE-02F9E1BF7B46"));
    TEST("guid: пробелы/табы по краям допустимы",
         od_valid_guid(L" \t 04b07795-8ddb-461a-bbee-02f9e1bf7b46 \t"));
    TEST("guid: короткий (35) -> FALSE", !od_valid_guid(L"04b07795-8ddb-461a-bbee-02f9e1bf7b4"));
    TEST("guid: не-hex символ 'g' -> FALSE", !od_valid_guid(L"04b07795-8ddb-461a-bgee-02f9e1bf7b46"));
    TEST("guid: 36 hex без дефисов -> FALSE",
         !od_valid_guid(L"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"));
    TEST("guid: лишний '-' в конце -> FALSE",
         !od_valid_guid(L"04b07795-8ddb-461a-bbee-02f9e1bf7b46-"));
    TEST("guid: хвостовой мусор 'x' -> FALSE",
         !od_valid_guid(L"04b07795-8ddb-461a-bbee-02f9e1bf7b46x"));
    TEST("guid: пустая строка -> FALSE", !od_valid_guid(L""));
    TEST("guid: NULL -> FALSE (не крашится)", !od_valid_guid(NULL));
    TEST("guid: дефис не на позиции 8 -> FALSE",
         !od_valid_guid(L"04b0779-58ddb-461a-bbee-02f9e1bf7b46"));
    TEST("guid: только пробелы -> FALSE", !od_valid_guid(L"   "));

    /* --- od_trim_w (на месте) --- */
    lstrcpynW(buf, L"  ab \t", 128); od_trim_w(buf);
    TEST_WSTR("trim: \"  ab \\t\" -> \"ab\"", buf, L"ab");
    lstrcpynW(buf, L"   ", 128); od_trim_w(buf);
    TEST_WSTR("trim: только пробелы -> \"\"", buf, L"");
    lstrcpynW(buf, L"", 128); od_trim_w(buf);
    TEST_WSTR("trim: пустая строка -> \"\"", buf, L"");
    TEST("trim: NULL -> NULL", od_trim_w(NULL) == NULL);
    lstrcpynW(buf, L" a  b ", 128); od_trim_w(buf);
    TEST_WSTR("trim: внутренние пробелы сохраняются -> \"a  b\"", buf, L"a  b");
    lstrcpynW(buf, L" \t x \t ", 128); od_trim_w(buf);
    TEST_WSTR("trim: \" \\t x \\t \" -> \"x\"", buf, L"x");
    lstrcpynW(buf, L"abc", 128); od_trim_w(buf);
    TEST_WSTR("trim: без пробелов не меняется", buf, L"abc");
    lstrcpynW(buf, L"\t\t", 128); od_trim_w(buf);
    TEST_WSTR("trim: только табы -> \"\"", buf, L"");

    /* --- od_is_hex_w --- */
    ok = 1;
    for (i = 0; "0123456789abcdefABCDEF"[i]; i++)
        if (!od_is_hex_w((WCHAR)"0123456789abcdefABCDEF"[i])) ok = 0;
    TEST("hex: 0-9 a-f A-F -> TRUE", ok);
    ok = 1;
    for (i = 0; "gG-Z.~ /"[i]; i++)
        if (od_is_hex_w((WCHAR)"gG-Z.~ /"[i])) ok = 0;
    TEST("hex: g G - Z . ~ пробел -> FALSE", ok);
    TEST("hex: L'\\0' -> FALSE", !od_is_hex_w(0));

    /* --- od_dup_w --- */
    TEST("dup: NULL -> NULL", od_dup_w(NULL) == NULL);
    d = od_dup_w(L"");
    TEST("dup: пустая -> не NULL, L\"\"", d != NULL && d[0] == 0);
    free(d);
    d = od_dup_w(L"Привет, мир!");
    TEST_WSTR("dup: кириллица roundtrip", d ? d : L"", L"Привет, мир!");
    free(d);
    {
        WCHAR longs[1000];
        for (i = 0; i < 999; i++) longs[i] = L'z';
        longs[999] = 0;
        d = od_dup_w(longs);
        TEST("dup: 999 символов roundtrip", d != NULL && wcscmp(d, longs) == 0);
        free(d);
    }
}

/* ------------------------------------------------------------------ */
/* known-bug слоты: заполняются только при реально найденном дефекте    */
/* (сейчас — фиксация фактического поведения, дефектов не выявлено).    */
/* ------------------------------------------------------------------ */
static void test_known_bugs(void)
{
    /* Резерв: здесь остаётся TEST_KNOWN_BUG(...) для багов src/.
     * Поведение L"\\.\\x" -> L"./x" (сегмент '.' не отбрасывается)
     * зафиксировано выше как допустимое (не path traversal). */
    TEST_KNOWN_BUG("known-bug: резерв (не используется)", 1);
}

/* ------------------------------------------------------------------ */
static void test_wizard_instruction_text(void);
static void test_config_save_value(void)
{
    WCHAR buf[MAX_PATH];
    TEST("od_config_save_value NULL key -> 0", od_config_save_value(NULL, L"x") == 0);
    TEST("od_config_save_value MirrorDir ok", od_config_save_value(L"MirrorDir", L"C:\\mirror") == 1);
    TEST("g_cfg.mirror_dir updated in memory", wcscmp(g_cfg.mirror_dir, L"C:\\mirror") == 0);
    GetPrivateProfileStringW(L"onedrive", L"MirrorDir", L"", buf, MAX_PATH, g_cfg.ini_path);
    TEST("MirrorDir persisted to config.ini", wcscmp(buf, L"C:\\mirror") == 0);
    TEST("od_config_save_value empty clears", od_config_save_value(L"MirrorDir", L"") == 1 && g_cfg.mirror_dir[0] == 0);
}

static void test_mirror_move(void)
{
    WCHAR old[MAX_PATH], nw[MAX_PATH], sub[MAX_PATH], f[MAX_PATH], f2[MAX_PATH], docs[MAX_PATH];
    HANDLE h; DWORD w;
    swprintf(old, MAX_PATH, L"%ls\\m_old", (WCHAR*)_wgetenv(L"TEMP"));
    swprintf(nw, MAX_PATH, L"%ls\\m_new", (WCHAR*)_wgetenv(L"TEMP"));
    swprintf(sub, MAX_PATH, L"%ls\\Docs", old);
    CreateDirectoryW(old, NULL); CreateDirectoryW(sub, NULL);
    swprintf(f, MAX_PATH, L"%ls\\a.txt", sub);
    h = CreateFileW(f, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL); WriteFile(h, "abc", 3, &w, NULL); CloseHandle(h);
    TEST("mirror move: returns 1", od_mirror_move(old, nw) == 1);
    swprintf(f2, MAX_PATH, L"%ls\\Docs\\a.txt", nw);
    TEST("mirror move: file moved with subfolders", GetFileAttributesW(f2) != INVALID_FILE_ATTRIBUTES);
    TEST("mirror move: source removed", GetFileAttributesW(f) == INVALID_FILE_ATTRIBUTES);
    DeleteFileW(f2);
    swprintf(docs, MAX_PATH, L"%ls\\Docs", nw); RemoveDirectoryW(docs); RemoveDirectoryW(nw); RemoveDirectoryW(sub); RemoveDirectoryW(old);
    TEST("mirror move: same dir -> no-op ok", od_mirror_move(nw, nw) == 1);
    TEST("mirror move: empty old -> ok", od_mirror_move(L"", nw) == 1);
}

/* ---------- Зеркало (od_mirror_copy из main.c) ---------- */
static void mkfile_w(const WCHAR* path, const char* data)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD w; WriteFile(h, data, (DWORD)strlen(data), &w, NULL); CloseHandle(h);
}
static BOOL same_content(const WCHAR* path, const char* data, DWORD len)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    char* buf = (char*)malloc(len + 1); DWORD got = 0; BOOL ok = FALSE;
    if (h == INVALID_HANDLE_VALUE) { free(buf); return FALSE; }
    ok = ReadFile(h, buf, len + 1, &got, NULL) && got == len && memcmp(buf, data, len) == 0;
    CloseHandle(h);
    free(buf);
    return ok;
}
static void rmrf_w(const WCHAR* dir)
{
    WCHAR spec[MAX_PATH], p[MAX_PATH]; WIN32_FIND_DATAW fd; HANDLE h;
    swprintf(spec, MAX_PATH, L"%ls\\*", dir);
    h = FindFirstFileW(spec, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) {
                swprintf(p, MAX_PATH, L"%ls\\%ls", dir, fd.cFileName);
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    WCHAR tgt[MAX_PATH];
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) RemoveDirectoryW(p);
                    else rmrf_w(p);
                    (void)tgt;
                } else DeleteFileW(p);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir);
}
static void test_mirror_copy(void)
{
    WCHAR tmp[MAX_PATH], root[MAX_PATH], src[MAX_PATH], dst[MAX_PATH], sub[MAX_PATH];
    char* big = (char*)malloc(600000); DWORD w; HANDLE h; size_t i;
    for (i = 0; i < 600000; i++) big[i] = (char)('a' + (i * 31) % 26);
    swprintf(tmp, MAX_PATH, L"%ls\\odmirror", (WCHAR*)_wgetenv(L"TEMP"));
    rmrf_w(tmp);
    swprintf(src, MAX_PATH, L"%ls\\src.bin", tmp); CreateDirectoryW(tmp, NULL);
    h = CreateFileW(src, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    WriteFile(h, big, 600000, &w, NULL); CloseHandle(h);
    swprintf(root, MAX_PATH, L"%ls\\root", tmp);

    /* 1) корень ещё НЕ существует: зеркало обязано его создать (типичный сценарий нового MirrorDir).
     * od_config_load() уже выполнен (лениво, первым od_log) — теперь g_cfg.mirror_dir наш. */
    od_config_load();
    lstrcpynW(g_cfg.mirror_dir, root, MAX_PATH);
    od_mirror_copy(L"Docs/a.bin", src);

    swprintf(dst, MAX_PATH, L"%ls\\Docs\\a.bin", root);
    TEST("mirror: non-existing root is created, nested file mirrored", same_content(dst, big, 600000));


    /* 2) перезапись существующего файла в зеркале */
    mkfile_w(dst, "OLD-SHORT");
    od_mirror_copy(L"Docs/a.bin", src);
    TEST("mirror: existing file overwritten with full content", same_content(dst, big, 600000));

    /* 3) корень существует, файл в корне без подкаталогов */
    od_mirror_copy(L"top.bin", src);
    swprintf(dst, MAX_PATH, L"%ls\\top.bin", root);
    TEST("mirror: file in mirror root", same_content(dst, big, 600000));

    /* 4) время изменения сохраняется */
    {
        FILETIME s1, s2, a, c; HANDLE hs = CreateFileW(src, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        HANDLE hd = CreateFileW(dst, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        GetFileTime(hs, &c, &a, &s1); GetFileTime(hd, &c, &a, &s2); CloseHandle(hs); CloseHandle(hd);
        TEST("mirror: modification time preserved", s1.dwLowDateTime == s2.dwLowDateTime && s1.dwHighDateTime == s2.dwHighDateTime);
    }

    /* 5) каталог-цель подменён junction/symlink на внешний каталог: запись должна быть ОТКЛОНЕНА */
    {
        WCHAR outside[MAX_PATH], link[MAX_PATH], victim[MAX_PATH];
        swprintf(outside, MAX_PATH, L"%ls\\outside", tmp); CreateDirectoryW(outside, NULL);
        swprintf(link, MAX_PATH, L"%ls\\Evil", root);
        CreateDirectoryW(link, NULL); RemoveDirectoryW(link);
        if (CreateSymbolicLinkW(link, outside, SYMBOLIC_LINK_FLAG_DIRECTORY)) {
            od_mirror_copy(L"Evil/x.bin", src);
            swprintf(victim, MAX_PATH, L"%ls\\x.bin", outside);
            TEST("mirror: write through symlinked directory is rejected", GetFileAttributesW(victim) == INVALID_FILE_ATTRIBUTES);
            RemoveDirectoryW(link);
        } else TEST("mirror: symlink creation unavailable (skipped)", 1);
        RemoveDirectoryW(outside);
    }
    /* 6) пустой MirrorDir -> no-op без ошибок */
    g_cfg.mirror_dir[0] = 0;
    od_mirror_copy(L"Docs/a.bin", src);
    TEST("mirror: empty MirrorDir is a no-op", 1);
    (void)sub;
    rmrf_w(tmp);
    free(big);
}

int main(void)
{
    test_mirror_copy();
    test_mirror_move();
    test_config_save_value();
    test_wizard_instruction_text();
    printf("== tc-onedrive unit tests (pure logic) ==\n");

    test_tc_to_graph_path();
    test_iso8601();
    test_url_encode();
    test_config();        /* до item_url: нужен od_config_load */
    test_item_url();
    test_path_split();
    test_convert();
    test_errors();
    test_setup_helpers();
    test_known_bugs();

    printf("RESULT: %d passed, %d failed\n", g_pass, g_fail);
    if (g_known > 0)
        printf("KNOWN BUGS (не считаются провалом): %d\n", g_known);
    return g_fail;
}

/* Regression (rc5-rc10 TC crash): the wizard instruction text must be a static
 * literal that comfortably fits any reasonable buffer; no runtime concatenation. */
static void test_wizard_instruction_text(void)
{
    extern const WCHAR* const g_instr_text;   /* from setup.c (included above) */
    size_t n = wcslen(g_instr_text);
    TEST("wizard instruction text is non-empty", n > 0);
    /* Текст статический (не собирается в стековый буфер) — проверяем только разумный
     * предел для контрола и отсутствие пустых/битых шагов; запрет склейки — в lint run_all.sh. */
    TEST("wizard instruction text < 4096 WCHAR (static, sanity)", n < 4096);
    TEST("wizard instruction text fits the 536x240 control budget (< 1400 chars)", n < 1400);
    TEST("wizard instruction text has 5 numbered steps", wcsstr(g_instr_text, L"1.") && wcsstr(g_instr_text, L"2.") && wcsstr(g_instr_text, L"3.") && wcsstr(g_instr_text, L"4.") && wcsstr(g_instr_text, L"5."));
}
