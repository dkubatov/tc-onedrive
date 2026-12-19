/*
 * setup.c — «Мастер подключения OneDrive» (модальное Win32-окно, чистый C).
 *
 * Два режима работы через один и тот же код окна (класс TCOneDriveSetupWnd):
 *
 *  Режим A: od_setup_run(HWND parent) — вызывается из main.c (FsInit),
 *    когда ClientId ещё не задан. Окно создаётся в вызывающем потоке,
 *    модальный цикл сообщений живёт в нём же. Шаги 1-2 (портал регистрации
 *    + ClientId + tenant), «Подключить» -> od_auth_save_client() -> шаг 3:
 *    вход выполняется в отдельном потоке (CreateThread -> od_auth_login),
 *    окно остаётся отзывчивым. Успех -> «Готово» -> вернуть 1.
 *    Отмена/закрытие -> вернуть 0.
 *
 *  Режим B: OD_AUTH_UI для auth.c (od_setup_ui()). od_auth_login() может
 *    вызываться из любого потока; show_code создаёт окно кода В НОВОМ
 *    потоке (CreateThread + структура-аргумент) и ждёт готовности окна
 *    (событие ev_ready, периодический опрос); wait(ms) ждёт на событии
 *    отмены ev_cancel с таймаутом; done() доставляет результат в окно.
 *    Если окно уже существует (режим A или retry режима B) — show_code
 *    только обновляет его содержимое (PostMessage WM_OD_CODE с копиями
 *    строк, malloc/free в WndProc).
 *
 * Потокобезопасность:
 *  - общее состояние g_st под критической секцией g_st.cs (hwnd, mode_b);
 *  - межпоточные сообщения — только PostMessageW с malloc-копиями строк;
 *  - шрифты и все контролы создаются/уничтожаются только в потоке окна;
 *  - ev_cancel — manual-reset (WaitForSingleObject в wait() и сброс в
 *    начале каждой попытки show_code), ev_ready/ev_wnd_gone/ev_worker_done
 *    — auto-reset.
 *
 * Только user32/gdi32/shell32, без .rc и DialogBox.
 */

#include <windows.h>
#include <shellapi.h>   /* ShellExecuteW */
#include <wchar.h>
#include "od.h"         /* контракт модулей: OD_AUTH_UI, od_auth_*, g_cfg */

/* ------------------------------------------------------------------ */
/* Идентификаторы контролов                                            */
/* ------------------------------------------------------------------ */
#define IDC_PORTAL    1001   /* «Открыть портал регистрации…»           */
#define IDC_DETAILS   1002   /* чекбокс «Показать инструкцию»            */
#define IDC_CLIENT    1003   /* edit ClientId                            */
#define IDC_TENANT    1004   /* combobox tenant                          */
#define IDC_CONNECT   1005   /* «Подключить»                             */
#define IDC_OPENLOGIN 1006   /* «Открыть страницу входа»                 */
#define IDC_RETRY     1007   /* «Повторить»                              */
#define IDC_DONE      1008   /* «Готово»                                 */
#define IDC_CANCEL    1009   /* «Отмена»                                 */
#define IDC_URILINK   1010   /* static с URI (STN_CLICKED -> открыть)    */
#define IDC_PORTAL_ALT 1011
#define IDC_MIRROR    1012
#define IDC_SETTINGS  1013   /* Settings…: показать шаги 1-2 из шага 3        */   /* MirrorDir (optional)                      */  /* запасной портал (entra.microsoft.com)    */

/* Сообщения между потоками (спецификация мастера):
 *  WM_OD_RESULT: wparam = 1 успех / 0 ошибка-отмена  (worker -> окно)
 *  WM_OD_CODE:   lparam = OD_CODE_MSG* (malloc, окно освобождает)      */
#define WM_OD_RESULT (WM_APP + 1)
#define WM_OD_CODE   (WM_APP + 2)

/* Геометрия окна (client area) */
#define OD_WIN_CX 560
#define OD_WIN_CY 625

/* Таймер обратного отсчёта */
#define OD_TIMER_ID 1

/* Регистрация приложения Microsoft (README, «Регистрация приложения») */
/* Прямой адрес раздела «App registrations» (без aka.ms-редиректа: короткие ссылки
 * бывают недоступны, и браузер уходит в поиск). */
#define OD_PORTAL_URL L"https://portal.azure.com/#view/Microsoft_AAD_RegisteredApps/ApplicationsListBlade"
#define OD_PORTAL_ALT L"https://entra.microsoft.com/#view/Microsoft_AAD_RegisteredApps/ApplicationsListBlade"

/* Копирует текст в буфер обмена (CF_UNICODETEXT). Неудача не критична. */
static void od_copy_to_clipboard(HWND hwnd, const WCHAR* text)
{
    size_t bytes;
    HGLOBAL h;
    WCHAR* p;
    if (text == NULL || text[0] == 0)
        return;
    bytes = (wcslen(text) + 1) * sizeof(WCHAR);
    h = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (h == NULL)
        return;
    p = (WCHAR*)GlobalLock(h);
    if (p == NULL) { GlobalFree(h); return; }
    memcpy(p, text, bytes);
    GlobalUnlock(h);
    if (OpenClipboard(hwnd)) {
        EmptyClipboard();
        if (SetClipboardData(CF_UNICODETEXT, h) == NULL)
            GlobalFree(h);
        CloseClipboard();
    } else {
        GlobalFree(h);
    }
}

/* Открывает URL; при отказе (нет ассоциации/ошибка) показывает ссылку для копирования. */
static void od_open_url(HWND hwnd, const WCHAR* uri)
{
    HINSTANCE h = ShellExecuteW(hwnd, L"open", uri, NULL, NULL, SW_SHOWNORMAL);
    if ((INT_PTR)h <= 32) {
        WCHAR msg[OD_URL_MAX + 128];
        _snwprintf(msg, (sizeof(msg) / sizeof(msg[0])) - 1,
                   L"Could not open the browser automatically. Copy this link manually:\n\n%ls", uri);
        msg[(sizeof(msg) / sizeof(msg[0])) - 1] = 0;
        MessageBoxW(hwnd, msg, L"OneDrive - Total Commander", MB_OK | MB_ICONINFORMATION);
    }
}

/* Смещения в cbWndExtra для шрифтов окна (HF_*): шрифты принадлежат
 * конкретному окну, а не g_st — окно может пересоздаваться много раз. */
#define OD_GWLP_HF_UI   0
#define OD_GWLP_HF_CODE (2 * sizeof(LONG_PTR))

/* ------------------------------------------------------------------ */
/* Состояние мастера (static; ctx для OD_AUTH_UI)                      */
/* ------------------------------------------------------------------ */
enum { OD_PHASE_12 = 0, OD_PHASE_LOGIN = 1, OD_PHASE_RESULT = 2 };

