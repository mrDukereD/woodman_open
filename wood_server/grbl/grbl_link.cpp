// grbl_link - см. grbl_link.h. Перенесено из main.dll (cnc.cpp): устройство GRBL, открытие порта, короткие команды.
// Компилируется без pch: и в wood_server, и в main.dll.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <setupapi.h>
#include <winhttp.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <deque>
#include <map>
#include <string>
#include <vector>
#include "grbl_link.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "winhttp.lib")

// ===============================================================================================
// Строки и словарь
// ===============================================================================================
std::string GrblW2U(const std::wstring& w)
{
    std::string u;
    if (w.empty()) return u;
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n > 0)
    {
        u.resize(n);
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &u[0], n, nullptr, nullptr);
    }
    return u;
}

std::wstring GrblU2W(const std::string& s)
{
    std::wstring w;
    if (s.empty()) return w;
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n > 0)
    {
        w.resize(n);
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    }
    return w;
}

static std::wstring TrimW(const std::wstring& s)
{
    size_t b = s.find_first_not_of(L" \t\r\n");
    if (b == std::wstring::npos) return std::wstring();
    size_t e = s.find_last_not_of(L" \t\r\n");
    return s.substr(b, e - b + 1);
}

static std::string FmtDouble(double v)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%.10g", v);
    return buf;
}

void GrblArgs::setDouble(const std::string& k, double v) { kv[k] = FmtDouble(v); }

std::wstring GrblArgs::text(const std::string& k) const
{
    auto it = kv.find(k);
    if (it == kv.end()) return std::wstring();
    return TrimW(GrblU2W(it->second));
}

int GrblArgs::getInt(const std::string& k, int def) const
{
    auto it = kv.find(k);
    if (it == kv.end() || it->second.empty()) return def;
    char* end = nullptr;
    double d = strtod(it->second.c_str(), &end);
    if (end == it->second.c_str()) return def;
    return (int)d;
}

bool GrblArgs::getBool(const std::string& k, bool def) const
{
    auto it = kv.find(k);
    if (it == kv.end() || it->second.empty()) return def;
    const std::string& v = it->second;
    if (v == "1" || v == "true" || v == "True" || v == "TRUE") return true;
    if (v == "0" || v == "false" || v == "False" || v == "FALSE") return false;
    return def;
}

bool GrblArgs::getDouble(const std::string& k, double& out) const
{
    out = 0.0;
    auto it = kv.find(k);
    if (it == kv.end() || it->second.empty()) return false;
    char* end = nullptr;
    double d = strtod(it->second.c_str(), &end);
    if (end == it->second.c_str()) return false;
    out = d;
    return true;
}

void GrblResult::setD(const std::string& k, double v) { kv[k] = GrblVal{ 'd', FmtDouble(v) }; }

bool GrblResult::getI(const std::string& k, int& out) const
{
    auto it = kv.find(k);
    if (it == kv.end()) return false;
    out = atoi(it->second.v.c_str());
    return true;
}

void GrblResult::addDebugA(const std::string& line)
{
    if (line.empty()) return;
    if (!debug.empty()) debug += "\r\n";
    debug += line;
}

void GrblResult::addDebug(const std::wstring& line) { addDebugA(GrblW2U(line)); }

// Коды ошибок по тексту транспорта (подмножество CncErrCodeFromText из cnc.cpp - то, что рождает связь с GRBL).
// Тексты "GRBL TCP ..." порождает CncGrblTcpOpen/Write: правишь текст - правь и разбор.
static const wchar_t* GrblErrCodeFromText(const std::wstring& e)
{
    auto starts = [&](const wchar_t* p) { return e.compare(0, wcslen(p), p) == 0; };
    if (e.empty()) return nullptr;
    if (e == L"ip is empty" || e == L"ip is required") return L"cnc_err_no_ip";
    if (e == L"invalid ip") return L"cnc_err_bad_ip";
    if (e == L"invalid port") return L"cnc_err_bad_port";
    if (starts(L"socket failed") || starts(L"WSAStartup failed")) return L"cnc_err_net";
    if (starts(L"GRBL TCP bad address")) return L"cnc_err_bad_ip";
    if (starts(L"GRBL TCP connect")) return L"cnc_err_wifi_connect";
    if (starts(L"GRBL TCP")) return L"cnc_err_net";
    if (e == L"COM not open") return L"cnc_err_com";
    if (starts(L"WriteFile failed") || starts(L"ReadFile failed")) return L"cnc_err_com";
    return nullptr;
}

int GrblResult::fail(const wchar_t* code, const std::wstring& err)
{
    const wchar_t* resolved = (code && code[0]) ? code : GrblErrCodeFromText(err);
    ok = false;
    error = GrblW2U(err);
    errCode = resolved ? GrblW2U(resolved) : std::string();
    addDebug(L"error: " + err + (resolved ? (L" [" + std::wstring(resolved) + L"]") : std::wstring()));
    return 0;
}

int GrblResult::success()
{
    ok = true;
    error.clear();
    errCode.clear();
    return 1;
}

// ---- плоский JSON ----
static void JsonEsc(std::string& out, const std::string& s)
{
    out.push_back('"');
    for (unsigned char c : s)
    {
        switch (c)
        {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); out += b; }
            else out.push_back((char)c);
        }
    }
    out.push_back('"');
}

static void AppendUtf8(std::string& out, unsigned cp)
{
    if (cp < 0x80) out.push_back((char)cp);
    else if (cp < 0x800) { out.push_back((char)(0xC0 | (cp >> 6))); out.push_back((char)(0x80 | (cp & 0x3F))); }
    else if (cp < 0x10000) { out.push_back((char)(0xE0 | (cp >> 12))); out.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); out.push_back((char)(0x80 | (cp & 0x3F))); }
    else { out.push_back((char)(0xF0 | (cp >> 18))); out.push_back((char)(0x80 | ((cp >> 12) & 0x3F))); out.push_back((char)(0x80 | ((cp >> 6) & 0x3F))); out.push_back((char)(0x80 | (cp & 0x3F))); }
}

static bool JsonParseString(const std::string& s, size_t& i, std::string& out)
{
    out.clear();
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    while (i < s.size())
    {
        char c = s[i++];
        if (c == '"') return true;
        if (c != '\\') { out.push_back(c); continue; }
        if (i >= s.size()) return false;
        char e = s[i++];
        switch (e)
        {
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'u':
        {
            if (i + 4 > s.size()) return false;
            unsigned cp = (unsigned)strtoul(s.substr(i, 4).c_str(), nullptr, 16);
            i += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u')
            {
                unsigned lo = (unsigned)strtoul(s.substr(i + 2, 4).c_str(), nullptr, 16);
                if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); i += 6; }
            }
            AppendUtf8(out, cp);
            break;
        }
        default: out.push_back(e);   // \" \\ \/
        }
    }
    return false;
}

// Объект «ключ -> значение»; значение - строка либо голое число/true/false/null (берётся как текст).
static bool JsonParseFlat(const std::string& s, std::map<std::string, std::string>& out)
{
    out.clear();
    size_t i = 0;
    auto ws = [&]() { while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i; };
    ws();
    if (i >= s.size() || s[i] != '{') return false;
    ++i;
    ws();
    if (i < s.size() && s[i] == '}') return true;
    for (;;)
    {
        ws();
        std::string k, v;
        if (!JsonParseString(s, i, k)) return false;
        ws();
        if (i >= s.size() || s[i] != ':') return false;
        ++i;
        ws();
        if (i < s.size() && s[i] == '"')
        {
            if (!JsonParseString(s, i, v)) return false;
        }
        else
        {
            size_t b = i;
            while (i < s.size() && s[i] != ',' && s[i] != '}') ++i;
            v = s.substr(b, i - b);
            while (!v.empty() && (v.back() == ' ' || v.back() == '\r' || v.back() == '\n' || v.back() == '\t')) v.pop_back();
            if (v == "null") v.clear();
        }
        out[k] = v;
        ws();
        if (i >= s.size()) return false;
        if (s[i] == ',') { ++i; continue; }
        if (s[i] == '}') return true;
        return false;
    }
}

std::string GrblArgsToJson(const GrblArgs& a)
{
    std::string o = "{";
    bool first = true;
    for (const auto& p : a.kv)
    {
        if (!first) o.push_back(',');
        first = false;
        JsonEsc(o, p.first);
        o.push_back(':');
        JsonEsc(o, p.second);
    }
    o.push_back('}');
    return o;
}

bool GrblArgsFromJson(const std::string& js, GrblArgs& a)
{
    a.kv.clear();
    return JsonParseFlat(js, a.kv);
}

std::string GrblResultToJson(const GrblResult& r)
{
    std::string o = "{";
    auto add = [&](const std::string& k, const std::string& v) {
        if (o.size() > 1) o.push_back(',');
        JsonEsc(o, k);
        o.push_back(':');
        JsonEsc(o, v);
    };
    add("_ok", r.ok ? "1" : "0");
    add("_error", r.error);
    add("_errCode", r.errCode);
    add("_debug", r.debug);
    for (const auto& p : r.kv) add(p.first, std::string(1, p.second.t) + ":" + p.second.v);
    o.push_back('}');
    return o;
}

bool GrblResultFromJson(const std::string& js, GrblResult& r)
{
    std::map<std::string, std::string> m;
    r = GrblResult();
    if (!JsonParseFlat(js, m)) return false;
    for (const auto& p : m)
    {
        if (p.first == "_ok") r.ok = p.second == "1";
        else if (p.first == "_error") r.error = p.second;
        else if (p.first == "_errCode") r.errCode = p.second;
        else if (p.first == "_debug") r.debug = p.second;
        else if (p.second.size() >= 2 && p.second[1] == ':') r.kv[p.first] = GrblVal{ p.second[0], p.second.substr(2) };
        else r.kv[p.first] = GrblVal{ 's', p.second };
    }
    return true;
}

// ===============================================================================================
// Журнал GRBL-WIFI: C:\Temp\grbl_wifi_log.txt
// Пишется всегда (без debugMode) и только для связи по сокету/HTTP: платы для
// проверки у нас нет, журнал присылает пользователь. Файл обнуляется на первой
// записи за загрузку модуля (= сеанс Corel), каждая строка сразу закрывается на
// диске - переживёт падение Corel. Что попадает: подключение и закрытие (с
// временем), каждая строка TX/RX, HTTP, события SD-задания. "?" и ответы <...>
// - первые kWifiLogStatusFull целиком, дальше только при смене состояния или
// набора полей и раз в 30 с. Сверх kWifiLogCap - только важное (important).
// ===============================================================================================
static SRWLOCK g_wifiLogLock = SRWLOCK_INIT;
static bool g_wifiLogStarted = false;
static size_t g_wifiLogBytes = 0;
static bool g_wifiLogCapped = false;
static DWORD g_wifiLogLastTick = 0;
static int g_wifiLogStatusShown = 0;
static std::string g_wifiLogStatusSig;
static DWORD g_wifiLogStatusTick = 0;
static const int kWifiLogStatusFull = 8;
static const size_t kWifiLogCap = 8u << 20;

void CncWifiLogA(const std::string& text, bool important)
{
    AcquireSRWLockExclusive(&g_wifiLogLock);
    if (g_wifiLogCapped && !important) { ReleaseSRWLockExclusive(&g_wifiLogLock); return; }
    const wchar_t* path = L"C:\\Temp\\grbl_wifi_log.txt";
    FILE* f = nullptr;
    if (!g_wifiLogStarted)
    {
        CreateDirectoryW(L"C:\\Temp", nullptr);
        if (_wfopen_s(&f, path, L"wb") == 0 && f)
        {
            SYSTEMTIME st; GetLocalTime(&st);
            char hdr[200];
            sprintf_s(hdr, sizeof(hdr),
                "woodman GRBL-WIFI log, %04d-%02d-%02d, built " __DATE__ " " __TIME__ "\r\n",
                st.wYear, st.wMonth, st.wDay);
            fputs(hdr, f);
            g_wifiLogBytes = strlen(hdr);
        }
        g_wifiLogStarted = true;
    }
    else
    {
        _wfopen_s(&f, path, L"ab");
    }
    if (f)
    {
        SYSTEMTIME st; GetLocalTime(&st);
        DWORD now = GetTickCount();
        DWORD dt = g_wifiLogLastTick ? now - g_wifiLogLastTick : 0;
        g_wifiLogLastTick = now;
        char pre[64];
        sprintf_s(pre, sizeof(pre), "%02d:%02d:%02d.%03d +%5u  ",
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, (unsigned)(dt > 99999 ? 99999 : dt));
        std::string line = pre + text + "\r\n";
        if (!important && g_wifiLogBytes + line.size() > kWifiLogCap)
        {
            line = std::string(pre) + "... log capped at 8 MB, only important events below\r\n";
            g_wifiLogCapped = true;
        }
        fwrite(line.data(), 1, line.size(), f);
        g_wifiLogBytes += line.size();
        fclose(f);
    }
    ReleaseSRWLockExclusive(&g_wifiLogLock);
}

void CncWifiLog(const std::wstring& text, bool important)
{
    CncWifiLogA(GrblW2U(text), important);
}

// Байты в читаемый вид: печатное как есть, прочее <0xNN>, \r выкидывается.
std::string CncWifiLogEsc(const char* p, size_t n)
{
    std::string out;
    for (size_t i = 0; i < n; ++i)
    {
        unsigned char b = (unsigned char)p[i];
        if (b == '\r') continue;
        if (b >= 0x20 && b < 0x7F) { out.push_back((char)b); continue; }
        char hx[8];
        sprintf_s(hx, sizeof(hx), "<0x%02X>", b);
        out += hx;
    }
    return out;
}

// Ответ <...>: писать ли (первые N, смена "состояние + имена полей", раз в 30 с).
static bool CncWifiLogStatusWanted(const std::string& line)
{
    std::string sig;
    size_t b = line.find('<');
    size_t e = line.find_first_of("|>", b == std::string::npos ? 0 : b + 1);
    if (b != std::string::npos && e != std::string::npos) sig = line.substr(b + 1, e - b - 1);
    for (size_t p = line.find('|'); p != std::string::npos; p = line.find('|', p + 1))
    {
        size_t c = line.find_first_of(":|>", p + 1);
        if (c == std::string::npos) break;
        sig += "|" + line.substr(p + 1, c - p - 1);
    }
    DWORD now = GetTickCount();
    AcquireSRWLockExclusive(&g_wifiLogLock);
    bool want = g_wifiLogStatusShown < kWifiLogStatusFull || sig != g_wifiLogStatusSig ||
                now - g_wifiLogStatusTick > 30000;
    if (want)
    {
        ++g_wifiLogStatusShown;
        g_wifiLogStatusSig = sig;
        g_wifiLogStatusTick = now;
    }
    ReleaseSRWLockExclusive(&g_wifiLogLock);
    return want;
}

