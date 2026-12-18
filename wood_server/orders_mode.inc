// orders_mode.inc - режим "wood_server.exe orders" (инструмент докера cat_orders: личные заказы laserman.by/myorders/).
// Включается в main.cpp после ai_mode.inc: ключ хранится в том же DPAPI-хранилище, что ключи cat_ai
// (команды `ai key-set|key-get|key-del --slot orders`, ключ приходит из переменной окружения WOOD_AI_KEY).
//
//   wood_server.exe orders req --store <файл ключей> --slot <слот> --url <https://хост/myorders/...> --method GET|POST
//                              --out <файл ответа> --status <файл статуса>
//                              [--field имя=значение]...        текстовое поле формы (UTF-8)
//                              [--field-file имя=путь]...       значение поля из файла UTF-8 (длинный текст, переводы строк)
//                              [--file имя=путь]...             файл (для заказов имя поля - files[])
//   Ключ уходит заголовком X-Myorders-Key. Разрешены только https и путь /myorders/...; переадресации запрещены
//   (ключ не должен уйти на другой адрес). POST всегда multipart/form-data, до 10 МБ за раз (как /myorders/add).
//   Ответ сервера как есть (JSON или двоичный файл) - в --out. --status (переписывается целиком):
//     {"ok":true,"http":200,"type":"application/json"}
//     {"ok":false,"error":"код","http":403}
//   Коды: key_reject - сервер не принял ключ (403/401), forbidden - не тот путь/адрес, size - запрос больше 10 МБ,
//   notfound - 404, server - 5xx, http - прочий код, net - нет связи, nokey - в слоте нет ключа, crypt - DPAPI отказал,
//   store - не прочитать хранилище, args - не те аргументы, file - не прочитать файл, out - не записать ответ.
// Коды выхода: 0 - сервер ответил 2xx, 1 - ошибка (см. error), 2 - неверные аргументы.

namespace ordmode {

static const size_t MAX_REQUEST = 10u * 1024 * 1024;
static const size_t MAX_RESPONSE = 64u * 1024 * 1024;

struct Part { string name, value, fileName; bool isFile; };

static int status(const wstring& file, bool ok, const char* err, DWORD http, const string& type = string()) {
    string j = string("{\"ok\":") + (ok ? "true" : "false");
    if (err) j += string(",\"error\":\"") + err + "\"";
    j += ",\"http\":" + std::to_string((unsigned long)http);
    if (!type.empty()) j += ",\"type\":\"" + jsonEsc(type) + "\"";
    j += "}";
    if (file.empty()) { fwrite(j.data(), 1, j.size(), stdout); return ok ? 0 : 1; }
    wstring tmp = file + L".tmp";
    for (int i = 0; i < 400; i++) {                      // докер может читать файл в этот момент - повторяем замену
        if (writeFile(tmp, j.data(), j.size()) && MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) break;
        Sleep(25);
    }
    return ok ? 0 : 1;
}

// метод, путь с запросом и тело; ключ - заголовком. Переадресации запрещены.
static bool request(const wstring& url, const wchar_t* method, const string& key, const string& contentType, const string& body,
                    DWORD& http, string& type, string& resp) {
    wchar_t host[256] = {}, path[4096] = {}, extra[4096] = {};
    URL_COMPONENTSW uc = {};
    uc.dwStructSize = sizeof uc;
    uc.lpszHostName = host; uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 4095;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 4095;   // запрос (?...) WinHttpCrackUrl кладёт отдельно от пути
    http = 0; resp.clear(); type.clear();
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) return false;
    wstring fullPath = wstring(path) + extra;
    HINTERNET ses = upd::openSession(L"woodman-orders/1.0");
    if (!ses) return false;
    DWORD protos = 0x00000800 | 0x00000200 | 0x00000080;
    WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof protos);
    WinHttpSetTimeouts(ses, 15000, 15000, 120000, 120000);
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, method, fullPath.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             WINHTTP_FLAG_SECURE) : nullptr;
    bool ok = false;
    if (req) {
        DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof never);
        wstring hdr = L"X-Myorders-Key: " + toWide(key);
        if (!contentType.empty()) hdr += L"\r\nContent-Type: " + toWide(contentType);
        ok = WinHttpSendRequest(req, hdr.c_str(), (DWORD)-1, body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.data(),
                                (DWORD)body.size(), (DWORD)body.size(), 0) && WinHttpReceiveResponse(req, nullptr);
        SecureZeroMemory(&hdr[0], hdr.size() * sizeof(wchar_t));
    }
    if (ok) {
        DWORD sz = sizeof http;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &http, &sz, WINHTTP_NO_HEADER_INDEX);
        wchar_t ct[256] = {};
        DWORD cs = sizeof ct - sizeof(wchar_t);
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, ct, &cs, WINHTTP_NO_HEADER_INDEX)) type = toUtf8(ct);
        char buf[16384];
        for (;;) {
            DWORD n = 0;
            if (!WinHttpReadData(req, buf, sizeof buf, &n)) { ok = false; break; }
            if (n == 0) break;
            if (resp.size() + n > MAX_RESPONSE) { ok = false; break; }
            resp.append(buf, n);
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return ok;
}

static string quoteName(const string& s) {              // имя в заголовке multipart: кавычки и переводы строк не пропускаем
    string o;
    for (char c : s) o += (c == '"' || c == '\r' || c == '\n') ? '_' : c;
    return o;
}

