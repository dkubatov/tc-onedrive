/*
 * main.c — WFX-интерфейс Total Commander для OneDrive (Microsoft Graph).
 *
 * Все 28 экспортов из src/onedrive.def. Unicode-варианты содержат логику,
 * ANSI-варианты — тонкие обёртки через конвертацию CP_ACP.
 *
 * Правила SDK (AGENTS.md):
 *  - состояние поиска только в search-handle (параллельные FNC-циклы);
 *  - FsGetDefRootName вызывается до FsInit — глобали не трогает;
 *  - функций, отсутствующих в onedrive.def, здесь нет (без пустых заглушек);
 *  - экспорт только через onedrive.def (--kill-at), без __declspec(dllexport).
 */

#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include "od.h"          /* включает fsplugin.h и весь контракт graph/auth/util */

/* ------------------------------------------------------------------ */
/* Функции, отсутствующие в inc/fsplugin.h — прототипы по тексту задачи */
/* ------------------------------------------------------------------ */
void __stdcall FsGetDefRootNameW(WCHAR* DefRootName, int maxlen);
int  __stdcall FsLastError(char* Error, int maxlen);
int  __stdcall FsLastErrorW(WCHAR* Error, int maxlen);
int  __stdcall FsExecuteFile(HWND MainWin, char* RemoteName, char* Verb);
int  __stdcall FsExecuteFileW(HWND MainWin, WCHAR* RemoteName, WCHAR* Verb);

/* Виртуальные элементы корня: настройки и выход (двойной клик -> FsExecuteFile). */
#define OD_VIRT_COUNT 2
static const WCHAR* const g_virt[OD_VIRT_COUNT] = { L"OneDrive settings", L"Sign out" };
static BOOL od_is_virt(const WCHAR* gpath)
{
    int i;
    for (i = 0; i < OD_VIRT_COUNT; i++)
        if (wcscmp(gpath, g_virt[i]) == 0)
            return TRUE;
    return FALSE;
}
static void fill_virt(int i, WIN32_FIND_DATAW* fd)
{
    ZeroMemory(fd, sizeof(*fd));
    fd->dwFileAttributes = FILE_ATTRIBUTE_ARCHIVE;
    lstrcpynW(fd->cFileName, g_virt[i], MAX_PATH);
}

/* src/setup.c — мастер подключения */
const OD_AUTH_UI* od_setup_ui(void);
int  od_setup_run(HWND parent);

/* ------------------------------------------------------------------ */
/* Глобали (объявлены в od.h) + ANSI-колбэки (static)                  */
/* ------------------------------------------------------------------ */
int            g_plugin_nr  = -1;
tProgressProcW g_progress_w = NULL;
tLogProcW      g_log_w      = NULL;
tRequestProcW  g_request_w  = NULL;
BOOL           g_unicode    = FALSE;

static tProgressProc g_progress_a = NULL;
static tLogProc      g_log_a      = NULL;
static tRequestProc  g_request_a  = NULL;

/* Однократная инициализация глобалей (указатели пишутся один раз в
 * FsInit/FsInitW; BSS и так нулевой, но явная INIT_ONCE-гарда по заданию). */
static INIT_ONCE g_globals_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK od_globals_init(INIT_ONCE* once, void* param, void** ctx)
{
    (void)once; (void)param; (void)ctx;
    g_plugin_nr  = -1;
    g_progress_w = NULL;
    g_log_w      = NULL;
    g_request_w  = NULL;
    g_progress_a = NULL;
    g_log_a      = NULL;
    g_request_a  = NULL;
    g_unicode    = FALSE;
    return TRUE;
}

static void od_globals_ensure(void)
{
    InitOnceExecuteOnce(&g_globals_once, od_globals_init, NULL, NULL);
}

/* ------------------------------------------------------------------ */
/* od_tc_log — лог в окно TC (LogProc). Безопасен при NULL-колбэках.   */
/* ------------------------------------------------------------------ */
void od_tc_log(int msg_type, const WCHAR* msg)
{
    char buf[1024];
    int  n;

    if (msg == NULL)
        return;

    if (g_unicode && g_log_w != NULL) {
        g_log_w(g_plugin_nr, msg_type, (WCHAR*)msg);
        return;
    }
    if (g_log_a != NULL) {
        n = WideCharToMultiByte(CP_ACP, 0, msg, -1, buf, (int)sizeof(buf),
                                NULL, NULL);
        if (n > 0)
            g_log_a(g_plugin_nr, msg_type, buf);
        /* при неудаче конвертации молча пропускаем: лог не критичен */
    }
}

/* ------------------------------------------------------------------ */
/* Внутренние хелперы                                                  */
/* ------------------------------------------------------------------ */
#define OD_PATHBUF 2048   /* пути TC до 1023 WCHAR + запас */

/* CP_ACP -> UTF-16. TRUE при успехе (out всегда NUL-терминирован). */
static BOOL ansi_to_wide(const char* in, WCHAR* out, int cap)
{
    int n;
    if (in == NULL || out == NULL || cap <= 0)
        return FALSE;
    n = MultiByteToWideChar(CP_ACP, 0, in, -1, out, cap);
    if (n <= 0) {
        out[0] = L'\0';
        return FALSE;
    }
    out[cap - 1] = L'\0';
    return TRUE;
}

/* UTF-16 -> CP_ACP. При неудаче out = "". */
static void wide_to_ansi(const WCHAR* in, char* out, int cap)
{
    int n;
    if (out == NULL || cap <= 0)
        return;
    if (in == NULL) {
        out[0] = '\0';
        return;
    }
    n = WideCharToMultiByte(CP_ACP, 0, in, -1, out, cap, NULL, NULL);
    if (n <= 0)
        out[0] = '\0';
    else
        out[cap - 1] = '\0';
}