// TX: по строке на команду; одиночный "?" - только пока ответы пишутся целиком.
void CncWifiLogTx(const char* tag, const char* p, size_t n)
{
    if (!p || n == 0) return;
    if (n == 1 && p[0] == '?')
    {
        AcquireSRWLockShared(&g_wifiLogLock);
        bool full = g_wifiLogStatusShown < kWifiLogStatusFull;
        ReleaseSRWLockShared(&g_wifiLogLock);
        if (full) CncWifiLogA(std::string(tag) + " ?");
        return;
    }
    size_t start = 0;
    for (size_t i = 0; i <= n; ++i)
    {
        if (i < n && p[i] != '\n') continue;
        std::string s = CncWifiLogEsc(p + start, i - start);
        if (!s.empty()) CncWifiLogA(std::string(tag) + " " + s);
        start = i + 1;
    }
}

// RX: приходят куски, пишутся целые строки; buf - недописанный хвост.
void CncWifiLogRx(std::string& buf, const char* p, size_t n)
{
    for (size_t i = 0; i < n; ++i)
    {
        char c = p[i];
        if (c == '\n' || buf.size() > 2000)
        {
            std::string line = CncWifiLogEsc(buf.data(), buf.size());
            buf.clear();
            if (line.empty()) continue;
            if (line[0] == '<' && !CncWifiLogStatusWanted(line)) continue;
            CncWifiLogA("RX " + line);
            if (c == '\n') continue;
        }
        buf.push_back(c);
    }
}

// ===============================================================================================
// Устройство GRBL: COM или telnet-сокет
// ===============================================================================================
void CncGrblSerialClose(CncGrblSerialDevice& dev)
{
    if (dev.h != INVALID_HANDLE_VALUE)
    {
        PurgeComm(dev.h, PURGE_TXABORT | PURGE_RXABORT | PURGE_TXCLEAR | PURGE_RXCLEAR);
        CloseHandle(dev.h);
        dev.h = INVALID_HANDLE_VALUE;
    }
    if (dev.s != INVALID_SOCKET)
    {
        if (!dev.logRx.empty()) CncWifiLogA("RX (no newline) " + CncWifiLogEsc(dev.logRx.data(), dev.logRx.size()));
        CncWifiLogA("close (open " + std::to_string((unsigned)(GetTickCount() - dev.openTick)) + " ms)");
        shutdown(dev.s, SD_BOTH);
        closesocket(dev.s);
        dev.s = INVALID_SOCKET;
    }
    if (dev.wsa)
    {
        WSACleanup();
        dev.wsa = false;
    }
    dev.rx.clear();
    dev.logRx.clear();
    dev.iacSkip = 0;
}

bool CncGrblDevIsOpen(const CncGrblSerialDevice& dev)
{
    return dev.h != INVALID_HANDLE_VALUE || dev.s != INVALID_SOCKET;
}

// ---- GRBL по Wi-Fi (TCP) ----
// Платы GRBL на ESP32 (FluidNC, grblHAL, Grbl_Esp32 / MKS DLC32) и мосты ESP3D
// дают сырой TCP ("telnet", обычно порт 23) с тем же потоком байт, что и COM:
// те же "?", "!", 0x18, "$J=", ответы "ok"/"error:N". Сокет неблокирующий:
// "нет данных" = WSAEWOULDBLOCK, как пустой буфер COM-порта. DTR тут нет, станок
// при подключении не перезагружается - как и по USB с DTR_CONTROL_DISABLE.
static bool CncGrblTcpOpenImpl(CncGrblSerialDevice& dev, const std::wstring& host, int port,
                               int timeoutMs, std::wstring& error)
{
    error.clear();
    CncGrblSerialClose(dev);
    if (host.empty()) { error = L"ip is required"; return false; }
    if (port <= 0 || port > 65535) { error = L"invalid port"; return false; }
    if (timeoutMs < 200) timeoutMs = 200;

    WSADATA wsaData;
    int rc = WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (rc != 0) { error = L"WSAStartup failed: " + std::to_wstring(rc); return false; }
    dev.wsa = true;

    ADDRINFOW hints;
    ZeroMemory(&hints, sizeof(hints));
    hints.ai_family = AF_INET;          // только IPv4: у .local-имён иначе лезет link-local IPv6
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    ADDRINFOW* res = nullptr;
    std::wstring portStr = std::to_wstring(port);
    std::wstring where = host + L":" + portStr;
    rc = GetAddrInfoW(host.c_str(), portStr.c_str(), &hints, &res);
    if (rc != 0 || !res)
    {
        error = L"GRBL TCP bad address (" + host + L"): " + std::to_wstring(rc);
        if (res) FreeAddrInfoW(res);
        CncGrblSerialClose(dev);
        return false;
    }

    SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == INVALID_SOCKET)
    {
        error = L"socket failed: " + std::to_wstring(WSAGetLastError());
        FreeAddrInfoW(res);
        CncGrblSerialClose(dev);
        return false;
    }
    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);

    rc = connect(s, res->ai_addr, (int)res->ai_addrlen);
    FreeAddrInfoW(res);
    if (rc == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK)
    {
        error = L"GRBL TCP connect failed (" + where + L"): " + std::to_wstring(WSAGetLastError());
        closesocket(s);
        CncGrblSerialClose(dev);
        return false;
    }
    if (rc == SOCKET_ERROR)
    {
        // Неблокирующий connect: готовность на запись = подключились,
        // exceptfds = отказ (так Windows сообщает о неудачном connect).
        fd_set wf, ef;
        FD_ZERO(&wf);
        FD_ZERO(&ef);
        FD_SET(s, &wf);
        FD_SET(s, &ef);
        timeval tv;
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
        rc = select(0, nullptr, &wf, &ef, &tv);
        if (rc == 0)
        {
            error = L"GRBL TCP connect timeout (" + where + L")";
            closesocket(s);
            CncGrblSerialClose(dev);
            return false;
        }
        if (rc == SOCKET_ERROR || FD_ISSET(s, &ef) || !FD_ISSET(s, &wf))
        {
            int soErr = 0;
            int len = sizeof(soErr);
            getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&soErr, &len);
            error = L"GRBL TCP connect failed (" + where + L"): " + std::to_wstring(soErr);
            closesocket(s);
            CncGrblSerialClose(dev);
            return false;
        }
    }
    // Realtime-байты ("?", "!", 0x85) должны уходить сразу, без склейки Nagle.
    BOOL noDelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&noDelay, sizeof(noDelay));
    dev.s = s;
    dev.rx.clear();
    dev.logRx.clear();
    dev.iacSkip = 0;
    dev.openTick = GetTickCount();
    dev.logDead = false;
    return true;
}

// Обёртка ради журнала: куда, сколько шло подключение, чем кончилось.
bool CncGrblTcpOpen(CncGrblSerialDevice& dev, const std::wstring& host, int port,
                    int timeoutMs, std::wstring& error)
{
    DWORD t0 = GetTickCount();
    bool ok = CncGrblTcpOpenImpl(dev, host, port, timeoutMs, error);
    std::wstring msg = L"connect " + host + L":" + std::to_wstring(port) + L" " +
        (ok ? std::wstring(L"OK") : L"FAILED: " + error) +
        L" (" + std::to_wstring((unsigned)(GetTickCount() - t0)) + L" ms, timeout " +
        std::to_wstring(timeoutMs) + L")";
    CncWifiLog(msg, true);
    return ok;
}

// Забрать из сокета всё, что уже пришло, в dev.rx (если пусто - ждать до waitMs).
// Байты telnet-согласования (IAC 0xFF + 2 байта) выкидываются: GRBL их не шлёт,
// но мост ESP3D или иной telnet-сервер может. false = соединение закрыто или
// сломано; то, что успело прийти до закрытия, остаётся в dev.rx.
static bool CncGrblTcpPump(CncGrblSerialDevice& dev, DWORD waitMs)
{
    if (dev.s == INVALID_SOCKET) return false;
    if (waitMs > 0)
    {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(dev.s, &rf);
        timeval tv;
        tv.tv_sec = (long)(waitMs / 1000);
        tv.tv_usec = (long)((waitMs % 1000) * 1000);
        if (select(0, &rf, nullptr, nullptr, &tv) == SOCKET_ERROR)
        {
            if (!dev.logDead) CncWifiLogA("recv select error " + std::to_string(WSAGetLastError()), true);
            dev.logDead = true;
            return false;
        }
    }
    char buf[1024];
    for (;;)
    {
        int n = recv(dev.s, buf, (int)sizeof(buf), 0);
        if (n > 0)
        {
            size_t from = dev.rx.size();
            int iac = 0;
            for (int i = 0; i < n; ++i)
            {
                unsigned char b = (unsigned char)buf[i];
                if (dev.iacSkip > 0) { dev.iacSkip--; continue; }
                if (b == 0xFF) { dev.iacSkip = 2; ++iac; continue; }
                dev.rx.push_back((char)b);
            }
            if (iac) CncWifiLogA("RX telnet IAC x" + std::to_string(iac) + " skipped");
            CncWifiLogRx(dev.logRx, dev.rx.data() + from, dev.rx.size() - from);
            if (dev.rx.size() > 65536) dev.rx.erase(0, dev.rx.size() - 65536);
            continue;
        }
        if (n == 0)                                   // станок закрыл соединение
        {
            if (!dev.logDead) CncWifiLogA("RX: connection closed by the machine", true);
            dev.logDead = true;
            return false;
        }
        int e = WSAGetLastError();
        if (e == WSAEWOULDBLOCK) return true;         // пусто - норма, прочее - обрыв
        if (!dev.logDead) CncWifiLogA("RX: socket error " + std::to_string(e), true);
        dev.logDead = true;
        return false;
    }
}

static bool CncGrblTcpWrite(CncGrblSerialDevice& dev, const void* data, DWORD len,
                            std::wstring& error)
{
    const char* p = (const char*)data;
    int left = (int)len;
    DWORD startTick = GetTickCount();
    CncWifiLogTx("TX", p, (size_t)len);
    while (left > 0)
    {
        int n = send(dev.s, p, left, 0);
        if (n > 0) { p += n; left -= n; continue; }
        int e = WSAGetLastError();
        if (n == SOCKET_ERROR && e == WSAEWOULDBLOCK && GetTickCount() - startTick < 2000)
        {
            fd_set wf;
            FD_ZERO(&wf);
            FD_SET(dev.s, &wf);
            timeval tv;
            tv.tv_sec = 0;
            tv.tv_usec = 50000;
            select(0, nullptr, &wf, nullptr, &tv);
            continue;
        }
        error = L"GRBL TCP send failed: " + std::to_wstring(e);
        CncWifiLog(L"TX " + error + L" (" + std::to_wstring(left) + L" bytes left)", true);
        return false;
    }
    DWORD took = GetTickCount() - startTick;
    if (took > 200) CncWifiLogA("TX slow: " + std::to_string((unsigned)took) + " ms", true);
    return true;
}

// Parse port spec: "3" → COM3:115200, "3:9600" → COM3:9600,
// "COM3" → COM3:115200, "COM3:9600" → COM3:9600.
// Empty/0/garbage → return false (signal for auto-detect).
bool CncGrblParsePortSpec(const std::wstring& raw, std::wstring& portName, int& baudRate)
{
    baudRate = 115200;
    portName.clear();
    if (raw.empty()) return false;

    std::wstring s = raw;
    size_t b = s.find_first_not_of(L" \t");
    size_t e = s.find_last_not_of(L" \t");
    if (b == std::wstring::npos) return false;
    s = s.substr(b, e - b + 1);
    if (s.empty()) return false;

    std::wstring left, right;
    size_t colon = s.find(L':');
    if (colon != std::wstring::npos)
    {
        left = s.substr(0, colon);
        right = s.substr(colon + 1);
    }
    else
    {
        left = s;
    }

    if (!right.empty())
    {
        for (wchar_t c : right)
            if (c < L'0' || c > L'9') return false;
        baudRate = _wtoi(right.c_str());
        if (baudRate < 1200 || baudRate > 4000000) return false;
    }

    std::wstring low = left;
    std::transform(low.begin(), low.end(), low.begin(), ::towlower);

    if (low.find(L"com") == 0)
    {
        std::wstring digits = left.substr(3);
        for (wchar_t c : digits)
            if (c < L'0' || c > L'9') return false;
        if (digits.empty()) return false;
        portName = L"COM" + digits;
        return true;
    }
    bool allDigits = !left.empty();
    for (wchar_t c : left)
        if (c < L'0' || c > L'9') { allDigits = false; break; }
    if (allDigits)
    {
        int n = _wtoi(left.c_str());
        if (n <= 0) return false;
        portName = L"COM" + std::to_wstring(n);
        return true;
    }
    return false;
}

