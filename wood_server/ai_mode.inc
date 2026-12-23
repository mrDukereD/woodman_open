// ai_mode.inc - режим "wood_server.exe ai" (ИИ-инструмент докера cat_ai: ключи API пользователя и генерация). Включается в main.cpp.
//
//   wood_server.exe ai status  --store <файл> --out <файл>
//   wood_server.exe ai key-set --store <файл> --out <файл> --slot <id>     (ключ - в переменной окружения WOOD_AI_KEY)
//   wood_server.exe ai key-del --store <файл> --out <файл> --slot <id>
//   wood_server.exe ai key-get --store <файл> --out <файл> --slot <id>     (показать ключ целиком - по просьбе пользователя)
//   wood_server.exe ai vector  --store <файл> --out <папка> --slot <id> --prompt-file <файл UTF-8>
//                              [--provider recraft|openrouter] [--model m] [--n 1..6] [--size w:h] [--style имя]
//                              [--ref <картинка PNG/JPG>] (до 3 раз: у Recraft - образцы стиля, style_reference_urls;
//                              у OpenRouter - картинки к запросу для модели со зрением)
//     openrouter - текстовая модель (по умолчанию openrouter/free) сама пишет SVG-код; --n/--size/--style не действуют,
//     дополнительные коды ошибок: nosvg - в ответе нет SVG, truncated - SVG оборван по длине.
//     Текст -> SVG у Recraft (POST /v1/images/generations/vector). В папке --out появляются 1.svg, 2.svg ... и
//     status.json (докер опрашивает): {"state":"send"} -> {"state":"done","files":["1.svg",...],"credits":80}
//     или {"state":"error","error":"код","message":"текст сервера"}. Коды: key_reject - ключ отклонён, credits - нет
//     средств, prompt - запрос не прошёл фильтр, param - не те параметры, rate - слишком часто, server - сбой у
//     провайдера, net - нет связи, answer - непонятный ответ, а также nokey, slot, store, crypt, args, noprompt.
//     Отмены здесь нет намеренно: запрос уже оплачивается, поэтому картинки всегда докачиваются в папку.
//   wood_server.exe ai vectorize --store <файл> --out <папка> --slot <id> --input <картинка PNG/JPG>
//                                [--provider recraft|vectorizer] [--model test]
//     Растр -> SVG у Recraft (POST /v1/images/vectorize, картинка уходит как data: URL, SVG скачивается по ссылке
//     из ответа). status.json и коды те же, что у vector; noinput - картинки нет или она больше 20 МБ.
//     vectorizer - Vectorizer.AI (POST /api/v1/vectorize, multipart, в ответе сразу SVG); ключ в слоте - пара
//     "API Id:API Secret" (HTTP Basic); --model test - бесплатный пробный режим с водяными знаками.
//   wood_server.exe ai chat --store <файл> --out <папка> --slot <id> --provider openrouter|openai --prompt-file <файл>
//                           [--history <файл: JSON-массив прошлых сообщений>] [--tools <файл: JSON-массив функций>]
//                           [--url <адрес API для openai>] [--model m] [--ref ...]
//     Диалог с текстовой моделью (chat/completions, без потока). Ответ сервера как есть - response.json в папке
//     (текст и вызовы функций разбирает докер), status.json {"state":"done","ms":время ответа сервера, мс}. http разрешён только на localhost.
//
// Ключи API хранятся в --store зашифрованными DPAPI (CryptProtectData: расшифровать может только тот же пользователь
// Windows на той же машине; копия файла на другом компьютере бесполезна; вредоносная программа того же пользователя
// ключ прочитать может - это граница DPAPI). Ключ приходит из переменной окружения WOOD_AI_KEY, а не из аргументов:
// командная строка видна в списке процессов. Строки файла: "слот<TAB>hex(DPAPI-блоб)<TAB>последние 4 символа ключа".
// Слот - короткое имя строки настроек докера ([A-Za-z0-9_-], до 32 символов). Названия, типы и модели провайдеров
// в этом файле не лежат - их хранит докер.
// Ответ - JSON (UTF-8) в --out, переписывается целиком:
//   {"ok":true,"keys":{"слот":"a3f9",...}}            status; после key-set / key-del - то же, уже с изменением;
//   {"ok":true,"key":"..."}                           key-get;
//   {"ok":false,"error":"..."}                        args - не те аргументы, slot - плохое имя слота, key - пустой или
//     слишком длинный ключ, nokey - в слоте ключа нет, store - не прочитать или не записать файл, crypt - DPAPI отказал.
// Коды выхода: 0 - ок, 1 - ошибка (см. error), 2 - неверные аргументы.
#include <wincrypt.h>
#pragma comment(lib, "crypt32.lib")

