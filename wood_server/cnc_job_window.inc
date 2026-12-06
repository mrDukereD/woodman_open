// cnc_job_window.inc - окно задания GRBL в хосте `wood_server cnc` (включается в cnc_mode.inc внутри namespace cncmode).
// Живёт в своём потоке с собственным циклом сообщений, не зависит от Corel: закрыли/уронили Corel - окно остаётся и
// показывает ход задания; из него можно поставить на паузу и остановить. Тексты присылает DLL в job_start
// (title, txtCancel, txtStopping, txtDone, txtClose); хост языков не знает.
// Успех/отмена: итог виден ~2.5 с и окно закрывается само. Срыв (потеря связи, ALARM): остаётся с текстом ошибки и
// кнопкой «Закрыть» - пока окно открыто, хост не выходит.

struct JobTexts
{
    std::wstring title = L"G-code", cancel = L"Cancel", stopping = L"Stopping...", done = L"Done", close = L"Close";
};

static HWND g_jw = nullptr, g_jwLabel = nullptr, g_jwBar = nullptr, g_jwPause = nullptr, g_jwCancel = nullptr;
static HANDLE g_jwThread = nullptr, g_jwReady = nullptr;
static std::shared_ptr<GrblJob> g_jwJob;
static JobTexts g_jwTx;
static std::atomic<bool> g_jwOpen{ false };
static DWORD g_jwDoneTick = 0;
static const UINT WM_JW_CLOSE = WM_APP + 21;
static const wchar_t* kJwClass = L"WoodmanCncHostJob";

static void jwShowFinal(GrblJob& job)
{
    g_jwDoneTick = GetTickCount();
    EnableWindow(g_jwPause, FALSE);
    EnableWindow(g_jwCancel, TRUE);
    SetWindowTextW(g_jwCancel, g_jwTx.close.c_str());
    SetWindowTextW(g_jwPause, L"");
    std::wstring t;
    if (job.failed.load())
    {
        std::lock_guard<std::mutex> g(job.mx);
        t = GrblU2W(job.lastError);
    }
    else if (job.cancelled.load()) t = g_jwTx.cancel;
    else t = g_jwTx.done;
    if (!job.failed.load() && !job.cancelled.load()) SendMessageW(g_jwBar, PBM_SETPOS, job.totalExec, 0);
    SetWindowTextW(g_jwLabel, t.c_str());
}