// Auto-detect GRBL COM port by VID/PID. Returns true if a candidate is found.
// Searches PORTS device class for known USB-UART chips:
//   CH340/CH341 (VID 1A86), CP210x (VID 10C4), FTDI (VID 0403),
//   Arduino (VID 2341), Arduino Micro/Leonardo CDC (VID 2A03), STM32 CDC (VID 0483).
bool CncGrblAutoDetectPort(std::wstring& portName, int& baudRate, std::vector<std::wstring>* dbg)
{
    portName.clear();
    baudRate = 115200;
    static const GUID GUID_DEVCLASS_PORTS_LOCAL = {
        0x4d36e978, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };

    HDEVINFO hDev = SetupDiGetClassDevsW(&GUID_DEVCLASS_PORTS_LOCAL, nullptr, nullptr, DIGCF_PRESENT);
    if (hDev == INVALID_HANDLE_VALUE)
    {
        if (dbg) dbg->push_back(L"grbl: SetupDiGetClassDevs(PORTS) failed: " + std::to_wstring(GetLastError()));
        return false;
    }

    static const wchar_t* kKnownVids[] = {
        L"vid_1a86",  // CH340/CH341
        L"vid_10c4",  // CP2102/CP2104
        L"vid_0403",  // FTDI FT232/FT245
        L"vid_2341",  // Arduino Uno/Mega CDC
        L"vid_2a03",  // Arduino clone (Micro/Leonardo)
        L"vid_0483",  // STM32 native USB CDC (e.g. Inectra MSC-4ES on STM32F407VG)
        nullptr
    };

    SP_DEVINFO_DATA devInfo;
    devInfo.cbSize = sizeof(devInfo);
    for (DWORD idx = 0; SetupDiEnumDeviceInfo(hDev, idx, &devInfo); ++idx)
    {
        WCHAR hwId[512] = { 0 };
        if (!SetupDiGetDeviceRegistryPropertyW(hDev, &devInfo, SPDRP_HARDWAREID,
               nullptr, (PBYTE)hwId, sizeof(hwId) - sizeof(WCHAR), nullptr))
            continue;

        std::wstring hwIdStr(hwId);
        std::wstring hwLower = hwIdStr;
        std::transform(hwLower.begin(), hwLower.end(), hwLower.begin(), ::towlower);

        bool match = false;
        for (size_t i = 0; kKnownVids[i]; ++i)
            if (hwLower.find(kKnownVids[i]) != std::wstring::npos) { match = true; break; }
        if (!match) continue;

        if (dbg) dbg->push_back(L"grbl autoDetect: candidate hwId=" + hwIdStr);

        // COM-имя из SPDRP_FRIENDLYNAME (например "USB-SERIAL CH340 (COM5)")
        WCHAR friendly[256] = { 0 };
        std::wstring comName;
        if (SetupDiGetDeviceRegistryPropertyW(hDev, &devInfo, SPDRP_FRIENDLYNAME,
               nullptr, (PBYTE)friendly, sizeof(friendly) - sizeof(WCHAR), nullptr))
        {
            std::wstring fname(friendly);
            size_t p1 = fname.find(L"(COM");
            if (p1 != std::wstring::npos)
            {
                size_t p2 = fname.find(L")", p1);
                if (p2 != std::wstring::npos)
                    comName = fname.substr(p1 + 1, p2 - p1 - 1);
            }
        }

        // Запасной путь: PortName из ключа "Device Parameters"
        if (comName.empty())
        {
            HKEY hKey = SetupDiOpenDevRegKey(hDev, &devInfo, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
            if (hKey != INVALID_HANDLE_VALUE)
            {
                HKEY hParams;
                if (RegOpenKeyExW(hKey, L"Device Parameters", 0, KEY_READ, &hParams) == ERROR_SUCCESS)
                {
                    WCHAR portReg[64] = { 0 };
                    DWORD sz = sizeof(portReg) - sizeof(WCHAR);
                    if (RegQueryValueExW(hParams, L"PortName", nullptr, nullptr, (LPBYTE)portReg, &sz) == ERROR_SUCCESS)
                        comName = portReg;
                    RegCloseKey(hParams);
                }
                RegCloseKey(hKey);
            }
        }

        if (!comName.empty())
        {
            portName = comName;
            if (dbg) dbg->push_back(L"grbl autoDetect: selected " + comName);
            SetupDiDestroyDeviceInfoList(hDev);
            return true;
        }
    }
    SetupDiDestroyDeviceInfoList(hDev);

    if (dbg) dbg->push_back(L"grbl autoDetect: no known USB-UART port found");
    return false;
}

// Open COM port for GRBL: 8N1, no flow control, configurable baud rate (default 115200).
bool CncGrblSerialOpen(CncGrblSerialDevice& dev, const std::wstring& portName, int baudRate, std::wstring& error)
{
    error.clear();
    CncGrblSerialClose(dev);

    std::wstring devPath = L"\\\\.\\" + portName;
    if (baudRate <= 0) baudRate = 115200;

    dev.h = CreateFileW(devPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (dev.h == INVALID_HANDLE_VALUE)
    {
        DWORD e = GetLastError();
        error = L"GRBL COM open failed (" + portName + L"): " + std::to_wstring(e);
        return false;
    }

    PurgeComm(dev.h, PURGE_TXABORT | PURGE_RXABORT | PURGE_TXCLEAR | PURGE_RXCLEAR);

    DCB dcb;
    ZeroMemory(&dcb, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);
    if (!GetCommState(dev.h, &dcb))
    {
        error = L"GRBL GetCommState failed: " + std::to_wstring(GetLastError());
        CncGrblSerialClose(dev);
        return false;
    }

    // DCB.BaudRate принимает числовое значение напрямую (230400/460800/921600 тоже).
    DWORD baud = (DWORD)baudRate;

    dcb.BaudRate = baud;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fRtsControl = RTS_CONTROL_DISABLE;
    dcb.fOutxDsrFlow = FALSE;
    // DTR_CONTROL_DISABLE - не перезагружать Arduino при каждом открытии порта.
    dcb.fDtrControl = DTR_CONTROL_DISABLE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fErrorChar = FALSE;
    dcb.fNull = FALSE;
    dcb.fAbortOnError = FALSE;

    if (!SetCommState(dev.h, &dcb))
    {
        error = L"GRBL SetCommState failed: " + std::to_wstring(GetLastError());
        CncGrblSerialClose(dev);
        return false;
    }

    // Таймауты: чтение возвращается сразу, если данные есть, иначе ждёт до 50 мс
    COMMTIMEOUTS to;
    to.ReadIntervalTimeout = 10;
    to.ReadTotalTimeoutMultiplier = 0;
    to.ReadTotalTimeoutConstant = 50;
    to.WriteTotalTimeoutMultiplier = 0;
    to.WriteTotalTimeoutConstant = 500;
    if (!SetCommTimeouts(dev.h, &to))
    {
        error = L"GRBL SetCommTimeouts failed: " + std::to_wstring(GetLastError());
        CncGrblSerialClose(dev);
        return false;
    }

    PurgeComm(dev.h, PURGE_TXABORT | PURGE_RXABORT | PURGE_TXCLEAR | PURGE_RXCLEAR);
    return true;
}

// Write raw bytes to COM port / socket. Blocking.
bool CncGrblSerialWrite(CncGrblSerialDevice& dev, const void* data, DWORD len, std::wstring& error)
{
    if (dev.s != INVALID_SOCKET) return CncGrblTcpWrite(dev, data, len, error);
    if (dev.h == INVALID_HANDLE_VALUE) { error = L"COM not open"; return false; }
    DWORD written = 0;
    if (!WriteFile(dev.h, data, len, &written, nullptr) || written != len)
    {
        error = L"WriteFile failed: " + std::to_wstring(GetLastError());
        return false;
    }
    return true;
}

// Write a line (ASCII, append \r\n). GRBL strips \n and processes \r as EOL.
bool CncGrblSerialWriteLine(CncGrblSerialDevice& dev, const std::string& line, std::wstring& error)
{
    std::string buf = line + "\r\n";
    return CncGrblSerialWrite(dev, buf.data(), (DWORD)buf.size(), error);
}

// Read available bytes into buffer. Returns number of bytes read.
// Reads in a loop until no more data OR timeout elapsed.
DWORD CncGrblSerialRead(CncGrblSerialDevice& dev, void* buf, DWORD bufLen, DWORD totalWaitMs)
{
    if (dev.s != INVALID_SOCKET && bufLen > 0)
    {
        DWORD startTick = GetTickCount();
        while (dev.rx.empty() && GetTickCount() - startTick < totalWaitMs)
            if (!CncGrblTcpPump(dev, 10)) break;
        DWORD n = dev.rx.size() < (size_t)bufLen ? (DWORD)dev.rx.size() : bufLen;
        if (n > 0)
        {
            memcpy(buf, dev.rx.data(), n);
            dev.rx.erase(0, n);
        }
        return n;
    }
    if (dev.h == INVALID_HANDLE_VALUE || bufLen == 0) return 0;
    DWORD totalRead = 0;
    DWORD startTick = GetTickCount();
    char* p = (char*)buf;
    while (totalRead < bufLen)
    {
        DWORD got = 0;
        if (!ReadFile(dev.h, p + totalRead, bufLen - totalRead, &got, nullptr))
            break;
        if (got == 0)
        {
            if (totalRead > 0) break;  // что-то получили - возвращаем
            if (GetTickCount() - startTick >= totalWaitMs) break;
            Sleep(1);
            continue;
        }
        totalRead += got;
        startTick = GetTickCount();  // сбрасываем при приходе данных
    }
    return totalRead;
}

// Read until we get a complete line ending with \n, or timeout.
// Returns the line (without trailing \r\n), false if timeout.
// Для COM: ClearCommError проверяет наличие данных без блокировки.
bool CncGrblSerialReadLine(CncGrblSerialDevice& dev, std::string& line, DWORD timeoutMs)
{
    line.clear();
    if (dev.s != INVALID_SOCKET)
    {
        // Сокет: строки режутся из dev.rx. Таймаут, как у COM ниже, отсчитывается
        // от последнего пришедшего байта.
        DWORD tcpStart = GetTickCount();
        for (;;)
        {
            size_t nl = dev.rx.find('\n');
            if (nl != std::string::npos)
            {
                line.assign(dev.rx, 0, nl);
                dev.rx.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                return true;
            }
            if (dev.rx.size() > 1024) { dev.rx.clear(); return false; }
            DWORD elapsed = GetTickCount() - tcpStart;
            if (elapsed >= timeoutMs) return false;
            DWORD waitMs = timeoutMs - elapsed;
            if (waitMs > 20) waitMs = 20;
            size_t before = dev.rx.size();
            bool alive = CncGrblTcpPump(dev, waitMs);
            if (dev.rx.size() != before) tcpStart = GetTickCount();
            else if (!alive) return false;
        }
    }
    char c;
    DWORD startTick = GetTickCount();
    while (GetTickCount() - startTick < timeoutMs)
    {
        DWORD errors = 0;
        COMSTAT stat;
        if (ClearCommError(dev.h, &errors, &stat) && stat.cbInQue > 0)
        {
            DWORD got = 0;
            if (!ReadFile(dev.h, &c, 1, &got, nullptr)) return false;
            if (got > 0)
            {
                if (c == '\n')
                {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    return true;
                }
                line.push_back(c);
                if (line.size() > 1024) return false;
                startTick = GetTickCount();  // сбрасываем таймаут при приходе данных
            }
        }
        else
        {
            Sleep(0);   // нет данных - отдать процессор
        }
    }
    return false;
}

// Purge RX buffer (discard any pending input).
void CncGrblSerialPurgeRx(CncGrblSerialDevice& dev)
{
    if (dev.s != INVALID_SOCKET)
    {
        CncGrblTcpPump(dev, 0);
        dev.rx.clear();
        return;
    }
    if (dev.h != INVALID_HANDLE_VALUE)
        PurgeComm(dev.h, PURGE_RXCLEAR | PURGE_RXABORT);
}

// GRBL по Wi-Fi? Решает контроллер (DLL нормализует его CncResolveController, но "_" на всякий случай заменяем).
bool GrblIsWifi(const GrblArgs& a)
{
    std::wstring c = a.text("controller");
    for (size_t i = 0; i < c.size(); ++i)
    {
        if (c[i] == L'_') c[i] = L'-';
        else c[i] = (wchar_t)towlower(c[i]);
    }
    return c == L"grbl-wifi";
}

// TCP-порт telnet у GRBL-WIFI: port, по умолчанию 23.
int GrblWifiTelnetPort(const GrblArgs& a)
{
    int p = a.getInt("port", 23);
    if (p <= 0 || p > 65535) p = 23;
    return p;
}

// Открыть порт: port (COM3, 3:9600, пусто/мусор = автопоиск по VID/PID) либо Wi-Fi telnet на ip:port.
bool GrblOpenDevice(CncGrblSerialDevice& dev, const GrblArgs& a, GrblResult& r, std::wstring& error)
{
    bool debugMode = a.getBool("debugMode", false);
    if (GrblIsWifi(a))
    {
        std::wstring host = a.text("ip");
        int tcpPort = GrblWifiTelnetPort(a);
        int connectMs = a.getInt("connectTimeoutMs", 2000);
        std::wstring where = host + L":" + std::to_wstring(tcpPort);
        if (debugMode) r.addDebug(L"grbl wifi: connect " + where);
        r.setS("resolvedPort", where);
        return CncGrblTcpOpen(dev, host, tcpPort, connectMs, error);
    }
    std::wstring portSpec = a.text("port");
    std::wstring portName;
    int baudRate = 115200;

    if (CncGrblParsePortSpec(portSpec, portName, baudRate))
    {
        if (debugMode) r.addDebug(L"grbl: explicit port=" + portName + L" baud=" + std::to_wstring(baudRate));
    }
    else
    {
        if (debugMode) r.addDebug(L"grbl: portSpec='" + portSpec + L"' → autoDetect");
        std::vector<std::wstring> dbgLines;
        bool found = CncGrblAutoDetectPort(portName, baudRate, debugMode ? &dbgLines : nullptr);
        for (const auto& l : dbgLines) r.addDebug(l);
        if (!found)
        {
            error = L"GRBL port not specified and auto-detect found no candidate";
            return false;
        }
    }

    r.setS("resolvedPort", portName);
    r.setI("resolvedBaudRate", baudRate);
    return CncGrblSerialOpen(dev, portName, baudRate, error);
}

// ===============================================================================================
// Постоянный порт (хост) / открыть-выполнить-закрыть (DLL)
// ===============================================================================================
void GrblLinkClose(GrblLink& L)
{
    EnterCriticalSection(&L.cs);
    CncGrblSerialClose(L.dev);
    L.openKey.clear();
    LeaveCriticalSection(&L.cs);
}

bool GrblRtWrite(GrblLink& L, const void* data, DWORD len)
{
    bool ok = false;
    EnterCriticalSection(&L.cs);
    if (CncGrblDevIsOpen(L.dev))
    {
        std::wstring e;
        ok = CncGrblSerialWrite(L.dev, data, len, e);
    }
    LeaveCriticalSection(&L.cs);
    return ok;
}

namespace {

static std::wstring A2W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

// Открыть порт для команды. Хост (keepOpen) использует уже открытый порт, если это тот же порт.
bool LinkOpen(GrblLink& L, const GrblArgs& a, GrblResult& r, std::wstring& error)
{
    std::string key = GrblIsWifi(a)
        ? "wifi|" + GrblW2U(a.text("ip")) + "|" + std::to_string(GrblWifiTelnetPort(a))
        : "usb|" + GrblW2U(a.text("port"));
    EnterCriticalSection(&L.cs);
    if (L.keepOpen && CncGrblDevIsOpen(L.dev) && L.openKey == key)
    {
        LeaveCriticalSection(&L.cs);
        if (!L.resolvedPort.empty()) r.setSu("resolvedPort", L.resolvedPort);
        if (L.resolvedBaud) r.setI("resolvedBaudRate", L.resolvedBaud);
        return true;
    }
    GrblResult tmp;
    bool ok = GrblOpenDevice(L.dev, a, tmp, error);
    if (ok)
    {
        L.openKey = key;
        auto it = tmp.kv.find("resolvedPort");
        L.resolvedPort = it != tmp.kv.end() ? it->second.v : std::string();
        int b = 0;
        L.resolvedBaud = tmp.getI("resolvedBaudRate", b) ? b : 0;
    }
    else L.openKey.clear();
    LeaveCriticalSection(&L.cs);
    for (auto& p : tmp.kv) r.kv[p.first] = p.second;
    if (!tmp.debug.empty()) r.addDebugA(tmp.debug);
    return ok;
}

// Закончить команду: в хосте порт остаётся открытым (кроме ошибки), в DLL - закрывается.
void LinkFin(GrblLink& L, bool failed)
{
    if (failed || !L.keepOpen) GrblLinkClose(L);
}

enum { W_NONE = 0, W_OK = 1, W_ERR = 2 };

// Ждать "ok" (или "error") после отправленной строки. contOnSilence - тишина дольше lineMs не обрывает ожидание.
int WaitOk(GrblLink& L, std::string& reply, DWORD totalMs, DWORD lineMs, bool contOnSilence,
           GrblResult& r, bool dbg, const wchar_t* tag, bool errBreaks = true)
{
    DWORD start = GetTickCount();
    while (GetTickCount() - start < totalMs)
    {
        if (L.abort.load()) return W_NONE;
        if (!CncGrblSerialReadLine(L.dev, reply, lineMs))
        {
            if (contOnSilence) continue;
            break;
        }
        if (dbg) r.addDebug(std::wstring(L"grbl ") + tag + L" rx: " + A2W(reply));
        if (reply.find("ok") != std::string::npos) return W_OK;
        if (errBreaks && reply.find("error") != std::string::npos) return W_ERR;
    }
    return W_NONE;
}

// --- ping: $I, ждём [VER:...]; при молчании - soft reset 0x18, ждём 3 с (STM32 грузятся 2-5 с) и снова $I.
// Не шлём Ctrl-X ПЕРЕД $I: $I во время перезагрузки теряется (главная причина "GRBL не отвечает" у Inectra MSC-4ES).
int HandlePing(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    bool debugMode = a.getBool("debugMode", false);

    // Диагностика ping пишется всегда (не только в debugMode): помогает разбирать жалобы.
    r.addDebug(L"grbl ping: portSpec='" + a.text("port") + L"'");

    if (!LinkOpen(L, a, r, error))
    {
        r.addDebug(L"grbl ping: OpenPort FAILED: " + error);
        return r.fail(error);
    }
    {
        auto it = r.kv.find("resolvedPort");
        r.addDebug(L"grbl ping: OpenPort OK, resolvedPort=" + (it != r.kv.end() ? GrblU2W(it->second.v) : std::wstring()));
    }

    CncGrblSerialPurgeRx(L.dev);
    Sleep(50);  // USB-UART (CH340/STM32 CDC) успокаивается

    // alive: станок хоть что-то ответил (error:N, ALARM, "<...>", ok). Классический GRBL на "$I" в Jog/Run/Hold/Home отвечает
    // "error:8" - это НЕ тишина: soft reset 0x18 посреди торможения джога = ALARM и потеря позиции, поэтому его не шлём.
    bool alive = false;
    auto sendIAndRead = [&](int timeoutMs, std::string& verLine, std::string& optLine) -> bool {
        verLine.clear();
        optLine.clear();
        CncGrblSerialPurgeRx(L.dev);
        r.addDebug(L"grbl ping: sending $I (timeout=" + std::to_wstring(timeoutMs) + L"ms)");
        if (!CncGrblSerialWriteLine(L.dev, "$I", error))
        {
            r.addDebug(L"grbl ping: WriteLine $I FAILED: " + error);
            return false;
        }
        DWORD startTick = GetTickCount();
        int rxLineCount = 0;
        while (GetTickCount() - startTick < (DWORD)timeoutMs)
        {
            if (L.abort.load()) break;
            std::string line;
            if (!CncGrblSerialReadLine(L.dev, line, 100)) break;
            rxLineCount++;
            if (rxLineCount <= 5 || line.find("[VER:") != std::string::npos || line.find("[OPT:") != std::string::npos)
                r.addDebug(L"grbl ping rx[" + std::to_wstring(rxLineCount) + L"]: " + A2W(line));
            if (line.find("[VER:") != std::string::npos) verLine = line;
            else if (line.find("[OPT:") != std::string::npos) optLine = line;
            if (line.compare(0, 5, "error") == 0 || line.compare(0, 5, "ALARM") == 0 || (!line.empty() && line[0] == '<') ||
                line.find("ok") != std::string::npos)
                alive = true;
            if (!verLine.empty()) break;                                   // [VER:] есть - остальные 18+ строк не ждём
            if (line.compare(0, 5, "error") == 0) break;   // error:8 (занят) - ответа с версией не будет
            if (line.find("ok") != std::string::npos && verLine.empty()) break;   // "ok" без [VER:] - не GRBL или старая прошивка
        }
        r.addDebug(L"grbl ping: read " + std::to_wstring(rxLineCount) + L" lines, verLine=" +
                   (verLine.empty() ? std::wstring(L"(empty)") : A2W(verLine)));
        return !verLine.empty();
    };

    std::string verLine, optLine;
    bool ok = sendIAndRead(1500, verLine, optLine);

    if (!ok && alive)
    {
        // Станок на связи, но $I не принят (занят: джог/ход/пауза/homing). Связь есть, версия неизвестна: успех с busy=1
        // (а не cnc_err_busy: подключение модуля не должно срываться из-за торможения джога). Без сброса.
        r.addDebug(L"grbl ping: controller answered but no [VER:] (busy: error:8 / status / ok) - no soft reset");
        LinkFin(L, false);
        r.setI("sent", 1);
        r.setI("received", 1);
        r.setB("foundPos", false);
        r.setB("pingBusy", true);
        return r.success();
    }

    if (!ok && !L.abort.load())
    {
        r.addDebug(L"grbl ping: no [VER:] on first $I (total silence). Trying Ctrl-X soft reset...");
        char softReset = 0x18;
        if (CncGrblSerialWrite(L.dev, &softReset, 1, error))
        {
            r.addDebug(L"grbl ping: Ctrl-X sent, waiting 3000ms for reboot...");
            Sleep(3000);
            CncGrblSerialPurgeRx(L.dev);
            ok = sendIAndRead(1500, verLine, optLine);
        }
        else
        {
            r.addDebug(L"grbl ping: Ctrl-X write FAILED: " + error);
        }
    }

    if (!ok || verLine.empty())
    {
        LinkFin(L, true);
        r.setI("sent", 3);
        r.setI("received", 0);
        r.setB("foundPos", false);
        return r.fail(L"cnc_err_timeout", L"GRBL не отвечает");
    }
    LinkFin(L, false);

    std::string ver = verLine;
    size_t p1 = ver.find("[VER:");
    if (p1 != std::string::npos)
    {
        p1 += 5;
        size_t p2 = ver.find("]", p1);
        if (p2 != std::string::npos) ver = ver.substr(p1, p2 - p1);
    }
    r.setS("firmwareVersion", A2W(ver));
    if (!optLine.empty()) r.setS("firmwareOptions", A2W(optLine));
    r.setI("sent", 3);
    r.setI("received", (int)(verLine.size() + optLine.size() + 4));
    r.setB("foundPos", false);
    if (debugMode) r.addDebug(L"grbl ping OK: ver=" + A2W(ver));
    return r.success();
}

} // namespace

// "<State|MPos:x,y,z|FS:...>" или WPos:. Предпочитаем MPos (машинные координаты от аппаратного нуля, не зависят от G54).
bool GrblParseStatusPos(const std::string& s, double& x, double& y, double& z, bool& fx, bool& fy, bool& fz)
{
    x = y = z = 0;
    fx = fy = fz = false;
    size_t mpos = s.find("MPos:");
    size_t wpos = s.find("WPos:");
    size_t pos = std::string::npos;
    if (mpos != std::string::npos) pos = mpos + 5;
    else if (wpos != std::string::npos) pos = wpos + 5;
    if (pos == std::string::npos) return false;
    size_t end = s.find("|", pos);
    if (end == std::string::npos) end = s.find(">", pos);
    if (end == std::string::npos) end = s.size();
    std::string nums = s.substr(pos, end - pos);
    std::vector<std::string> parts;
    std::string cur;
    for (char c : nums)
    {
        if (c == ',') { parts.push_back(cur); cur.clear(); }
        else cur.push_back(c);
    }
    if (!cur.empty()) parts.push_back(cur);
    if (parts.size() >= 1) { x = atof(parts[0].c_str()); fx = true; }
    if (parts.size() >= 2) { y = atof(parts[1].c_str()); fy = true; }
    if (parts.size() >= 3) { z = atof(parts[2].c_str()); fz = true; }
    return fx || fy || fz;
}

namespace {

// position: "?" -> разбор статуса. x,y,z в r, foundPos.
int HandlePosition(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    bool debugMode = a.getBool("debugMode", false);

    if (!LinkOpen(L, a, r, error)) return r.fail(error);
    Sleep(50);   // CH340 успокаивается, потом чистим и спрашиваем
    CncGrblSerialPurgeRx(L.dev);

    if (!CncGrblSerialWrite(L.dev, "?", 1, error))
    {
        LinkFin(L, true);
        return r.fail(error);
    }

    // GRBL отвечает на ? почти мгновенно, но CH340 бывает с задержкой
    std::string statusLine;
    DWORD startTick = GetTickCount();
    while (GetTickCount() - startTick < 500)
    {
        std::string line;
        if (!CncGrblSerialReadLine(L.dev, line, 100)) break;
        if (!line.empty() && line[0] == '<') { statusLine = line; break; }
    }
    LinkFin(L, statusLine.empty());

    if (statusLine.empty())
    {
        r.setI("sent", 1);
        r.setI("received", 0);
        r.setB("foundPos", false);
        return r.fail(L"cnc_err_timeout", L"GRBL: нет ответа <status>");
    }

    double x, y, z;
    bool fx, fy, fz;
    GrblParseStatusPos(statusLine, x, y, z, fx, fy, fz);
    r.setI("sent", 1);
    r.setI("received", (int)statusLine.size());
    if (fx) r.setD("x", x);
    if (fy) r.setD("y", y);
    if (fz) r.setD("z", z);
    r.setB("foundPos", fx || fy || fz);
    if (debugMode) r.addDebug(L"grbl position: " + A2W(statusLine) + L" → x=" + std::to_wstring(x) +
                              L" y=" + std::to_wstring(y) + L" z=" + std::to_wstring(z));
    if (!fx && !fy && !fz)
        return r.fail(L"cnc_err_pos_not_found", L"GRBL: ошибка разбора позиции: " + A2W(statusLine));
    return r.success();
}

// move: относительный/абсолютный G0. Вход уже разобран DLL (dpad/оси/углы): mx, my, [z], moveMode, useMachineCoords.
int HandleMove(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    bool debugMode = a.getBool("debugMode", false);

    double inputX = 0, inputY = 0, inputZ = 0;
    if (!a.getDouble("mx", inputX) || !a.getDouble("my", inputY))
        return r.fail(L"cnc_err_bad_arg", L"move requires x and y");
    std::wstring moveMode = a.text("moveMode");
    if (moveMode == L"abs") moveMode = L"absolute";
    else if (moveMode == L"rel") moveMode = L"relative";
    if (moveMode != L"absolute" && moveMode != L"relative")
        return r.fail(L"cnc_err_bad_arg", L"GRBL: неподдерживаемый режим: " + moveMode);
    bool hasZ = a.getDouble("z", inputZ);
    // "Перейти" использует МАШИННЫЕ координаты (G53) от аппаратного нуля; Ctrl+Ноль - рабочие (G54).
    bool useMachineCoords = a.getBool("useMachineCoords", false);

    if (!LinkOpen(L, a, r, error)) return r.fail(error);
    CncGrblSerialPurgeRx(L.dev);

    // G90/G91 отдельной строкой, затем G0; G53 - на ТОЙ ЖЕ строке (немодальна: "G53\nG0 ..." не работает).
    std::vector<std::string> lines;
    lines.push_back(moveMode == L"relative" ? "G91" : "G90");
    char buf[128];
    if (moveMode == L"absolute" && useMachineCoords)
        snprintf(buf, sizeof(buf), "G53 G0 X%.4f Y%.4f", inputX, inputY);
    else
        snprintf(buf, sizeof(buf), "G0 X%.4f Y%.4f", inputX, inputY);
    std::string g0 = buf;
    if (hasZ)
    {
        snprintf(buf, sizeof(buf), " Z%.4f", inputZ);
        g0 += buf;
    }
    lines.push_back(g0);

    DWORD totalSent = 0;
    for (const auto& line : lines)
    {
        if (debugMode) r.addDebug(L"grbl move tx: " + A2W(line));
        if (!CncGrblSerialWriteLine(L.dev, line, error))
        {
            LinkFin(L, true);
            return r.fail(error);
        }
        totalSent += (DWORD)(line.size() + 1);
        std::string reply;
        int w = WaitOk(L, reply, 2000, 100, false, r, debugMode, L"move");
        if (w == W_ERR)
        {
            LinkFin(L, true);
            return r.fail(L"cnc_err_reject", L"GRBL: ошибка перемещения: " + A2W(reply));
        }
        if (w != W_OK)
        {
            LinkFin(L, true);
            return r.fail(L"cnc_err_timeout", L"GRBL: нет ответа на перемещение: " + A2W(line));
        }
    }

    LinkFin(L, false);
    r.setI("sent", (int)totalSent);
    r.setI("received", 0);
    if (debugMode)
        r.addDebug(L"grbl move OK: " + A2W(lines[0] + "\n" + lines[1]) + L" (mode=" + moveMode + L")");
    return r.success();
}

// jog_start: "$J=G91 <axis><delta> F<feed>" - неблокирующий jog; "ok" читаем, чтобы буфер был чист.
int HandleJogStart(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    bool debugMode = a.getBool("debugMode", false);

    std::wstring axis = a.text("axis");
    double direction = 0.0, distance = 0.0, feed = 0.0;
    a.getDouble("direction", direction);
    a.getDouble("distance", distance);
    a.getDouble("feed", feed);

    if (axis.empty() || distance <= 0.0 || feed <= 0.0)
        return r.fail(L"cnc_err_bad_arg", L"GRBL jog: invalid axis/distance/feed");
    if (axis.size() >= 1) axis[0] = (wchar_t)towupper((wint_t)axis[0]);

    char buf[128];
    double delta = distance * direction;
    snprintf(buf, sizeof(buf), "$J=G91 %c%.4f F%.4f", (char)axis[0], delta, feed);
    std::string cmd(buf);

    if (!LinkOpen(L, a, r, error)) return r.fail(error);
    CncGrblSerialPurgeRx(L.dev);

    if (debugMode) r.addDebug(L"grbl jog tx: " + A2W(cmd));
    if (!CncGrblSerialWriteLine(L.dev, cmd, error))
    {
        LinkFin(L, true);
        return r.fail(error);
    }

    std::string reply;
    int w = WaitOk(L, reply, 2000, 100, false, r, debugMode, L"jog");
    if (w == W_ERR)
    {
        LinkFin(L, true);
        return r.fail(L"cnc_err_reject", L"GRBL: ошибка jog: " + A2W(reply));
    }
    LinkFin(L, w != W_OK);
    r.setI("sent", (int)cmd.size() + 1);
    r.setI("received", w == W_OK ? 2 : 0);
    if (w != W_OK) return r.fail(L"cnc_err_timeout", L"GRBL: нет ответа на jog");
    return r.success();
}

// jog_cancel: real-time 0x85, без "ok". Безопасно без активного jog.
int HandleJogCancel(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    bool debugMode = a.getBool("debugMode", false);
    if (!LinkOpen(L, a, r, error)) return r.fail(error);
    CncGrblSerialPurgeRx(L.dev);

    unsigned char jogCancel = 0x85;
    if (debugMode) r.addDebug(L"grbl jog cancel: 0x85");
    if (!CncGrblSerialWrite(L.dev, &jogCancel, 1, error))
    {
        LinkFin(L, true);
        return r.fail(error);
    }
    Sleep(20);   // дать GRBL обработать
    LinkFin(L, false);
    r.setI("sent", 1);
    r.setI("received", 0);
    return r.success();
}

// reset: "Сброс" = soft reset (0x18) + unlock ($X) + homing ($H, если включён); work offset (G54) не трогаем.
// Окна здесь нет: этапы видны в L.stage, отмена - L.cancel (окно рисует клиент: DLL).
int HandleReset(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    bool debugMode = a.getBool("debugMode", false);
    L.cancel.store(false);
    L.stage.store(0);

    if (!LinkOpen(L, a, r, error)) return r.fail(error);

    bool cancelled = false;
    bool homingDone = false;

    // Шаг 1: soft reset - real-time, без ответа
    L.stage.store(1);
    char reset = 0x18;
    CncGrblSerialWrite(L.dev, &reset, 1, error);
    Sleep(200);
    CncGrblSerialPurgeRx(L.dev);

    // Шаг 2: unlock ($X)
    L.stage.store(2);
    if (CncGrblSerialWriteLine(L.dev, "$X", error))
    {
        std::string reply;
        DWORD start = GetTickCount();
        while (GetTickCount() - start < 500)
        {
            if (L.cancel.load()) { cancelled = true; break; }
            if (!CncGrblSerialReadLine(L.dev, reply, 50)) continue;
            if (debugMode) r.addDebug(L"grbl reset unlock rx: " + A2W(reply));
            if (reply.find("ok") != std::string::npos) break;
        }
    }
    CncGrblSerialPurgeRx(L.dev);

    // Шаг 3: homing ($H). Выключен ($22=0) - GRBL вернёт error, считаем "без homing" и идём дальше.
    if (!cancelled)
    {
        L.stage.store(3);
        if (CncGrblSerialWriteLine(L.dev, "$H", error))
        {
            std::string reply;
            DWORD start = GetTickCount();
            while (GetTickCount() - start < 30000)
            {
                if (L.cancel.load() || L.abort.load())
                {
                    cancelled = true;
                    char softReset = 0x18;       // оборвать homing немедленно
                    CncGrblSerialWrite(L.dev, &softReset, 1, error);
                    if (debugMode) r.addDebug(L"grbl reset: cancelled by user, sent soft reset");
                    break;
                }
                if (!CncGrblSerialReadLine(L.dev, reply, 200)) continue;
                if (debugMode) r.addDebug(L"grbl reset home rx: " + A2W(reply));
                if (reply.find("ok") != std::string::npos) { homingDone = true; break; }
                if (reply.find("error") != std::string::npos)
                {
                    if (debugMode) r.addDebug(L"grbl reset: homing error (probably disabled) — skipping");
                    break;
                }
            }
        }
    }

    // Work offset (G54) НЕ сбрасываем: хранится в EEPROM, пользователь начнёт задание там же ("Ноль" - G10 L20).
    L.stage.store(4);
    LinkFin(L, cancelled);
    r.setI("sent", 10);
    r.setI("received", 0);
    r.setB("cancelled", cancelled);
    r.setB("homingDone", homingDone);

    if (debugMode)
        r.addDebug(cancelled ? L"grbl reset CANCELLED" :
                   (homingDone ? L"grbl reset OK (soft-reset + unlock + home)" : L"grbl reset OK (soft-reset + unlock, no homing)"));
    if (cancelled) return r.fail(L"cnc_err_cancelled", L"Задание отменено");
    return r.success();
}

// origin: G10 L20 X0 Y0 Z0 - текущая точка становится нулём в рабочих координатах.
int HandleOrigin(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    bool debugMode = a.getBool("debugMode", false);
    if (!LinkOpen(L, a, r, error)) return r.fail(error);
    CncGrblSerialPurgeRx(L.dev);

    std::string cmd = "G10 L20 X0 Y0 Z0";
    if (!CncGrblSerialWriteLine(L.dev, cmd, error))
    {
        LinkFin(L, true);
        return r.fail(error);
    }
    std::string reply;
    int w = WaitOk(L, reply, 500, 100, false, r, debugMode, L"origin");
    if (w == W_ERR)
    {
        LinkFin(L, true);
        return r.fail(L"cnc_err_reject", L"GRBL: ошибка установки ноля: " + A2W(reply));
    }
    LinkFin(L, w != W_OK);
    if (w != W_OK) return r.fail(L"cnc_err_timeout", L"GRBL: нет ответа на установку ноля");

    r.setI("sent", (int)(cmd.size() + 1));
    r.setI("received", 0);
    if (debugMode) r.addDebug(L"grbl origin OK");
    return r.success();
}

// start: cycle start "~" (real-time, без ответа)
int HandleStart(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    bool debugMode = a.getBool("debugMode", false);
    if (!LinkOpen(L, a, r, error)) return r.fail(error);
    if (!CncGrblSerialWrite(L.dev, "~", 1, error))
    {
        LinkFin(L, true);
        return r.fail(error);
    }
    Sleep(20);
    LinkFin(L, false);
    r.setI("sent", 1);
    r.setI("received", 0);
    if (debugMode) r.addDebug(L"grbl start OK (cycle start)");
    return r.success();
}

// stop (когда задания в DLL нет): "!" + soft reset + unlock.
int HandleStop(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    bool debugMode = a.getBool("debugMode", false);
    if (!LinkOpen(L, a, r, error))
        return r.fail(L"cnc_err_reject", L"GRBL: ошибка остановки: " + error);

    std::wstring dummy;
    CncGrblSerialWrite(L.dev, "!", 1, dummy);
    Sleep(50);
    char reset = 0x18;
    CncGrblSerialWrite(L.dev, &reset, 1, dummy);
    Sleep(100);
    CncGrblSerialPurgeRx(L.dev);   // СТОП = только остановка: без $X (блокировку снимает «Разблокировать»)
    LinkFin(L, false);

    r.setI("sent", 3);
    r.setI("received", 0);
    if (debugMode) r.addDebug(L"grbl stop OK (feed-hold + soft-reset + unlock)");
    return r.success();
}

// pulse: лазерный импульс - M3 S1000, G4 P<сек>, M5. pulseMs по умолчанию 50.
int HandlePulse(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    bool debugMode = a.getBool("debugMode", false);
    int pulseMs = a.getInt("pulseMs", 50);
    if (pulseMs < 1) pulseMs = 1;

    if (!LinkOpen(L, a, r, error)) return r.fail(error);
    CncGrblSerialPurgeRx(L.dev);

    char buf[64];
    snprintf(buf, sizeof(buf), "G4 P%.3f", pulseMs / 1000.0);
    std::string cmds[] = { "M3 S1000", buf, "M5" };
    DWORD totalSent = 0;
    for (const auto& c : cmds)
    {
        if (debugMode) r.addDebug(L"grbl pulse tx: " + A2W(c));
        if (!CncGrblSerialWriteLine(L.dev, c, error))
        {
            CncGrblSerialWriteLine(L.dev, "M5", error);   // лазер выключить перед выходом
            LinkFin(L, true);
            return r.fail(error);
        }
        totalSent += (DWORD)(c.size() + 1);
        std::string reply;
        int w = WaitOk(L, reply, 500, 100, false, r, debugMode, L"pulse", true);
        if (w == W_ERR)
        {
            CncGrblSerialWriteLine(L.dev, "M5", error);
            LinkFin(L, true);
            return r.fail(L"cnc_err_reject", L"GRBL: ошибка импульса: " + A2W(reply));
        }
        if (w != W_OK)
        {
            CncGrblSerialWriteLine(L.dev, "M5", error);
            LinkFin(L, true);
            return r.fail(L"cnc_err_timeout", L"GRBL: нет ответа на импульс: " + A2W(c));
        }
    }
    LinkFin(L, false);
    r.setI("sent", (int)totalSent);
    r.setI("received", 0);
    if (debugMode) r.addDebug(L"grbl pulse OK: " + std::to_wstring(pulseMs) + L"ms");
    return r.success();
}

// home: $H (нужен $22=1), ждём до 30 с.
int HandleHome(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    bool debugMode = a.getBool("debugMode", false);
    if (!LinkOpen(L, a, r, error)) return r.fail(error);
    CncGrblSerialPurgeRx(L.dev);

    if (!CncGrblSerialWriteLine(L.dev, "$H", error))
    {
        LinkFin(L, true);
        return r.fail(error);
    }
    std::string reply;
    int w = WaitOk(L, reply, 30000, 200, true, r, debugMode, L"home");
    if (w == W_ERR)
    {
        LinkFin(L, true);
        return r.fail(L"cnc_err_reject", L"GRBL: ошибка выхода домой: " + A2W(reply));
    }
    LinkFin(L, w != W_OK);
    if (w != W_OK) return r.fail(L"cnc_err_timeout", L"GRBL: таймаут выхода домой");

    r.setI("sent", 3);
    r.setI("received", 0);
    if (debugMode) r.addDebug(L"grbl home OK");
    return r.success();
}

// zprobe: G0 Z<safe>; G91 G38.2 Z-<depth> F<feed>; G90 G10 L20 P0 Z<offset>; G0 Z<safe>. По 10 с на строку.
int HandleZProbe(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    bool debugMode = a.getBool("debugMode", false);

    double probeDepth = 5.0, probeFeed = 100.0, probeOffset = 0.0, probeSafeZ = 20.0;
    a.getDouble("probeDepth", probeDepth);
    a.getDouble("probeFeed", probeFeed);
    a.getDouble("probeOffset", probeOffset);
    a.getDouble("probeSafeZ", probeSafeZ);
    if (probeDepth <= 0.0) probeDepth = 5.0;
    if (probeFeed <= 0.0) probeFeed = 100.0;
    if (probeSafeZ < 0.0) probeSafeZ = 20.0;

    if (!LinkOpen(L, a, r, error)) return r.fail(error);
    CncGrblSerialPurgeRx(L.dev);

    char buf[128];
    std::vector<std::string> lines;
    snprintf(buf, sizeof(buf), "G90 G0 Z%.4f", probeSafeZ);               lines.push_back(buf);
    snprintf(buf, sizeof(buf), "G91 G38.2 Z-%.4f F%.4f", probeDepth, probeFeed); lines.push_back(buf);
    snprintf(buf, sizeof(buf), "G90 G10 L20 P0 Z%.4f", probeOffset);       lines.push_back(buf);
    snprintf(buf, sizeof(buf), "G0 Z%.4f", probeSafeZ);                    lines.push_back(buf);

    DWORD totalSent = 0;
    for (const auto& line : lines)
    {
        if (debugMode) r.addDebug(L"grbl zprobe tx: " + A2W(line));
        if (!CncGrblSerialWriteLine(L.dev, line, error))
        {
            LinkFin(L, true);
            return r.fail(error);
        }
        totalSent += (DWORD)(line.size() + 1);
        std::string reply;
        int w = WaitOk(L, reply, 10000, 100, false, r, debugMode, L"zprobe");
        if (w == W_ERR)
        {
            LinkFin(L, true);
            return r.fail(L"cnc_err_reject", L"GRBL: ошибка Z-probe: " + A2W(reply));
        }
        if (w != W_OK)
        {
            LinkFin(L, true);
            return r.fail(L"cnc_err_timeout", L"GRBL: нет ответа на Z-probe: " + A2W(line));
        }
    }
    LinkFin(L, false);
    r.setI("sent", (int)totalSent);
    r.setI("received", 0);
    if (debugMode) r.addDebug(L"grbl zprobe OK");
    return r.success();
}

// unlock: $X. Ответ "error" не обрывает ожидание (как раньше): ждём "ok" до 500 мс.
int HandleUnlock(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    if (!LinkOpen(L, a, r, error)) return r.fail(error);
    CncGrblSerialPurgeRx(L.dev);

    if (!CncGrblSerialWriteLine(L.dev, "$X", error))
    {
        LinkFin(L, true);
        return r.fail(error);
    }
    std::string reply;
    int w = WaitOk(L, reply, 500, 100, false, r, false, L"unlock", false);
    LinkFin(L, w != W_OK);
    if (w != W_OK) return r.fail(L"cnc_err_timeout", L"GRBL: нет ответа на разблокировку");

    r.setI("sent", 3);
    r.setI("received", 0);
    return r.success();
}

// ---- настройки $$ / $N=value ----
// "$N=value" или "$N = value" -> (N, value). Стартовые строки $N0/$N1 -> 1000/1001.
bool ParseSettingLine(const std::string& line, int& dollarN, std::string& value)
{
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) i++;
    if (i >= line.size() || line[i] != '$') return false;
    i++;
    if (i < line.size() && (line[i] == 'N' || line[i] == 'n'))
    {
        i++;
        if (i >= line.size() || line[i] < '0' || line[i] > '9') return false;
        int nidx = line[i] - '0';
        i++;
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) i++;
        if (i >= line.size() || line[i] != '=') return false;
        i++;
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) i++;
        dollarN = 1000 + nidx;
        value = line.substr(i);
        if (!value.empty() && value.back() == '\r') value.pop_back();
        return true;
    }
    int n = 0;
    bool any = false;
    while (i < line.size() && line[i] >= '0' && line[i] <= '9') { n = n * 10 + (line[i] - '0'); i++; any = true; }
    if (!any) return false;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) i++;
    if (i >= line.size() || line[i] != '=') return false;
    i++;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) i++;
    dollarN = n;
    value = line.substr(i);
    if (!value.empty() && value.back() == '\r') value.pop_back();
    return true;
}

