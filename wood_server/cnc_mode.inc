// Режим `wood_server cnc` - хост связи со станком GRBL (USB и Wi-Fi telnet). Отдельный процесс того же exe.
// Зачем: Corel не висит на коротких командах (порт держит хост, статус "?" опрашивается в фоне), а задание (этап 2)
// переживёт закрытие/падение Corel. Решения - Repo\todo_cnc.txt, раздел «ТРАНСПОРТ GRBL ВНЕ COREL».
//
// Связь с main.dll - именованный пайп \\.\pipe\woodman_cnc_<SessionId>: одно соединение = один запрос, строка
// плоского JSON (GrblArgs) -> строка JSON (GrblResult). Ключ "cmd" - команда, "waitMs" - сколько ждать ответ.
// Команды: hello, status, disconnect, shutdown, reset_cancel, resume_warm (протокол 4: 0x9E, пауза warmMs в хосте, "~"; статус warmPending) + все короткие GRBL из grbl_link (ping, position, move,
// jog_start, jog_cancel, reset, origin, start, stop, pause, pulse, home, zprobe, grbl_read, grbl_write, unlock, raw_line).
// Wi-Fi (controller=grbl-wifi, ip, port): те же команды и то же потоковое задание поверх telnet-сокета (одно открытое
// соединение на хост); job_start с sdJob=1 - SD-задание FluidNC: файл по HTTP на карту, $SD/Run, слежение (grbl_link GrblJobRunSd).
// Задание (протокол 2): job_start (поле gcode - весь G-code; title/txtCancel/txtStopping/txtDone/txtClose - тексты окна),
// job_state (счётчики, состояние, ошибка), job_pause / job_resume / job_cancel. Поток задания - grbl_link (GrblJobRun),
// окно - cnc_job_window.inc. Пока задание идёт, порт принадлежит ему: short-команды получают cnc_err_busy, кроме
// position (кэш), stop/pause (= отмена), start/jog_cancel/raw_line с real-time байтом; хост не выходит.
// Порт обслуживает один поток с очередью; байты реального времени (! ~ 0x18 0x85) идут мимо очереди (GrblRtWrite).
// Подписку проверяет DLL ДО пересылки. Подключается из main.cpp после fonts_mode.inc.
#include <memory>
#include <cstdarg>
#include "grbl/grbl_link.h"

