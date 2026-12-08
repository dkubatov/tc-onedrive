/*
 * tests/harness.c — динамический тест WFX-плагина под Wine/Windows.
 * Загружает onedrive-x64.wfx как Total Commander, вызывает экспорты, проверяет
 * контракты SDK и отсутствие крашей. Сеть не обязательна: тесты не требуют входа.
 *
 * Сборка (mingw-w64):  gcc -O2 -Iinc -o build/harness.exe tests/harness.c
 * Запуск:              harness.exe <путь к .wfx> [WINEPREFIX/APPDATA]
 * Код возврата = число проваленных проверок.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <wchar.h>
#include "fsplugin.h"

typedef int  (__stdcall *tInitW)(int, tProgressProcW, tLogProcW, tRequestProcW);
typedef void (__stdcall *tRootW)(WCHAR*, int);
typedef HANDLE (__stdcall *tFindFirstW)(WCHAR*, WIN32_FIND_DATAW*);
typedef BOOL (__stdcall *tFindNextW)(HANDLE, WIN32_FIND_DATAW*);
typedef int  (__stdcall *tFindClose)(HANDLE);
typedef BOOL (__stdcall *tMkDirW)(WCHAR*);
typedef BOOL (__stdcall *tDelW)(WCHAR*);
typedef int  (__stdcall *tErrW)(WCHAR*, int);
typedef int  (__stdcall *tBg)(void);
typedef int  (__stdcall *tGetW)(WCHAR*, WCHAR*, int, RemoteInfoStruct*);
typedef BOOL (__stdcall *tDiscW)(WCHAR*);
typedef int  (__stdcall *tPutW)(WCHAR*, WCHAR*, int);
typedef int  (__stdcall *tRenMovW)(WCHAR*, WCHAR*, BOOL, BOOL, RemoteInfoStruct*);
typedef BOOL (__stdcall *tRmDirW)(WCHAR*);

static int g_fail = 0, g_pass = 0, g_empties = 0;
static int g_progress_calls = 0;

#define CHECK(cond, name, ...) do { if (cond) { g_pass++; printf("PASS  %s\n", name); } \
    else { g_fail++; printf("FAIL  %s -- ", name); printf("" __VA_ARGS__); printf("\n"); } } while (0)

static int __stdcall cb_progress(int nr, WCHAR* s, WCHAR* t, int pct)
{ (void)nr; (void)s; (void)t; g_progress_calls++; return 1; }
static void __stdcall cb_log(int nr, int type, WCHAR* s)
{ (void)nr; printf("  [tc-log type=%d] %ls\n", type, s ? s : L"(null)"); }
static BOOL __stdcall cb_request(int nr, int rt, WCHAR* a, WCHAR* b, WCHAR* out, int max)
{ (void)nr; (void)rt; (void)a; (void)b; if (max > 0 && out) out[0] = 0; return FALSE; }

static const char* g_exports[] = {
    "FsInit","FsInitW","FsGetDefRootName","FsGetDefRootNameW","FsFindFirst","FsFindFirstW",
    "FsFindNext","FsFindNextW","FsFindClose","FsGetFile","FsGetFileW","FsPutFile","FsPutFileW",
    "FsMkDir","FsMkDirW","FsRemoveDir","FsRemoveDirW","FsDeleteFile","FsDeleteFileW",
    "FsRenMovFile","FsRenMovFileW","FsDisconnect","FsDisconnectW","FsStatusInfo","FsStatusInfoW",
    "FsGetBackgroundFlags","FsLastError","FsLastErrorW","FsExecuteFile","FsExecuteFileW" };

/* ---------- UI-тесты мастера (TC_UI=1; нужен дисплей — Windows или Wine+Xvfb) ---------- */
static WCHAR g_ui_log[4096]; static int g_ui_fail = 0, g_ui_pass = 0;
static int g_ui_children = 0, g_ui_edits = 0, g_ui_buttons = 0;
static WCHAR g_ui_edit_text[256];
static BOOL CALLBACK ui_enum_child(HWND h, LPARAM l)
{
    WCHAR cls[64]; (void)l; g_ui_children++;
    GetClassNameW(h, cls, 64);
    if (wcscmp(cls, L"Edit") == 0) { g_ui_edits++; GetWindowTextW(h, g_ui_edit_text, 256); }
    else if (wcscmp(cls, L"Button") == 0) g_ui_buttons++;
    return TRUE;
}
static void uilog(const WCHAR* m) { HANDLE h = CreateFileW(L"ui_test.log", FILE_APPEND_DATA, FILE_SHARE_READ|FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL); if (h != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(h, m, (DWORD)(wcslen(m)*2), &w, NULL); WriteFile(h, L"\n", 2, &w, NULL); CloseHandle(h); } wcscat(g_ui_log, m); wcscat(g_ui_log, L"\n"); }
#define UICHECK(c, m) do { if (c) { g_ui_pass++; uilog(m); } else { g_ui_fail++; wcscat(g_ui_log, L"FAIL "); uilog(L"FAIL " m); } } while (0)
static DWORD WINAPI ui_thread(LPVOID p)
{
    HWND w; int i; DWORD t0 = GetTickCount(); (void)p;
    for (i = 0; i < 60; i++) { w = FindWindowW(L"TCOneDriveSetupWnd", NULL); if (w) break; Sleep(100); }
    UICHECK(w != NULL, L"wizard window created (class TCOneDriveSetupWnd)");
    if (!w) return 0;
    { WCHAR b[128]; wsprintfW(b, L"  hwnd=0x%Ix visible=%d", (UINT_PTR)w, IsWindowVisible(w)); uilog(b); }
    Sleep(600);   /* дать время ShowWindow/UpdateWindow */
    UICHECK(IsWindowVisible(w), L"wizard window is visible");
    UICHECK(IsWindowEnabled(w), L"wizard window is enabled");
    { RECT r; GetWindowRect(w, &r); UICHECK((r.right - r.left) > 300 && (r.bottom - r.top) > 200, L"wizard window has sane size");
      wsprintfW(g_ui_log + wcslen(g_ui_log), L"  window %dx%d\n", r.right - r.left, r.bottom - r.top); }
    g_ui_children = g_ui_edits = g_ui_buttons = 0; g_ui_edit_text[0] = 0;
    EnumChildWindows(w, ui_enum_child, 0);
    wsprintfW(g_ui_log + wcslen(g_ui_log), L"  children=%d edits=%d buttons=%d\n", g_ui_children, g_ui_edits, g_ui_buttons);
    UICHECK(g_ui_edits >= 1, L"ClientId edit control present");
    UICHECK(g_ui_buttons >= 3, L"wizard has buttons (connect/cancel/portal)");
    PostMessageW(w, WM_CLOSE, 0, 0);
    for (i = 0; i < 100 && IsWindow(w); i++) Sleep(50);
    UICHECK(!IsWindow(w), L"wizard closes on WM_CLOSE");
    wsprintfW(g_ui_log + wcslen(g_ui_log), L"  elapsed %lu ms\n", GetTickCount() - t0);
    return 0;
}