std::vector<std::wstring> SplitFields(const std::wstring& s)
{
    std::vector<std::wstring> out;
    std::wstring cur;
    for (wchar_t c : s)
    {
        if (c == L',') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
        else cur.push_back(c);
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// grbl_read: fields = имена через запятую, q_<имя> = "$N"; ответ a_<имя> = значение.
int HandleSettingsRead(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    bool debugMode = a.getBool("debugMode", false);
    int timeoutMs = a.getInt("timeoutMs", 1500);

    std::wstring fieldsStr = a.text("fields");
    if (fieldsStr.empty())
        return r.fail(L"cnc_err_no_fields", L"GRBL: нет полей для чтения");
    std::vector<std::wstring> fieldNames = SplitFields(fieldsStr);
    if (fieldNames.empty())
        return r.fail(L"cnc_err_no_fields", L"GRBL: нет полей для чтения");

    std::map<int, std::wstring> dollarToName;
    std::vector<std::pair<std::wstring, int> > nameToDollar;
    for (const auto& name : fieldNames)
    {
        std::wstring qVal = a.text("q_" + GrblW2U(name));
        if (qVal.empty()) continue;
        int dollarN = -1;
        if (qVal.size() >= 2 && qVal[0] == L'$')
        {
            std::wstring rest = qVal.substr(1);
            if (rest.size() >= 2 && (rest[0] == L'N' || rest[0] == L'n'))
            {
                if (rest.size() == 2 && rest[1] >= L'0' && rest[1] <= L'9') dollarN = 1000 + (rest[1] - L'0');
            }
            else
            {
                int n = 0;
                bool any = false;
                for (wchar_t c : rest)
                {
                    if (c < L'0' || c > L'9') break;
                    n = n * 10 + (c - L'0');
                    any = true;
                }
                if (any) dollarN = n;
            }
        }
        if (dollarN < 0) continue;
        dollarToName[dollarN] = name;
        nameToDollar.push_back(std::make_pair(name, dollarN));
    }
    if (dollarToName.empty())
        return r.fail(L"cnc_err_no_fields", L"GRBL: нет валидных адресов $N");

    if (!LinkOpen(L, a, r, error)) return r.fail(error);
    CncGrblSerialPurgeRx(L.dev);

    if (!CncGrblSerialWriteLine(L.dev, "$$", error))
    {
        LinkFin(L, true);
        return r.fail(error);
    }

    std::map<int, std::string> settings;
    int totalLines = 0;
    DWORD startTick = GetTickCount();
    while (GetTickCount() - startTick < (DWORD)timeoutMs)
    {
        if (L.abort.load()) break;
        std::string line;
        if (!CncGrblSerialReadLine(L.dev, line, 100)) continue;
        totalLines++;
        if (debugMode && totalLines < 10) r.addDebug(L"grbl_read rx: " + A2W(line));
        if (line.find("ok") == 0) break;   // конец списка
        int dn = -1;
        std::string val;
        if (ParseSettingLine(line, dn, val)) settings[dn] = val;
    }
    LinkFin(L, false);

    int count = 0;
    for (const auto& nv : nameToDollar)
    {
        auto it = settings.find(nv.second);
        if (it == settings.end()) continue;
        r.setS("a_" + GrblW2U(nv.first), A2W(it->second));
        count++;
    }

    r.setI("sent", 3);   // "$$\n"
    r.setI("received", totalLines);
    r.setI("settingsCount", count);
    if (debugMode) r.addDebug(L"grbl_read OK: " + std::to_wstring(count) + L"/" +
                              std::to_wstring((long long)nameToDollar.size()) + L" fields, " + std::to_wstring(totalLines) + L" lines");
    if (count == 0)
        return r.fail(L"cnc_err_no_addr", L"GRBL: нет совпадающих настроек");
    return r.success();
}

// grbl_write: fields = имена, q_<имя> = "$N", w_<имя> = значение; шлём "$N=value" по одному.
int HandleSettingsWrite(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    std::wstring error;
    bool debugMode = a.getBool("debugMode", false);

    std::wstring fieldsStr = a.text("fields");
    if (fieldsStr.empty())
        return r.fail(L"cnc_err_no_fields", L"GRBL: нет полей для записи");
    std::vector<std::wstring> fieldNames = SplitFields(fieldsStr);

    std::vector<std::pair<std::string, std::string> > writes;
    for (const auto& name : fieldNames)
    {
        std::wstring qVal = a.text("q_" + GrblW2U(name));
        std::wstring wVal = a.text("w_" + GrblW2U(name));
        if (qVal.empty() || wVal.empty()) continue;
        std::string addr, val;
        for (wchar_t c : qVal) if (c < 128) addr.push_back((char)c);
        for (wchar_t c : wVal) if (c < 128) val.push_back((char)c);
        writes.push_back(std::make_pair(addr, val));
    }
    if (writes.empty())
        return r.fail(L"cnc_err_no_fields", L"GRBL: нет полей для записи");

    if (!LinkOpen(L, a, r, error)) return r.fail(error);
    CncGrblSerialPurgeRx(L.dev);

    DWORD totalSent = 0;
    int okCount = 0, errCount = 0;
    std::string lastError;
    for (size_t i = 0; i < writes.size(); i++)
    {
        std::string cmd = writes[i].first + "=" + writes[i].second;
        if (debugMode) r.addDebug(L"grbl_write tx: " + A2W(cmd));
        if (!CncGrblSerialWriteLine(L.dev, cmd, error))
        {
            LinkFin(L, true);
            return r.fail(error);
        }
        totalSent += (DWORD)(cmd.size() + 1);

        std::string reply;
        int w = WaitOk(L, reply, 1000, 100, false, r, false, L"write");
        if (w == W_OK) okCount++;
        else if (w == W_ERR)
        {
            errCount++;
            lastError = reply;
            if (debugMode) r.addDebug(L"grbl_write error: " + A2W(reply));
        }
        if (w == W_NONE && errCount == 0)
        {
            LinkFin(L, true);
            return r.fail(L"cnc_err_timeout", L"GRBL: нет ответа на запись: " + A2W(cmd));
        }
    }

    LinkFin(L, false);
    r.setI("sent", (int)totalSent);
    r.setI("received", okCount + errCount);
    r.setI("settingsCount", okCount);
    if (errCount > 0)
    {
        r.setS("lastError", A2W(lastError));
        if (debugMode) r.addDebug(L"grbl_write done: ok=" + std::to_wstring(okCount) + L" err=" + std::to_wstring(errCount));
        return r.fail(L"cnc_err_timeout", L"GRBL: ошибки записи: " + std::to_wstring(errCount) + L" errors. Last: " + A2W(lastError));
    }
    if (debugMode) r.addDebug(L"grbl_write OK: " + std::to_wstring(okCount) + L" settings written");
    return r.success();
}

// raw_line: ручная команда из консоли. line - как есть. Однобайтовые real-time ("?", "!", "~", "^X" = 0x18, 0x9E)
// уходят ОДНИМ байтом без перевода строки; прочее ($I, $$, G-код) - строкой. Ответ целиком (до ok/error/ALARM
// или тишины) - в reply, строки через '\n'. "Идёт задание в DLL" проверяет клиент (DLL), здесь этого не знают.
int HandleRawLine(GrblLink& L, const GrblArgs& a, GrblResult& r)
{
    bool debugMode = a.getBool("debugMode", false);
    std::wstring lw = a.text("line");
    std::string line;
    for (wchar_t c : lw) line.push_back(c < 128 ? (char)c : '?');
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r' || line.back() == '\n'))
        line.pop_back();
    size_t lb = line.find_first_not_of(" \t");
    line = (lb == std::string::npos) ? std::string() : line.substr(lb);
    if (line.empty())
        return r.fail(L"cnc_err_bad_arg", L"GRBL: пустая команда");

    char rt = 0;
    if (line == "?" || line == "!" || line == "~") rt = line[0];
    else if (line == "^X" || line == "^x" || _stricmp(line.c_str(), "ctrl-x") == 0 || _stricmp(line.c_str(), "0x18") == 0) rt = 0x18;
    // GRBL 1.1 Toggle Spindle Stop (только в Hold). Байт > 127 текстом не пройдёт - только словом.
    else if (_stricmp(line.c_str(), "0x9E") == 0 || _stricmp(line.c_str(), "spindle_toggle") == 0) rt = (char)0x9E;

    std::wstring error;
    if (!LinkOpen(L, a, r, error)) return r.fail(error);
    Sleep(30);
    CncGrblSerialPurgeRx(L.dev);

    bool wrote = rt ? CncGrblSerialWrite(L.dev, &rt, 1, error) : CncGrblSerialWriteLine(L.dev, line, error);
    if (!wrote)
    {
        LinkFin(L, true);
        return r.fail(error);
    }
    if (debugMode) r.addDebug(L"grbl raw tx: " + A2W(line));

    // Soft-reset: плата перезагружается и печатает приветствие - ждём дольше.
    int timeoutMs = a.getInt("timeoutMs", rt == 0x18 ? 3000 : 2000);
    std::string reply;
    int nLines = 0;
    DWORD start = GetTickCount();
    while (GetTickCount() - start < (DWORD)timeoutMs)
    {
        if (L.abort.load()) break;
        std::string ln;
        // Пауза между строками $$ / $I маленькая; 300 мс тишины = ответ кончился (первую строку ждём до общего таймаута).
        if (!CncGrblSerialReadLine(L.dev, ln, nLines ? 300 : 100))
        {
            if (nLines) break;
            continue;
        }
        if (ln.empty()) continue;
        if (!reply.empty()) reply += "\n";
        reply += ln;
        nLines++;
        if (debugMode) r.addDebug(L"grbl raw rx: " + A2W(ln));
        if (rt == '?' && ln[0] == '<') break;
        if (ln == "ok" || ln.compare(0, 6, "error:") == 0 || ln.compare(0, 6, "ALARM:") == 0) break;
    }
    LinkFin(L, false);

    r.setS("reply", A2W(reply));
    r.setI("sent", (int)line.size() + (rt ? 0 : 1));
    r.setI("received", (int)reply.size());
    // "!" / "~" / 0x9E GRBL молча исполняет - пустой ответ для них не ошибка.
    if (nLines == 0 && rt != '!' && rt != '~' && rt != (char)0x9E)
        return r.fail(L"cnc_err_timeout", L"GRBL: нет ответа на команду");
    return r.success();
}

} // namespace

int GrblRunShort(GrblLink& L, const std::string& cmd, const GrblArgs& a, GrblResult& r)
{
    L.abort.store(false);
    if (cmd == "ping" || cmd == "test") return HandlePing(L, a, r);
    if (cmd == "position")  return HandlePosition(L, a, r);
    if (cmd == "move")      return HandleMove(L, a, r);
    if (cmd == "reset")     return HandleReset(L, a, r);
    if (cmd == "origin")    return HandleOrigin(L, a, r);
    if (cmd == "start")     return HandleStart(L, a, r);
    if (cmd == "stop" || cmd == "pause") return HandleStop(L, a, r);
    if (cmd == "pulse")     return HandlePulse(L, a, r);
    if (cmd == "home")      return HandleHome(L, a, r);
    if (cmd == "zprobe")    return HandleZProbe(L, a, r);
    if (cmd == "grbl_read") return HandleSettingsRead(L, a, r);
    if (cmd == "grbl_write") return HandleSettingsWrite(L, a, r);
    if (cmd == "unlock")    return HandleUnlock(L, a, r);
    if (cmd == "raw_line")  return HandleRawLine(L, a, r);
    if (cmd == "jog_start") return HandleJogStart(L, a, r);
    if (cmd == "jog_cancel") return HandleJogCancel(L, a, r);
    return r.fail(L"cnc_err_unsupported_cmd", L"GRBL: команда не поддерживается: " + GrblU2W(cmd));
}

bool GrblLinkEnsureOpen(GrblLink& L, const GrblArgs& a, GrblResult& r, std::wstring& error)
{
    return LinkOpen(L, a, r, error);
}

// ===============================================================================================
// Задание: потоковая отправка G-code (USB) со счётом байтов RX-буфера GRBL
// ===============================================================================================
bool GrblJobSplit(const std::string& gcode, GrblJob& J)
{
    J.lines.clear();
    J.totalExec = 0;
    std::string cur;
    for (char c : gcode)
    {
        if (c == '\n') { J.lines.push_back(cur); cur.clear(); }
        else if (c != '\r') cur.push_back(c);
    }
    if (!cur.empty()) J.lines.push_back(cur);
    for (const auto& ln : J.lines)
    {
        size_t tb = ln.find_first_not_of(" \t");
        if (tb == std::string::npos || ln[tb] == ';') continue;
        J.totalExec++;
    }
    return J.totalExec > 0;
}

void GrblJobCancel(GrblLink& L, GrblJob& J)
{
    if (J.done.load()) return;
    J.cancelled.store(true);
    J.paused.store(false);
    J.phase.store(GJ_STOPPING);
    unsigned char b = '!';
    GrblRtWrite(L, &b, 1);          // feed hold сразу; остальное (0x18) делает поток задания
}

void GrblJobPause(GrblLink& L, GrblJob& J, bool pause)
{
    if (J.done.load() || J.cancelled.load()) return;
    J.paused.store(pause);
    // Пауза = "!" + 0x9E (Toggle Spindle Stop, действует в Hold: гасит нагрев/шпиндель/лазер); продолжение = "~"
    // (GRBL 1.1 сам возвращает шпиндель после spindle-stop-override). Для всех модулей (решение 06.12.2026).
    if (pause)
    {
        unsigned char b[2] = { (unsigned char)'!', (unsigned char)0x9E };
        GrblRtWrite(L, b, 2);
    }
    else
    {
        unsigned char b = '~';
        GrblRtWrite(L, &b, 1);
    }
}

namespace {

// Окно RX-буфера GRBL: 128 байт, один занят служебно -> 127; берём с запасом 120.
const int kRxBudget = 120;
const DWORD kJobPollMs = 250;           // опрос "?"
const DWORD kJobSilenceMs = 15000;      // ни байта (даже статуса) столько - связь потеряна

void JobFail(GrblJob& J, const char* code, const std::string& text)
{
    {
        std::lock_guard<std::mutex> g(J.mx);
        J.errCode = code;
        J.lastError = text;
    }
    J.failed.store(true);
}

} // namespace

int GrblJobRun(GrblLink& L, GrblJob& J)
{
    CncGrblSerialDevice& dev = L.dev;
    J.phase.store(GJ_RUN);
    if (!CncGrblDevIsOpen(dev))
    {
        JobFail(J, "cnc_err_com", "GRBL: порт не открыт");
        J.phase.store(GJ_DONE);
        J.done.store(true);
        return 0;
    }

    std::deque<int> infl;               // длины ушедших и ещё не подтверждённых строк
    std::deque<size_t> inflIdx;         // их номера в J.lines (для текста ошибки stopOnError)
    int inflBytes = 0;
    std::string rx;
    DWORD lastRx = GetTickCount();
    DWORD lastPoll = 0;
    bool linkLost = false, freshIdle = false;
    std::string alarmText;

    auto handleLine = [&](const std::string& line) {
        if (line.empty()) return;
        if (line == "ok")
        {
            if (!infl.empty()) { inflBytes -= infl.front(); infl.pop_front(); inflIdx.pop_front(); }
            J.okCount.fetch_add(1);
            freshIdle = false;
        }
        else if (line.compare(0, 5, "error") == 0)
        {
            size_t badIdx = (size_t)-1;
            if (!infl.empty()) { inflBytes -= infl.front(); infl.pop_front(); badIdx = inflIdx.front(); inflIdx.pop_front(); }
            J.errCount.fetch_add(1);
            { std::lock_guard<std::mutex> g(J.mx); J.lastError = line; }
            freshIdle = false;
            // stopOnError: первая error:N срывает задание (hold + 0x18 ниже), а не пропускается
            if (J.stopOnError && alarmText.empty())
            {
                alarmText = "GRBL: " + line;
                if (badIdx < J.lines.size())
                    alarmText += " (строка " + std::to_string(badIdx + 1) + ": " + J.lines[badIdx].substr(0, 60) + ")";
            }
            // error:9 - G-code заблокирован (ALARM / станок не разблокирован): остальные строки получат то же, не гнать их
            if (line.compare(0, 7, "error:9") == 0 && alarmText.empty())
                alarmText = "GRBL: " + line + " (станок заблокирован, нужна разблокировка)";
        }
        else if (line[0] == '<')
        {
            size_t e = line.find_first_of("|>", 1);
            std::string st = line.substr(1, e == std::string::npos ? std::string::npos : e - 1);
            char c = st.empty() ? 0 : st[0];
            J.machState.store(c);
            { std::lock_guard<std::mutex> g(J.mx); J.statusLine = line; }
            if (c == 'A' && st.compare(0, 5, "Alarm") == 0 && alarmText.empty()) alarmText = "GRBL: " + st;
            if (c == 'I') freshIdle = true;
            if (J.onStatus) J.onStatus(line);
        }
        else if (line.compare(0, 5, "ALARM") == 0)
        {
            if (alarmText.empty()) alarmText = "GRBL: " + line;
        }
        else if (line.compare(0, 5, "Grbl ") == 0 && !J.cancelled.load())
        {
            if (alarmText.empty()) alarmText = "GRBL: станок перезагрузился во время задания";   // сброс кнопкой/аварийка
        }
        // [MSG:...], [GC:...] и прочее - игнорируем
    };

    // Принять всё, что пришло (без ожидания), разобрать на строки.
    auto readRx = [&]() {
        if (dev.s != INVALID_SOCKET)           // Wi-Fi (telnet): без ожидания забрать пришедшее; закрытие станком = потеря связи
        {
            bool alive = CncGrblTcpPump(dev, 0);
            if (!dev.rx.empty())
            {
                rx.append(dev.rx);
                dev.rx.clear();
                lastRx = GetTickCount();
            }
            if (!alive) linkLost = true;
        }
        else
        {
        if (dev.h == INVALID_HANDLE_VALUE) { linkLost = true; return; }
        DWORD errs = 0;
        COMSTAT st;
        if (!ClearCommError(dev.h, &errs, &st)) { linkLost = true; return; }
        while (st.cbInQue > 0)
        {
            char buf[256];
            DWORD want = st.cbInQue < sizeof(buf) ? st.cbInQue : (DWORD)sizeof(buf), got = 0;
            if (!ReadFile(dev.h, buf, want, &got, nullptr) || got == 0) break;
            rx.append(buf, got);
            st.cbInQue -= got;
            lastRx = GetTickCount();
        }
        }
        size_t p;
        while ((p = rx.find('\n')) != std::string::npos)
        {
            std::string line = rx.substr(0, p);
            rx.erase(0, p + 1);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            handleLine(line);
        }
        if (rx.size() > 2048) rx.clear();
        J.inflightBytes.store(inflBytes);
    };

    auto poll = [&]() {
        if (GetTickCount() - lastPoll < kJobPollMs) return;
        lastPoll = GetTickCount();
        unsigned char q = '?';
        if (!GrblRtWrite(L, &q, 1)) linkLost = true;
    };

    // Общая проверка срыва: true - задание надо бросать.
    auto broken = [&]() -> bool {
        if (!alarmText.empty()) { JobFail(J, "cnc_err_reject", alarmText); return true; }
        if (linkLost) { JobFail(J, "cnc_err_com", "GRBL: потеряна связь со станком"); return true; }
        if (GetTickCount() - lastRx > kJobSilenceMs) { JobFail(J, "cnc_err_timeout", "GRBL: станок не отвечает"); return true; }
        return false;
    };

    CncGrblSerialPurgeRx(dev);
    bool abortedByFault = false;

    for (size_t i = 0; i < J.lines.size() && !abortedByFault; ++i)
    {
        if (J.cancelled.load()) break;
        const std::string& ln = J.lines[i];
        size_t tb = ln.find_first_not_of(" \t");
        if (tb == std::string::npos || ln[tb] == ';') continue;
        int need = (int)ln.size() + 1;

        // ждать места в буфере станка и снятия паузы
        while (!J.cancelled.load() && (J.paused.load() || (inflBytes > 0 && inflBytes + need > kRxBudget)))
        {
            readRx();
            poll();
            if (broken()) { abortedByFault = true; break; }
            Sleep(1);
        }
        if (abortedByFault || J.cancelled.load()) break;

        std::string buf = ln + "\n";
        if (!GrblRtWrite(L, buf.data(), (DWORD)buf.size()))
        {
            linkLost = true;
            broken();
            abortedByFault = true;
            break;
        }
        infl.push_back(need);
        inflIdx.push_back(i);
        inflBytes += need;
        J.inflightBytes.store(inflBytes);
        J.execNum.fetch_add(1);
        readRx();
        poll();
        if (broken()) abortedByFault = true;
    }

    // все строки ушли: дождаться подтверждений и конца движения (Idle после последнего "ok")
    if (!abortedByFault && !J.cancelled.load())
    {
        J.phase.store(GJ_FINISH);
        freshIdle = false;
        for (;;)
        {
            if (J.cancelled.load()) break;
            readRx();
            poll();
            if (broken()) { abortedByFault = true; break; }
            if (inflBytes == 0 && freshIdle) break;
            Sleep(5);
        }
    }

    // Отмена = только остановка: плавный hold, сброс планировщика (0x18 гасит и шпиндель/нагрев).
    // Без $X и без возврата в ноль - станок сам никуда не едет.
    if (J.cancelled.load() && !abortedByFault)
    {
        J.phase.store(GJ_STOPPING);
        std::wstring e;
        Sleep(500);                                  // feed hold уже ушёл, дать станку остановиться
        char reset = 0x18;
        GrblRtWrite(L, &reset, 1);
        Sleep(200);
        CncGrblSerialPurgeRx(dev);
    }

    // Срыв (error:9, stopOnError, ALARM, 15 с тишины), порт/сокет жив: снять нагрев/шпиндель - hold + 0x18.
    // Потеря связи - как раньше (писать некуда).
    if (abortedByFault && !linkLost)
    {
        J.phase.store(GJ_STOPPING);
        unsigned char hold = '!';
        GrblRtWrite(L, &hold, 1);
        Sleep(300);
        unsigned char reset = 0x18;
        GrblRtWrite(L, &reset, 1);
        Sleep(200);
        CncGrblSerialPurgeRx(dev);
    }

    J.inflightBytes.store(0);
    J.phase.store(GJ_DONE);
    J.done.store(true);
    return J.failed.load() ? 0 : 1;
}

// ===============================================================================================
// SD-задание (FluidNC): HTTP-загрузка файла на SD, разбор ответов станка. Перенесено из cnc.cpp: одна копия на хост и DLL.
// ===============================================================================================
// Один HTTP-запрос к веб-серверу станка. Тело = head + data + tail (многомегабайтный
// файл не склеивается в лишнюю копию). onSent(отправлено, всего) зовётся по ходу
// записи тела; вернула false - запрос прерывается (отмена).
bool CncGrblHttp(const std::wstring& host, int port, const wchar_t* verb,
                        const std::wstring& path, const std::wstring& headers,
                        const std::string& head, const std::string* data, const std::string& tail,
                        std::string& respBody, DWORD& status, std::wstring& error,
                        const std::function<bool(size_t, size_t)>& onSent)
{
    respBody.clear();
    status = 0;
    error.clear();
    std::wstring where = host + L":" + std::to_wstring(port);
    DWORD httpT0 = GetTickCount();
    struct HttpLog {
        const wchar_t* verb; const std::wstring& where; const std::wstring& path;
        size_t sendBytes; DWORD t0; DWORD& status; std::wstring& error; std::string& body;
        ~HttpLog() {
            std::wstring m = L"HTTP " + std::wstring(verb) + L" " + where + path +
                L" sent=" + std::to_wstring((long long)sendBytes) +
                L" -> " + (error.empty() ? L"status " + std::to_wstring(status) : error) +
                L" (" + std::to_wstring((unsigned)(GetTickCount() - t0)) + L" ms)";
            CncWifiLog(m, true);
            if (!body.empty())
                CncWifiLogA("HTTP body[" + std::to_string(body.size()) + "]: " +
                            CncWifiLogEsc(body.data(), body.size() > 600 ? 600 : body.size()), true);
        }
    } httpLog{ verb, where, path, head.size() + (data ? data->size() : 0) + tail.size(),
               httpT0, status, error, respBody };
    HINTERNET hSes = WinHttpOpen(L"woodman", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                 WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSes) { error = L"HTTP: WinHttpOpen " + std::to_wstring(GetLastError()); return false; }
    WinHttpSetTimeouts(hSes, 3000, 3000, 30000, 30000);
    HINTERNET hCon = WinHttpConnect(hSes, host.c_str(), (INTERNET_PORT)port, 0);
    HINTERNET hReq = hCon ? WinHttpOpenRequest(hCon, verb, path.c_str(), nullptr,
                                               WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0) : nullptr;
    bool ok = false;
    if (!hReq)
    {
        error = L"HTTP: " + where + L" (" + std::to_wstring(GetLastError()) + L")";
    }
    else
    {
        size_t total = head.size() + (data ? data->size() : 0) + tail.size();
        size_t sentBytes = 0;
        bool aborted = false;
        auto writePart = [&](const char* p, size_t n) -> bool {
            while (n > 0)
            {
                DWORD chunk = n > 8192 ? 8192 : (DWORD)n;
                DWORD written = 0;
                if (!WinHttpWriteData(hReq, p, chunk, &written) || written == 0) return false;
                p += written;
                n -= written;
                sentBytes += written;
                if (onSent && !onSent(sentBytes, total)) { aborted = true; return false; }
            }
            return true;
        };
        BOOL sent = WinHttpSendRequest(hReq,
            headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
            headers.empty() ? 0 : (DWORD)-1L,
            WINHTTP_NO_REQUEST_DATA, 0, (DWORD)total, 0);
        if (!sent)
        {
            error = L"HTTP: no answer from " + where + L" (" + std::to_wstring(GetLastError()) + L")";
        }
        else if (!writePart(head.data(), head.size()) ||
                 (data && !writePart(data->data(), data->size())) ||
                 !writePart(tail.data(), tail.size()))
        {
            error = aborted ? std::wstring(L"HTTP: cancelled")
                            : L"HTTP: send failed (" + std::to_wstring(GetLastError()) + L")";
        }
        else if (!WinHttpReceiveResponse(hReq, nullptr))
        {
            error = L"HTTP: no response from " + where + L" (" + std::to_wstring(GetLastError()) + L")";
        }
        else
        {
            DWORD sz = sizeof(status);
            WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
            for (;;)
            {
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(hReq, &avail) || avail == 0) break;
                std::string part(avail, '\0');
                DWORD got = 0;
                if (!WinHttpReadData(hReq, &part[0], avail, &got) || got == 0) break;
                respBody.append(part.data(), got);
                if (respBody.size() > (1u << 20)) break;
            }
            ok = true;
        }
    }
    if (hReq) WinHttpCloseHandle(hReq);
    if (hCon) WinHttpCloseHandle(hCon);
    WinHttpCloseHandle(hSes);
    return ok;
}