static LRESULT CALLBACK jwProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    std::shared_ptr<GrblJob> job = g_jwJob;
    switch (m)
    {
    case WM_COMMAND:
        if (!job) return 0;
        if (LOWORD(w) == 1001)                      // Отмена, а после конца задания - Закрыть
        {
            if (job->done.load()) { DestroyWindow(h); return 0; }
            GrblJobCancel(g_link, *job);
            SetWindowTextW(g_jwLabel, g_jwTx.stopping.c_str());
            EnableWindow(g_jwCancel, FALSE);
            EnableWindow(g_jwPause, FALSE);
            logf("job: cancel from window");
        }
        else if (LOWORD(w) == 1002 && !job->done.load() && !job->cancelled.load())
        {
            if (job->sd && !job->sdStarted.load()) return 0;                 // SD: пока грузится файл, паузы нет
            bool p = !job->paused.load();
            GrblJobPause(g_link, *job, p);
            SetWindowTextW(g_jwPause, p ? L"▶" : L"❚❚");
            logf("job: %s from window", p ? "pause" : "resume");
        }
        return 0;
    case WM_TIMER:
        if (!job) return 0;
        if (!job->done.load())
        {
            if (!job->cancelled.load())
            {
                if (job->sd)                                                   // SD: подпись и процент ведёт поток задания
                {
                    std::wstring lb;
                    { std::lock_guard<std::mutex> g(job->mx); lb = job->label; }
                    SetWindowTextW(g_jwLabel, lb.c_str());
                    SendMessageW(g_jwBar, PBM_SETPOS, job->barPos.load(), 0);
                    EnableWindow(g_jwPause, job->sdStarted.load() ? TRUE : FALSE);
                }
                else
                {
                    wchar_t b[128];
                    swprintf(b, _countof(b), L"%d / %d  (ok=%d)", job->execNum.load(), job->totalExec, job->okCount.load());
                    SetWindowTextW(g_jwLabel, b);
                    SendMessageW(g_jwBar, PBM_SETPOS, job->execNum.load(), 0);
                }
            }
        }
        else
        {
            if (!g_jwDoneTick) jwShowFinal(*job);
            else if (!job->failed.load() && GetTickCount() - g_jwDoneTick > 2500) DestroyWindow(h);
        }
        return 0;
    case WM_CLOSE:
        if (job && job->done.load()) DestroyWindow(h);       // пока задание идёт - крестика нет, только Отмена
        return 0;
    case WM_JW_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static DWORD WINAPI jwThread(LPVOID)
{
    INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_PROGRESS_CLASS };
    InitCommonControlsEx(&icc);
    HINSTANCE hi = GetModuleHandleW(nullptr);
    WNDCLASSW wc = {};
    wc.lpfnWndProc = jwProc;
    wc.hInstance = hi;
    wc.lpszClassName = kJwClass;
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    const int W = 400, H = 140;
    g_jw = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kJwClass, g_jwTx.title.c_str(), WS_POPUP | WS_CAPTION,
                           (GetSystemMetrics(SM_CXSCREEN) - W) / 2, (GetSystemMetrics(SM_CYSCREEN) - H) / 3, W, H,
                           nullptr, nullptr, hi, nullptr);
    HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    g_jwLabel = CreateWindowExW(0, L"STATIC", L"0 / 0", WS_CHILD | WS_VISIBLE | SS_LEFT, 16, 10, W - 32, 20, g_jw, nullptr, hi, nullptr);
    g_jwBar = CreateWindowExW(0, PROGRESS_CLASSW, L"", WS_CHILD | WS_VISIBLE | PBS_SMOOTH, 16, 36, W - 32, 18, g_jw, nullptr, hi, nullptr);
    int total = g_jwJob ? g_jwJob->totalExec : 1;
    SendMessageW(g_jwBar, PBM_SETRANGE32, 0, total > 0 ? total : 1);
    g_jwPause = CreateWindowExW(0, L"BUTTON", L"❚❚", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP, W / 2 - 160, 68, 140, 30, g_jw, (HMENU)1002, hi, nullptr);
    g_jwCancel = CreateWindowExW(0, L"BUTTON", g_jwTx.cancel.c_str(), WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP, W / 2 + 20, 68, 140, 30, g_jw, (HMENU)1001, hi, nullptr);
    SendMessageW(g_jwLabel, WM_SETFONT, (WPARAM)font, TRUE);
    SendMessageW(g_jwPause, WM_SETFONT, (WPARAM)font, TRUE);
    SendMessageW(g_jwCancel, WM_SETFONT, (WPARAM)font, TRUE);
    if (g_jwJob && g_jwJob->sd) EnableWindow(g_jwPause, FALSE);       // до запуска файла паузы нет
    SetTimer(g_jw, 1, 250, nullptr);
    g_jwDoneTick = 0;
    ShowWindow(g_jw, SW_SHOWNOACTIVATE);
    g_jwOpen.store(true);
    SetEvent(g_jwReady);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    g_jw = nullptr;
    g_jwOpen.store(false);
    return 0;
}

// Открыть окно для задания (прежнее, если ещё висит с ошибкой, закрывается).
static void jwStart(const std::shared_ptr<GrblJob>& job, const JobTexts& tx)
{
    if (g_jwThread)
    {
        if (g_jw) PostMessageW(g_jw, WM_JW_CLOSE, 0, 0);
        WaitForSingleObject(g_jwThread, 3000);
        CloseHandle(g_jwThread);
        g_jwThread = nullptr;
    }
    g_jwJob = job;
    g_jwTx = tx;
    if (!g_jwReady) g_jwReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ResetEvent(g_jwReady);
    g_jwThread = CreateThread(nullptr, 0, jwThread, nullptr, 0, nullptr);
    if (g_jwThread) WaitForSingleObject(g_jwReady, 3000);
}