static wstring baseName(const wstring& p) {
    size_t i = p.find_last_of(L"\\/");
    return i == wstring::npos ? p : p.substr(i + 1);
}

static string splitFirst(const wstring& arg, wstring& rest) {   // "имя=значение": имя - до первого '='
    size_t i = arg.find(L'=');
    if (i == wstring::npos) { rest.clear(); return string(); }
    rest = arg.substr(i + 1);
    return toUtf8(arg.substr(0, i));
}

static int run(int argc, wchar_t** argv) {
    wstring sub = argc > 2 ? argv[2] : L"", store, out, statusFile, url, method = L"GET";
    string slot;
    vector<wstring> fields, fieldFiles, files;
    for (int i = 3; i < argc; i++) {
        wstring a = argv[i];
        if (a == L"--store" && i + 1 < argc) store = argv[++i];
        else if (a == L"--out" && i + 1 < argc) out = argv[++i];
        else if (a == L"--status" && i + 1 < argc) statusFile = argv[++i];
        else if (a == L"--slot" && i + 1 < argc) slot = toUtf8(argv[++i]);
        else if (a == L"--url" && i + 1 < argc) url = argv[++i];
        else if (a == L"--method" && i + 1 < argc) method = argv[++i];
        else if (a == L"--field" && i + 1 < argc) fields.push_back(argv[++i]);
        else if (a == L"--field-file" && i + 1 < argc) fieldFiles.push_back(argv[++i]);
        else if (a == L"--file" && i + 1 < argc) files.push_back(argv[++i]);
    }
    if (sub != L"req" || store.empty() || url.empty() || out.empty() || (method != L"GET" && method != L"POST")) {
        fprintf(stderr, "wood_server.exe orders req --store <file> --slot <id> --url <https://host/myorders/...> --method GET|POST --out <file> --status <file> [--field k=v] [--field-file k=path] [--file k=path]\n");
        { status(statusFile, false, "args", 0); return 2; }
    }
    // только https и путь /myorders/...
    wchar_t host[256] = {}, path[4096] = {};
    URL_COMPONENTSW uc = {};
    uc.dwStructSize = sizeof uc;
    uc.lpszHostName = host; uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 4095;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS || wcsncmp(path, L"/myorders/", 10) != 0)
        return status(statusFile, false, "forbidden", 0);

    string key;
    {
        vector<aimode::Entry> v;
        if (!aimode::slotOk(slot)) { status(statusFile, false, "args", 0); return 2; }
        if (!aimode::loadStore(store, v)) return status(statusFile, false, "store", 0);
        int idx = -1;
        for (size_t i = 0; i < v.size(); i++) if (v[i].slot == slot) idx = (int)i;
        if (idx < 0) return status(statusFile, false, "nokey", 0);
        if (!aimode::unprotect(v[idx].hex, key)) return status(statusFile, false, "crypt", 0);
    }

    string ctype, body;
    if (method == L"POST") {
        vector<Part> parts;
        for (const wstring& f : fields) { wstring r; string n = splitFirst(f, r); if (!n.empty()) parts.push_back({ n, toUtf8(r), string(), false }); }
        for (const wstring& f : fieldFiles) {
            wstring r; string n = splitFirst(f, r);
            string txt;
            if (n.empty() || !readFile(r, txt, MAX_REQUEST)) { SecureZeroMemory(&key[0], key.size()); return status(statusFile, false, "file", 0); }
            if (txt.compare(0, 3, "\xEF\xBB\xBF") == 0) txt.erase(0, 3);   // BOM от ADODB.Stream в значение не берём
            parts.push_back({ n, txt, string(), false });
        }
        for (const wstring& f : files) {
            wstring r; string n = splitFirst(f, r);
            string data;
            if (n.empty() || !readFile(r, data, MAX_REQUEST)) { SecureZeroMemory(&key[0], key.size()); return status(statusFile, false, "file", 0); }
            parts.push_back({ n, data, toUtf8(baseName(r)), true });
        }
        string boundary = "----woodorders" + std::to_string((unsigned long long)GetTickCount64()) + std::to_string((unsigned long)GetCurrentProcessId());
        ctype = "multipart/form-data; boundary=" + boundary;
        for (const Part& p : parts) {
            body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + quoteName(p.name) + "\"";
            if (p.isFile) body += "; filename=\"" + quoteName(p.fileName) + "\"\r\nContent-Type: application/octet-stream";
            body += "\r\n\r\n" + p.value + "\r\n";
            if (body.size() > MAX_REQUEST) { SecureZeroMemory(&key[0], key.size()); return status(statusFile, false, "size", 0); }
        }
        body += "--" + boundary + "--\r\n";
    }

    DWORD http = 0;
    string type, resp;
    bool ok = request(url, method.c_str(), key, ctype, body, http, type, resp);
    SecureZeroMemory(&key[0], key.size());
    if (!ok) return status(statusFile, false, "net", http);
    if (!writeFile(out, resp.data(), resp.size())) return status(statusFile, false, "out", http);
    if (http >= 200 && http < 300) return status(statusFile, true, nullptr, http, type);
    const char* err = (http == 401 || http == 403) ? "key_reject" : http == 404 ? "notfound" : http == 413 ? "size" : http >= 500 ? "server" : "http";
    return status(statusFile, false, err, http, type);
}

} // namespace ordmode