// Значение "key" в JSON-ответе FluidNC на [from, to) - строкой, без кавычек.
// Разбор нарочно примитивный: ответ плоский и известный. valEnd - конец значения.
bool CncJsonFindValue(const std::string& js, const char* key, size_t from, size_t to,
                             std::string& val, size_t* valEnd)
{
    std::string pat = std::string("\"") + key + "\"";
    size_t p = js.find(pat, from);
    if (p == std::string::npos || p >= to) return false;
    p = js.find(':', p + pat.size());
    if (p == std::string::npos || p >= to) return false;
    ++p;
    while (p < js.size() && (js[p] == ' ' || js[p] == '\t')) ++p;
    if (p < js.size() && js[p] == '"')
    {
        ++p;
        size_t e = js.find('"', p);
        if (e == std::string::npos) return false;
        val = js.substr(p, e - p);
        if (valEnd) *valEnd = e + 1;
        return true;
    }
    size_t e = js.find_first_of(",}]", p);
    if (e == std::string::npos) e = js.size();
    val = js.substr(p, e - p);
    while (!val.empty() && (val.back() == ' ' || val.back() == '\r' || val.back() == '\n')) val.pop_back();
    if (valEnd) *valEnd = e;
    return true;
}

// "123456" -> точно; "12.3 KB" / "1.2 MB" -> примерно (так FluidNC пишет total/used).
bool CncParseSizeText(const std::string& s, double& bytes, bool& exact)
{
    bytes = 0.0;
    exact = false;
    const char* p = s.c_str();
    char* end = nullptr;
    double v = strtod(p, &end);
    if (end == p) return false;
    std::string u;
    for (const char* q = end; *q; ++q)
    {
        char c = *q;
        if (c == ' ' || c == '\t') continue;
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        u.push_back(c);
    }
    if (u.empty() || u == "B") { bytes = v; exact = (v == floor(v)); return true; }
    if (u == "KB" || u == "K") { bytes = v * 1024.0; return true; }
    if (u == "MB" || u == "M") { bytes = v * 1024.0 * 1024.0; return true; }
    if (u == "GB" || u == "G") { bytes = v * 1024.0 * 1024.0 * 1024.0; return true; }
    return false;
}