typedef struct {
    CRITICAL_SECTION cs;

    HWND   hwnd;           /* окно мастера; NULL = окна нет (под g_st.cs) */
    DWORD  wnd_tid;        /* поток, владеющий окном                     */
    int    mode_b;         /* TRUE = окно в отдельном потоке (режим B)    */

    HANDLE ev_cancel;      /* manual-reset: отмена текущей попытки       */
    HANDLE ev_ready;       /* auto-reset: окно кода показано             */
    HANDLE ev_wnd_gone;    /* auto-reset: поток окна завершился          */
    HANDLE ev_worker_done; /* auto-reset: worker od_auth_login завершён  */

    int    phase;          /* только поток окна                          */
    BOOL   cancel_req;     /* пользователь отменил текущую попытку       */
    UINT   attempt;        /* идентификатор попытки входа (окно/worker)   */
    BOOL   worker_active;  /* worker запущен (поток окна)                */
    BOOL   result;         /* результат od_setup_run                     */
    int    secs_left;      /* обратный отсчёт кода (поток окна)          */
    int    status_error;   /* статус красным (поток окна)               */
    WCHAR  cur_uri[OD_URL_MAX]; /* URI входа (поток окна)               */

    /* HWND контролов: валидны только в потоке окна */
    HWND h_step1, h_portal, h_portal_alt, h_instr[1];
    HWND h_step2, h_client, h_tenant, h_connect;
    HWND h_step3, h_uri, h_openlogin, h_codelabel, h_code;
    HWND h_mirror_label, h_mirror, h_settings, h_ver;
    HWND h_status, h_cfg, h_retry, h_done, h_cancel;
    WCHAR mirror_old[MAX_PATH];   /* зеркало на момент открытия окна */
} OD_SETUP_STATE;

/* Сообщение WM_OD_CODE: копии строк, владелец — окно (WndProc). */
typedef struct {
    WCHAR* code;
    WCHAR* uri;
    int    expires_min;
} OD_CODE_MSG;

/* Аргумент потока окна (режим B): копия стартовых данных кода. */
typedef struct {
    WCHAR code[64];
    WCHAR uri[OD_URL_MAX];
    int   expires_min;
} OD_WND_ARG;

/* Инструкция регистрации (5 шагов, README «Регистрация приложения»). */
static const WCHAR* const g_instr_text =
    L"1. Sign in to the portal with a work or school account and click \"New registration\". "
      L"For personal OneDrive the app is still registered in an organization directory "
      L"(create a free one on the portal via \"Create a tenant\"); the account type "
      L"\"Accounts in any directory\" will then also admit personal accounts.\n"
    L"2. Name: TC OneDrive. Supported account types (IMPORTANT): \"Accounts in any "
      L"organizational directory and personal Microsoft accounts\" - works for both "
      L"work/school and personal OneDrive. \"Personal Microsoft accounts only\" is "
      L"fine for personal OneDrive; \"My organization only\" for a single work tenant. "
      L"Redirect URI: leave empty. Click Register.\n"
    L"3. Copy the \"Application (client) ID\" - this is your Client ID; paste it into the field below.\n"
    L"4. Authentication > Add a platform > Mobile and desktop applications > tick "
      L"https://login.microsoftonline.com/common/oauth2/nativeclient > Add. Then on the "
      L"same page scroll down: 'Allow public client flows' = Yes > Save. REQUIRED: "
      L"without it sign-in fails with AADSTS70002.\n"
    L"5. API permissions → Add a permission → Microsoft Graph → Delegated → "
      L"Files.ReadWrite.All and User.Read > Add a permission.";


/* Tenant для combobox: индекс -> строка. */
static const WCHAR* const g_tenants[3] = {
    L"common", L"consumers", L"organizations"
};

static OD_SETUP_STATE g_st;
static OD_AUTH_UI     g_ui;              /* ctx = &g_st */
static INIT_ONCE      g_once = INIT_ONCE_STATIC_INIT;
static BOOL           g_settings_only;   /* режим «только настройки» */
static ATOM           g_cls;              /* регистрация класса под g_st.cs */

static LRESULT CALLBACK od_wnd_proc(HWND, UINT, WPARAM, LPARAM);

/* ------------------------------------------------------------------ */
/* Мелкие helpers                                                      */
/* ------------------------------------------------------------------ */

/* malloc-копия строки (NUL-терминирована); NULL при ошибке/NULL. */
static WCHAR* od_dup_w(const WCHAR* s)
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

/* Обрезает пробелы/табуляции с обоих концов на месте. */
static WCHAR* od_trim_w(WCHAR* s)
{
    WCHAR* p;
    size_t n;

    if (s == NULL)
        return s;
    p = s;
    while (*p == L' ' || *p == L'\t')
        p++;
    if (*p == L'\0') {
        s[0] = L'\0';
        return s;
    }
    n = wcslen(p);
    while (n > 0 && (p[n - 1] == L' ' || p[n - 1] == L'\t'))
        n--;
    p[n] = L'\0';
    if (p != s)
        memmove(s, p, (n + 1) * sizeof(WCHAR));
    return s;
}

static BOOL od_is_hex_w(WCHAR c)
{
    return (c >= L'0' && c <= L'9') ||
           (c >= L'a' && c <= L'f') ||
           (c >= L'A' && c <= L'F');
}

/* GUID 8-4-4-4-12 hex: длина 36, дефисы на позициях 8/13/18/23. */
static BOOL od_valid_guid(const WCHAR* s)
{
    int i;

    if (s == NULL)
        return FALSE;
    while (*s == L' ' || *s == L'\t')
        s++;
    for (i = 0; i < 36; i++, s++) {
        if (*s == L'\0')
            return FALSE;
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (*s != L'-')
                return FALSE;
        } else if (!od_is_hex_w(*s)) {
            return FALSE;
        }
    }
    return (*s == L'\0' || *s == L' ' || *s == L'\t');
}

/* CreateWindowExW-обёртка: id=0 -> без HMENU. */
static HWND od_mk(HWND parent, const WCHAR* cls, const WCHAR* text,
                  DWORD style, int x, int y, int w, int h, int id)
{
    return CreateWindowExW(0, cls, (text != NULL) ? text : L"", style,
                           x, y, w, h, parent,
                           (id != 0) ? (HMENU)(INT_PTR)id : NULL,
                           GetModuleHandleW(NULL), NULL);
}

/* ------------------------------------------------------------------ */
/* Инициализация состояния (INIT_ONCE)                                 */
/* ------------------------------------------------------------------ */
static BOOL CALLBACK od_setup_init(INIT_ONCE* once, void* param, void** ctx)
{
    (void)once; (void)param; (void)ctx;

    InitializeCriticalSection(&g_st.cs);
    g_st.hwnd    = NULL;
    g_st.wnd_tid = 0;
    g_st.ev_cancel     = CreateEventW(NULL, TRUE,  FALSE, NULL);
    g_st.ev_ready      = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_st.ev_wnd_gone   = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_st.ev_worker_done= CreateEventW(NULL, FALSE, FALSE, NULL);
    lstrcpynW(g_st.cur_uri, L"https://microsoft.com/devicelogin",
              (int)(sizeof(g_st.cur_uri) / sizeof(WCHAR)));

    g_ui.ctx       = &g_st;
    g_ui.show_code = NULL;  /* заполняется ниже (нужны прототипы) */
    return TRUE;
}

