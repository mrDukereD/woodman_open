// ai_mode.inc - режим "wood_server.exe ai" (ИИ-инструмент докера cat_ai: ключи API пользователя). Включается в main.cpp.
//
//   wood_server.exe ai status  --store <файл> --out <файл>
//   wood_server.exe ai key-set --store <файл> --out <файл> --slot <id>     (ключ - в переменной окружения WOOD_AI_KEY)
//   wood_server.exe ai key-del --store <файл> --out <файл> --slot <id>
//   wood_server.exe ai key-get --store <файл> --out <файл> --slot <id>     (показать ключ целиком - по просьбе пользователя)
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

static int run(int argc, wchar_t** argv) {
    wstring sub_cmd = argc > 2 ? argv[2] : L"", store, out;
    string slot;
    for (int i = 3; i < argc; i++) {
        wstring a = argv[i];
        if (a == L"--store" && i + 1 < argc) store = argv[++i];
        else if (a == L"--out" && i + 1 < argc) out = argv[++i];
        else if (a == L"--slot" && i + 1 < argc) slot = toUtf8(argv[++i]);
    }
    bool isSet = sub_cmd == L"key-set", isDel = sub_cmd == L"key-del", isGet = sub_cmd == L"key-get";
    if (store.empty() || !(sub_cmd == L"status" || isSet || isDel || isGet)) {
        fprintf(stderr, "wood_server.exe ai status|key-set|key-del|key-get --store <file> --out <file> [--slot <id>]\n");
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