namespace aimode {

struct Entry { string slot, hex, tail; };

static const char* const ENTROPY = "woodman-ai-v1";

static bool slotOk(const string& s) {
    if (s.empty() || s.size() > 32) return false;
    for (unsigned char c : s) if (!(isalnum(c) || c == '_' || c == '-')) return false;
    return true;
}

static string toHex(const unsigned char* p, size_t n) {
    static const char* d = "0123456789abcdef";
    string o;
    for (size_t i = 0; i < n; i++) { o += d[p[i] >> 4]; o += d[p[i] & 15]; }
    return o;
}
static bool fromHex(const string& s, string& out) {
    out.clear();
    if (s.size() % 2) return false;
    auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (size_t i = 0; i < s.size(); i += 2) {
        int a = v(s[i]), b = v(s[i + 1]);
        if (a < 0 || b < 0) return false;
        out += (char)(a * 16 + b);
    }
    return true;
}

static bool protect(const string& plain, string& hex) {
    DATA_BLOB in = { (DWORD)plain.size(), (BYTE*)plain.data() }, ent = { (DWORD)strlen(ENTROPY), (BYTE*)ENTROPY }, out = {};
    if (!CryptProtectData(&in, L"woodman-ai", &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false;
    hex = toHex(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return true;
}
static bool unprotect(const string& hex, string& plain) {
    string blob;
    if (!fromHex(hex, blob) || blob.empty()) return false;
    DATA_BLOB in = { (DWORD)blob.size(), (BYTE*)blob.data() }, ent = { (DWORD)strlen(ENTROPY), (BYTE*)ENTROPY }, out = {};
    if (!CryptUnprotectData(&in, nullptr, &ent, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false;
    plain.assign((const char*)out.pbData, out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return true;
}

static vector<string> splitTab(const string& l) {
    vector<string> r;
    size_t p = 0;
    for (;;) {
        size_t q = l.find('\t', p);
        if (q == string::npos) { r.push_back(l.substr(p)); break; }
        r.push_back(l.substr(p, q - p));
        p = q + 1;
    }
    return r;
}

static bool loadStore(const wstring& path, vector<Entry>& v) {
    v.clear();
    string txt;
    if (!exists(path)) return true;                      // файла ещё нет - ключей нет
    if (!readFile(path, txt, 4ULL * 1024 * 1024)) return false;
    size_t p = 0;
    while (p < txt.size()) {
        size_t q = txt.find('\n', p);
        if (q == string::npos) q = txt.size();
        string l = txt.substr(p, q - p);
        p = q + 1;
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        vector<string> f = splitTab(l);
        if (f.size() >= 2 && slotOk(f[0])) v.push_back({ f[0], f[1], f.size() > 2 ? f[2] : string() });
    }
    return true;
}
static bool saveStore(const wstring& path, const vector<Entry>& v) {
    string o;
    for (const Entry& e : v) o += e.slot + "\t" + e.hex + "\t" + e.tail + "\n";
    wstring tmp = path + L".tmp";
    size_t cut = path.find_last_of(L"\\/");
    if (cut != wstring::npos) makeDirs(path.substr(0, cut));
    if (!writeFile(tmp, o.data(), o.size())) return false;
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

static string keysJson(const vector<Entry>& v) {
    string o = "{\"ok\":true,\"keys\":{";
    for (size_t i = 0; i < v.size(); i++) {
        if (i) o += ",";
        o += "\"" + jsonEsc(v[i].slot) + "\":\"" + jsonEsc(v[i].tail) + "\"";
    }
    return o + "}}";
}

static int answer(const wstring& out, const string& json, int rc) {
    if (!out.empty()) writeFile(out, json.data(), json.size());
    else fwrite(json.data(), 1, json.size(), stdout);
    return rc;
}
static int fail(const wstring& out, const char* err, int rc = 1) {
    return answer(out, string("{\"ok\":false,\"error\":\"") + err + "\"}", rc);
}

// ---- ai vector: Recraft ----

static const wchar_t* const RECRAFT_VECTOR_URL = L"https://external.api.recraft.ai/v1/images/generations/vector";
static const wchar_t* const RECRAFT_STYLED_URL = L"https://external.api.recraft.ai/v1/images/generations";
static const char* const RECRAFT_VECTOR_MODEL = "recraftv4_1_vector";

// через временный файл, чтобы докер не прочитал половину; пока он читает, замена не проходит - повторяем
static bool writeStatus(const wstring& dir, const string& json) {
    wstring file = dir + L"\\status.json", tmp = file + L".tmp";
    for (int i = 0; i < 400; i++) {
        if (writeFile(tmp, json.data(), json.size()) && MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
        Sleep(25);
    }
    return false;
}
static int vecFail(const wstring& dir, const string& code, const string& message = string()) {
    writeStatus(dir, "{\"state\":\"error\",\"error\":\"" + code + "\",\"message\":\"" + jsonEsc(message) + "\"}");
    return 1;
}

// POST с ключом в заголовке (переадресации запрещены: ключ не должен уйти на другой адрес); без ключа и тела - GET.
// basic - ключ это пара "id:secret" для HTTP Basic, иначе Bearer.
static bool postJson(const wchar_t* url, const string& key, const string& body, DWORD& status, string& resp,
                     const string& type = "application/json", bool basic = false) {
    wchar_t host[256] = {}, path[4096] = {};                       // в подписанных ссылках на результат путь длинный
    URL_COMPONENTSW uc = {};
    uc.dwStructSize = sizeof uc;
    uc.lpszHostName = host; uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 4095;
    status = 0; resp.clear();
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) return false;
    HINTERNET ses = upd::openSession(L"woodman-ai/1.0");
    if (!ses) return false;
    DWORD protos = 0x00000800 | 0x00000200 | 0x00000080;           // TLS 1.2 | 1.1 | 1.0 (на Win7 TLS 1.2 надо включать явно)
    WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof protos);
    WinHttpSetTimeouts(ses, 15000, 15000, 60000, 180000);
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, key.empty() && body.empty() ? L"GET" : L"POST", path, nullptr, WINHTTP_NO_REFERER,
                                             WINHTTP_DEFAULT_ACCEPT_TYPES, uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    bool ok = false;
    if (req) {
        DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER, wait = 180000;   // генерация идёт до ответа дольше 90 с по умолчанию
        if (!key.empty()) WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof never);
        WinHttpSetOption(req, WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT, &wait, sizeof wait);
        wstring hdr = L"Content-Type: " + toWide(type);
        if (!key.empty() && !basic) hdr += L"\r\nAuthorization: Bearer " + toWide(key);
        else if (!key.empty()) {
            DWORD n = 0;
            CryptBinaryToStringA((const BYTE*)key.data(), (DWORD)key.size(), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &n);
            string b64(n, 0);
            if (n && CryptBinaryToStringA((const BYTE*)key.data(), (DWORD)key.size(), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, &b64[0], &n)) {
                b64.resize(n);
                hdr += L"\r\nAuthorization: Basic " + toWide(b64);
                SecureZeroMemory(&b64[0], b64.size());
            }
        }
        ok = WinHttpSendRequest(req, hdr.c_str(), (DWORD)-1, (LPVOID)body.data(), (DWORD)body.size(), (DWORD)body.size(), 0) &&
             WinHttpReceiveResponse(req, nullptr);
        SecureZeroMemory(&hdr[0], hdr.size() * sizeof(wchar_t));
    }
    if (ok) {
        DWORD sz = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        char buf[16384];
        for (;;) {
            DWORD n = 0;
            if (!WinHttpReadData(req, buf, sizeof buf, &n)) { ok = false; break; }
            if (n == 0) break;
            if (resp.size() + n > 64u * 1024 * 1024) { ok = false; break; }
            resp.append(buf, n);
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return ok;
}

// все значения "b64_json" из ответа (в base64 из экранирования возможно только \/)
static vector<string> b64Items(const string& j) {
    vector<string> r;
    const string tag = "\"b64_json\"";
    for (size_t p = j.find(tag); p != string::npos; p = j.find(tag, p)) {
        p = j.find_first_not_of(": \t\r\n", p + tag.size());
        if (p == string::npos || j[p] != '"') continue;
        string v;
        for (p++; p < j.size() && j[p] != '"'; p++) if (j[p] != '\\') v += j[p];
        r.push_back(v);
    }
    return r;
}
static bool b64Decode(const string& s, string& out) {
    DWORD n = 0;
    if (s.empty() || !CryptStringToBinaryA(s.c_str(), (DWORD)s.size(), CRYPT_STRING_BASE64, nullptr, &n, nullptr, nullptr) || !n) return false;
    out.resize(n);
    return CryptStringToBinaryA(s.c_str(), (DWORD)s.size(), CRYPT_STRING_BASE64, (BYTE*)&out[0], &n, nullptr, nullptr) != 0;
}


struct VecArgs { wstring store, dir, promptFile; string slot, provider, model, size, style; int n = 1; wstring input; vector<wstring> refs; wstring history, tools; string url; };

// картинка PNG/JPG (до 20 МБ) -> data: URL; false - не прочитать или не картинка
static bool dataUrl(const wstring& path, string& out) {
    string img;
    if (!readFile(path, img, 20ULL * 1024 * 1024) || img.size() < 4) return false;
    DWORD n = 0;
    CryptBinaryToStringA((const BYTE*)img.data(), (DWORD)img.size(), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &n);
    string b64(n, 0);
    if (!n || !CryptBinaryToStringA((const BYTE*)img.data(), (DWORD)img.size(), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, &b64[0], &n))
        return false;
    b64.resize(n);
    const char* mime = (unsigned char)img[0] == 0xFF && (unsigned char)img[1] == 0xD8 ? "image/jpeg" : "image/png";
    out = string("data:") + mime + ";base64," + b64;
    return true;
}

// ---- ai vector: OpenRouter - текстовая модель пишет SVG ----

static const wchar_t* const OPENROUTER_URL = L"https://openrouter.ai/api/v1/chat/completions";
static const char* const OPENROUTER_MODEL = "openrouter/free";
static const char* const SVG_SYSTEM =
    "You are a vector illustrator. Reply with ONLY one complete SVG document that draws what the user asks for: "
    "no markdown, no explanations. Use a viewBox, paths and basic shapes with flat colors set by presentation "
    "attributes (fill, stroke). No CSS, no scripts, no external references, no raster images, no text elements.";

// HTTP-статус и текст ошибки провайдера -> наш код
static const char* httpError(DWORD status) {
    return status == 401 ? "key_reject" : status == 402 ? "credits" : status == 403 ? "prompt" : status == 429 ? "rate" :
           status == 408 || status >= 500 ? "server" : "param";
}

static bool postRetry(const wchar_t* url, const string& key, const string& body, DWORD& status, string& resp,
                      const string& type = "application/json", bool basic = false) {
    for (int i = 0; ; i++) {
        if (!postJson(url, key, body, status, resp, type, basic)) return false;
        if (status != 429 || i >= 3) return true;                  // повторяем только 429: после сбоя сервера повтор мог бы оплатиться дважды
        Sleep(2000u << i);
    }
}

static int openRouterRun(const VecArgs& a, string& key, const string& prompt) {
    string content = "\"" + jsonEsc(prompt) + "\"";
    if (!a.refs.empty()) {
        content = "[{\"type\":\"text\",\"text\":" + content + "}";
        for (const wstring& r : a.refs) {
            string url;
            if (!dataUrl(r, url)) return vecFail(a.dir, "noinput");
            content += ",{\"type\":\"image_url\",\"image_url\":{\"url\":\"" + url + "\"}}";
        }
        content += "]";
    }
    string body = "{\"model\":\"" + jsonEsc(a.model.empty() ? string(OPENROUTER_MODEL) : a.model) +
                  "\",\"messages\":[{\"role\":\"system\",\"content\":\"" + jsonEsc(SVG_SYSTEM) +
                  "\"},{\"role\":\"user\",\"content\":" + content +
                  "}],\"max_completion_tokens\":16000}";
    writeStatus(a.dir, "{\"state\":\"send\"}");
    DWORD status = 0;
    string resp;
    bool sent = postRetry(OPENROUTER_URL, key, body, status, resp);
    SecureZeroMemory(&key[0], key.size());
    if (!sent) return vecFail(a.dir, "net");

    string text, finish, msg;
    shareJsonVal(resp, "content", text);                           // choices[0].message.content; null - останется пустым
    shareJsonVal(resp, "finish_reason", finish);
    // ошибка бывает и внутри ответа 200
    if (status != 200 || (text.empty() && resp.find("\"error\"") != string::npos)) {
        string code;
        shareJsonVal(resp, "code", code);
        shareJsonVal(resp, "message", msg);
        if (msg.empty()) msg = resp.substr(0, 300);
        DWORD st = status != 200 ? status : (DWORD)atoi(code.c_str());
        return vecFail(a.dir, st ? httpError(st) : "server", "HTTP " + std::to_string(st) + ": " + msg);
    }
    writeFile(a.dir + L"\\answer.txt", text.data(), text.size());  // что ответила модель - чтобы разобраться, если SVG не вышел

    size_t from = text.find("<svg"), to = text.rfind("</svg>");
    if (from == string::npos || to == string::npos || to < from) {
        return vecFail(a.dir, finish == "length" ? "truncated" : from == string::npos ? "nosvg" : "truncated", text.substr(0, 200));
    }
    string svg = text.substr(from, to + 6 - from);
    if (svg.substr(0, svg.find('>')).find("xmlns=") == string::npos) svg.insert(4, " xmlns=\"http://www.w3.org/2000/svg\"");
    if (!writeFile(a.dir + L"\\1.svg", svg.data(), svg.size())) return vecFail(a.dir, "store");
    writeStatus(a.dir, "{\"state\":\"done\",\"files\":[\"1.svg\"],\"credits\":0}");
    return 0;
}

// ответ с ошибкой (Recraft): код наш + текст сервера
static int vecHttpFail(const wstring& dir, DWORD status, const string& resp) {
    string code, msg;
    shareJsonVal(resp, "code", code);
    shareJsonVal(resp, "message", msg);
    if (msg.empty()) msg = resp.substr(0, 300);                    // не всякая ошибка приходит в JSON
    const char* err = code == "not_enough_credits" ? "credits" : code == "prompt_is_improper" ? "prompt" :
                      status == 401 || status == 403 ? "key_reject" : httpError(status);
    return vecFail(dir, err, "HTTP " + std::to_string(status) + " " + code + (msg.empty() ? "" : ": " + msg));
}

// ключ строки из хранилища; "" - ок, иначе код ошибки
static const char* slotKey(const VecArgs& a, string& key) {
    vector<Entry> v;
    if (!loadStore(a.store, v)) return "store";
    for (const Entry& e : v) if (e.slot == a.slot) return unprotect(e.hex, key) ? "" : "crypt";
    return "nokey";
}

// ---- ai vectorize: растр -> SVG у Vectorizer.AI ----

static const wchar_t* const VECTORIZER_URL = L"https://api.vectorizer.ai/api/v1/vectorize";
static const char* const VECTORIZER_BOUNDARY = "----woodman-ai-7d1f3a9c5e2b4086";

static int vectorizerRun(const VecArgs& a, string& key) {
    if (key.find(':') == string::npos) return vecFail(a.dir, "key_reject", "API Id:API Secret");
    string img;
    if (!readFile(a.input, img, 20ULL * 1024 * 1024) || img.size() < 4) return vecFail(a.dir, "noinput");

    const string b = VECTORIZER_BOUNDARY;
    // preview отдаёт PNG, поэтому из режимов разрешён только test, иначе production
    string body = "--" + b + "\r\nContent-Disposition: form-data; name=\"mode\"\r\n\r\n" + (a.model == "test" ? "test" : "production") +
                  "\r\n--" + b + "\r\nContent-Disposition: form-data; name=\"image\"; filename=\"input.png\"\r\n" +
                  "Content-Type: application/octet-stream\r\n\r\n";
    body += img;
    body += "\r\n--" + b + "--\r\n";

    writeStatus(a.dir, "{\"state\":\"send\"}");
    DWORD status = 0;
    string resp;
    bool sent = postRetry(VECTORIZER_URL, key, body, status, resp, "multipart/form-data; boundary=" + b, true);
    SecureZeroMemory(&key[0], key.size());
    if (!sent) return vecFail(a.dir, "net");
    if (status != 200) {                                           // {"error":{"status":..,"code":..,"message":..}}
        string msg;
        shareJsonVal(resp, "message", msg);
        if (msg.empty()) msg = resp.substr(0, 300);
        return vecFail(a.dir, httpError(status), "HTTP " + std::to_string(status) + ": " + msg);
    }
    if (resp.find("<svg") == string::npos) return vecFail(a.dir, "answer");
    if (!writeFile(a.dir + L"\\1.svg", resp.data(), resp.size())) return vecFail(a.dir, "store");
    writeStatus(a.dir, "{\"state\":\"done\",\"files\":[\"1.svg\"],\"credits\":0}");
    return 0;
}

// ---- ai vectorize: растр -> SVG у Recraft ----

static const wchar_t* const RECRAFT_TRACE_URL = L"https://external.api.recraft.ai/v1/images/vectorize";

static int vectorizeRun(const VecArgs& a) {
    if (a.dir.empty()) return 2;
    makeDirs(a.dir);
    if (a.store.empty() || a.input.empty()) return vecFail(a.dir, "args");
    if (!slotOk(a.slot)) return vecFail(a.dir, "slot");

    string key;
    const char* ke = slotKey(a, key);
    if (*ke) return vecFail(a.dir, ke);
    if (a.provider == "vectorizer") return vectorizerRun(a, key);

    string image;
    if (!dataUrl(a.input, image)) return vecFail(a.dir, "noinput");

    writeStatus(a.dir, "{\"state\":\"send\"}");
    string body = "{\"image_url\":\"" + image + "\"}";
    DWORD status = 0;
    string resp;
    bool sent = postRetry(RECRAFT_TRACE_URL, key, body, status, resp);
    SecureZeroMemory(&key[0], key.size());
    if (!sent) return vecFail(a.dir, "net");
    if (status != 200) return vecHttpFail(a.dir, status, resp);

    string url, credits, svg;                                      // ответ: {"credits":N,"image":{"image_id":..,"url":..}}
    if (!shareJsonVal(resp, "url", url) || url.compare(0, 8, "https://") != 0) return vecFail(a.dir, "answer");
    if (!shareJsonVal(resp, "credits", credits)) credits = "0";
    writeFile(a.dir + L"\\url.txt", url.data(), url.size());       // оплачено: если не скачается, ссылка живёт около суток
    DWORD got = 0;
    for (int i = 0; i < 3; i++) {
        if (postJson(toWide(url).c_str(), string(), string(), got, svg) && got == 200) break;
        got = 0;
        Sleep(2000);
    }
    if (got != 200 || svg.find("<svg") == string::npos) return vecFail(a.dir, "download", url);
    if (!writeFile(a.dir + L"\\1.svg", svg.data(), svg.size())) return vecFail(a.dir, "store");
    writeStatus(a.dir, "{\"state\":\"done\",\"files\":[\"1.svg\"],\"credits\":" + std::to_string(atoi(credits.c_str())) + "}");
    return 0;
}

static int vectorRun(const VecArgs& a) {
    if (a.dir.empty()) return 2;
    makeDirs(a.dir);
    if (a.store.empty() || a.promptFile.empty()) return vecFail(a.dir, "args");
    if (!slotOk(a.slot)) return vecFail(a.dir, "slot");
    string prompt;
    if (!readFile(a.promptFile, prompt, 256 * 1024)) return vecFail(a.dir, "noprompt");
    if (prompt.compare(0, 3, "\xEF\xBB\xBF") == 0) prompt.erase(0, 3);
    while (!prompt.empty() && (unsigned char)prompt.back() <= ' ') prompt.pop_back();
    if (prompt.empty()) return vecFail(a.dir, "noprompt");

    string key;
    const char* ke = slotKey(a, key);
    if (*ke) return vecFail(a.dir, ke);

    if (a.provider == "openrouter") return openRouterRun(a, key, prompt);

    string body = "{\"prompt\":\"" + jsonEsc(prompt) + "\",\"model\":\"" + jsonEsc(a.model.empty() ? string(RECRAFT_VECTOR_MODEL) : a.model) +
                  "\",\"n\":" + std::to_string(a.n < 1 ? 1 : a.n > 6 ? 6 : a.n) + ",\"response_format\":\"b64_json\"";
    if (!a.size.empty()) body += ",\"size\":\"" + jsonEsc(a.size) + "\"";
    if (!a.style.empty()) body += ",\"style\":\"" + jsonEsc(a.style) + "\"";
    for (size_t i = 0; i < a.refs.size(); i++) {
        string url;
        if (!dataUrl(a.refs[i], url)) return vecFail(a.dir, "noinput");
        body += (i ? ",\"" : ",\"style_reference_urls\":[\"") + url + "\"";
    }
    if (!a.refs.empty()) body += "]";
    body += "}";

    writeStatus(a.dir, "{\"state\":\"send\"}");
    DWORD status = 0;
    string resp;
    bool sent = false;
    sent = postRetry(a.refs.empty() ? RECRAFT_VECTOR_URL : RECRAFT_STYLED_URL, key, body, status, resp);
    SecureZeroMemory(&key[0], key.size());
    if (!sent) return vecFail(a.dir, "net");

    if (status != 200) return vecHttpFail(a.dir, status, resp);

    vector<string> items = b64Items(resp);
    string files;
    int num = 0;
    for (const string& it : items) {
        string svg;
        if (!b64Decode(it, svg)) continue;
        string name = std::to_string(++num) + ".svg";
        if (!writeFile(a.dir + L"\\" + toWide(name), svg.data(), svg.size())) return vecFail(a.dir, "store");
        files += string(files.empty() ? "" : ",") + "\"" + name + "\"";
    }
    if (files.empty()) return vecFail(a.dir, "answer");
    string credits;
    if (!shareJsonVal(resp, "credits", credits)) credits = "0";
    writeStatus(a.dir, "{\"state\":\"done\",\"files\":[" + files + "],\"credits\":" + std::to_string(atoi(credits.c_str())) + "}");
    return 0;
}

// ---- ai chat: диалог с текстовой моделью (OpenRouter и любой OpenAI-совместимый адрес) ----

static const char* const CHAT_SYSTEM =
    "You are an assistant built into a CorelDRAW docker used for laser, plotter and CNC work. "
    "Answer in the user's language, briefly and to the point, plain text without Markdown.";

// содержимое сообщения пользователя: строка, а с картинками - массив частей; false - картинку не прочитать
static bool userContent(const VecArgs& a, const string& prompt, string& content) {
    content = "\"" + jsonEsc(prompt) + "\"";
    if (a.refs.empty()) return true;
    content = "[{\"type\":\"text\",\"text\":" + content + "}";
    for (const wstring& r : a.refs) {
        string url;
        if (!dataUrl(r, url)) return false;
        content += ",{\"type\":\"image_url\",\"image_url\":{\"url\":\"" + url + "\"}}";
    }
    content += "]";
    return true;
}

// адрес OpenAI-совместимого сервера -> .../chat/completions; без шифрования ключ пускаем только на свой компьютер
static bool chatUrl(string u, string& out) {
    while (!u.empty() && u.back() == '/') u.pop_back();
    bool safe = u.compare(0, 8, "https://") == 0;
    for (const char* local : { "http://localhost", "http://127.0.0.1" }) {
        size_t n = strlen(local);
        if (u.compare(0, n, local) == 0 && (u.size() == n || u[n] == ':' || u[n] == '/')) safe = true;
    }
    if (!safe) return false;
    const string tail = "/chat/completions";
    if (u.size() < tail.size() || u.compare(u.size() - tail.size(), tail.size(), tail) != 0) u += tail;
    out = u;
    return true;
}

static int chatRun(const VecArgs& a) {
    if (a.dir.empty()) return 2;
    makeDirs(a.dir);
    if (a.store.empty() || a.promptFile.empty()) return vecFail(a.dir, "args");
    if (!slotOk(a.slot)) return vecFail(a.dir, "slot");
    string prompt;
    if (!readFile(a.promptFile, prompt, 1024 * 1024)) return vecFail(a.dir, "noprompt");
    if (prompt.compare(0, 3, "\xEF\xBB\xBF") == 0) prompt.erase(0, 3);
    if (prompt.empty()) return vecFail(a.dir, "noprompt");

    string url, model = a.model;
    if (a.provider == "openrouter") {
        chatUrl("https://openrouter.ai/api/v1", url);
        if (model.empty()) model = OPENROUTER_MODEL;
    } else {
        if (!chatUrl(a.url, url)) return vecFail(a.dir, "url");
        if (model.empty()) return vecFail(a.dir, "nomodel");
    }

    string history;                                                // "[{...},{...}]" от докера, берём содержимое скобок
    if (!a.history.empty() && readFile(a.history, history, 4ULL * 1024 * 1024)) {
        size_t from = history.find('['), to = history.rfind(']');
        history = from != string::npos && to != string::npos && to > from + 1 ? history.substr(from + 1, to - from - 1) : string();
    }
    string content;
    if (!userContent(a, prompt, content)) return vecFail(a.dir, "noinput");

    string key;
    const char* ke = slotKey(a, key);
    if (*ke) return vecFail(a.dir, ke);

    string body = "{\"model\":\"" + jsonEsc(model) + "\",\"messages\":[{\"role\":\"system\",\"content\":\"" + jsonEsc(CHAT_SYSTEM) + "\"}," +
                  (history.empty() ? string() : history + ",") + "{\"role\":\"user\",\"content\":" + content + "}]";
    string tools;                                                  // описания функций докера
    if (!a.tools.empty() && readFile(a.tools, tools, 512 * 1024)) {
        size_t from = tools.find('['), to = tools.rfind(']');
        if (from != string::npos && to != string::npos && to > from + 1)
            body += ",\"tools\":" + tools.substr(from, to - from + 1) + ",\"temperature\":0.2";   // вызов функций - без лишней случайности
    }
    body += "}";
    writeStatus(a.dir, "{\"state\":\"send\"}");
    DWORD status = 0;
    string resp;
    ULONGLONG t0 = GetTickCount64();                               // сколько сервер думал: от отправки до ответа
    bool sent = postRetry(toWide(url).c_str(), key, body, status, resp);
    ULONGLONG ms = GetTickCount64() - t0;
    SecureZeroMemory(&key[0], key.size());
    if (!sent) return vecFail(a.dir, "net");

    // ошибка бывает и внутри ответа 200 - тогда в нём нет choices
    if (status != 200 || resp.find("\"choices\"") == string::npos) {
        string code, msg;
        shareJsonVal(resp, "code", code);
        shareJsonVal(resp, "message", msg);
        if (msg.empty()) msg = resp.substr(0, 300);
        DWORD st = status != 200 ? status : (DWORD)atoi(code.c_str());
        return vecFail(a.dir, st ? httpError(st) : "server", "HTTP " + std::to_string(st) + ": " + msg);
    }
    if (!writeFile(a.dir + L"\\response.json", resp.data(), resp.size())) return vecFail(a.dir, "store");
    writeStatus(a.dir, "{\"state\":\"done\",\"ms\":" + std::to_string((unsigned long long)ms) + "}");
    return 0;
}

static int run(int argc, wchar_t** argv) {
    wstring sub_cmd = argc > 2 ? argv[2] : L"", store, out;
    string slot;
    VecArgs va;
    for (int i = 3; i < argc; i++) {
        wstring a = argv[i];
        if (a == L"--store" && i + 1 < argc) store = argv[++i];
        else if (a == L"--out" && i + 1 < argc) out = argv[++i];
        else if (a == L"--slot" && i + 1 < argc) slot = toUtf8(argv[++i]);
        else if (a == L"--ref" && i + 1 < argc) { if (va.refs.size() < 3) va.refs.push_back(argv[++i]); else ++i; }
        else if (a == L"--history" && i + 1 < argc) va.history = argv[++i];
        else if (a == L"--tools" && i + 1 < argc) va.tools = argv[++i];
        else if (a == L"--url" && i + 1 < argc) va.url = toUtf8(argv[++i]);
        else if (a == L"--input" && i + 1 < argc) va.input = argv[++i];
        else if (a == L"--prompt-file" && i + 1 < argc) va.promptFile = argv[++i];
        else if (a == L"--provider" && i + 1 < argc) va.provider = toUtf8(argv[++i]);
        else if (a == L"--model" && i + 1 < argc) va.model = toUtf8(argv[++i]);
        else if (a == L"--size" && i + 1 < argc) va.size = toUtf8(argv[++i]);
        else if (a == L"--style" && i + 1 < argc) va.style = toUtf8(argv[++i]);
        else if (a == L"--n" && i + 1 < argc) va.n = _wtoi(argv[++i]);
    }
    if (sub_cmd == L"chat") {
        va.store = store; va.dir = out; va.slot = slot;
        return chatRun(va);
    }
    if (sub_cmd == L"vector" || sub_cmd == L"vectorize") {
        va.store = store; va.dir = out; va.slot = slot;
        return sub_cmd == L"vector" ? vectorRun(va) : vectorizeRun(va);
    }
    bool isSet = sub_cmd == L"key-set", isDel = sub_cmd == L"key-del", isGet = sub_cmd == L"key-get";
    if (store.empty() || !(sub_cmd == L"status" || isSet || isDel || isGet)) {
        fprintf(stderr, "wood_server.exe ai status|key-set|key-del|key-get|vector|vectorize|chat --store <file> --out <file|dir> [--slot <id>]\n");
        return fail(out, "args", 2);
    }
    if ((isSet || isDel || isGet) && !slotOk(slot)) return fail(out, "slot");

    vector<Entry> v;
    if (!loadStore(store, v)) return fail(out, "store");
    auto find = [&](const string& s) { for (size_t i = 0; i < v.size(); i++) if (v[i].slot == s) return (int)i; return -1; };

    if (isSet) {
        wstring w = envVar(L"WOOD_AI_KEY");
        string key = toUtf8(w);
        SecureZeroMemory(&w[0], w.size() * sizeof(wchar_t));
        size_t a = 0, b = key.size();
        while (a < b && (unsigned char)key[a] <= ' ') a++;
        while (b > a && (unsigned char)key[b - 1] <= ' ') b--;
        key = key.substr(a, b - a);
        if (key.empty() || key.size() > 4096) return fail(out, "key");
        for (unsigned char c : key) if (c < 0x20) return fail(out, "key");
        Entry e;
        e.slot = slot;
        if (!protect(key, e.hex)) return fail(out, "crypt");
        e.tail = key.size() >= 8 ? key.substr(key.size() - 4) : string();   // у короткого ключа хвост не показываем
        SecureZeroMemory(&key[0], key.size());
        int i = find(slot);
        if (i >= 0) v[i] = e; else v.push_back(e);
        if (!saveStore(store, v)) return fail(out, "store");
        return answer(out, keysJson(v), 0);
    }
    if (isDel) {
        int i = find(slot);
        if (i >= 0) { v.erase(v.begin() + i); if (!saveStore(store, v)) return fail(out, "store"); }
        return answer(out, keysJson(v), 0);
    }
    if (isGet) {
        int i = find(slot);
        if (i < 0) return fail(out, "nokey");
        string plain;
        if (!unprotect(v[i].hex, plain)) return fail(out, "crypt");
        string r = "{\"ok\":true,\"key\":\"" + jsonEsc(plain) + "\"}";
        SecureZeroMemory(&plain[0], plain.size());
        return answer(out, r, 0);
    }
    return answer(out, keysJson(v), 0);                  // status
}

} // namespace aimode
