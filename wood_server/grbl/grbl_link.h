// grbl_link - связь со станком GRBL (USB COM / Wi-Fi telnet): устройство, открытие порта, короткие команды.
// ОДИН исходник на двоих: компилируется и в wood_server (режим `cnc`, хост станка), и в main.dll
// (запасной прямой путь, когда хост не запустился; плюс поток задания, который пока живёт в DLL).
// Ни IDispatch, ни окон здесь нет: обработчики берут плоский словарь GrblArgs и пишут в GrblResult.
// Подробности и решения - Repo\todo_cnc.txt, раздел «ТРАНСПОРТ GRBL ВНЕ COREL».
//
// Перед включением этого файла подключить <winsock2.h> и <windows.h> (в таком порядке).
#pragma once
#include <string>
#include <map>
#include <vector>
#include <atomic>
#include <mutex>
#include <functional>

// ---------------------------------------------------------------------------------------------
// Словарь аргументов и результата
// ---------------------------------------------------------------------------------------------
std::string  GrblW2U(const std::wstring& w);
std::wstring GrblU2W(const std::string& s);

struct GrblArgs
{
    std::map<std::string, std::string> kv;      // UTF-8 ключ -> значение (числа и флаги текстом, точка как разделитель)

    void set(const std::string& k, const std::string& v) { kv[k] = v; }
    void setW(const std::string& k, const std::wstring& v) { kv[k] = GrblW2U(v); }
    void setInt(const std::string& k, int v) { kv[k] = std::to_string(v); }
    void setBool(const std::string& k, bool v) { kv[k] = v ? "1" : "0"; }
    void setDouble(const std::string& k, double v);

    bool has(const std::string& k) const { return kv.find(k) != kv.end(); }
    std::wstring text(const std::string& k) const;                // обрезанная по краям строка, пусто если нет
    int  getInt(const std::string& k, int def) const;
    bool getBool(const std::string& k, bool def) const;
    bool getDouble(const std::string& k, double& out) const;      // false - ключа нет или не число
};

struct GrblVal { char t = 's'; std::string v; };                  // t: 's' строка, 'i' целое, 'd' дробное, 'b' флаг

struct GrblResult
{
    bool ok = false;
    std::string error;                           // UTF-8, как раньше английский/русский запасной текст
    std::string errCode;                         // cnc_err_*
    std::string debug;                           // строки через \r\n
    std::map<std::string, GrblVal> kv;           // sent, received, x, y, z, foundPos, reply, a_<имя> ...

    void setS(const std::string& k, const std::wstring& v) { kv[k] = GrblVal{ 's', GrblW2U(v) }; }
    void setSu(const std::string& k, const std::string& v) { kv[k] = GrblVal{ 's', v }; }
    void setI(const std::string& k, int v) { kv[k] = GrblVal{ 'i', std::to_string(v) }; }
    void setD(const std::string& k, double v);
    void setB(const std::string& k, bool v) { kv[k] = GrblVal{ 'b', v ? "1" : "0" }; }
    bool getI(const std::string& k, int& out) const;
    void addDebug(const std::wstring& line);
    void addDebugA(const std::string& line);

    int fail(const wchar_t* code, const std::wstring& err);       // как CncFailCode: возвращает 0
    int fail(const std::wstring& err) { return fail(nullptr, err); }
    int success();                                                // возвращает 1
};

// Плоский JSON: объект «строка -> строка». Результат кодирует тип значения префиксом "t:".
std::string GrblArgsToJson(const GrblArgs& a);
bool        GrblArgsFromJson(const std::string& js, GrblArgs& a);
std::string GrblResultToJson(const GrblResult& r);
bool        GrblResultFromJson(const std::string& js, GrblResult& r);

// ---------------------------------------------------------------------------------------------
// Журнал GRBL-WIFI: C:\Temp\grbl_wifi_log.txt (пишется только для сокета/HTTP)
// ---------------------------------------------------------------------------------------------
void CncWifiLogA(const std::string& text, bool important = false);
void CncWifiLog(const std::wstring& text, bool important = false);
std::string CncWifiLogEsc(const char* p, size_t n);
void CncWifiLogTx(const char* tag, const char* p, size_t n);
void CncWifiLogRx(std::string& buf, const char* p, size_t n);

// ---------------------------------------------------------------------------------------------
// Устройство: COM-порт (h) ИЛИ telnet-сокет (s)
// ---------------------------------------------------------------------------------------------
struct CncGrblSerialDevice
{
    HANDLE h = INVALID_HANDLE_VALUE;
    SOCKET s = INVALID_SOCKET;
    bool wsa = false;      // этот объект делал WSAStartup -> WSACleanup в Close
    std::string rx;        // принятое из сокета, ещё не разобранное на строки
    int iacSkip = 0;       // сколько байт telnet-согласования ещё выкинуть
    std::string logRx;     // журнал GRBL-WIFI: недописанная строка RX
    DWORD openTick = 0;    // журнал: когда открыт сокет
    bool logDead = false;  // журнал: обрыв уже записан
};