/* Внутренние прототипы колбэков OD_AUTH_UI. */
static int  od_ui_show_code(void* ctx, const WCHAR* user_code,
                            const WCHAR* verification_uri, int expires_min);
static int  od_ui_wait(void* ctx, DWORD ms);
static void od_ui_done(void* ctx, int success);

/* Ленивая инициализация g_st/g_ui; потокобезопасно. */
static void od_setup_ensure(void)
{
    InitOnceExecuteOnce(&g_once, od_setup_init, NULL, NULL);
    g_ui.show_code = od_ui_show_code;
    g_ui.wait      = od_ui_wait;
    g_ui.done      = od_ui_done;
    if (g_st.ev_cancel == NULL)
        od_log(OD_LOG_ERROR, L"setup: CreateEventW failed: %lu",
               (unsigned long)GetLastError());
}

/* ------------------------------------------------------------------ */
/* Шрифты окна (создаются/удаляются в потоке окна)                     */
/* ------------------------------------------------------------------ */
static void od_fonts_create(HWND hwnd)
{
    HFONT f_ui, f_code;

    f_ui = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       VARIABLE_PITCH | FF_SWISS, L"Segoe UI");
    f_code = CreateFontW(-32, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                         CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                         VARIABLE_PITCH | FF_SWISS, L"Segoe UI");
    SetWindowLongPtrW(hwnd, OD_GWLP_HF_UI,   (LONG_PTR)f_ui);
    SetWindowLongPtrW(hwnd, OD_GWLP_HF_CODE, (LONG_PTR)f_code);
}

static void od_fonts_delete(HWND hwnd)
{
    HFONT f;

    f = (HFONT)GetWindowLongPtrW(hwnd, OD_GWLP_HF_UI);
    if (f != NULL) {
        DeleteObject(f);
        SetWindowLongPtrW(hwnd, OD_GWLP_HF_UI, (LONG_PTR)NULL);
    }
    f = (HFONT)GetWindowLongPtrW(hwnd, OD_GWLP_HF_CODE);
    if (f != NULL) {
        DeleteObject(f);
        SetWindowLongPtrW(hwnd, OD_GWLP_HF_CODE, (LONG_PTR)NULL);
    }
}

static void od_set_ctrl_font(HWND hwnd, HWND ctrl, int code_font)
{
    HFONT f = (HFONT)GetWindowLongPtrW(hwnd,
                   code_font ? OD_GWLP_HF_CODE : OD_GWLP_HF_UI);
    if (f != NULL && ctrl != NULL)
        SendMessageW(ctrl, WM_SETFONT, (WPARAM)f, MAKELPARAM(TRUE, 0));
}

/* ------------------------------------------------------------------ */
/* Создание контролов (поток окна)                                     */
/* ------------------------------------------------------------------ */
static void od_create_controls(HWND hwnd, OD_SETUP_STATE* st)
{
    int i;

    /* --- Шаг 1: портал регистрации + раскрываемая инструкция --- */
    st->h_step1 = od_mk(hwnd, L"STATIC",
        L"1. Register a Microsoft application - one time, about 5 minutes",
        WS_CHILD | WS_VISIBLE, 12, 10, 536, 20, 0);
    st->h_portal = od_mk(hwnd, L"BUTTON", L"Open registration portal...",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP, 12, 34, 220, 26, IDC_PORTAL);
    st->h_portal_alt = od_mk(hwnd, L"BUTTON", L"Alternate link (entra.microsoft.com)",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP, 240, 34, 250, 26, IDC_PORTAL_ALT);
    /* Инструкция показывается всегда, одним блоком с переносом строк
     * (статическая строка: склейка в стековый буфер переполняла его). */
    st->h_instr[0] = od_mk(hwnd, L"STATIC", g_instr_text,
        WS_CHILD | WS_VISIBLE, 12, 68, 536, 240, 0);

    /* --- Шаг 2: ClientId + tenant + «Подключить» --- */
    st->h_step2 = od_mk(hwnd, L"STATIC",
        L"2. Paste the Application (client) ID",
        WS_CHILD | WS_VISIBLE, 12, 320, 536, 20, 0);
    st->h_client = od_mk(hwnd, L"EDIT", g_cfg.client_id,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER |
        ES_AUTOHSCROLL | ES_UPPERCASE, 12, 342, 340, 24, IDC_CLIENT);
    st->h_tenant = od_mk(hwnd, L"COMBOBOX", NULL,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
        360, 342, 150, 200, IDC_TENANT);
    for (i = 0; i < 3; i++)
        SendMessageW(st->h_tenant, CB_ADDSTRING, 0, (LPARAM)g_tenants[i]);
    SendMessageW(st->h_tenant, CB_SETCURSEL,
                 (wcscmp(g_cfg.tenant, L"consumers") == 0) ? 1 :
                 (wcscmp(g_cfg.tenant, L"organizations") == 0) ? 2 : 0, 0);
    st->h_mirror_label = od_mk(hwnd, L"STATIC",
        L"Local mirror folder (optional): every downloaded file is also copied here, keeping the cloud folder structure",
        WS_CHILD | WS_VISIBLE, 12, 374, 536, 20, 0);
    lstrcpynW(st->mirror_old, g_cfg.mirror_dir, MAX_PATH);
    st->h_mirror = od_mk(hwnd, L"EDIT", g_cfg.mirror_dir,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL, 12, 396, 498, 24, IDC_MIRROR);
    st->h_connect = od_mk(hwnd, L"BUTTON", L"Connect",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP, 12, 428, 130, 28, IDC_CONNECT);

    /* --- Шаг 3: код устройства, URI входа, статус (скрыт до входа) --- */
    st->h_step3 = od_mk(hwnd, L"STATIC", L"3. Sign in to your Microsoft account",
        WS_CHILD, 12, 320, 536, 20, 0);
    st->h_uri = od_mk(hwnd, L"STATIC", L"https://microsoft.com/devicelogin",
        WS_CHILD | SS_NOTIFY, 12, 344, 536, 20, IDC_URILINK);
    st->h_openlogin = od_mk(hwnd, L"BUTTON", L"Open sign-in page",
        WS_CHILD | WS_TABSTOP, 12, 368, 220, 26, IDC_OPENLOGIN);
    st->h_settings = od_mk(hwnd, L"BUTTON", L"Settings...",
        WS_CHILD | WS_TABSTOP, 240, 368, 150, 26, IDC_SETTINGS);
    st->h_codelabel = od_mk(hwnd, L"STATIC", L"Device code (copied to clipboard, select to copy again):",
        WS_CHILD, 12, 404, 536, 20, 0);
    /* Код устройства — поле «только чтение»: можно выделить и скопировать (Ctrl+C). */
    st->h_code = od_mk(hwnd, L"EDIT", L"",
        WS_CHILD | WS_TABSTOP | WS_BORDER | ES_READONLY | ES_CENTER | ES_AUTOHSCROLL,
        12, 424, 536, 36, 0);
    st->h_status = od_mk(hwnd, L"STATIC", L"",
        WS_CHILD | SS_EDITCONTROL, 12, 474, 536, 44, 0);
    st->h_cfg = od_mk(hwnd, L"STATIC", L"",
        WS_CHILD, 12, 522, 536, 20, 0);
    st->h_retry = od_mk(hwnd, L"BUTTON", L"Retry",
        WS_CHILD | WS_TABSTOP, 12, 550, 110, 28, IDC_RETRY);
    st->h_done = od_mk(hwnd, L"BUTTON", L"Done",
        WS_CHILD | WS_TABSTOP, 12, 550, 110, 28, IDC_DONE);

    /* --- Отмена — в обоих режимах --- */
    st->h_cancel = od_mk(hwnd, L"BUTTON", L"Cancel",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP, 450, 550, 98, 28, IDC_CANCEL);
    /* Версия сборки (из git describe) — рядом с Cancel, мелким шрифтом. */
    st->h_ver = od_mk(hwnd, L"STATIC", OD_VERSION,
        WS_CHILD | WS_VISIBLE | SS_RIGHT, 330, 556, 112, 16, 0);

    /* Шрифты */
    od_set_ctrl_font(hwnd, st->h_step1, 0);
    od_set_ctrl_font(hwnd, st->h_portal, 0);
    od_set_ctrl_font(hwnd, st->h_instr[0], 0);
    od_set_ctrl_font(hwnd, st->h_step2, 0);
    od_set_ctrl_font(hwnd, st->h_client, 0);
    od_set_ctrl_font(hwnd, st->h_mirror_label, 0);
    od_set_ctrl_font(hwnd, st->h_mirror, 0);
    od_set_ctrl_font(hwnd, st->h_tenant, 0);
    od_set_ctrl_font(hwnd, st->h_connect, 0);
    od_set_ctrl_font(hwnd, st->h_step3, 0);
    od_set_ctrl_font(hwnd, st->h_uri, 0);
    od_set_ctrl_font(hwnd, st->h_openlogin, 0);
    od_set_ctrl_font(hwnd, st->h_settings, 0);
    od_set_ctrl_font(hwnd, st->h_codelabel, 0);
    od_set_ctrl_font(hwnd, st->h_code, 1);
    od_set_ctrl_font(hwnd, st->h_status, 0);
    od_set_ctrl_font(hwnd, st->h_cfg, 0);
    od_set_ctrl_font(hwnd, st->h_retry, 0);
    od_set_ctrl_font(hwnd, st->h_done, 0);
    od_set_ctrl_font(hwnd, st->h_cancel, 0);
    od_set_ctrl_font(hwnd, st->h_ver, 0);
}