/* Поиск подстроки без учёта регистра в копии строки (для разбора
 * od_get_error(): "HTTP 404: Folder not found (itemNotFound)"). */
static BOOL od_wcs_contains(const WCHAR* hay, const WCHAR* needle)
{
    WCHAR tmp[512];

    if (hay == NULL || needle == NULL)
        return FALSE;
    lstrcpynW(tmp, hay, 512);            /* всегда NUL-терминирует */
    CharLowerBuffW(tmp, (DWORD)lstrlenW(tmp));
    return wcsstr(tmp, needle) != NULL;
}

/* Видимое окно с причиной отказа (TC может молча проглотить ошибку листинга). */
static void od_show_error_box(const WCHAR* fmt, ...)
{
    WCHAR msg[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(msg, 1024, fmt, ap);
    va_end(ap);
    msg[1023] = 0;
    MessageBoxW(NULL, msg, L"OneDrive - Total Commander",
                MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
}

#define OD_MIRROR_PATH_CAP  (MAX_PATH + 512)
#define OD_MIRROR_COPY_SIZE (64u * 1024u)

/* GetFinalPathNameByHandleW returns a normalized \\?\ path.  Comparing those
 * names at a component boundary catches an unexpected resolution outside the
 * root; rejecting every reparse component below makes that boundary stable. */
static BOOL od_mirror_path_is_under(const WCHAR* root, const WCHAR* path)
{
    size_t n;

    if (root == NULL || path == NULL)
        return FALSE;
    n = wcslen(root);
    if (n == 0 || _wcsnicmp(root, path, n) != 0)
        return FALSE;
    if (root[n - 1] == L'\\')
        return TRUE;
    return path[n] == L'\0' || path[n] == L'\\';
}

static BOOL od_mirror_final_path(HANDLE h, WCHAR* out, DWORD cap)
{
    DWORD n = GetFinalPathNameByHandleW(h, out, cap,
                                        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    return n != 0 && n < cap;
}

static BOOL od_mirror_is_volume_root(const WCHAR* path, size_t len)
{
    if (len == 3 && path[1] == L':' && path[2] == L'\\')
        return TRUE;
    if (len == 7 && path[0] == L'\\' && path[1] == L'\\' &&
        (path[2] == L'?' || path[2] == L'.') && path[3] == L'\\' &&
        path[5] == L':' && path[6] == L'\\')
        return TRUE;
    return len > 12 && _wcsnicmp(path, L"\\\\?\\Volume{", 11) == 0 &&
           path[len - 2] == L'}' && path[len - 1] == L'\\';
}

/* Open the named directory itself, never its reparse target.  Omitting write
 * and delete sharing keeps an accepted component from becoming a reparse point
 * or being replaced while a descendant is opened. */
static HANDLE od_mirror_open_dir(const WCHAR* path, const WCHAR* canonical_root)
{
    BY_HANDLE_FILE_INFORMATION info;
    WCHAR final_path[OD_MIRROR_PATH_CAP];
    HANDLE h;
    DWORD err;

    h = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ, NULL,
                    OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                    NULL);
    if (h == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
            od_log(OD_LOG_ERROR, L"mirror: cannot open directory %lu: %ls",
                   (unsigned long)err, path);
            return INVALID_HANDLE_VALUE;
        }
        if (!CreateDirectoryW(path, NULL)) {
            err = GetLastError();
            if (err != ERROR_ALREADY_EXISTS && err != ERROR_FILE_EXISTS) {
                od_log(OD_LOG_ERROR, L"mirror: cannot create directory %lu: %ls",
                       (unsigned long)err, path);
                return INVALID_HANDLE_VALUE;
            }
        }
        /* Reopen even a directory just created by us: another process may have
         * won the create or replaced it before this handle was acquired. */
        h = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ, NULL,
                        OPEN_EXISTING,
                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                        NULL);
        if (h == INVALID_HANDLE_VALUE) {
            err = GetLastError();
            od_log(OD_LOG_ERROR, L"mirror: cannot verify directory %lu: %ls",
                   (unsigned long)err, path);
            return INVALID_HANDLE_VALUE;
        }
    }

    if (!GetFileInformationByHandle(h, &info)) {
        err = GetLastError();
        od_log(OD_LOG_ERROR, L"mirror: cannot inspect directory %lu: %ls",
               (unsigned long)err, path);
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        od_log(OD_LOG_ERROR, L"mirror: unsafe directory component rejected: %ls", path);
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    if (!od_mirror_final_path(h, final_path, OD_MIRROR_PATH_CAP) ||
        !od_mirror_path_is_under(canonical_root, final_path)) {
        od_log(OD_LOG_ERROR, L"mirror: directory escaped configured root: %ls", path);
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

static BOOL od_mirror_same_file(const BY_HANDLE_FILE_INFORMATION* a,
                                const BY_HANDLE_FILE_INFORMATION* b)
{
    return a->dwVolumeSerialNumber == b->dwVolumeSerialNumber &&
           a->nFileIndexHigh == b->nFileIndexHigh &&
           a->nFileIndexLow == b->nFileIndexLow;
}

/* Copy through an already validated destination handle.  CREATE_NEW closes the
 * final-component race: if an attacker plants a link first, creation fails; an
 * existing object is opened with OPEN_REPARSE_POINT and inspected before it is
 * truncated. */
static BOOL od_mirror_copy_file(const WCHAR* local_path, const WCHAR* dst,
                                const WCHAR* canonical_root)
{
    BY_HANDLE_FILE_INFORMATION src_info, dst_info;
    FILETIME creation_time, access_time, write_time;
    HANDLE src = INVALID_HANDLE_VALUE;
    HANDLE out = INVALID_HANDLE_VALUE;
    WCHAR final_path[OD_MIRROR_PATH_CAP];
    BYTE* buf = NULL;
    LARGE_INTEGER zero;
    DWORD got, put, off, err;
    BOOL have_times = FALSE;
    BOOL ok = FALSE;

    src = CreateFileW(local_path, GENERIC_READ | FILE_READ_ATTRIBUTES,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (src == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        od_log(OD_LOG_ERROR, L"mirror: cannot open source %lu: %ls",
               (unsigned long)err, local_path);
        goto done;
    }
    if (!GetFileInformationByHandle(src, &src_info)) {
        err = GetLastError();
        od_log(OD_LOG_ERROR, L"mirror: cannot inspect source %lu: %ls",
               (unsigned long)err, local_path);
        goto done;
    }
    have_times = GetFileTime(src, &creation_time, &access_time, &write_time);

    buf = (BYTE*)malloc(OD_MIRROR_COPY_SIZE);
    if (buf == NULL) {
        od_log(OD_LOG_ERROR, L"mirror: out of memory copying %ls", dst);
        goto done;
    }

    out = CreateFileW(dst, GENERIC_WRITE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                      FILE_SHARE_READ, NULL, OPEN_EXISTING,
                      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (out == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND) {
            od_log(OD_LOG_ERROR, L"mirror: cannot open destination %lu: %ls",
                   (unsigned long)err, dst);
            goto done;
        }
        out = CreateFileW(dst,
                          GENERIC_WRITE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                          FILE_SHARE_READ, NULL, CREATE_NEW,
                          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
                          NULL);
        if (out == INVALID_HANDLE_VALUE) {
            err = GetLastError();
            od_log(OD_LOG_ERROR, L"mirror: cannot create destination %lu: %ls",
                   (unsigned long)err, dst);
            goto done;
        }
    }

    if (!GetFileInformationByHandle(out, &dst_info)) {
        err = GetLastError();
        od_log(OD_LOG_ERROR, L"mirror: cannot inspect destination %lu: %ls",
               (unsigned long)err, dst);
        goto done;
    }
    if ((dst_info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY |
                                      FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        od_log(OD_LOG_ERROR, L"mirror: unsafe destination rejected: %ls", dst);
        goto done;
    }
    if (dst_info.nNumberOfLinks > 1) {
        od_log(OD_LOG_ERROR, L"mirror: hard-linked destination rejected: %ls", dst);
        goto done;
    }
    if (!od_mirror_final_path(out, final_path, OD_MIRROR_PATH_CAP) ||
        !od_mirror_path_is_under(canonical_root, final_path)) {
        od_log(OD_LOG_ERROR, L"mirror: destination escaped configured root: %ls", dst);
        goto done;
    }
    if (od_mirror_same_file(&src_info, &dst_info)) {
        od_log(OD_LOG_ERROR, L"mirror: source and destination are the same file: %ls", dst);
        goto done;
    }

    zero.QuadPart = 0;
    if (!SetFilePointerEx(out, zero, NULL, FILE_BEGIN) || !SetEndOfFile(out)) {
        err = GetLastError();
        od_log(OD_LOG_ERROR, L"mirror: cannot truncate destination %lu: %ls",
               (unsigned long)err, dst);
        goto done;
    }

    for (;;) {
        if (!ReadFile(src, buf, OD_MIRROR_COPY_SIZE, &got, NULL)) {
            err = GetLastError();
            od_log(OD_LOG_ERROR, L"mirror: source read failed %lu: %ls",
                   (unsigned long)err, local_path);
            goto done;
        }
        if (got == 0)
            break;
        off = 0;
        while (off < got) {
            if (!WriteFile(out, buf + off, got - off, &put, NULL) || put == 0) {
                err = GetLastError();
                od_log(OD_LOG_ERROR, L"mirror: destination write failed %lu: %ls",
                       (unsigned long)err, dst);
                goto done;
            }
            off += put;
        }
    }
    if (have_times && !SetFileTime(out, &creation_time, &access_time, &write_time)) {
        err = GetLastError();
        od_log(OD_LOG_ERROR, L"mirror: cannot preserve file times %lu: %ls",
               (unsigned long)err, dst);
        goto done;
    }
    ok = TRUE;

done:
    if (out != INVALID_HANDLE_VALUE)
        CloseHandle(out);
    if (src != INVALID_HANDLE_VALUE)
        CloseHandle(src);
    free(buf);
    return ok;
}

/* Создать каталог со всеми недостающими родителями (по компонентам; UNC-префиксы
 * \\server\share и \\?\ пропускаются). 1 = каталог существует. */
static BOOL od_mkpath(const WCHAR* path)
{
    WCHAR part[OD_MIRROR_PATH_CAP];
    size_t i, n = wcslen(path);
    if (n == 0 || n >= OD_MIRROR_PATH_CAP)
        return FALSE;
    for (i = 0; i < n; i++) {
        WCHAR c = path[i];
        if (c != L'\\')
            continue;
        /* не режем UNC-префикс и корень диска */
        if (i == 0) continue;
        memcpy(part, path, i * sizeof(WCHAR));
        part[i] = 0;
        if (i <= 2 && part[1] == L':') continue;                /* C: */
        if (i >= 2 && part[0] == L'\\' && part[1] == L'\\') {
            /* \\server\share : создаём только начиная с share (3-й компонент) */
            size_t bs = 0, k;
            for (k = 2; k < i; k++) if (part[k] == L'\\') bs++;
            if (bs < 1) continue;
        }
        if (!CreateDirectoryW(part, NULL)) {
            DWORD e = GetLastError();
            if (e != ERROR_ALREADY_EXISTS && e != ERROR_FILE_EXISTS)
                return FALSE;
        }
    }
    if (!CreateDirectoryW(path, NULL)) {
        DWORD e = GetLastError();
        if (e != ERROR_ALREADY_EXISTS && e != ERROR_FILE_EXISTS)
            return FALSE;
    }
    return TRUE;
}

/* Зеркало: копировать скачанный файл в MirrorDir с относительным путём gpath
 * (создавая подкаталоги). Ошибки только в лог — операция скачивания уже удалась. */
static void od_mirror_copy(const WCHAR* gpath, const WCHAR* local_path)
{
    BY_HANDLE_FILE_INFORMATION root_info;
    WCHAR configured_root[MAX_PATH];
    WCHAR root[OD_MIRROR_PATH_CAP];
    WCHAR canonical_root[OD_MIRROR_PATH_CAP];
    WCHAR dst[OD_MIRROR_PATH_CAP];
    HANDLE* held_dirs = NULL;
    HANDLE h;
    WCHAR* relative;
    WCHAR* p;
    size_t root_len, path_len, held_count = 0;
    DWORD n, err;
    BOOL copied = FALSE;

    if (gpath == NULL || local_path == NULL || gpath[0] == 0)
        return;
    od_config_snapshot(NULL, 0, NULL, 0, configured_root, MAX_PATH);
    if (configured_root[0] == 0)
        return;

    n = GetFullPathNameW(configured_root, OD_MIRROR_PATH_CAP, root, NULL);
    if (n == 0 || n >= OD_MIRROR_PATH_CAP) {
        od_log(OD_LOG_ERROR, L"mirror: invalid configured root: %ls", configured_root);
        return;
    }
    for (p = root; *p; p++)
        if (*p == L'/')
            *p = L'\\';
    root_len = wcslen(root);
    while (root_len > 3 && root[root_len - 1] == L'\\' &&
           !od_mirror_is_volume_root(root, root_len))
        root[--root_len] = L'\0';

    path_len = wcslen(gpath);
    if (root_len + path_len + 2 > OD_MIRROR_PATH_CAP) {
        od_log(OD_LOG_ERROR, L"mirror: destination path is too long");
        return;
    }
    memcpy(dst, root, root_len * sizeof(WCHAR));
    if (root_len == 0 || dst[root_len - 1] != L'\\')
        dst[root_len++] = L'\\';
    relative = dst + root_len;
    for (n = 0; n < path_len; n++)
        relative[n] = (gpath[n] == L'/') ? L'\\' : gpath[n];
    relative[path_len] = L'\0';

    held_dirs = (HANDLE*)malloc((path_len + 1) * sizeof(HANDLE));
    if (held_dirs == NULL) {
        od_log(OD_LOG_ERROR, L"mirror: out of memory validating %ls", dst);
        return;
    }

    /* Корень создаём при отсутствии (новый MirrorDir в настройках): родитель
     * корня не проверяем — это путь, выбранный самим пользователем. Затем корень
     * открывается как reparse-объект и проходит ту же проверку, что и подкаталоги. */
    h = CreateFileW(root, FILE_READ_ATTRIBUTES, FILE_SHARE_READ, NULL,
                    OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                    NULL);
    if (h == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
            od_log(OD_LOG_ERROR, L"mirror: cannot open configured root %lu: %ls",
                   (unsigned long)err, root);
            goto done;
        }
        if (!od_mkpath(root)) {
            err = GetLastError();
            od_log(OD_LOG_ERROR, L"mirror: cannot create configured root %lu: %ls",
                   (unsigned long)err, root);
            goto done;
        }
        h = CreateFileW(root, FILE_READ_ATTRIBUTES, FILE_SHARE_READ, NULL,
                        OPEN_EXISTING,
                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                        NULL);
        if (h == INVALID_HANDLE_VALUE) {
            err = GetLastError();
            od_log(OD_LOG_ERROR, L"mirror: cannot open configured root %lu: %ls",
                   (unsigned long)err, root);
            goto done;
        }
    }
    held_dirs[held_count++] = h;
    if (!GetFileInformationByHandle(h, &root_info) ||
        (root_info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (root_info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        !od_mirror_final_path(h, canonical_root, OD_MIRROR_PATH_CAP)) {
        od_log(OD_LOG_ERROR, L"mirror: unsafe configured root rejected: %ls", root);
        goto done;
    }

    for (p = relative; *p; p++) {
        if (*p != L'\\' || p == relative || p[-1] == L'\\')
            continue;
        *p = L'\0';
        h = od_mirror_open_dir(dst, canonical_root);
        *p = L'\\';
        if (h == INVALID_HANDLE_VALUE)
            goto done;
        held_dirs[held_count++] = h;
    }

    copied = od_mirror_copy_file(local_path, dst, canonical_root);

done:
    while (held_count > 0)
        CloseHandle(held_dirs[--held_count]);
    free(held_dirs);
    if (copied)
        od_log(OD_LOG_DEBUG, L"mirror: %ls -> %ls", local_path, dst);
}

/* OD_ITEM -> WIN32_FIND_DATAW */
static void fill_find_data_w(const OD_ITEM* item, WIN32_FIND_DATAW* fd)
{
    ZeroMemory(fd, sizeof(*fd));
    if (item == NULL)
        return;
    fd->dwFileAttributes = item->is_dir ? FILE_ATTRIBUTE_DIRECTORY
                                        : FILE_ATTRIBUTE_ARCHIVE;
    fd->nFileSizeLow  = (DWORD)(item->size & 0xFFFFFFFFull);
    fd->nFileSizeHigh = (DWORD)(item->size >> 32);
    fd->ftLastWriteTime = item->mtime;
    fd->ftLastAccessTime = item->mtime;
    fd->ftCreationTime   = item->ctime;
    wcsncpy(fd->cFileName, item->name, 259);
    fd->cFileName[259] = L'\0';
    fd->cAlternateFileName[0] = L'\0';
}

/* WIN32_FIND_DATAW -> WIN32_FIND_DATA (ANSI, CP_ACP) */
static void find_data_w_to_a(const WIN32_FIND_DATAW* w, WIN32_FIND_DATAA* a)
{
    ZeroMemory(a, sizeof(*a));
    if (w == NULL)
        return;
    a->dwFileAttributes   = w->dwFileAttributes;
    a->ftCreationTime     = w->ftCreationTime;
    a->ftLastAccessTime   = w->ftLastAccessTime;
    a->ftLastWriteTime    = w->ftLastWriteTime;
    a->nFileSizeHigh      = w->nFileSizeHigh;
    a->nFileSizeLow       = w->nFileSizeLow;
    wide_to_ansi(w->cFileName, a->cFileName, (int)sizeof(a->cFileName));
    a->cAlternateFileName[0] = '\0';
}

/* Состояние поиска — ТОЛЬКО здесь (параллельные FNC-циклы независимы). */
typedef struct {
    OD_LIST* list;
    int      idx;
    int      virt;        /* сколько виртуальных элементов отдать до реальных */
    int      vidx;
} OD_SEARCH;

/* ------------------------------------------------------------------ */
/* FsInit / FsInitW                                                    */
/* ------------------------------------------------------------------ */
int __stdcall FsInit(int PluginNr, tProgressProc pProgressProc,
                     tLogProc pLogProc, tRequestProc pRequestProc)
{
    int auth_ok;

    od_globals_ensure();
    g_plugin_nr  = PluginNr;
    od_config_load();
    od_log(OD_LOG_INFO, L"FsInit: start " OD_VERSION);
    g_progress_a = pProgressProc;
    g_log_a      = pLogProc;
    g_request_a  = pRequestProc;
    g_unicode    = FALSE;   /* ANSI-режим: W-колбэков у TC нет */

    auth_ok = od_auth_init();
    od_log(auth_ok ? OD_LOG_INFO : OD_LOG_ERROR,
           auth_ok ? L"od_auth_init ok" : L"od_auth_init failed");
    if (!g_cfg.no_msgbox)
        od_auth_set_ui(od_setup_ui());   /* код устройства показываем в мастере; NoMessageBox=1 -> headless */
    od_log(OD_LOG_INFO, L"tc-onedrive " OD_VERSION L" (plugin nr %d, %ls)", PluginNr,
           g_unicode ? L"Unicode" : L"ANSI");
    od_tc_log(MSGTYPE_CONNECT, L"OneDrive plugin loaded");
    return 0;
}

int __stdcall FsInitW(int PluginNr, tProgressProcW pProgressProcW,
                      tLogProcW pLogProcW, tRequestProcW pRequestProcW)
{
    int auth_ok;

    od_globals_ensure();
    g_plugin_nr  = PluginNr;
    od_config_load();                       /* лог доступен с первой строки */
    od_log(OD_LOG_INFO, L"FsInitW: start " OD_VERSION);
    g_progress_w = pProgressProcW;
    g_log_w      = pLogProcW;
    g_request_w  = pRequestProcW;
    g_unicode    = TRUE;

    auth_ok = od_auth_init();
    od_log(auth_ok ? OD_LOG_INFO : OD_LOG_ERROR,
           auth_ok ? L"od_auth_init ok" : L"od_auth_init failed");
    if (!g_cfg.no_msgbox)
        od_auth_set_ui(od_setup_ui());   /* код устройства показываем в мастере; NoMessageBox=1 -> headless */
    od_log(OD_LOG_INFO, L"tc-onedrive " OD_VERSION L" (plugin nr %d, %ls)", PluginNr,
           g_unicode ? L"Unicode" : L"ANSI");
    od_tc_log(MSGTYPE_CONNECT, L"OneDrive plugin loaded");
    return 0;
}

/* ------------------------------------------------------------------ */
/* FsGetDefRootName / FsGetDefRootNameW — вызывается ДО FsInit          */
/* ------------------------------------------------------------------ */
void __stdcall FsGetDefRootName(char* DefRootName, int maxlen)
{
    if (DefRootName == NULL || maxlen <= 0)
        return;
    wide_to_ansi(L"OneDrive", DefRootName, maxlen);
}

void __stdcall FsGetDefRootNameW(WCHAR* DefRootName, int maxlen)
{
    if (DefRootName == NULL || maxlen <= 0)
        return;
    wcsncpy(DefRootName, L"OneDrive", (size_t)(maxlen - 1));
    DefRootName[maxlen - 1] = L'\0';
}

/* ------------------------------------------------------------------ */
/* FsFindFirst / FsFindFirstW / FsFindNext / FsFindNextW / FsFindClose  */
/* ------------------------------------------------------------------ */
HANDLE __stdcall FsFindFirstW(WCHAR* Path, WIN32_FIND_DATAW* FindData)
{
    WCHAR         gpath[OD_PATHBUF];
    OD_LIST*      list;
    OD_SEARCH*    h;

    if (FindData == NULL) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    ZeroMemory(FindData, sizeof(*FindData));

    if (Path == NULL || !od_tc_to_graph_path(Path, gpath, OD_PATHBUF)) {
        od_set_error(L"Invalid path: %ls", Path ? Path : L"(null)");
        SetLastError(ERROR_PATH_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    od_config_load();   /* FsFindFirst может прийти до FsInit (hotlist) */

    /* Нет ClientId — запускаем мастер подключения (один простой диалог:
     * портал регистрации, вставка ID, вход по коду). Только для корня. */
    if (gpath[0] == 0 && g_cfg.client_id[0] == 0) {
        od_log(OD_LOG_INFO, L"ClientId не задан - запуск мастера подключения");
        if (!od_setup_run(NULL)) {
            /* od_get_error() указывает на TLS-буфер, в который пишет od_set_error:
             * копируем, иначе форматирование поверх аргумента даёт мусор. */
            WCHAR reason[512];
            lstrcpynW(reason, od_get_error(), 512);
            od_log(OD_LOG_ERROR, L"Мастер подключения не завершился: %ls", reason);
            /* TC может не показать ошибку листинга корня — гарантируем видимый итог. */
            od_show_error_box(L"OneDrive is not set up.\n\nTo sign in, register a Microsoft "
                              L"application (one time, about 5 minutes) and enter its Client ID "
                              L"in the wizard or in this file:\n%ls", g_cfg.ini_path);
            od_set_error(L"OneDrive is not set up (wizard cancelled: %ls). "
                         L"Client ID is set in %ls", reason, g_cfg.ini_path);
            SetLastError(ERROR_ACCESS_DENIED);
            return INVALID_HANDLE_VALUE;
        }
    }

    od_log(OD_LOG_INFO, L"FindFirst: '%ls' -> graph '%ls'", Path, gpath);
    list = od_graph_list(gpath);
    if (list == NULL) {
        WCHAR reason[512];
        lstrcpynW(reason, od_get_error(), 512);
        od_log(OD_LOG_ERROR, L"FindFirst failed: %ls", reason);
        /* TC не всегда показывает ошибку листинга корня плагина — показываем сами,
         * кроме случая "папка не найдена" (TC обрабатывает его сам). */
        if (gpath[0] == 0 && !od_wcs_contains(reason, L"404") &&
            !od_wcs_contains(reason, L"not found") && reason[0])
            od_show_error_box(L"OneDrive: %ls\n\n(LogLevel/Client ID: %ls)", reason, g_cfg.ini_path);
        { const WCHAR* err = reason;
        /* 404 / "not found" => папка не существует; иначе путь/доступ */
        if (od_wcs_contains(err, L"404") ||
            od_wcs_contains(err, L"not found"))
            SetLastError(ERROR_FILE_NOT_FOUND);
        else if (od_wcs_contains(err, L"лимит") ||
                 od_wcs_contains(err, L"memory") ||
                 od_wcs_contains(err, L"памят"))
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        else
            SetLastError(ERROR_PATH_NOT_FOUND);
        }
        return INVALID_HANDLE_VALUE;
    }

    h = (OD_SEARCH*)malloc(sizeof(OD_SEARCH));
    if (h == NULL) {
        od_graph_list_free(list);
        od_set_error(L"Out of memory (search handle)");
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
    h->list = list;
    h->idx  = 0;
    h->virt = (gpath[0] == 0) ? OD_VIRT_COUNT : 0;   /* служебные элементы — только в корне */
    h->vidx = 0;

    if (h->virt > 0) {
        fill_virt(0, FindData);
        h->vidx = 1;
    } else if (od_graph_list_count(list) > 0) {
        fill_find_data_w(od_graph_list_item(list, 0), FindData);
        h->idx = 1;
    } else {
        /* Папка существует, но пуста — по SDK это ERROR_NO_MORE_FILES
         * при валидном handle; TC сам вызовет FsFindClose. */
        SetLastError(ERROR_NO_MORE_FILES);
    }
    return (HANDLE)h;
}

HANDLE __stdcall FsFindFirst(char* Path, WIN32_FIND_DATAA* FindData)
{
    WCHAR            wpath[OD_PATHBUF];
    WIN32_FIND_DATAW fdw;
    HANDLE           h;

    if (FindData == NULL) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    if (!ansi_to_wide(Path, wpath, OD_PATHBUF)) {
        od_set_error(L"Path conversion failed: %ls", Path ? Path : "(null)");
        SetLastError(ERROR_PATH_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }

    h = FsFindFirstW(wpath, &fdw);
    if (h == INVALID_HANDLE_VALUE)
        return INVALID_HANDLE_VALUE;

    find_data_w_to_a(&fdw, FindData);
    return h;   /* handle совместим с FsFindNext/FsFindClose (обе версии) */
}

BOOL __stdcall FsFindNextW(HANDLE Hdl, WIN32_FIND_DATAW* FindData)
{
    OD_SEARCH* h = (OD_SEARCH*)Hdl;
    int        count;
    int        page_result;

    if (FindData == NULL) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    ZeroMemory(FindData, sizeof(*FindData));
    if (h == NULL || h->list == NULL) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    if (h->vidx < h->virt) {
        fill_virt(h->vidx, FindData);
        h->vidx++;
        return TRUE;
    }
    for (;;) {
        count = od_graph_list_count(h->list);
        if (h->idx < count) {
            fill_find_data_w(od_graph_list_item(h->list, h->idx), FindData);
            h->idx++;
            return TRUE;
        }
        page_result = od_graph_list_next_page(h->list);
        if (page_result <= 0) {
            SetLastError(page_result < 0 ? ERROR_OPERATION_ABORTED
                                         : ERROR_NO_MORE_FILES);
            return FALSE;
        }
        h->idx = 0;
    }
}

BOOL __stdcall FsFindNext(HANDLE Hdl, WIN32_FIND_DATAA* FindData)
{
    WIN32_FIND_DATAW fdw;
    BOOL             ok;

    if (FindData == NULL)
        return FALSE;
    ok = FsFindNextW(Hdl, &fdw);
    if (ok)
        find_data_w_to_a(&fdw, FindData);
    return ok;
}

int __stdcall FsFindClose(HANDLE Hdl)
{
    OD_SEARCH* h = (OD_SEARCH*)Hdl;

    if (h == NULL)
        return 0;
    if (h->list != NULL)
        od_graph_list_free(h->list);
    free(h);
    return 0;
}

/* ------------------------------------------------------------------ */
/* FsGetFile / FsPutFile / FsRenMovFile                                */
/* ------------------------------------------------------------------ */
int __stdcall FsGetFileW(WCHAR* RemoteName, WCHAR* LocalName, int CopyFlags,
                         RemoteInfoStruct* ri)
{
    WCHAR gpath[OD_PATHBUF];
    int rc;

    (void)ri;   /* не используется, NULL-safe */

    if (RemoteName == NULL || LocalName == NULL)
        return FS_FILE_READERROR;
    if (!od_tc_to_graph_path(RemoteName, gpath, OD_PATHBUF)) {
        od_set_error(L"Invalid remote path: %ls", RemoteName);
        return FS_FILE_READERROR;
    }
    od_log(OD_LOG_INFO, L"GetFile: graph='%ls' local='%ls' flags=0x%x", gpath, LocalName, CopyFlags);
    rc = od_graph_get_file(gpath, LocalName, CopyFlags, g_progress_w, g_plugin_nr);
    od_log(rc == FS_FILE_OK ? OD_LOG_INFO : OD_LOG_ERROR,
           L"GetFile: result=%d (%ls)", rc,
           rc == FS_FILE_OK ? L"ok" : od_get_error());
    if (rc == FS_FILE_OK && (CopyFlags & FS_COPYFLAGS_MOVE) == 0)
        od_mirror_copy(gpath, LocalName);
    return rc;
}

int __stdcall FsGetFile(char* RemoteName, char* LocalName, int CopyFlags,
                        RemoteInfoStruct* ri)
{
    WCHAR wremote[OD_PATHBUF];
    WCHAR wlocal[OD_PATHBUF];

    if (!ansi_to_wide(RemoteName, wremote, OD_PATHBUF) ||
        !ansi_to_wide(LocalName, wlocal, OD_PATHBUF)) {
        od_set_error(L"Path conversion failed (FsGetFile)");
        return FS_FILE_READERROR;
    }
    return FsGetFileW(wremote, wlocal, CopyFlags, ri);
}

int __stdcall FsPutFileW(WCHAR* LocalName, WCHAR* RemoteName, int CopyFlags)
{
    WCHAR gpath[OD_PATHBUF];

    if (RemoteName == NULL || LocalName == NULL)
        return FS_FILE_WRITEERROR;
    if (!od_tc_to_graph_path(RemoteName, gpath, OD_PATHBUF)) {
        od_set_error(L"Invalid remote path: %ls", RemoteName);
        return FS_FILE_WRITEERROR;
    }
    if (od_is_virt(gpath)) {
        od_set_error(L"'%ls' is a built-in item and cannot be overwritten", gpath);
        return FS_FILE_WRITEERROR;
    }
    return od_graph_put_file(LocalName, gpath, CopyFlags,
                             g_progress_w, g_plugin_nr);
}

int __stdcall FsPutFile(char* LocalName, char* RemoteName, int CopyFlags)
{
    WCHAR wlocal[OD_PATHBUF];
    WCHAR wremote[OD_PATHBUF];

    if (!ansi_to_wide(LocalName, wlocal, OD_PATHBUF) ||
        !ansi_to_wide(RemoteName, wremote, OD_PATHBUF)) {
        od_set_error(L"Path conversion failed (FsPutFile)");
        return FS_FILE_WRITEERROR;
    }
    return FsPutFileW(wlocal, wremote, CopyFlags);
}

int __stdcall FsRenMovFileW(WCHAR* OldName, WCHAR* NewName, BOOL Move,
                            BOOL OverWrite, RemoteInfoStruct* ri)
{
    WCHAR gold[OD_PATHBUF];
    WCHAR gnew[OD_PATHBUF];

    (void)ri;

    if (OldName == NULL || NewName == NULL)
        return FS_FILE_WRITEERROR;
    if (!od_tc_to_graph_path(OldName, gold, OD_PATHBUF) ||
        !od_tc_to_graph_path(NewName, gnew, OD_PATHBUF)) {
        od_set_error(L"Invalid path in rename/move: %ls -> %ls",
                     OldName, NewName);
        return FS_FILE_WRITEERROR;
    }
    if (od_is_virt(gold) || od_is_virt(gnew)) {
        od_set_error(L"Built-in items ('OneDrive settings', 'Sign out') cannot be renamed or replaced");
        return FS_FILE_WRITEERROR;
    }
    return od_graph_renmov(gold, gnew, Move, OverWrite,
                           g_progress_w, g_plugin_nr);
}

int __stdcall FsRenMovFile(char* OldName, char* NewName, BOOL Move,
                           BOOL OverWrite, RemoteInfoStruct* ri)
{
    WCHAR wold[OD_PATHBUF];
    WCHAR wnew[OD_PATHBUF];

    if (!ansi_to_wide(OldName, wold, OD_PATHBUF) ||
        !ansi_to_wide(NewName, wnew, OD_PATHBUF)) {
        od_set_error(L"Path conversion failed (FsRenMovFile)");
        return FS_FILE_WRITEERROR;
    }
    return FsRenMovFileW(wold, wnew, Move, OverWrite, ri);
}

/* ------------------------------------------------------------------ */
/* FsMkDir / FsRemoveDir / FsDeleteFile / FsDisconnect                 */
/* ------------------------------------------------------------------ */
BOOL __stdcall FsMkDirW(WCHAR* Path)
{
    WCHAR gpath[OD_PATHBUF];

    if (Path == NULL)
        return FALSE;
    if (!od_tc_to_graph_path(Path, gpath, OD_PATHBUF)) {
        od_set_error(L"Invalid path: %ls", Path);
        return FALSE;
    }
    if (od_is_virt(gpath)) {
        od_set_error(L"'%ls' is a built-in item name and cannot be used for a folder", gpath);
        return FALSE;
    }
    return od_graph_mkdir(gpath) == FS_FILE_OK ? TRUE : FALSE;
}

BOOL __stdcall FsMkDir(char* Path)
{
    WCHAR wpath[OD_PATHBUF];

    if (!ansi_to_wide(Path, wpath, OD_PATHBUF))
        return FALSE;
    return FsMkDirW(wpath);
}

BOOL __stdcall FsDeleteFileW(WCHAR* RemoteName)
{
    WCHAR gpath[OD_PATHBUF];

    if (RemoteName == NULL)
        return FALSE;
    if (!od_tc_to_graph_path(RemoteName, gpath, OD_PATHBUF)) {
        od_set_error(L"Invalid path: %ls", RemoteName);
        return FALSE;
    }
    if (od_is_virt(gpath)) {
        od_set_error(L"This is a built-in item and cannot be deleted");
        return FALSE;
    }
    return od_graph_delete(gpath);
}

BOOL __stdcall FsDeleteFile(char* RemoteName)
{
    WCHAR wpath[OD_PATHBUF];

    if (!ansi_to_wide(RemoteName, wpath, OD_PATHBUF))
        return FALSE;
    return FsDeleteFileW(wpath);
}

BOOL __stdcall FsRemoveDirW(WCHAR* RemoteName)
{
    /* Graph: удаление папки = тот же DELETE /items/{id} */
    return FsDeleteFileW(RemoteName);
}

BOOL __stdcall FsRemoveDir(char* RemoteName)
{
    return FsDeleteFile(RemoteName);
}

BOOL __stdcall FsDisconnectW(WCHAR* DisconnectRoot)
{
    (void)DisconnectRoot;   /* единственный корень «\» */
    od_auth_logout();
    od_tc_log(MSGTYPE_DISCONNECT, L"OneDrive plugin disconnected");
    return TRUE;
}

BOOL __stdcall FsDisconnect(char* DisconnectRoot)
{
    /* od_auth_logout не зависит от имени корня; конвертация не нужна */
    (void)DisconnectRoot;
    return FsDisconnectW(NULL);
}

/* ------------------------------------------------------------------ */
/* FsStatusInfo / FsStatusInfoW — только лог (INFO-уровень)            */
/* ------------------------------------------------------------------ */
void __stdcall FsStatusInfoW(WCHAR* RemoteDir, int InfoStartEnd,
                             int InfoOperation)
{
    if (g_cfg.log_level >= OD_LOG_INFO) {
        WCHAR buf[OD_PATHBUF];
        swprintf(buf, OD_PATHBUF, L"Op %ls: op=%d dir=%ls",
                 (InfoStartEnd == FS_STATUS_START) ? L"start" : L"end",
                 InfoOperation,
                 RemoteDir ? RemoteDir : L"");
        od_tc_log(MSGTYPE_DETAILS, buf);
    }
}

void __stdcall FsStatusInfo(char* RemoteDir, int InfoStartEnd,
                            int InfoOperation)
{
    if (g_cfg.log_level >= OD_LOG_INFO) {
        WCHAR wdir[OD_PATHBUF];
        ansi_to_wide(RemoteDir, wdir, OD_PATHBUF);
        FsStatusInfoW(wdir, InfoStartEnd, InfoOperation);
    }
}

/* ------------------------------------------------------------------ */
/* FsGetBackgroundFlags / FsLastError                                  */
/* ------------------------------------------------------------------ */
int __stdcall FsExecuteFileW(HWND MainWin, WCHAR* RemoteName, WCHAR* Verb)
{
    WCHAR gpath[OD_PATHBUF];
    if (RemoteName == NULL)
        return FS_EXEC_ERROR;
    if (!od_tc_to_graph_path(RemoteName, gpath, OD_PATHBUF))
        return FS_EXEC_ERROR;
    od_log(OD_LOG_INFO, L"ExecuteFile: '%ls' verb=%ls", RemoteName, Verb ? Verb : L"(null)");
    if (Verb != NULL && _wcsicmp(Verb, L"open") == 0) {
        if (wcscmp(gpath, g_virt[0]) == 0) {         /* OneDrive settings */
            od_config_load();
            od_setup_run_settings(MainWin);
            return FS_EXEC_OK;
        }
        if (wcscmp(gpath, g_virt[1]) == 0) {         /* Sign out */
            od_config_load();
            od_auth_logout();
            MessageBoxW(MainWin, L"Signed out of OneDrive. Open the folder again to sign in.",
                        L"OneDrive - Total Commander", MB_OK | MB_ICONINFORMATION);
            return FS_EXEC_OK;
        }
        return FS_EXEC_YOURSELF;                    /* обычный файл: TC скачает и откроет */
    }
    return FS_EXEC_OK;                              /* properties/quote не поддерживаем */
}

int __stdcall FsExecuteFile(HWND MainWin, char* RemoteName, char* Verb)
{
    WCHAR wremote[OD_PATHBUF], wverb[32];
    if (!ansi_to_wide(RemoteName, wremote, OD_PATHBUF))
        return FS_EXEC_ERROR;
    if (!ansi_to_wide(Verb ? Verb : "", wverb, 32))
        wverb[0] = 0;
    return FsExecuteFileW(MainWin, wremote, wverb);
}

int __stdcall FsGetBackgroundFlags(void)
{
    /* BG_DOWNLOAD=1, BG_UPLOAD=2 (fsplugin.h); функции потокобезопасны */
    return BG_DOWNLOAD | BG_UPLOAD;
}

int __stdcall FsLastError(char* Error, int maxlen)
{
    if (Error == NULL || maxlen <= 0)
        return 0;
    wide_to_ansi(od_get_error(), Error, maxlen);
    return 0;
}

int __stdcall FsLastErrorW(WCHAR* Error, int maxlen)
{
    if (Error == NULL || maxlen <= 0)
        return 0;
    wcsncpy(Error, od_get_error(), (size_t)(maxlen - 1));
    Error[maxlen - 1] = L'\0';
    return 0;
}