void  CncGrblSerialClose(CncGrblSerialDevice& dev);
bool  CncGrblTcpOpen(CncGrblSerialDevice& dev, const std::wstring& host, int port, int timeoutMs, std::wstring& error);
bool  CncGrblParsePortSpec(const std::wstring& raw, std::wstring& portName, int& baudRate);
// dbg != nullptr - складывать туда строки отладки
bool  CncGrblAutoDetectPort(std::wstring& portName, int& baudRate, std::vector<std::wstring>* dbg);
bool  CncGrblSerialOpen(CncGrblSerialDevice& dev, const std::wstring& portName, int baudRate, std::wstring& error);
bool  CncGrblSerialWrite(CncGrblSerialDevice& dev, const void* data, DWORD len, std::wstring& error);
bool  CncGrblSerialWriteLine(CncGrblSerialDevice& dev, const std::string& line, std::wstring& error);
DWORD CncGrblSerialRead(CncGrblSerialDevice& dev, void* buf, DWORD bufLen, DWORD totalWaitMs);
bool  CncGrblSerialReadLine(CncGrblSerialDevice& dev, std::string& line, DWORD timeoutMs);
void  CncGrblSerialPurgeRx(CncGrblSerialDevice& dev);
bool  CncGrblDevIsOpen(const CncGrblSerialDevice& dev);

bool  GrblIsWifi(const GrblArgs& a);
int   GrblWifiTelnetPort(const GrblArgs& a);
// Открыть порт по аргументам (port/controller/ip/connectTimeoutMs/debugMode); пишет resolvedPort, resolvedBaudRate в r.
bool  GrblOpenDevice(CncGrblSerialDevice& dev, const GrblArgs& a, GrblResult& r, std::wstring& error);

// ---------------------------------------------------------------------------------------------
// Связь с постоянным портом и короткие команды
// ---------------------------------------------------------------------------------------------
struct GrblLink
{
    CncGrblSerialDevice dev;
    bool keepOpen = false;                // хост: порт остаётся открытым между командами; DLL: открыть-выполнить-закрыть
    std::string openKey;                  // для чего открыт порт (порт+контроллер), чужой запрос переоткрывает
    std::string resolvedPort;             // что открыто (для ответа при повторном использовании)
    int resolvedBaud = 0;
    std::atomic<bool> abort{ false };     // оборвать текущую команду (хост: Стоп посреди долгой команды)
    std::atomic<bool> cancel{ false };    // «Отмена» в окне сброса
    std::atomic<int>  stage{ 0 };         // этап сброса: 1 soft reset, 2 unlock, 3 homing, 4 готово
    CRITICAL_SECTION cs;                  // защищает открытие/закрытие и запись real-time байтов
    GrblLink() { InitializeCriticalSection(&cs); }
    ~GrblLink() { DeleteCriticalSection(&cs); }
    GrblLink(const GrblLink&) = delete;
    GrblLink& operator=(const GrblLink&) = delete;
};

void GrblLinkClose(GrblLink& L);                                  // закрыть порт (под cs)
// Байты real-time (! ~ 0x18 0x85 0x9E ...) мимо очереди команд. false - порт не открыт или запись не вышла.
bool GrblRtWrite(GrblLink& L, const void* data, DWORD len);

// Разбор строки статуса "<Idle|MPos:x,y,z|...>": x,y,z и признак, что позиция найдена.
bool GrblParseStatusPos(const std::string& statusLine, double& x, double& y, double& z, bool& fx, bool& fy, bool& fz);

// Выполнить короткую команду (ping, position, move, jog_start, jog_cancel, reset, origin, start, stop, pulse, home,
// zprobe, grbl_read, grbl_write, unlock, raw_line). Возвращает 1 (ok) / 0 (ошибка в r). Неизвестная - ошибка
// cnc_err_unsupported_cmd. Сама НЕ знает ни про подписку, ни про идущее задание.
int GrblRunShort(GrblLink& L, const std::string& cmd, const GrblArgs& a, GrblResult& r);

// Открыть порт (или убедиться, что он уже открыт тем же ключом port/ip) без закрытия после команды: для задания в хосте.
bool GrblLinkEnsureOpen(GrblLink& L, const GrblArgs& a, GrblResult& r, std::wstring& error);