namespace cncmode {

static const int kProto = 4;                      // версия протокола пайпа (DLL сверяет в hello); 2 - команды job_*, 3 - Wi-Fi и SD-задание, 4 - resume_warm, stopOnError, ping "занят"
static const DWORD kIdleExitMs = 180000;          // N = 3 мин без запросов -> отпустить порт и выйти
static const DWORD kPollMs = 250;                 // опрос "?"
static const DWORD kCacheFreshMs = 500;           // статус из кэша, пока он свежее

struct Job
{
    std::string cmd;
    GrblArgs args;
    GrblResult res;
    int rc = 0;
    HANDLE done = nullptr;
    Job() { done = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    ~Job() { if (done) CloseHandle(done); }
};

static GrblLink g_link;
static CRITICAL_SECTION g_qcs;
static std::vector<std::shared_ptr<Job> > g_queue;
static HANDLE g_qev = nullptr;
static std::atomic<bool> g_busy{ false };
static std::atomic<LONG64> g_lastReq{ 0 };
static std::atomic<bool> g_quit{ false };

struct Cache
{
    bool valid = false;
    DWORD tick = 0;
    double x = 0, y = 0, z = 0;
    bool fx = false, fy = false, fz = false;
    std::string line;
};
static CRITICAL_SECTION g_cacheCs;
static Cache g_cache;

static void logf(const char* fmt, ...)
{
    static CRITICAL_SECTION cs;
    static bool init = false;
    if (!init) { InitializeCriticalSection(&cs); init = true; }
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(msg, sizeof(msg), _TRUNCATE, fmt, ap);
    va_end(ap);
    EnterCriticalSection(&cs);
    FILE* f = nullptr;
    CreateDirectoryW(L"C:\\Temp", nullptr);
    if (_wfopen_s(&f, L"C:\\Temp\\woodman_cnc_host.log", L"ab") == 0 && f)
    {
        SYSTEMTIME st; GetLocalTime(&st);
        fprintf(f, "%02d:%02d:%02d.%03d [%lu] %s\r\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                (unsigned long)GetCurrentThreadId(), msg);
        fclose(f);
    }
    LeaveCriticalSection(&cs);
}

static void cacheInvalidate()
{
    EnterCriticalSection(&g_cacheCs);
    g_cache.valid = false;
    LeaveCriticalSection(&g_cacheCs);
}

static void cacheSet(const std::string& line, double x, double y, double z, bool fx, bool fy, bool fz)
{
    EnterCriticalSection(&g_cacheCs);
    g_cache.valid = true;
    g_cache.tick = GetTickCount();
    g_cache.x = x; g_cache.y = y; g_cache.z = z;
    g_cache.fx = fx; g_cache.fy = fy; g_cache.fz = fz;
    g_cache.line = line;
    LeaveCriticalSection(&g_cacheCs);
}

static void touch() { g_lastReq.store((LONG64)GetTickCount64()); }

// ---------- задание (этап 2): поток G-code в хосте, переживает Corel ----------
static CRITICAL_SECTION g_jobCs;
static std::shared_ptr<GrblJob> g_job;            // последнее задание (после конца остаётся до следующего job_start)
static std::atomic<bool> g_jobActive{ false };    // задание идёт: порт принадлежит ему, поток порта не опрашивает

static std::string g_jobTitle;                    // заголовок окна задания (для панели после перезапуска Corel), под g_jobCs

static std::shared_ptr<GrblJob> jobGet()
{
    EnterCriticalSection(&g_jobCs);
    std::shared_ptr<GrblJob> j = g_job;
    LeaveCriticalSection(&g_jobCs);
    return j;
}

#include "cnc_job_window.inc"

// ---------- resume_warm (протокол 4): прогрев нагрева после паузы живёт в хосте, переживает Corel и «Отключиться» ----------
// Пауза пенорезки гасит нагрев (0x9E в Hold). resume_warm: 0x9E (нагрев снова), ждать warmMs в своём потоке, затем "~".
// Отмена ожидания: stop/pause/job_pause (снова 0x9E - нагрев выключить), job_cancel/reset (0x18 сам гасит), новый resume_warm.
// disconnect во время прогрева откладывается: порт закроется после "~".
static CRITICAL_SECTION g_warmCs;
static bool g_warmPending = false;                // под g_warmCs
static LONG g_warmGen = 0;                        // под g_warmCs: номер ожидания, старый поток при несовпадении выходит
static DWORD g_warmEnd = 0;                       // под g_warmCs: GetTickCount() конца прогрева
static bool g_warmDisconnect = false;             // под g_warmCs: был disconnect - закрыть порт после "~"

static bool warmIsPending() { EnterCriticalSection(&g_warmCs); bool p = g_warmPending; LeaveCriticalSection(&g_warmCs); return p; }

static void warmCancel(bool spindleOff)
{
    EnterCriticalSection(&g_warmCs);
    ++g_warmGen;
    bool was = g_warmPending;
    g_warmPending = false;
    g_warmDisconnect = false;
    if (was && spindleOff) { unsigned char b = 0x9E; GrblRtWrite(g_link, &b, 1); }
    LeaveCriticalSection(&g_warmCs);
    if (was) logf("resume_warm: cancelled%s", spindleOff ? " (0x9E: heat off)" : "");
}

static DWORD WINAPI warmThread(LPVOID p)
{
    LONG gen = (LONG)(INT_PTR)p;
    for (;;)
    {
        EnterCriticalSection(&g_warmCs);
        bool stale = gen != g_warmGen;
        bool due = (LONG)(GetTickCount() - g_warmEnd) >= 0;
        LeaveCriticalSection(&g_warmCs);
        if (stale || g_quit.load()) return 0;
        if (due) break;
        Sleep(50);
    }
    EnterCriticalSection(&g_warmCs);
    if (gen != g_warmGen) { LeaveCriticalSection(&g_warmCs); return 0; }
    auto j = jobGet();
    if (g_jobActive.load() && j && !j->done.load() && !j->cancelled.load()) GrblJobPause(g_link, *j, false);   // "~" + paused=false
    else { unsigned char b = '~'; GrblRtWrite(g_link, &b, 1); }
    g_warmPending = false;
    bool disc = g_warmDisconnect;
    g_warmDisconnect = false;
    LeaveCriticalSection(&g_warmCs);
    logf("resume_warm: warm-up done, '~' sent%s", disc ? ", deferred disconnect" : "");
    if (disc && !g_jobActive.load()) { GrblLinkClose(g_link); cacheInvalidate(); }
    return 0;
}

static int warmStart(const GrblArgs& a, GrblResult& r)
{
    if (!CncGrblDevIsOpen(g_link.dev)) return r.fail(L"cnc_err_com", L"GRBL: порт не открыт");
    int ms = a.getInt("warmMs", 0);
    if (ms < 0) ms = 0;
    if (ms > 300000) ms = 300000;
    EnterCriticalSection(&g_warmCs);
    if (!g_warmPending)                           // нагрев уже включён предыдущим resume_warm - повторный 0x9E его бы выключил
    {
        unsigned char b = 0x9E;
        if (!GrblRtWrite(g_link, &b, 1)) { LeaveCriticalSection(&g_warmCs); return r.fail(L"cnc_err_com", L"GRBL: не удалось отправить 0x9E"); }
    }
    LONG gen = ++g_warmGen;
    g_warmPending = true;
    g_warmDisconnect = false;
    g_warmEnd = GetTickCount() + (DWORD)ms;
    LeaveCriticalSection(&g_warmCs);
    HANDLE t = CreateThread(nullptr, 0, warmThread, (LPVOID)(INT_PTR)gen, 0, nullptr);
    if (!t) { warmCancel(true); return r.fail(L"cnc_err_internal", L"GRBL: ошибка создания потока прогрева"); }
    CloseHandle(t);
    logf("resume_warm: 0x9E sent, wait %d ms then '~'", ms);
    r.setB("warmPending", true);
    r.setI("warmMs", ms);
    return r.success();
}

// ---------- опрос "?" в фоне ----------
static void pollStatus()
{
    if (!CncGrblDevIsOpen(g_link.dev)) { cacheInvalidate(); return; }
    std::wstring err;
    if (!CncGrblSerialWrite(g_link.dev, "?", 1, err))
    {
        logf("poll: write failed (%s), port closed", GrblW2U(err).c_str());
        GrblLinkClose(g_link);
        cacheInvalidate();
        return;
    }
    DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < 150)
    {
        std::string line;
        if (!CncGrblSerialReadLine(g_link.dev, line, 50)) continue;
        if (!line.empty() && line[0] == '<')
        {
            double x, y, z; bool fx, fy, fz;
            GrblParseStatusPos(line, x, y, z, fx, fy, fz);
            cacheSet(line, x, y, z, fx, fy, fz);
            return;
        }
    }
}

// ---------- задание: запуск и поток ----------
static DWORD WINAPI jobThread(LPVOID p)
{
    std::shared_ptr<GrblJob>* sp = (std::shared_ptr<GrblJob>*)p;
    std::shared_ptr<GrblJob> job = *sp;
    delete sp;
    logf("job: start, %d lines to run%s", job->totalExec, job->sd ? " (SD file via Wi-Fi)" : "");
    int rc = job->sd ? GrblJobRunSd(g_link, *job) : GrblJobRun(g_link, *job);
    {
        std::lock_guard<std::mutex> g(job->mx);
        logf("job: end rc=%d cancelled=%d sent=%d ok=%d err=%d%s%s", rc, (int)job->cancelled.load(), job->execNum.load(),
             job->okCount.load(), job->errCount.load(), job->lastError.empty() ? "" : " last=", job->lastError.c_str());
    }
    if (job->failed.load())
    {
        std::lock_guard<std::mutex> g(job->mx);
        if (job->errCode == "cnc_err_com") GrblLinkClose(g_link);       // связь мертва - порт переоткроется
    }
    cacheInvalidate();
    touch();
    g_jobActive.store(false);
    return 0;
}

// Имя файла на SD-карте: только [A-Za-z0-9_.-], до 40 знаков; иначе "woodman.nc".
static std::string sdSafeName(const std::string& in)
{
    std::string out;
    for (size_t i = 0; i < in.size() && out.size() < 40; ++i)
    {
        char c = in[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')
            out.push_back(c);
    }
    if (out.empty() || out[0] == '.') out = "woodman.nc";
    return out;
}

// SD-задание: станок должен стоять (Idle) - загрузка во время движения FluidNC может отбить, запуск поверх чужого файла - тем более.
static bool sdCheckIdle(GrblResult& r)
{
    CncGrblSerialPurgeRx(g_link.dev);
    std::string statusLine;
    std::wstring e;
    if (CncGrblSerialWrite(g_link.dev, "?", 1, e))
    {
        DWORD t0 = GetTickCount();
        while (GetTickCount() - t0 < 1500)
        {
            std::string line;
            if (!CncGrblSerialReadLine(g_link.dev, line, 100)) { if (g_link.dev.s == INVALID_SOCKET) break; continue; }
            if (!line.empty() && line[0] == '<') { statusLine = line; break; }
        }
    }
    if (statusLine.empty())
    {
        GrblLinkClose(g_link);
        return r.fail(L"cnc_err_timeout", L"GRBL: нет ответа <status>") != 0;
    }
    std::string state;
    double pct = -1.0;
    CncGrblParseStatus(statusLine, state, pct);
    if (state != "Idle") return r.fail(L"cnc_err_busy", L"GRBL: станок не в Idle (" + GrblU2W(state) + L")") != 0;
    return true;
}

static int startJob(const GrblArgs& a, GrblResult& r)
{
    bool wifi = GrblIsWifi(a);
    bool sd = wifi && a.getBool("sdJob", false);
    auto it = a.kv.find("gcode");
    if (it == a.kv.end() || it->second.empty()) return r.fail(L"cnc_err_job_empty", L"GRBL: нет данных G-code");
    auto job = std::make_shared<GrblJob>();
    if (!GrblJobSplit(it->second, *job)) return r.fail(L"cnc_err_job_empty", L"GRBL: нет исполняемых строк");
    job->stopOnError = a.getBool("stopOnError", false);      // "1": первая error:N срывает задание (hold + 0x18)
    if (wifi && a.text("ip").empty()) return r.fail(L"cnc_err_no_ip", L"ip is required");
    std::wstring err;
    if (!GrblLinkEnsureOpen(g_link, a, r, err)) return r.fail(err);
    if (sd)
    {
        if (!sdCheckIdle(r)) return 0;
        job->sd = true;
        job->sdName = sdSafeName(GrblW2U(a.text("sdFileName")));
        job->sdData = it->second;
        job->lines.clear();
        job->lines.shrink_to_fit();
        job->totalExec = 100;                    // у SD-задания execNum = процент
        job->host = a.text("ip");
        job->telnetPort = GrblWifiTelnetPort(a);
        job->httpPort = a.getInt("httpPort", 80);
        if (job->httpPort <= 0 || job->httpPort > 65535) job->httpPort = 80;
        job->txtCheck = a.text("txtCheck");
        job->txtUpload = a.text("txtUpload");
        job->txtRun = a.text("txtRun");
        job->txtHold = a.text("txtHold");
        job->txtLinkLost = a.text("txtLinkLost");
        job->txtStopping = a.text("sdStopping");
        job->label = job->txtCheck;
        r.setSu("sdFile", "/" + job->sdName);
    }
    CncGrblSerialPurgeRx(g_link.dev);
    job->onStatus = [](const std::string& line) {
        double x, y, z; bool fx, fy, fz;
        GrblParseStatusPos(line, x, y, z, fx, fy, fz);
        cacheSet(line, x, y, z, fx, fy, fz);
    };
    JobTexts tx;
    if (a.has("title")) tx.title = a.text("title");
    if (a.has("txtCancel")) tx.cancel = a.text("txtCancel");
    if (a.has("txtStopping")) tx.stopping = a.text("txtStopping");
    if (a.has("txtDone")) tx.done = a.text("txtDone");
    if (a.has("txtClose")) tx.close = a.text("txtClose");

    EnterCriticalSection(&g_jobCs);
    g_job = job;
    g_jobTitle = GrblW2U(tx.title);
    LeaveCriticalSection(&g_jobCs);
    cacheInvalidate();
    g_jobActive.store(true);
    jwStart(job, tx);
    HANDLE t = CreateThread(nullptr, 0, jobThread, new std::shared_ptr<GrblJob>(job), 0, nullptr);
    if (!t)
    {
        g_jobActive.store(false);
        job->done.store(true);
        if (g_jw) PostMessageW(g_jw, WM_JW_CLOSE, 0, 0);
        return r.fail(L"cnc_err_internal", L"GRBL: ошибка создания потока задания");
    }
    CloseHandle(t);
    r.setI("totalExec", job->totalExec);
    r.setI("lines", (int)job->lines.size());
    logf("job_start: %d exec lines, %d bytes", job->totalExec, (int)it->second.size());
    return r.success();
}

static void fillJobState(GrblResult& r, GrblJob& j)
{
    r.setB("jobActive", g_jobActive.load());
    r.setB("jobDone", j.done.load());
    r.setB("jobPaused", j.paused.load());
    r.setB("jobCancelled", j.cancelled.load());
    r.setB("jobFailed", j.failed.load());
    r.setB("jobSd", j.sd);
    if (j.sd) r.setSu("sdFile", "/" + j.sdName);
    r.setI("jobPhase", j.phase.load());
    r.setI("execNum", j.execNum.load());
    r.setI("totalExec", j.totalExec);
    r.setI("okCount", j.okCount.load());
    r.setI("errCount", j.errCount.load());
    r.setI("inflight", j.inflightBytes.load());
    char ms = j.machState.load();
    r.setSu("machState", ms ? std::string(1, ms) : std::string());
    EnterCriticalSection(&g_jobCs);
    std::string ttl = g_jobTitle;
    LeaveCriticalSection(&g_jobCs);
    r.setSu("jobTitle", ttl);
    std::lock_guard<std::mutex> g(j.mx);
    r.setSu("jobError", j.lastError);
    r.setSu("jobErrCode", j.errCode);
}

// ---------- поток порта ----------
static DWORD WINAPI portThread(LPVOID)
{
    DWORD lastPoll = 0;
    while (!g_quit.load())
    {
        WaitForSingleObject(g_qev, 50);
        for (;;)
        {
            std::shared_ptr<Job> j;
            EnterCriticalSection(&g_qcs);
            if (!g_queue.empty()) { j = g_queue.front(); g_queue.erase(g_queue.begin()); }
            LeaveCriticalSection(&g_qcs);
            if (!j) break;

            if (g_jobActive.load())             // порт у задания: опоздавшие в очередь команды не выполняем
            {
                j->rc = j->res.fail(L"cnc_err_busy", L"GRBL: идёт задание");
                SetEvent(j->done);
                continue;
            }
            DWORD t0 = GetTickCount();
            g_busy.store(true);
            if (j->cmd == "job_start")
            {
                j->rc = startJob(j->args, j->res);
            }
            else if (j->cmd == "disconnect")
            {
                GrblLinkClose(g_link);
                cacheInvalidate();
                j->res.setB("portOpen", false);
                j->rc = j->res.success();
            }
            else
            {
                j->rc = GrblRunShort(g_link, j->cmd, j->args, j->res);
                if (j->cmd == "position" && j->rc)
                {
                    double x = 0, y = 0, z = 0;
                    auto get = [&](const char* k, double& v) { auto it = j->res.kv.find(k); if (it == j->res.kv.end()) return false; v = atof(it->second.v.c_str()); return true; };
                    bool fx = get("x", x), fy = get("y", y), fz = get("z", z);
                    cacheSet(std::string(), x, y, z, fx, fy, fz);
                }
                else if (j->cmd != "position") cacheInvalidate();   // состояние станка могло смениться
            }
            g_busy.store(false);
            logf("%s rc=%d %lu ms%s%s", j->cmd.c_str(), j->rc, (unsigned long)(GetTickCount() - t0),
                 j->rc ? "" : " err=", j->rc ? "" : j->res.error.c_str());
            SetEvent(j->done);
            lastPoll = GetTickCount();
        }
        if (!g_jobActive.load() && GetTickCount() - lastPoll >= kPollMs)
        {
            lastPoll = GetTickCount();
            pollStatus();
        }
    }
    return 0;
}

static std::shared_ptr<Job> enqueue(const std::string& cmd, const GrblArgs& a)
{
    auto j = std::make_shared<Job>();
    j->cmd = cmd;
    j->args = a;
    EnterCriticalSection(&g_qcs);
    g_queue.push_back(j);
    LeaveCriticalSection(&g_qcs);
    SetEvent(g_qev);
    return j;
}

static GrblResult runViaQueue(const std::string& cmd, const GrblArgs& a, DWORD waitMs)
{
    auto j = enqueue(cmd, a);
    if (WaitForSingleObject(j->done, waitMs) != WAIT_OBJECT_0)
    {
        GrblResult r;
        r.fail(L"cnc_err_timeout", L"GRBL: хост не успел ответить (команда продолжает выполняться)");
        return r;
    }
    return j->res;
}

// ---------- обработка запроса ----------
static GrblResult handleCore(const GrblArgs& a);

// Пока идёт задание, КАЖДЫЙ ответ несёт его состояние (jobActive, execNum, totalExec, jobPaused, jobTitle ...):
// заново открытый Corel узнаёт о задании из первого же ответа (hello, position, ping, "?" из консоли).
static GrblResult handle(const GrblArgs& a)
{
    GrblResult r = handleCore(a);
    // Прогрев resume_warm виден в КАЖДОМ ответе (в т.ч. raw_line "?"): панель после перезапуска Corel подхватывает и снимает его по этому полю.
    if (r.kv.find("warmPending") == r.kv.end()) r.setB("warmPending", warmIsPending());
    if (g_jobActive.load())
    {
        if (r.kv.find("jobPhase") == r.kv.end())
            if (auto j = jobGet()) fillJobState(r, *j);
        // «станок занят» из-за задания - отдельный код: панель скажет «идёт задание», а не «нужно состояние Idle»
        if (!r.ok && r.errCode == "cnc_err_busy") r.errCode = "cnc_err_job_running";
    }
    return r;
}

static GrblResult handleCore(const GrblArgs& a)
{
    GrblResult r;
    std::string cmd = GrblW2U(a.text("cmd"));
    std::transform(cmd.begin(), cmd.end(), cmd.begin(), [](unsigned char c) { return (char)tolower(c); });
    DWORD waitMs = (DWORD)a.getInt("waitMs", 20000);
    if (waitMs < 500) waitMs = 500;
    if (waitMs > 120000) waitMs = 120000;
    touch();

    // идущий прогрев (resume_warm) отменяют Стоп/Пауза/сброс/новый прогрев
    if (cmd == "stop" || cmd == "pause" || cmd == "job_pause") warmCancel(true);       // нагрев снова выключить (0x9E)
    else if (cmd == "job_cancel" || cmd == "reset") warmCancel(false);                // 0x18 гасит нагрев сам

    if (cmd == "hello")
    {
        r.setB("warmPending", warmIsPending());
        r.setI("proto", kProto);
        r.setI("pid", (int)GetCurrentProcessId());
        r.setSu("build", std::string(__DATE__ " " __TIME__));
        r.setB("portOpen", CncGrblDevIsOpen(g_link.dev));
        r.setB("busy", g_busy.load());
        return r.success(), r;
    }
    if (cmd == "status")
    {
        r.setB("portOpen", CncGrblDevIsOpen(g_link.dev));
        r.setB("busy", g_busy.load());
        r.setI("stage", g_link.stage.load());
        r.setB("jobActive", g_jobActive.load());
        r.setB("warmPending", warmIsPending());
        if (auto j = jobGet()) fillJobState(r, *j);
        EnterCriticalSection(&g_cacheCs);
        if (g_cache.valid)
        {
            r.setI("ageMs", (int)(GetTickCount() - g_cache.tick));
            if (g_cache.fx) r.setD("x", g_cache.x);
            if (g_cache.fy) r.setD("y", g_cache.y);
            if (g_cache.fz) r.setD("z", g_cache.z);
            r.setSu("line", g_cache.line);
        }
        LeaveCriticalSection(&g_cacheCs);
        return r.success(), r;
    }
    if (cmd == "shutdown")
    {
        if (g_jobActive.load() || warmIsPending()) { r.fail(L"cnc_err_busy", L"GRBL: идёт задание или прогрев"); return r; }
        g_quit.store(true);
        r.success();
        return r;
    }
    if (cmd == "job_state")
    {
        auto j = jobGet();
        if (!j) { r.setB("jobActive", false); r.setB("jobNone", true); return r.success(), r; }
        fillJobState(r, *j);
        return r.success(), r;
    }
    if (cmd == "job_pause" || cmd == "job_resume" || cmd == "job_cancel")
    {
        auto j = jobGet();
        if (!j || j->done.load() || !g_jobActive.load()) { r.fail(L"cnc_err_internal", L"GRBL: нет идущего задания"); return r; }
        if (cmd == "job_cancel") GrblJobCancel(g_link, *j);
        else GrblJobPause(g_link, *j, cmd == "job_pause");
        logf("%s (pipe)", cmd.c_str());
        return r.success(), r;
    }
    if (cmd == "job_start")
    {
        if (g_jobActive.load()) { r.fail(L"cnc_err_busy", L"GRBL: задание уже идёт"); return r; }
        return runViaQueue(cmd, a, waitMs);
    }
    if (cmd == "reset_cancel")
    {
        g_link.cancel.store(true);
        r.success();
        return r;
    }
    if (cmd == "resume_warm")
    {
        warmStart(a, r);
        return r;
    }
    if (cmd == "disconnect")
    {
        if (g_jobActive.load()) { r.fail(L"cnc_err_busy", L"GRBL: идёт задание"); return r; }
        EnterCriticalSection(&g_warmCs);
        bool warm = g_warmPending;
        if (warm) g_warmDisconnect = true;     // прогрев переживает «Отключиться»: порт закроется после "~"
        LeaveCriticalSection(&g_warmCs);
        if (warm)
        {
            r.setB("portOpen", true);
            r.setB("warmPending", true);
            logf("disconnect deferred: warm-up pending");
            return r.success(), r;
        }
        g_link.abort.store(true);          // долгая команда в работе - оборвать
        return runViaQueue(cmd, a, waitMs);
    }
    // position: из кэша, если он свежий; пока порт занят долгой командой - из кэша любого возраста
    if (cmd == "position")
    {
        bool have = false;
        Cache c;
        EnterCriticalSection(&g_cacheCs);
        c = g_cache;
        have = g_cache.valid;
        LeaveCriticalSection(&g_cacheCs);
        DWORD age = have ? GetTickCount() - c.tick : 0;
        if (have && (age < kCacheFreshMs || g_busy.load() || g_jobActive.load()) && (c.fx || c.fy || c.fz))
        {
            r.setI("sent", 1);
            r.setI("received", (int)c.line.size());
            if (c.fx) r.setD("x", c.x);
            if (c.fy) r.setD("y", c.y);
            if (c.fz) r.setD("z", c.z);
            r.setB("foundPos", true);
            r.setB("cached", true);
            r.setI("ageMs", (int)age);
            return r.success(), r;
        }
        if (g_busy.load() || g_jobActive.load())
        {
            r.fail(L"cnc_err_busy", L"GRBL: станок занят командой");
            return r;
        }
    }

    // Идёт задание: порт у него. Real-time байты - сразу (мимо очереди), остальное отклоняем.
    if (g_jobActive.load())
    {
        auto j = jobGet();
        if (cmd == "stop" || cmd == "pause")                  // Стоп из панели = Отмена задания (только остановка: поток задания шлёт 0x18, без $X и без возврата в ноль)
        {
            if (j) GrblJobCancel(g_link, *j);
            r.setI("sent", 1);
            r.setI("received", 0);
            return r.success(), r;
        }
        if (cmd == "start" && j && j->paused.load())          // "~" после паузы окна/кнопки - продолжить задание
        {
            GrblJobPause(g_link, *j, false);
            r.setI("sent", 1);
            r.setI("received", 0);
            return r.success(), r;
        }
        if (cmd == "start" || cmd == "jog_cancel")
        {
            unsigned char b = cmd == "start" ? (unsigned char)'~' : (unsigned char)0x85;
            GrblRtWrite(g_link, &b, 1);
            r.setI("sent", 1);
            r.setI("received", 0);
            return r.success(), r;
        }
        if (cmd == "raw_line")                                 // из консоли - только real-time байты
        {
            std::string line = GrblW2U(a.text("line"));
            char rt = 0;
            if (line == "?" || line == "!" || line == "~") rt = line[0];
            else if (line == "^X" || line == "^x" || _stricmp(line.c_str(), "ctrl-x") == 0 || _stricmp(line.c_str(), "0x18") == 0) rt = 0x18;
            else if (_stricmp(line.c_str(), "0x9E") == 0 || _stricmp(line.c_str(), "spindle_toggle") == 0) rt = (char)0x9E;
            if (!rt) { r.fail(L"cnc_err_busy", L"GRBL: идёт задание, команда не отправлена"); return r; }
            if (rt == '?')                                      // порт у задания, оно само опрашивает "?": отдаём последний статус из кэша
            {
                std::string cl;
                EnterCriticalSection(&g_cacheCs);
                if (g_cache.valid) cl = g_cache.line;
                LeaveCriticalSection(&g_cacheCs);
                r.setSu("reply", cl);
                r.setI("sent", 1);
                r.setI("received", (int)cl.size());
                return r.success(), r;
            }
            GrblRtWrite(g_link, &rt, 1);
            r.setSu("reply", std::string());
            r.setI("sent", 1);
            return r.success(), r;
        }
        r.fail(L"cnc_err_busy", L"GRBL: идёт задание");
        return r;
    }

    // real-time байты мимо очереди (порт уже открыт): "~" cycle start, 0x85 отмена jog
    if (cmd == "start" || cmd == "jog_cancel")
    {
        unsigned char b = cmd == "start" ? (unsigned char)'~' : (unsigned char)0x85;
        if (GrblRtWrite(g_link, &b, 1))
        {
            r.setI("sent", 1);
            r.setI("received", 0);
            return r.success(), r;
        }
    }
    // Стоп: "!" сразу, не дожидаясь очереди; долгую команду в работе обрываем
    if (cmd == "stop" || cmd == "pause")
    {
        unsigned char b = '!';
        GrblRtWrite(g_link, &b, 1);
        if (g_busy.load()) g_link.abort.store(true);
    }
    if (cmd == "reset" || cmd == "ping" || cmd == "position" || cmd == "move" || cmd == "jog_start" || cmd == "origin" ||
        cmd == "start" || cmd == "jog_cancel" || cmd == "stop" || cmd == "pause" || cmd == "pulse" || cmd == "home" ||
        cmd == "zprobe" || cmd == "grbl_read" || cmd == "grbl_write" || cmd == "unlock" || cmd == "raw_line" || cmd == "test")
        return runViaQueue(cmd, a, waitMs);

    r.fail(L"cnc_err_unsupported_cmd", L"GRBL: команда не поддерживается: " + GrblU2W(cmd));
    return r;
}

// ---------- пайп ----------
static std::wstring pipeName()
{
    DWORD sid = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    return L"\\\\.\\pipe\\woodman_cnc_" + std::to_wstring(sid);
}

static DWORD WINAPI connThread(LPVOID p)
{
    HANDLE h = (HANDLE)p;
    std::string req;
    char buf[4096];
    DWORD t0 = GetTickCount();
    bool gotLine = false;
    // job_start несёт G-code целиком (до десятков МБ): ищем конец строки только в новом куске, а не во всём запросе
    while (GetTickCount() - t0 < 30000 && req.size() < (96u << 20))
    {
        DWORD n = 0;
        if (!ReadFile(h, buf, sizeof(buf), &n, nullptr) || n == 0) break;
        req.append(buf, n);
        if (memchr(buf, '\n', n)) { gotLine = true; break; }
    }
    GrblResult res;
    GrblArgs args;
    if (!gotLine || !GrblArgsFromJson(req.substr(0, req.find('\n')), args))
        res.fail(L"cnc_err_internal", L"bad request");
    else
        res = handle(args);
    std::string out = GrblResultToJson(res) + "\n";
    DWORD wr = 0;
    WriteFile(h, out.data(), (DWORD)out.size(), &wr, nullptr);
    FlushFileBuffers(h);
    DisconnectNamedPipe(h);
    CloseHandle(h);
    return 0;
}

static DWORD WINAPI pipeThread(LPVOID)
{
    std::wstring name = pipeName();
    while (!g_quit.load())
    {
        HANDLE h = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            PIPE_UNLIMITED_INSTANCES, 1 << 16, 1 << 16, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) { logf("CreateNamedPipe failed %lu", GetLastError()); Sleep(500); continue; }
        BOOL c = ConnectNamedPipe(h, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
        if (!c) { CloseHandle(h); continue; }
        HANDLE t = CreateThread(nullptr, 0, connThread, h, 0, nullptr);
        if (t) CloseHandle(t); else { DisconnectNamedPipe(h); CloseHandle(h); }
    }
    return 0;
}

// ---------- сбой самого хоста: 0x18, чтобы станок не остался с включённым шпинделем/лазером ----------
static void emergencyReset()
{
    HANDLE h = g_link.dev.h;
    if (h != INVALID_HANDLE_VALUE)
    {
        char b = 0x18;
        DWORD w = 0;
        WriteFile(h, &b, 1, &w, nullptr);
    }
}

static LONG WINAPI crashFilter(EXCEPTION_POINTERS* ep)
{
    emergencyReset();
    logf("CRASH 0x%08lX, sent 0x18", (unsigned long)(ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0));
    return EXCEPTION_EXECUTE_HANDLER;
}

static BOOL WINAPI ctrlHandler(DWORD type)
{
    if (type == CTRL_SHUTDOWN_EVENT || type == CTRL_LOGOFF_EVENT)
    {
        emergencyReset();
        logf("session end (%lu), sent 0x18", (unsigned long)type);
    }
    return FALSE;
}

// ---------- жизнь: нет Corel ~10 с или 3 мин без запросов (этап 2: идущее задание держит процесс) ----------
static void lifeLoop()
{
    bool seenCorel = false;
    int gone = 0;
    DWORD lastCheck = 0;
    while (!g_quit.load())
    {
        Sleep(500);
        ULONGLONG now = GetTickCount64();
        LONG64 lr = g_lastReq.load();
        // идёт задание или открыто окно задания (с ошибкой): не выходить, при любом Corel
        if (g_jobActive.load() || g_jwOpen.load() || warmIsPending()) { gone = 0; continue; }
        if (!g_busy.load() && lr && now - (ULONGLONG)lr > kIdleExitMs) { logf("exit: idle"); break; }
        if (GetTickCount() - lastCheck < 5000) continue;
        lastCheck = GetTickCount();
        if (corelRunning()) { seenCorel = true; gone = 0; continue; }
        if (seenCorel && ++gone >= 2) { logf("exit: Corel closed"); break; }
    }
}

static int run(int, wchar_t**)
{
    HANDLE mx = CreateMutexW(nullptr, TRUE, L"Local\\woodman_cnc_host");
    if (!mx || GetLastError() == ERROR_ALREADY_EXISTS) return 0;     // хост уже есть
    InitializeCriticalSection(&g_qcs);
    InitializeCriticalSection(&g_cacheCs);
    InitializeCriticalSection(&g_jobCs);
    InitializeCriticalSection(&g_warmCs);
    g_qev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_link.keepOpen = true;
    SetUnhandledExceptionFilter(crashFilter);
    SetConsoleCtrlHandler(ctrlHandler, TRUE);
    touch();
    logf("cnc host started, proto %d, build " __DATE__ " " __TIME__, kProto);

    HANDLE tp = CreateThread(nullptr, 0, portThread, nullptr, 0, nullptr);
    HANDLE tpipe = CreateThread(nullptr, 0, pipeThread, nullptr, 0, nullptr);
    if (!tp || !tpipe) { logf("threads failed"); return 1; }
    lifeLoop();

    g_quit.store(true);
    SetEvent(g_qev);
    WaitForSingleObject(tp, 3000);            // дать потоку порта закончить текущую команду
    GrblLinkClose(g_link);                     // отпустить порт
    logf("cnc host exit");
    ReleaseMutex(mx);
    ExitProcess(0);
    return 0;
}

} // namespace cncmode