// Размер файла fileName (без "/") в JSON-списке SD. false - файла нет.
bool CncGrblSdFindFile(const std::string& js, const std::string& fileName,
                              double& size, bool& exact)
{
    size_t pos = 0;
    for (;;)
    {
        std::string name;
        size_t after = 0;
        if (!CncJsonFindValue(js, "name", pos, js.size(), name, &after)) return false;
        size_t objStart = js.rfind('{', after);
        if (objStart == std::string::npos) objStart = 0;
        size_t objEnd = js.find('}', after);
        if (objEnd == std::string::npos) objEnd = js.size();
        if (_stricmp(name.c_str(), fileName.c_str()) == 0)
        {
            std::string sz;
            return CncJsonFindValue(js, "size", objStart, objEnd, sz, nullptr) &&
                   CncParseSizeText(sz, size, exact);
        }
        pos = after;
    }
}

// "<Run|MPos:...|FS:...|SD:12.34,/woodman.nc>" -> state "Run", pct 12.34.
// Формат поля прогресса FluidNC (jc->_progress) по исходникам не найден: ищем
// "SD:" / "LocalFS:" и берём число. Поля нет -> pct < 0.
void CncGrblParseStatus(const std::string& line, std::string& state, double& pct)
{
    state.clear();
    pct = -1.0;
    size_t b = line.find('<');
    if (b == std::string::npos) return;
    size_t e = line.find_first_of("|>", b + 1);
    if (e == std::string::npos) return;
    state = line.substr(b + 1, e - b - 1);
    size_t colon = state.find(':');      // "Hold:0", "Door:1"
    if (colon != std::string::npos) state = state.substr(0, colon);
    static const char* keys[] = { "|SD:", "|LocalFS:", "|Localfs:" };
    for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); ++k)
    {
        size_t p = line.find(keys[k]);
        if (p == std::string::npos) continue;
        pct = atof(line.c_str() + p + strlen(keys[k]));
        if (pct < 0.0) pct = 0.0;
        break;
    }
}
std::wstring CncGrblMmSs(DWORD ms)
{
    DWORD s = ms / 1000;
    wchar_t buf[32];
    swprintf_s(buf, 32, L"%u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
    return buf;
}

// ---- SD-задание GRBL по Wi-Fi (FluidNC), в хосте ----
// Файл не стримится построчно: обрыв посреди потока = станок доедает буфер и встаёт с включённым M3. Как у 3Д-принтеров:
// файл целиком по HTTP на SD-карту станка, сверка размера, запуск $SD/Run, дальше только слежение по telnet ("?" раз в ~300 мс).
// По исходникам FluidNC (WebUIServer.cpp / FileCommands.cpp / Job.cpp):
//  - POST /upload = SD; имя файла, начинающееся с "/", берётся как есть; размер - поле "<полное имя>S";
//  - GET /upload?path=/ - JSON: files[{name,size}], total/used - строками;
//  - $SD/Run отвечает "ok" только когда файл ДОРАБОТАЛ (ack отложен).
// СТОП = только остановка (решение 06.12.2026): "!" и 0x18, без $X и без возврата в ноль.
int GrblJobRunSd(GrblLink& L, GrblJob& J)
{
    CncGrblSerialDevice& dev = L.dev;
    J.phase.store(GJ_RUN);
    auto finish = [&]() -> int {
        J.phase.store(GJ_DONE);
        J.done.store(true);
        return J.failed.load() ? 0 : 1;
    };
    auto setLabel = [&](const std::wstring& s) { std::lock_guard<std::mutex> g(J.mx); J.label = s; };
    auto setBar = [&](int pct) {
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        J.barPos.store(pct);
        J.execNum.store(pct);
    };
    auto log = [&](const std::wstring& s) { CncWifiLog(L"SD " + s, true); };
    auto fail = [&](const char* code, const std::wstring& text) {
        CncWifiLog(L"SD FAIL " + GrblU2W(code) + L": " + text, true);
        JobFail(J, code, GrblW2U(text));
    };
    CncWifiLog(L"SD job: file /" + GrblU2W(J.sdName) + L", " + std::to_wstring((long long)J.sdData.size()) +
               L" bytes, http port " + std::to_wstring(J.httpPort), true);
    const std::string empty;
    std::string body;
    DWORD status = 0;
    std::wstring err;

    // --- 1. Карта на месте и места хватает ---
    setLabel(J.txtCheck);
    if (!CncGrblHttp(J.host, J.httpPort, L"GET", L"/upload?path=/", L"", empty, nullptr, empty, body, status, err, nullptr))
    {
        fail("cnc_err_http", L"GRBL Wi-Fi: " + err);
        return finish();
    }
    log(L"sd list: http " + std::to_wstring(status) + L" " + GrblU2W(body.substr(0, 300)));
    if (status != 200 || body.find("\"files\"") == std::string::npos)
    {
        fail("cnc_err_sd_none", L"GRBL Wi-Fi: SD-карта не отвечает (HTTP " + std::to_wstring(status) + L")");
        return finish();
    }
    {
        std::string tv, uv;
        double t = 0.0, u = 0.0;
        bool ex = false;
        if (CncJsonFindValue(body, "total", 0, body.size(), tv, nullptr) &&
            CncJsonFindValue(body, "used", 0, body.size(), uv, nullptr) &&
            CncParseSizeText(tv, t, ex) && CncParseSizeText(uv, u, ex) && t > 0.0)
        {
            double oldSize = 0.0;
            bool oldExact = false;
            if (CncGrblSdFindFile(body, J.sdName, oldSize, oldExact)) u -= oldSize;   // файл с тем же именем перезапишется
            if (t - u < (double)J.sdData.size() + 4096.0)
            {
                fail("cnc_err_sd_full", L"GRBL Wi-Fi: на SD мало места (" + GrblU2W(tv) + L", занято " + GrblU2W(uv) + L")");
                return finish();
            }
        }
    }
    if (J.cancelled.load()) return finish();

    // --- 2. Загрузка ---
    const std::string boundary = "----woodmanGrblSdBoundary7d1f";
    const std::string full = "/" + J.sdName;
    const std::string sizeStr = std::to_string(J.sdData.size());
    std::string head =
        "--" + boundary + "\r\n"
        "Content-Disposition: form-data; name=\"path\"\r\n\r\n"
        "/\r\n"
        "--" + boundary + "\r\n"
        "Content-Disposition: form-data; name=\"" + full + "S\"\r\n\r\n" +
        sizeStr + "\r\n"
        "--" + boundary + "\r\n"
        "Content-Disposition: form-data; name=\"" + J.sdName + "S\"\r\n\r\n" +
        sizeStr + "\r\n"
        "--" + boundary + "\r\n"
        "Content-Disposition: form-data; name=\"myfile[]\"; filename=\"" + full + "\"\r\n"
        "Content-Type: application/octet-stream\r\n\r\n";
    std::string tail = "\r\n--" + boundary + "--\r\n";
    std::wstring hdr = L"Content-Type: multipart/form-data; boundary=" + GrblU2W(boundary);
    int lastPct = -1;
    auto onSent = [&](size_t sent, size_t total) -> bool {
        int pct = total ? (int)((double)sent * 100.0 / (double)total) : 100;
        if (pct != lastPct)
        {
            lastPct = pct;
            setBar(pct);
            setLabel(J.txtUpload + L" " + std::to_wstring(pct) + L"%");
        }
        return !J.cancelled.load();
    };
    setBar(0);
    setLabel(J.txtUpload + L" 0%");
    if (!CncGrblHttp(J.host, J.httpPort, L"POST", L"/upload", hdr, head, &J.sdData, tail, body, status, err, onSent))
    {
        if (J.cancelled.load()) return finish();
        fail("cnc_err_sd_upload", L"GRBL Wi-Fi: " + err);
        return finish();
    }
    log(L"sd upload: http " + std::to_wstring(status) + L" " + GrblU2W(body.substr(0, 300)));
    if (status != 200)
    {
        fail("cnc_err_sd_upload", L"GRBL Wi-Fi: загрузка не принята (HTTP " + std::to_wstring(status) + L")");
        return finish();
    }

    // --- 3. Сверка: файл на карте и размер тот же ---
    setLabel(J.txtCheck);
    if (!CncGrblHttp(J.host, J.httpPort, L"GET", L"/upload?path=/", L"", empty, nullptr, empty, body, status, err, nullptr))
    {
        fail("cnc_err_http", L"GRBL Wi-Fi: " + err);
        return finish();
    }
    {
        double listed = 0.0;
        bool exact = false;
        if (!CncGrblSdFindFile(body, J.sdName, listed, exact))
        {
            fail("cnc_err_sd_upload", L"GRBL Wi-Fi: после загрузки файла нет на SD: " + GrblU2W(full));
            return finish();
        }
        double actual = (double)J.sdData.size();
        bool same = exact ? (listed == actual) : (fabs(listed - actual) <= actual * 0.01 + 1024.0);
        log(L"sd verify: listed=" + std::to_wstring((long long)listed) + L" actual=" + GrblU2W(sizeStr));
        if (!same)
        {
            fail("cnc_err_sd_upload", L"GRBL Wi-Fi: размер на SD " + std::to_wstring((long long)listed) +
                 L" вместо " + GrblU2W(sizeStr));
            return finish();
        }
    }
    if (J.cancelled.load()) return finish();

    // --- 4. Запуск. "ok" придёт только по окончании файла (ack отложен) ---
    {
        std::string runCmd = "$SD/Run=" + full + "\r\n";
        CncGrblSerialPurgeRx(dev);
        if (!GrblRtWrite(L, runCmd.data(), (DWORD)runCmd.size()))
        {
            fail("cnc_err_net", L"GRBL Wi-Fi: не удалось отправить запуск файла (нет связи)");
            return finish();
        }
        log(L"sd run: " + GrblU2W(runCmd.substr(0, runCmd.size() - 2)));
    }
    J.sdStarted.store(true);
    setBar(0);

    // --- 5. Слежение ---
    DWORD runStart = GetTickCount();
    DWORD lastReply = runStart;
    DWORD lastReconnect = 0;
    bool seenActive = false, finishedOk = false, linkLost = false;
    int idleCount = 0;
    for (;;)
    {
        DWORD now = GetTickCount();

        if (linkLost)
        {
            setLabel(J.cancelled.load() ? J.txtStopping + L" " + J.txtLinkLost : J.txtLinkLost);
            if (now - lastReconnect < 2000) { Sleep(100); continue; }
            lastReconnect = now;
            std::wstring rerr;
            EnterCriticalSection(&L.cs);
            bool ok = CncGrblTcpOpen(dev, J.host, J.telnetPort, 1500, rerr);
            LeaveCriticalSection(&L.cs);
            if (!ok) { Sleep(100); continue; }
            log(L"sd: reconnected");
            linkLost = false;
            lastReply = GetTickCount();
            if (J.cancelled.load())          // «Стоп» нажали без связи - "!" тогда не ушёл
            {
                unsigned char b = '!';
                GrblRtWrite(L, &b, 1);
            }
            continue;
        }

        if (J.cancelled.load())
        {
            // hold уже ушёл (GrblJobCancel): плавно встать, сброс (снимает и SD-задание). Без $X и без возврата в ноль.
            setLabel(J.txtStopping);
            J.phase.store(GJ_STOPPING);
            unsigned char hold = '!';
            GrblRtWrite(L, &hold, 1);
            Sleep(500);
            unsigned char reset = 0x18;
            GrblRtWrite(L, &reset, 1);
            Sleep(300);
            CncGrblSerialPurgeRx(dev);
            log(L"sd: cancelled (hold + reset)");
            return finish();
        }

        bool alive = GrblRtWrite(L, "?", 1);

        std::string state, statusLine;
        double pct = -1.0;
        bool gotStatus = false;
        DWORD pollStart = GetTickCount();
        while (alive && GetTickCount() - pollStart < 300)
        {
            std::string line;
            if (!CncGrblSerialReadLine(dev, line, 50))
            {
                if (dev.s == INVALID_SOCKET) { alive = false; break; }
                continue;
            }
            if (!line.empty() && line[0] == '<')
            {
                CncGrblParseStatus(line, state, pct);
                statusLine = line;
                gotStatus = true;
                lastReply = GetTickCount();
                break;
            }
            if (line == "ok")
            {
                finishedOk = true;   // отложенный ack $SD/Run = файл доработал
                log(L"sd: ok (file finished)");
            }
            else if (line.compare(0, 6, "error:") == 0 || line.compare(0, 6, "ALARM:") == 0)
            {
                log(L"sd rx: " + GrblU2W(line));
                if (!seenActive && line.compare(0, 6, "error:") == 0)
                {
                    fail("cnc_err_sd_run", L"GRBL Wi-Fi: станок не запустил файл: " + GrblU2W(line));
                    return finish();
                }
            }
            else if (!line.empty() && line[0] == '[')
            {
                log(L"sd rx: " + GrblU2W(line));
            }
        }

        now = GetTickCount();
        if (!alive || now - lastReply > 3000)
        {
            // Задание продолжается на станке - только пропала связь.
            log(L"sd: link lost");
            EnterCriticalSection(&L.cs);
            CncGrblSerialClose(dev);
            LeaveCriticalSection(&L.cs);
            linkLost = true;
            lastReconnect = now;
            continue;
        }
        if (!gotStatus) continue;
        J.machState.store(state.empty() ? (char)0 : state[0]);
        { std::lock_guard<std::mutex> g(J.mx); J.statusLine = statusLine; }
        if (J.onStatus) J.onStatus(statusLine);

        if (state == "Alarm")
        {
            fail("cnc_err_alarm", L"GRBL Wi-Fi: станок в аварии (Alarm)");
            return finish();
        }
        bool active = pct >= 0.0 || state == "Run" || state == "Hold" || state == "Jog" ||
                      state == "Home" || state == "Door";
        if (active)
        {
            seenActive = true;
            idleCount = 0;
        }
        else if (state == "Idle")
        {
            ++idleCount;
            if ((seenActive || finishedOk) && idleCount >= 2)
            {
                setBar(100);
                log(L"sd: done in " + CncGrblMmSs(now - runStart));
                return finish();
            }
            if (!seenActive && !finishedOk && now - runStart > 5000)
            {
                fail("cnc_err_sd_run", L"GRBL Wi-Fi: файл не запустился (станок в Idle)");
                return finish();
            }
        }

        std::wstring lbl = (state == "Hold" ? J.txtHold : J.txtRun);
        if (pct >= 0.0)
        {
            wchar_t pbuf[32];
            swprintf_s(pbuf, 32, L" %.1f%%", pct);
            lbl += pbuf;
            setBar((int)pct);
        }
        lbl += L"  " + CncGrblMmSs(now - runStart);
        setLabel(lbl);
        Sleep(150);
    }
}