// ---------------------------------------------------------------------------------------------
// Задание: потоковая отправка G-code в GRBL по USB (COM). Живёт в потоке вызывающего (хост `wood_server cnc`).
// Окно RX-буфера GRBL считается БАЙТАМИ (128, с запасом), а не числом строк: очередь длин ушедших строк, каждый
// "ok"/"error" снимает самую старую. Строки уходят с LF (не CR+LF: пустая строка после CR даёт лишний "ok" и
// ломает счёт). Статус "?" опрашивается самим заданием (порт занят), ответы идут в onStatus.
// Состояние читают другие потоки (окно, пайп) - только атомики и мьютекс.
// ---------------------------------------------------------------------------------------------
enum GrblJobPhase { GJ_IDLE = 0, GJ_RUN = 1, GJ_FINISH = 2, GJ_STOPPING = 3, GJ_DONE = 4 };

struct GrblJob
{
    std::vector<std::string> lines;
    int totalExec = 0;                    // исполняемых строк (не пустые и не ';')
    std::atomic<int> phase{ GJ_IDLE };
    std::atomic<bool> cancelled{ false };
    std::atomic<bool> paused{ false };
    bool stopOnError = false;             // первая "error:N" срывает задание (JobFail + hold + 0x18); по умолчанию строка пропускается
    std::atomic<bool> done{ false };
    std::atomic<bool> failed{ false };    // сорвалось не по Отмене (потеря связи, ALARM, сброс станка)
    std::atomic<int> execNum{ 0 };        // отправлено строк
    std::atomic<int> okCount{ 0 };
    std::atomic<int> errCount{ 0 };
    std::atomic<int> inflightBytes{ 0 };
    std::atomic<char> machState{ 0 };     // первая буква состояния из "<Idle|...>": I R H A D C J S
    std::mutex mx;                        // защищает три строки ниже
    std::string lastError;                // последняя "error:N" / причина срыва
    std::string errCode;                  // cnc_err_* при failed
    std::string statusLine;               // последний "<...>"
    std::function<void(const std::string&)> onStatus;   // каждый принятый статус "<...>"

    // SD-задание GRBL по Wi-Fi (FluidNC): файл целиком по HTTP на SD-карту станка, запуск $SD/Run, дальше слежение по telnet.
    // Тогда lines пусты, totalExec = 100 (execNum = процент), подпись окна - label (под mx), barPos - 0..100.
    bool sd = false;
    std::string sdName;                   // "woodman.nc" (на карте - "/woodman.nc")
    std::string sdData;                   // файл целиком
    std::wstring host;                    // ip станка
    int telnetPort = 23;
    int httpPort = 80;
    std::wstring txtCheck, txtUpload, txtRun, txtLinkLost, txtStopping, txtHold;   // тексты ведёт DLL (хост языков не знает)
    std::atomic<bool> sdStarted{ false }; // файл запущен на станке ($SD/Run)
    std::atomic<int> barPos{ 0 };
    std::wstring label;                   // под mx
};

// Разбить G-code на строки, посчитать исполняемые. false - нет исполняемых строк.
bool GrblJobSplit(const std::string& gcode, GrblJob& J);
// Выполнить задание до конца (блокирует поток). Порт L.dev должен быть открыт, это COM. Всегда ставит J.done.
// Возвращает 1, если дошло до конца или отменено; 0 при срыве (J.failed).
int  GrblJobRun(GrblLink& L, GrblJob& J);
// Из других потоков: Отмена ("!" сразу, дальше поток сам: 0x18; без $X и без возврата в ноль) и Пауза/Продолжить
// (пауза = "!" + 0x9E - гасит нагрев/шпиндель; продолжение = "~").
void GrblJobCancel(GrblLink& L, GrblJob& J);
// SD-задание (J.sd): проверка карты, загрузка, запуск, слежение. Порт L.dev - открытый telnet. Блокирует поток, всегда ставит J.done.
int  GrblJobRunSd(GrblLink& L, GrblJob& J);

// SD/HTTP-помощники (общие с DLL). onSent(отправлено, всего) - false прерывает запрос.
bool CncGrblHttp(const std::wstring& host, int port, const wchar_t* verb,
                 const std::wstring& path, const std::wstring& headers,
                 const std::string& head, const std::string* data, const std::string& tail,
                 std::string& respBody, DWORD& status, std::wstring& error,
                 const std::function<bool(size_t, size_t)>& onSent);
bool CncJsonFindValue(const std::string& js, const char* key, size_t from, size_t to, std::string& val, size_t* valEnd);
bool CncParseSizeText(const std::string& s, double& bytes, bool& exact);
bool CncGrblSdFindFile(const std::string& js, const std::string& fileName, double& size, bool& exact);
void CncGrblParseStatus(const std::string& line, std::string& state, double& pct);
std::wstring CncGrblMmSs(DWORD ms);
void GrblJobPause(GrblLink& L, GrblJob& J, bool pause);