/* ------------------------------------------------------------------ */
/* Фазы окна                                                           */
/* ------------------------------------------------------------------ */

/* Переключить окно к шагу 3 (скрыть шаги 1-2). Поток окна. */
/* Из шага 3 обратно к настройкам (свой ClientId / тенант / зеркало). */
static void od_start_worker(HWND hwnd, OD_SETUP_STATE* st);

/* Перенос содержимого зеркала old -> new (SHFileOperation, работает между дисками).
 * 1 = успешно (или нечего переносить), 0 = ошибка (в лог). */
int od_mirror_move(const WCHAR* old_dir, const WCHAR* new_dir)
{
    WCHAR spec[MAX_PATH], src[MAX_PATH], dst[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int moved = 0, failed = 0;
    if (old_dir == NULL || new_dir == NULL || old_dir[0] == 0 || new_dir[0] == 0 ||
        _wcsicmp(old_dir, new_dir) == 0)
        return 1;
    CreateDirectoryW(new_dir, NULL);
    swprintf(spec, MAX_PATH, L"%ls\\*", old_dir);
    h = FindFirstFileW(spec, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return 1;                 /* пусто или нет каталога */
    do {
        WCHAR from[MAX_PATH + 2], to[MAX_PATH + 2];
        SHFILEOPSTRUCTW op;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
            continue;
        swprintf(src, MAX_PATH, L"%ls\\%ls", old_dir, fd.cFileName);
        swprintf(dst, MAX_PATH, L"%ls\\%ls", new_dir, fd.cFileName);
        memset(from, 0, sizeof(from)); memset(to, 0, sizeof(to));
        lstrcpynW(from, src, MAX_PATH);
        lstrcpynW(to, dst, MAX_PATH);
        memset(&op, 0, sizeof(op));
        op.wFunc = FO_MOVE;
        op.pFrom = from;
        op.pTo = to;
        op.fFlags = FOF_NOCONFIRMATION | FOF_NOCONFIRMMKDIR | FOF_SILENT | FOF_NOERRORUI;
        if (SHFileOperationW(&op) == 0 && GetFileAttributesW(src) == INVALID_FILE_ATTRIBUTES)
            moved++;
        else {
            failed++;
            od_log(OD_LOG_ERROR, L"mirror move failed: %ls -> %ls", src, dst);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    od_log(OD_LOG_INFO, L"mirror moved %d items (%d failed): %ls -> %ls", moved, failed, old_dir, new_dir);
    return failed == 0;
}

/* Применить смену каталога зеркала: спросить про перенос содержимого. */
static void od_mirror_apply(HWND hwnd, const WCHAR* old_dir, const WCHAR* new_dir)
{
    if (old_dir == NULL || new_dir == NULL || wcscmp(old_dir, new_dir) == 0)
        return;
    if (old_dir[0] == 0 || new_dir[0] == 0)
        return;                   /* включение/выключение зеркала — переносить нечего */
    {
        WIN32_FIND_DATAW fd; WCHAR spec[MAX_PATH]; HANDLE h; BOOL nonempty = FALSE;
        swprintf(spec, MAX_PATH, L"%ls\\*", old_dir);
        h = FindFirstFileW(spec, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) { nonempty = TRUE; break; }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        if (!nonempty)
            return;
        if (MessageBoxW(hwnd, L"The mirror folder has changed.\n\nMove the existing mirror content to the new folder?",
                        L"OneDrive - Total Commander", MB_YESNO | MB_ICONQUESTION) == IDYES) {
            HCURSOR c = SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_WAIT));
            ShowCursor(TRUE);
            if (od_mirror_move(old_dir, new_dir))
                RemoveDirectoryW(old_dir);   /* только если опустел */
            ShowCursor(FALSE);
            SetCursor(c);
        }
    }
}
static void od_enter_setup(HWND hwnd, OD_SETUP_STATE* st)
{
    int i;
    ShowWindow(st->h_step3, SW_HIDE);
    ShowWindow(st->h_uri, SW_HIDE);
    ShowWindow(st->h_openlogin, SW_HIDE);
    ShowWindow(st->h_settings, SW_HIDE);
    ShowWindow(st->h_codelabel, SW_HIDE);
    ShowWindow(st->h_code, SW_HIDE);
    ShowWindow(st->h_status, SW_HIDE);
    ShowWindow(st->h_cfg, SW_HIDE);
    ShowWindow(st->h_retry, SW_HIDE);
    ShowWindow(st->h_done, SW_HIDE);
    ShowWindow(st->h_step1, SW_SHOWNORMAL);
    ShowWindow(st->h_portal, SW_SHOWNORMAL);
    ShowWindow(st->h_portal_alt, SW_SHOWNORMAL);
    for (i = 0; i < 1; i++)
        ShowWindow(st->h_instr[i], SW_SHOWNORMAL);
    ShowWindow(st->h_step2, SW_SHOWNORMAL);
    ShowWindow(st->h_client, SW_SHOWNORMAL);
    ShowWindow(st->h_tenant, SW_SHOWNORMAL);
    ShowWindow(st->h_mirror_label, SW_SHOWNORMAL);
    ShowWindow(st->h_mirror, SW_SHOWNORMAL);
    ShowWindow(st->h_connect, SW_SHOWNORMAL);
    st->phase = OD_PHASE_12;
    (void)hwnd;
}

static void od_enter_step3(HWND hwnd, OD_SETUP_STATE* st)
{
    int i;

    ShowWindow(st->h_step1, SW_HIDE);
    ShowWindow(st->h_portal, SW_HIDE);
    ShowWindow(st->h_portal_alt, SW_HIDE);
    for (i = 0; i < 1; i++)
        ShowWindow(st->h_instr[i], SW_HIDE);
    ShowWindow(st->h_step2, SW_HIDE);
    ShowWindow(st->h_client, SW_HIDE);
    ShowWindow(st->h_tenant, SW_HIDE);
    ShowWindow(st->h_connect, SW_HIDE);
    ShowWindow(st->h_mirror_label, SW_HIDE);
    ShowWindow(st->h_mirror, SW_HIDE);

    ShowWindow(st->h_step3, SW_SHOWNORMAL);
    ShowWindow(st->h_uri, SW_SHOWNORMAL);
    ShowWindow(st->h_openlogin, SW_SHOWNORMAL);
    ShowWindow(st->h_codelabel, SW_SHOWNORMAL);
    ShowWindow(st->h_code, SW_SHOWNORMAL);
    ShowWindow(st->h_status, SW_SHOWNORMAL);
    ShowWindow(st->h_settings, SW_SHOWNORMAL);

    st->phase = 1;
    st->status_error = 0;
    SetWindowTextW(st->h_status, L"Requesting device code...");
    (void)hwnd;
}

/* Показать/скрыть инструкцию по чекбоксу. Поток окна. */

/* Применить код устройства/URI/срок: обновить static-и и запустить
 * обратный отсчёт. Поток окна. */
static void od_apply_code(HWND hwnd, OD_SETUP_STATE* st,
                          const WCHAR* code, const WCHAR* uri,
                          int expires_min)
{
    WCHAR buf[128];
    int mins = (expires_min > 0) ? expires_min : 15;

    if (uri != NULL && uri[0] != L'\0')
        lstrcpynW(st->cur_uri, uri,
                  (int)(sizeof(g_st.cur_uri) / sizeof(WCHAR)));
    SetWindowTextW(st->h_code, (code != NULL) ? code : L"");
    SetWindowTextW(st->h_uri, st->cur_uri);
    od_copy_to_clipboard(hwnd, code);   /* код уже в буфере — осталось вставить */

    KillTimer(hwnd, OD_TIMER_ID);
    st->secs_left = mins * 60;
    st->status_error = 0;
    wsprintfW(buf, L"Waiting for sign-in... %d min left", mins);
    SetWindowTextW(st->h_status, buf);
    SetTimer(hwnd, OD_TIMER_ID, 1000, NULL);

    ShowWindow(st->h_retry, SW_HIDE);
    ShowWindow(st->h_cancel, SW_SHOWNORMAL);
    EnableWindow(st->h_cancel, TRUE);
}

/* Открыть текущую страницу входа. Поток окна. */
static void od_open_login_uri(HWND hwnd, OD_SETUP_STATE* st)
{
    WCHAR uri[OD_URL_MAX];

    lstrcpynW(uri, st->cur_uri, (int)(sizeof(uri) / sizeof(WCHAR)));
    if (uri[0] != L'\0')
        od_open_url(hwnd, uri);
}

/* ------------------------------------------------------------------ */
/* Worker: od_auth_login в отдельном потоке                            */
/* ------------------------------------------------------------------ */
static DWORD WINAPI od_login_worker(LPVOID param)
{
    HWND hwnd = (HWND)param;
    int ok;

    ok = od_auth_login();

    /* od_get_error() потоково-локален: рабочий поток обязан передать текст окну. */
    if (!ok)
        od_log(OD_LOG_ERROR, L"setup: sign-in failed: %ls", od_get_error());

    /* Постим ТОЛЬКО в окно своей попытки (параметр потока), а не в st->hwnd:
     * пока шёл вход, мастер могли закрыть и открыть заново — чужое окно не должно
     * получить наш результат. */
    hwnd = (HWND)param;
    if (hwnd != NULL && IsWindow(hwnd)) {
        WCHAR* err = ok ? NULL : od_dup_w(od_get_error());
        if (!PostMessageW(hwnd, WM_OD_RESULT, (WPARAM)ok, (LPARAM)err))
            free(err);
    }
    SetEvent(g_st.ev_worker_done);
    return 0;
}

/* Запустить worker (или перезапустить при «Повторить»). Поток окна. */
static void od_start_worker(HWND hwnd, OD_SETUP_STATE* st)
{
    HANDLE h;

    ResetEvent(st->ev_worker_done);
    ResetEvent(st->ev_cancel);
    st->cancel_req = FALSE;
    st->worker_active = TRUE;

    h = CreateThread(NULL, 0, od_login_worker, (LPVOID)hwnd, 0, NULL);
    if (h != NULL) {
        CloseHandle(h);   /* worker живёт дальше; результат — через PostMessage */
    } else {
        st->worker_active = FALSE;
        st->status_error = 1;
        SetWindowTextW(st->h_status, L"Could not start the sign-in thread");
        od_log(OD_LOG_ERROR, L"setup: CreateThread failed: %lu",
               (unsigned long)GetLastError());
    }
}

/* ------------------------------------------------------------------ */
/* Обработчики кнопок (поток окна)                                     */
/* ------------------------------------------------------------------ */
static void od_on_connect(HWND hwnd, OD_SETUP_STATE* st)
{
    WCHAR cid[128];
    int sel;
    const WCHAR* tenant;

    GetWindowTextW(st->h_client, cid, (int)(sizeof(cid) / sizeof(WCHAR)));
    od_trim_w(cid);

    if (!od_valid_guid(cid)) {
        st->status_error = 1;
        SetWindowTextW(st->h_status,
            L"Client ID must be a GUID like 12345678-abcd-1234-1234-1234567890123");
        SetFocus(st->h_client);
        return;
    }

    sel = (int)SendMessageW(st->h_tenant, CB_GETCURSEL, 0, 0);
    tenant = (sel >= 0 && sel < 3) ? g_tenants[sel] : g_tenants[0];

    if (!od_auth_save_client(cid, tenant)) {
        st->status_error = 1;
        SetWindowTextW(st->h_status, od_get_error());
        return;
    }
    {
        WCHAR mirror[MAX_PATH];
        GetWindowTextW(st->h_mirror, mirror, MAX_PATH);
        od_trim_w(mirror);
        if (!od_config_save_value(L"MirrorDir", mirror))
            od_log(OD_LOG_ERROR, L"setup: MirrorDir not saved");
        od_mirror_apply(hwnd, st->mirror_old, mirror);
        lstrcpynW(st->mirror_old, mirror, MAX_PATH);
    }
    if (g_settings_only) {           /* только настройки: закрыть после сохранения */
        st->result = TRUE;
        DestroyWindow(hwnd);
        return;
    }
    od_log(OD_LOG_INFO, L"setup: Client ID saved, starting sign-in");

    od_enter_step3(hwnd, st);
    od_start_worker(hwnd, st);
}

static void od_on_retry(HWND hwnd, OD_SETUP_STATE* st)
{
    st->phase = 1;
    st->cancel_req = FALSE;
    st->status_error = 0;
    ShowWindow(st->h_retry, SW_HIDE);
    ShowWindow(st->h_cancel, SW_SHOWNORMAL);
    EnableWindow(st->h_cancel, TRUE);
    SetWindowTextW(st->h_status, L"Retrying sign-in...");
    od_start_worker(hwnd, st);
}

/* «Отмена» / WM_CLOSE. Поток окна. */
static void od_on_cancel(HWND hwnd, OD_SETUP_STATE* st)
{
    SetEvent(st->ev_cancel);

    if (st->phase == 1 && st->worker_active) {
        /* worker ещё работает: пометить отмену, дождаться WM_OD_RESULT */
        st->cancel_req = TRUE;
        st->status_error = 0;
        SetWindowTextW(st->h_status, L"Cancelling...");
        EnableWindow(st->h_cancel, FALSE);
    } else {
        /* worker нет (шаги 1-2, режим B — вход в чужом потоке, результат) */
        st->result = FALSE;
        DestroyWindow(hwnd);
    }
}

/* ------------------------------------------------------------------ */
/* Окно: создание                                                      */
/* ------------------------------------------------------------------ */
static HWND od_create_wnd(HWND parent, int mode_b)
{
    OD_SETUP_STATE* st = &g_st;
    WNDCLASSEXW wc;
    RECT r;
    HWND hwnd;
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    DWORD ex    = WS_EX_WINDOWEDGE | ((parent != NULL) ? 0 : WS_EX_TOPMOST);

    EnterCriticalSection(&st->cs);
    if (g_cls == 0) {
        memset(&wc, 0, sizeof(wc));
        wc.cbSize        = sizeof(wc);
        wc.style         = 0;
        wc.lpfnWndProc   = od_wnd_proc;
        wc.cbWndExtra    = 2 * sizeof(LONG_PTR) * 2;  /* шрифты окна */
        wc.hInstance     = GetModuleHandleW(NULL);
        wc.hIcon         = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
        wc.hCursor       = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"TCOneDriveSetupWnd";
        g_cls = RegisterClassExW(&wc);
    }
    LeaveCriticalSection(&st->cs);
    if (g_cls == 0) {
        od_set_error(L"setup: RegisterClassExW: %lu",
                     (unsigned long)GetLastError());
        return NULL;
    }

    r.left = 0;
    r.top = 0;
    r.right = OD_WIN_CX;
    r.bottom = OD_WIN_CY;
    AdjustWindowRect(&r, style, FALSE);

    EnterCriticalSection(&st->cs);
    st->mode_b = mode_b;          /* читается в WM_CREATE */
    LeaveCriticalSection(&st->cs);

    {
        WCHAR title[256];
        _snwprintf(title, 255, L"OneDrive %ls - Total Commander", OD_VERSION);
        title[255] = 0;
        hwnd = CreateWindowExW(ex, (LPCWSTR)MAKEINTATOM(g_cls), title,
                               style, CW_USEDEFAULT, CW_USEDEFAULT,
                               r.right - r.left, r.bottom - r.top,
                               parent, NULL, GetModuleHandleW(NULL),
                               (LPVOID)st);
    }
    if (hwnd == NULL) {
        od_set_error(L"setup: CreateWindowExW: %lu",
                     (unsigned long)GetLastError());
        return NULL;
    }
    EnterCriticalSection(&st->cs);
    st->hwnd = hwnd;
    st->wnd_tid = GetCurrentThreadId();
    LeaveCriticalSection(&st->cs);
    return hwnd;
}

/* ------------------------------------------------------------------ */
/* Оконная процедура                                                   */
/* ------------------------------------------------------------------ */
static LRESULT CALLBACK od_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam,
                                    LPARAM lParam)
{
    OD_SETUP_STATE* st = (OD_SETUP_STATE*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    /* Сообщения от старых worker'ов не должны попадать в новое окно: если это
     * окно уже не активное (st->hwnd != hwnd), служебные сообщения игнорируем.
     * Массив_od код/результат содержат malloc-строки — освобождаем и уходим. */
    if (st != NULL && (msg == WM_OD_CODE || msg == WM_OD_RESULT) && st->hwnd != hwnd) {
        if (msg == WM_OD_CODE) {
            OD_CODE_MSG* m = (OD_CODE_MSG*)lParam;
            if (m != NULL) { free(m->code); free(m->uri); free(m); }
        } else {
            free((WCHAR*)lParam);
        }
        return 0;
    }

    switch (msg) {
    case WM_CREATE: {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)lParam;
        st = (OD_SETUP_STATE*)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)st);
        od_fonts_create(hwnd);
        od_create_controls(hwnd, st);
        if (st->mode_b)
            od_enter_step3(hwnd, st);   /* режим B сразу на шаге 3 */
        return 0;
    }

    case WM_COMMAND: {
        int id   = LOWORD(wParam);
        int code = HIWORD(wParam);

        if (st == NULL)
            break;
        switch (id) {
        case IDC_PORTAL:
            od_open_url(hwnd, OD_PORTAL_URL);
            return 0;
        case IDC_SETTINGS:
            /* только когда вход не идёт (иначе отмена — через Cancel/Retry) */
            if (!st->worker_active)
                od_enter_setup(hwnd, st);
            return 0;
        case IDC_PORTAL_ALT:
            od_open_url(hwnd, OD_PORTAL_ALT);
            return 0;
        case IDC_URILINK:
            if (code == STN_CLICKED)
                od_open_login_uri(hwnd, st);
            return 0;
        case IDC_OPENLOGIN:
            od_open_login_uri(hwnd, st);
            return 0;
        case IDC_CONNECT:
            od_on_connect(hwnd, st);
            return 0;
        case IDC_RETRY:
            od_on_retry(hwnd, st);
            return 0;
        case IDC_DONE:
            st->result = TRUE;
            DestroyWindow(hwnd);
            return 0;
        case IDC_CANCEL:
            od_on_cancel(hwnd, st);
            return 0;
        default:
            break;
        }
        break;
    }

    case WM_TIMER:
        if (st != NULL && wParam == OD_TIMER_ID && st->phase == 1 &&
            st->secs_left > 0) {
            WCHAR buf[128];
            st->secs_left--;
            if (st->secs_left > 0)
                wsprintfW(buf, L"Waiting for sign-in... %d min left",
                          (st->secs_left + 59) / 60);
            else
                lstrcpynW(buf, L"Device code expired", 128);
            SetWindowTextW(st->h_status, buf);
        }
        return 0;

    case WM_OD_CODE: {
        /* payload — malloc-копии строк; освобождаем здесь (поток окна) */
        OD_CODE_MSG* m = (OD_CODE_MSG*)lParam;
        if (st != NULL && m != NULL) {
            od_apply_code(hwnd, st, m->code, m->uri, m->expires_min);
        }
        if (m != NULL) {
            free(m->code);
            free(m->uri);
            free(m);
        }
        return 0;
    }

    case WM_OD_RESULT: {
        int ok = (int)wParam;
        WCHAR* err = (WCHAR*)lParam;   /* malloc-копия от worker (или NULL) */
        if (st == NULL || st->phase != 1) {
            free(err);
            return 0;                 /* повторный done()/worker — игнорируем */
        }
        KillTimer(hwnd, OD_TIMER_ID);
        if (ok) {
            WCHAR buf[MAX_PATH + 64];
            st->phase = 2;
            st->result = TRUE;
            st->status_error = 0;
            SetWindowTextW(st->h_status, L"Done! OneDrive is connected.");
            wsprintfW(buf, L"Configuration: %s", g_cfg.ini_path);
            SetWindowTextW(st->h_cfg, buf);
            ShowWindow(st->h_cfg, SW_SHOW);
            ShowWindow(st->h_retry, SW_HIDE);
            ShowWindow(st->h_cancel, SW_HIDE);
            ShowWindow(st->h_done, SW_SHOWNORMAL);
            SetFocus(st->h_done);
        } else if (st->cancel_req) {
            st->result = FALSE;
            DestroyWindow(hwnd);      /* отмена: worker уже завершился */
        } else {
            st->phase = 2;
            st->status_error = 1;
            SetWindowTextW(st->h_status, (err != NULL && err[0]) ? err
                             : (st->cancel_req ? L"Cancelled" : L"Unknown error"));
            od_log(OD_LOG_INFO, L"setup: status shown: %ls", (err != NULL) ? err : L"(none)");
            ShowWindow(st->h_cfg, SW_HIDE);
            ShowWindow(st->h_done, SW_HIDE);
            ShowWindow(st->h_retry, SW_SHOWNORMAL);
            SetFocus(st->h_retry);
        }
        free(err);
        return 0;
    }

    case WM_CLOSE:
        if (st != NULL)
            od_on_cancel(hwnd, st);
        return 0;

    case WM_CTLCOLORSTATIC: {
        HDC  hdc  = (HDC)wParam;
        HWND hctl = (HWND)lParam;
        if (st == NULL)
            break;
        SetBkColor(hdc, GetSysColor(COLOR_BTNFACE));
        if (hctl == st->h_uri) {
            SetTextColor(hdc, RGB(0, 51, 153));          /* «ссылка» */
        } else if (hctl == st->h_status && st->status_error) {
            SetTextColor(hdc, RGB(192, 0, 0));           /* ошибка красным */
        } else {
            SetTextColor(hdc, GetSysColor(COLOR_WINDOWTEXT));
        }
        return (LRESULT)(INT_PTR)GetSysColorBrush(COLOR_BTNFACE);
    }

    case WM_DESTROY:
        KillTimer(hwnd, OD_TIMER_ID);
        if (st != NULL) {
            BOOL active;
            EnterCriticalSection(&st->cs);
            active = (st->hwnd == hwnd);
            if (active) {
                st->hwnd = NULL;
                st->wnd_tid = 0;
            }
            LeaveCriticalSection(&st->cs);
            if (active) {
                /* гарантия: wait() живого входа больше не блокируется;
                 * неактивное окно отмену не ставит (см. od_setup_run) */
                SetEvent(st->ev_cancel);
            }
        }
        od_fonts_delete(hwnd);
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }

    /* Сообщения «осиротевшего» окна (пересоздание мастера поверх живого
     * окна режима B): не трогаем состояние нового окна. */
    if (st != NULL && st->hwnd != hwnd)
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ------------------------------------------------------------------ */
/* Режим B: поток окна кода                                            */
/* ------------------------------------------------------------------ */
static DWORD WINAPI od_wnd_thread(LPVOID param)
{
    OD_WND_ARG* arg = (OD_WND_ARG*)param;
    MSG msg;
    HWND hwnd;

    hwnd = od_create_wnd(NULL, TRUE);
    od_log(OD_LOG_INFO, L"setup: code window thread: hwnd=0x%Ix err=%lu",
           (UINT_PTR)hwnd, hwnd ? 0ul : (unsigned long)GetLastError());
    if (hwnd != NULL) {
        ShowWindow(hwnd, SW_SHOWNORMAL);
        UpdateWindow(hwnd);
        od_apply_code(hwnd, &g_st, arg->code, arg->uri, arg->expires_min);
        SetEvent(g_st.ev_ready);
        while (GetMessageW(&msg, NULL, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    } else {
        od_log(OD_LOG_ERROR, L"setup: code window not created");
    }
    free(arg);
    SetEvent(g_st.ev_wnd_gone);
    return 0;
}

/* ------------------------------------------------------------------ */
/* OD_AUTH_UI                                                          */
/* ------------------------------------------------------------------ */

/* show_code: показать окно с кодом (ровно один раз на попытку входа;
 * вызывается из потока, выполняющего od_auth_login). */
static int od_ui_show_code(void* ctx, const WCHAR* user_code,
                           const WCHAR* verification_uri, int expires_min)
{
    OD_SETUP_STATE* st = (OD_SETUP_STATE*)ctx;
    OD_CODE_MSG* m;
    HWND hwnd;
    BOOL posted = FALSE;
    int mins = (expires_min > 0) ? expires_min : 15;

    od_setup_ensure();

    /* Отмена относится к КОНКРЕТНОЙ попытке. Новая попытка (в т.ч. фоновый вход
     * после закрытого мастером) начинается с чистого состояния: иначе один Cancel
     * навсегда блокировал бы все последующие входы. */
    st->cancel_req = FALSE;
    if (st->ev_cancel != NULL)
        ResetEvent(st->ev_cancel);
    st->attempt++;

    /* Окно уже есть (режим A или retry режима B): только обновить его. */
    m = (OD_CODE_MSG*)malloc(sizeof(*m));
    if (m == NULL) {
        od_set_error(L"setup: out of memory for sign-in code");
        return 0;
    }
    m->code = od_dup_w((user_code != NULL) ? user_code : L"");
    m->uri  = od_dup_w((verification_uri != NULL) ? verification_uri : L"");
    if (m->code == NULL || m->uri == NULL) {
        free(m->code);
        free(m->uri);
        free(m);
        od_set_error(L"setup: out of memory for sign-in code");
        return 0;
    }
    m->expires_min = mins;

    EnterCriticalSection(&st->cs);
    hwnd = st->hwnd;
    if (hwnd != NULL)
        posted = PostMessageW(hwnd, WM_OD_CODE, 0, (LPARAM)m);
    LeaveCriticalSection(&st->cs);

    od_log(OD_LOG_INFO, L"setup: show_code: existing hwnd=0x%Ix posted=%d",
           (UINT_PTR)hwnd, posted ? 1 : 0);
    if (posted)
        return 1;
    free(m->code);
    free(m->uri);
    free(m);

    /* Окна нет (вход из чужого потока): создать его в новом потоке. */
    {
        OD_WND_ARG* arg;
        HANDLE h;

        arg = (OD_WND_ARG*)malloc(sizeof(*arg));
        if (arg == NULL) {
            od_set_error(L"setup: out of memory for code window");
            return 0;
        }
        lstrcpynW(arg->code, (user_code != NULL) ? user_code : L"",
                  (int)(sizeof(arg->code) / sizeof(WCHAR)));
        lstrcpynW(arg->uri,
                  (verification_uri != NULL && verification_uri[0] != L'\0')
                      ? verification_uri : L"https://microsoft.com/devicelogin",
                  (int)(sizeof(arg->uri) / sizeof(WCHAR)));
        arg->expires_min = mins;

        ResetEvent(st->ev_ready);
        ResetEvent(st->ev_wnd_gone);
        h = CreateThread(NULL, 0, od_wnd_thread, arg, 0, NULL);
        if (h == NULL) {
            free(arg);
            od_set_error(L"setup: code window CreateThread failed: %lu",
                         (unsigned long)GetLastError());
            return 0;
        }
        CloseHandle(h);

        /* Ждём показа окна (или его смерти) с периодическим опросом. */
        for (;;) {
            HANDLE hs[2];
            DWORD w;

            hs[0] = st->ev_ready;
            hs[1] = st->ev_wnd_gone;
            w = WaitForMultipleObjects(2, hs, FALSE, 250);
            if (w == WAIT_OBJECT_0)
                return 1;
            if (w == WAIT_OBJECT_0 + 1 || w == WAIT_FAILED)
                return 0;
            /* WAIT_TIMEOUT: продолжаем опрос */
        }
    }
}

/* wait: подождать ms на событии отмены. 0 = пользователь отменил. */
static int od_ui_wait(void* ctx, DWORD ms)
{
    OD_SETUP_STATE* st = (OD_SETUP_STATE*)ctx;

    od_setup_ensure();
    if (st->ev_cancel == NULL) {
        Sleep(ms);     /* без события отмены: просто ждём */
        return 1;
    }
    return (WaitForSingleObject(st->ev_cancel, ms) == WAIT_OBJECT_0) ? 0 : 1;
}

/* done: результат попытки в окно (если оно живо). */
static void od_ui_done(void* ctx, int success)
{
    OD_SETUP_STATE* st = (OD_SETUP_STATE*)ctx;
    HWND hwnd;

    od_setup_ensure();
    EnterCriticalSection(&st->cs);
    hwnd = st->hwnd;
    if (hwnd != NULL)
        PostMessageW(hwnd, WM_OD_RESULT, (WPARAM)success, 0);
    LeaveCriticalSection(&st->cs);
    od_log(OD_LOG_DEBUG, L"setup: done(success=%d)", success);
}

/* ------------------------------------------------------------------ */
/* Публичный API                                                       */
/* ------------------------------------------------------------------ */

/* Единый UI авторизации: показывает код устройства внутри мастера.
 * Потокобезопасно (INIT_ONCE + g_st.cs). */
const OD_AUTH_UI* od_setup_ui(void)
{
    od_setup_ensure();
    return &g_ui;
}

/* Ждать событие, продолжая перекачивать сообщения потока (используется
 * od_setup_run-ом после разрушения окна, пока жив worker). */
static void od_pump_wait(HANDLE ev)
{
    MSG msg;

    if (ev == NULL)
        return;
    for (;;) {
        DWORD w = MsgWaitForMultipleObjects(1, &ev, FALSE, INFINITE,
                                            QS_ALLINPUT);
        if (w == WAIT_OBJECT_0)
            return;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT)
                return;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (w == WAIT_FAILED)
            return;
        /* WAIT_TIMEOUT / новый ввод: продолжаем */
    }
}

/* Режим A: модальный мастер в вызывающем потоке.
 * 1 = подключено (токен получен), 0 = отмена/закрытие/ошибка. */
int od_setup_run(HWND parent)
{
    OD_SETUP_STATE* st;
    HWND hwnd;
    MSG msg;
    BOOL parent_enabled = FALSE;

    od_config_load();
    od_setup_ensure();
    st = &g_st;

    EnterCriticalSection(&st->cs);
    st->mode_b = FALSE;
    st->hwnd = NULL;        /* зависшее окно режима B более не активно */
    st->phase = OD_PHASE_12;
    st->cancel_req = FALSE;
    st->worker_active = FALSE;
    st->result = FALSE;
    st->status_error = 0;
    LeaveCriticalSection(&st->cs);
    if (st->ev_cancel != NULL)
        ResetEvent(st->ev_cancel);
    if (st->ev_worker_done != NULL)
        ResetEvent(st->ev_worker_done);

    hwnd = od_create_wnd(parent, FALSE);
    od_log(OD_LOG_INFO, L"setup: wizard window: hwnd=0x%Ix, thread=%lu",
           (UINT_PTR)hwnd, (unsigned long)GetCurrentThreadId());
    if (hwnd == NULL) {     /* od_set_error уже заполнена */
        g_settings_only = FALSE;
        return 0;
    }

    if (parent != NULL && IsWindow(parent)) {
        parent_enabled = IsWindowEnabled(parent);
        if (parent_enabled)
            EnableWindow(parent, FALSE);
    }

    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);
    if (g_settings_only) {             /* только настройки: шаги 1-2, кнопка Save */
        od_enter_setup(hwnd, st);
        SetWindowTextW(st->h_connect, L"Save");
        SetWindowTextW(st->h_step1, L"Settings: Client ID, tenant, local mirror folder");
        SetFocus(st->h_mirror);
    }
    /* ClientId уже известен (вшит по умолчанию или сохранён) — сразу к входу. */
    else if (g_cfg.client_id[0] != 0) {
        od_enter_step3(hwnd, st);
        od_start_worker(hwnd, st);
    } else
        SetFocus(st->h_client);

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (parent != NULL && parent_enabled && IsWindow(parent))
        EnableWindow(parent, TRUE);

    /* Worker мог пережить окно (отмена при живом od_auth_login):
     * дождаться его завершения, перекачивая сообщения. */
    if (st->worker_active)
        od_pump_wait(st->ev_worker_done);

    od_log(OD_LOG_INFO, L"setup: wizard finished, result=%d", st->result ? 1 : 0);
    g_settings_only = FALSE;
    return st->result ? 1 : 0;
}

int od_setup_run_settings(HWND parent)
{
    g_settings_only = TRUE;
    return od_setup_run(parent);
}