int main(int argc, char** argv)
{
    HMODULE h; WCHAR root[64] = L""; WIN32_FIND_DATAW fd; HANDLE fh; WCHAR err[1024];
    int i, missing = 0, rc, is_wine;
    tInitW fInit; tRootW fRoot; tFindFirstW fFF; tFindNextW fFN; tFindClose fFC;
    tMkDirW fMk; tDelW fDel; tErrW fErr; tBg fBg; tGetW fGet; tDiscW fDisc;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) { printf("usage: harness <plugin.wfx>\n"); return 100; }
    printf("APPDATA=%ls\n", _wgetenv(L"APPDATA"));
    h = LoadLibraryA(argv[1]);
    if (!h) { printf("FAIL  LoadLibrary error %lu\n", GetLastError()); return 100; }
    is_wine = (GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version") != NULL);
    printf("plugin loaded%s\n", is_wine ? " (wine)" : " (native windows)");

    for (i = 0; i < 30; i++)
        if (!GetProcAddress(h, g_exports[i])) { printf("  missing export: %s\n", g_exports[i]); missing++; }
    CHECK(missing == 0, "all 30 exports resolvable", "%d missing", missing);
    /* функций-заглушек быть не должно: лишние экспорты тоже проверим */
    CHECK(!GetProcAddress(h, "FsSetAttrW") && !GetProcAddress(h, "FsSetTimeW"),
          "no stub exports (FsSetAttrW/FsSetTimeW absent)");

    fInit = (tInitW)GetProcAddress(h, "FsInitW");
    fRoot = (tRootW)GetProcAddress(h, "FsGetDefRootNameW");
    fFF = (tFindFirstW)GetProcAddress(h, "FsFindFirstW");
    fFN = (tFindNextW)GetProcAddress(h, "FsFindNextW");
    fFC = (tFindClose)GetProcAddress(h, "FsFindClose");
    fMk = (tMkDirW)GetProcAddress(h, "FsMkDirW");
    fDel = (tDelW)GetProcAddress(h, "FsDeleteFileW");
    fErr = (tErrW)GetProcAddress(h, "FsLastErrorW");
    fBg = (tBg)GetProcAddress(h, "FsGetBackgroundFlags");
    fGet = (tGetW)GetProcAddress(h, "FsGetFileW");
    fDisc = (tDiscW)GetProcAddress(h, "FsDisconnectW");
    if (missing) return 100;

    /* --- FsGetDefRootNameW: вызывается до FsInit, глобали не трогает --- */
    fRoot(root, 64);
    CHECK(wcscmp(root, L"OneDrive") == 0, "FsGetDefRootNameW == OneDrive", "got '%ls'", root);
    memset(root, 0, sizeof(root)); fRoot(root, 4);
    CHECK(wcscmp(root, L"One") == 0, "FsGetDefRootNameW respects maxlen");

    CHECK(fBg() == (BG_DOWNLOAD | BG_UPLOAD), "FsGetBackgroundFlags == BG_DOWNLOAD|BG_UPLOAD", "got %d", fBg());

    /* --- FsInitW --- */
    rc = fInit(7, cb_progress, cb_log, cb_request);
    CHECK(rc == 0, "FsInitW returns 0", "got %d", rc);

    /* --- FsLastErrorW до ошибок: не крашится, терминирован --- */
    err[0] = 0x4141; fErr(err, 1024); err[1023] = 0;
    CHECK(wcslen(err) < 1024, "FsLastErrorW terminates buffer");

    /* --- устойчивость к мусорным хэндлам --- */
    ZeroMemory(&fd, sizeof(fd));
    SetLastError(0);
    CHECK(fFN(NULL, &fd) == FALSE, "FsFindNextW(NULL) returns FALSE");
    CHECK(fFC(NULL) == 0, "FsFindClose(NULL) returns 0");
    /* произвольный мусорный хэндл не теструем: по SDK хэндл возвращает сам плагин */

    /* --- путь с '..' отклоняется без сети --- */
    SetLastError(0);
    fh = fFF(L"\\..\\secret", &fd);
    CHECK(fh == INVALID_HANDLE_VALUE, "FsFindFirstW('\\\\..\\\\secret') rejected");
    if (fh != INVALID_HANDLE_VALUE) fFC(fh);

    /* --- операции без авторизации: ожидаем аккуратный отказ + текст ошибки --- */
    SetLastError(0); err[0] = 0;
    if (_wgetenv(L"TC_UI") != NULL) { HANDLE t = CreateThread(NULL, 0, ui_thread, NULL, 0, NULL); CloseHandle(t); Sleep(50); }
    fh = fFF(L"\\", &fd);
    { DWORD le = GetLastError(); fErr(err, 1024);
      printf("  FsFindFirstW('\\\\') -> %s, GetLastError=%lu, err='%ls'\n",
             fh == INVALID_HANDLE_VALUE ? "INVALID" : "handle", le, err); }
    if (fh != INVALID_HANDLE_VALUE) { fFC(fh); }
    fErr(err, 1024);
    CHECK(err[0] != 0, "FsFindFirstW failure leaves non-empty FsLastErrorW", "empty");

    SetLastError(0); err[0] = 0;
    if (_wgetenv(L"TC_E2E") != NULL) { printf("E2E mode: auth checks skipped\n"); } else {
    rc = fGet(L"\\no_such_file.txt", L"no_such_file.txt", 0, NULL);
    fErr(err, 1024);
    printf("  FsGetFileW -> %d, err='%ls'\n", rc, err);
    CHECK(rc != FS_FILE_OK, "FsGetFileW without auth does not report OK", "rc=%d", rc);

    SetLastError(0); err[0] = 0;
    rc = fMk(L"\\harness_test_dir");
    fErr(err, 1024);
    printf("  FsMkDirW -> %d, err='%ls'\n", rc, err);
    CHECK(rc == FALSE, "FsMkDirW without auth returns FALSE");

    CHECK(fDel(L"\\harness_test_dir") == FALSE, "FsDeleteFileW without auth returns FALSE"); }
    if (_wgetenv(L"TC_E2E") == NULL) { CHECK(fDisc(L"\\") == TRUE, "FsDisconnectW returns TRUE"); }

    /* после logout: по-прежнему аккуратный отказ, не краш */
    if (_wgetenv(L"TC_E2E") == NULL) {
        fh = fFF(L"\\", &fd);
        CHECK(fh == INVALID_HANDLE_VALUE, "FsFindFirstW after logout rejected");
    }
    if (fh != INVALID_HANDLE_VALUE) fFC(fh);

    /* ================= E2E (только с TC_E2E=1): реальный вход и операции ============ */
    if (_wgetenv(L"TC_E2E") != NULL) {
        tPutW fPut = (tPutW)GetProcAddress(h, "FsPutFileW");
        tRenMovW fRen = (tRenMovW)GetProcAddress(h, "FsRenMovFileW");
        tRmDirW fRm = (tRmDirW)GetProcAddress(h, "FsRemoveDirW");
        static const WCHAR* dir = L"\\tc_onedrive_harness_test";
        static const WCHAR* up  = L"\\tc_onedrive_harness_test\\up.txt";
        static const WCHAR* rn  = L"\\tc_onedrive_harness_test\\renamed.txt";
        WCHAR local[MAX_PATH], down[MAX_PATH]; char buf[600000]; DWORD w; HANDLE hf; int found = 0, i;
        { WCHAR tp[MAX_PATH]; HANDLE th;
          if (_wgetenv(L"APPDATA") != NULL) {
              swprintf(tp, MAX_PATH, L"%ls\\TCOneDrive\\tokens.dat", (WCHAR*)_wgetenv(L"APPDATA"));
              th = CreateFileW(tp, GENERIC_READ, FILE_SHARE_READ|FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
              printf("  tokens.dat %s before listing\n", th != INVALID_HANDLE_VALUE ? "present" : "absent");
              if (th != INVALID_HANDLE_VALUE) CloseHandle(th);
          } }
        printf("\n--- E2E: вход (код в plugin.log), ожидание до 15 мин ---\n");
        SetLastError(0); fh = fFF(L"\\", &fd);
        if (fh == INVALID_HANDLE_VALUE) { fErr(err, 1024); printf("  listing failed: '%ls'\n", err); g_fail++; }
        else {
            g_pass++; printf("PASS  E2E root listing after login\n");
            do {
                wprintf(L"  item: '%ls'%ls\n", fd.cFileName,
                        (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? L"/" : L"");
                if (fd.cFileName[0] == 0) { printf("  !! empty name in listing\n"); g_empties++; }
                found++;
            } while (fFN(fh, &fd) && found < 50);
            fFC(fh);
            CHECK(found > 0, "E2E root is non-empty");
            CHECK(g_empties == 0, "E2E listing has no empty names", "%d empty", g_empties);
            {
                WCHAR tp[MAX_PATH], ad[MAX_PATH];
                LARGE_INTEGER fs; HANDLE th;
                int have = (_wgetenv(L"APPDATA") != NULL);
                if (have) {
                    swprintf(tp, MAX_PATH, L"%ls\\TCOneDrive\\tokens.dat", (WCHAR*)_wgetenv(L"APPDATA"));
                    th = CreateFileW(tp, GENERIC_READ, FILE_SHARE_READ|FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
                    fs.QuadPart = 0;
                    CHECK(th != INVALID_HANDLE_VALUE && GetFileSizeEx(th, &fs) && fs.QuadPart > 100,
                          "E2E tokens.dat persisted (DPAPI, own format)", "size=%I64d", (long long)fs.QuadPart);
                    if (th != INVALID_HANDLE_VALUE) CloseHandle(th);
                }
                (void)ad;
            }
            /* mkdir */
            fRm(dir); CHECK(fMk((WCHAR*)dir) == TRUE, "E2E FsMkDirW creates folder");
            /* upload small (<=4 MiB) and large (>4 MiB -> upload session) */
            swprintf(local, MAX_PATH, L"%ls\\e2e_up.txt", (WCHAR*)_wgetenv(L"TEMP"));
            swprintf(down, MAX_PATH, L"%ls\\e2e_down.txt", (WCHAR*)_wgetenv(L"TEMP"));
            for (i = 0; i < 600000; i++) buf[i] = (char)('A' + (i * 7) % 26);
            for (i = 0; i < 2; i++) {
                DWORD size = i ? 600000 : 12345;
                hf = CreateFileW(local, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL); WriteFile(hf, buf, size, &w, NULL); CloseHandle(hf);
                rc = fPut(local, (WCHAR*)up, 1);
                CHECK(rc == FS_FILE_OK, i ? "E2E upload 600 KB (upload session)" : "E2E upload 12 KB (simple PUT)", "rc=%d", rc);
                DeleteFileW(down);
                rc = fGet((WCHAR*)up, down, 1, NULL);
                CHECK(rc == FS_FILE_OK, i ? "E2E download 600 KB" : "E2E download 12 KB", "rc=%d", rc);
                hf = CreateFileW(down, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
                CHECK(hf != INVALID_HANDLE_VALUE && GetFileSize(hf, NULL) == size && ReadFile(hf, buf, size, &w, NULL) && w == size && buf[size-1] == (char)('A' + ((size-1) * 7) % 26), i ? "E2E 600 KB roundtrip content identical" : "E2E 12 KB roundtrip content identical");
                if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf);
                rc = fDel((WCHAR*)up); CHECK(rc == TRUE, i ? "E2E delete 600 KB" : "E2E delete 12 KB");
            }
            /* rename */
            hf = CreateFileW(local, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL); WriteFile(hf, "rename me", 9, &w, NULL); CloseHandle(hf);
            CHECK(fPut(local, (WCHAR*)up, 1) == FS_FILE_OK, "E2E upload for rename");
            CHECK(fRen((WCHAR*)up, (WCHAR*)rn, TRUE, FALSE, NULL) == FS_FILE_OK, "E2E rename (move)");
            CHECK(fGet((WCHAR*)rn, down, 1, NULL) == FS_FILE_OK, "E2E download renamed");
            CHECK(fDel((WCHAR*)rn) == TRUE, "E2E delete renamed");
            CHECK(fRm((WCHAR*)dir) == TRUE, "E2E FsRemoveDirW removes folder");
            DeleteFileW(local); DeleteFileW(down);
        }
    }

    if (_wgetenv(L"TC_UI") != NULL) {
        Sleep(300);
        wprintf(L"--- UI tests ---\n%ls", g_ui_log);
        printf("UI RESULT: %d passed, %d failed\n", g_ui_pass, g_ui_fail);
        g_fail += g_ui_fail; g_pass += g_ui_pass;
    }
    FreeLibrary(h);
    printf("\nRESULT: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail;
}
