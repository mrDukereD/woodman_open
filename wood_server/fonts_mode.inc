// fonts_mode.inc - режим "wood_server.exe fonts" (шрифты пользователя для поиска шрифтов). Включается в main.cpp.
//
//   wood_server.exe fonts scan [--installed] [--dir <папка>] [--sub] [--list <файл>] [--compare] --out <папка результата>
//
// --list: вместо обхода проверяются только шрифты из готового списка (путь после последней табуляции в строке) -
// перепроверка woodfontlist.txt. error "nolist" - списка нет или он пуст.
// Берутся только .ttf и .otf (.ttc пропускаются). Имя читается из самого файла (таблица name), повторы убираются
// по имени без регистра и разделителей. В папке --dir шрифты ищутся и внутри zip-архивов (только первый уровень;
// архивы больше ZIP_SRC_MAX и файлы больше FILE_MAX пропускаются, сломанные - в "bad"); путь такого шрифта -
// "D:\Fonts\pack.zip|inner/dir/Font.ttf", имена внутри без флага UTF-8 читаются как CP866.
// Результат в папке --out (всё UTF-8):
//   fonts.tsv   - по строке на шрифт: семейство<TAB>начертание<TAB>путь к файлу;
//   status.json - {"state":"scan|compare|done|error","done":N,"total":N,"found":N,"dups":N,"bad":N,"missing":N,
//                 "listfile":0|1,"wait":N,"error":""}, переписывается по ходу работы (докер опрашивает по таймеру).
// --compare: названия (только названия) шрифтов уходят на ff.mrwoodman.by/api/missing порциями, в ответ - те, которых
//   в базе поиска нет. Они всегда пишутся в C:\Temp\woodfontlist.txt: "семейство — начертание<TAB>путь". Если их не
//   больше LIST_MAX, ещё и в missing.tsv (тот же вид, что fonts.tsv), иначе "listfile":1 - список правят в блокноте.
// error: nodir - нет такой папки, write - не записать результат, net - нет связи, http<код> - отказ сервера,
//   answer - непонятный ответ.
//
//   wood_server.exe fonts send --list <файл> --out <папка результата>
//
// Файлы шрифтов из списка (в каждой строке путь после последней табуляции) упаковываются в zip и по одному архиву
// уходят на ff.mrwoodman.by/api/upload. Архив - до ZIP_MAX и до ZIP_FILES файлов, файлы больше FILE_MAX пропускаются.
// status.json: {"state":"pack|send|done|error", "done" - файлов пройдено из "total", "sent" - принято архивов,
//   "files" - шрифтов в них, "skipped" - пропущено, "bytes" из "zipbytes" - передано байт текущего архива,
//   "wait" - ждём секунд}. После каждого принятого архива его строки убираются из --list: повтор шлёт только остаток.
// 503 - ждём минуту, 429 - сколько велит Retry-After, 507 (на сервере мало места) - стоп.
// error: nolist - не прочитать список, nofiles - в нём нет ни одного шрифта, net, http<код>, zip - не собрать архив.
//
// Отклонённые сервером (обе команды, --rejected <файл>): после отправки состояние каждого архива спрашивается у
// GET /api/upload/{id} (state "check", всего не дольше CHECK_MS); отклонённые файлы запоминаются в --rejected строками
// "crc32<TAB>размер<TAB>причина<TAB>имя" и больше не предлагаются и не отправляются (ключ - содержимое, не путь).
// Что не дождались, лежит рядом в myfonts_pending.tsv ("id<TAB>имя в архиве<TAB>crc32<TAB>размер") и дочитывается
// при следующем запуске. Сервер называет только первые 50 отклонённых.
// status.json: "rejected" - при сравнении сколько новых не предложено, при отправке сколько не принял сервер;
//   "remembered" - из них запомнено, "known" - пропущено отклонённых раньше, "pending" - архивов без итога,
//   "reasons" - первые причины отказа, "uperror" - почему сервер не разобрал архив целиком.
//
// Коды выхода: 0 - ок, 1 - ошибка (см. status.json), 2 - неверные аргументы.
#include <set>

namespace fonts {

struct Name { string family, style; };

static const ULONGLONG FILE_MAX = 50ULL << 20;           // шрифты больше не берём (сервер не принимает)
static const ULONGLONG ZIP_SRC_MAX = 500ULL << 20;       // zip-архивы пользователя больше не открываем

static unsigned be16(const unsigned char* p) { return (p[0] << 8) | p[1]; }
static unsigned be32(const unsigned char* p) { return ((unsigned)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

static bool readAt(HANDLE h, ULONGLONG off, void* buf, size_t len) {
    LARGE_INTEGER pos; pos.QuadPart = (LONGLONG)off;
    DWORD n = 0;
    return SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) && ReadFile(h, buf, (DWORD)len, &n, nullptr) && n == len;
}

// шрифт на диске или уже в памяти (из zip)
struct Src {
    HANDLE h = INVALID_HANDLE_VALUE;
    const string* mem = nullptr;
    bool read(unsigned off, void* buf, unsigned len) const {
        if (!mem) return readAt(h, off, buf, len);
        if ((ULONGLONG)off + len > mem->size()) return false;
        memcpy(buf, mem->data() + off, len);
        return true;
    }
};

// строка имени: без управляющих символов (они сломали бы fonts.tsv) и пробелов по краям
static wstring clean(const wstring& s) {
    wstring o;
    for (wchar_t c : s) o += (c < 0x20) ? L' ' : c;
    size_t a = o.find_first_not_of(L' ');
    if (a == wstring::npos) return wstring();
    return o.substr(a, o.find_last_not_of(L' ') - a + 1);
}

// чем меньше, тем лучше: Windows en-US, любая Windows Unicode, Mac Roman английский, любой Mac Roman; -1 - не берём
static int rankOf(unsigned platform, unsigned encoding, unsigned language) {
    if (platform == 3 && (encoding == 0 || encoding == 1 || encoding == 10)) return language == 0x409 ? 0 : 1;
    if (platform == 1 && encoding == 0) return language == 0 ? 2 : 3;
    return -1;
}

static wstring decode(const unsigned char* p, unsigned len, unsigned platform) {
    wstring w;
    if (platform == 3) {                                     // UTF-16BE
        for (unsigned i = 0; i + 1 < len; i += 2) { wchar_t c = (wchar_t)be16(p + i); if (c) w += c; }
    } else if (len) {                                        // Mac Roman
        int n = MultiByteToWideChar(10000, 0, (const char*)p, (int)len, nullptr, 0);
        if (n > 0) { w.resize(n); MultiByteToWideChar(10000, 0, (const char*)p, (int)len, &w[0], n); }
    }
    return clean(w);
}

// имя из таблицы name: семейство - поле 16, иначе 1; начертание - поле 17, иначе 2
static bool readName(const Src& src, Name& out) {
    unsigned char head[12];
    if (!src.read(0, head, 12)) return false;
    unsigned ver = be32(head), nt = be16(head + 4);
    if (ver != 0x00010000 && ver != 0x4F54544F /*OTTO*/ && ver != 0x74727565 /*true*/) return false;
    if (!nt || nt > 512) return false;
    vector<unsigned char> dir(nt * 16);
    if (!src.read(12, dir.data(), (unsigned)dir.size())) return false;
    unsigned off = 0, len = 0;
    for (unsigned i = 0; i < nt; i++)
        if (be32(&dir[i * 16]) == 0x6E616D65 /*name*/) { off = be32(&dir[i * 16 + 8]); len = be32(&dir[i * 16 + 12]); break; }
    if (len < 6 || len > (4u << 20)) return false;
    vector<unsigned char> t(len);
    if (!src.read(off, t.data(), len)) return false;

    unsigned count = be16(&t[2]), strings = be16(&t[4]);
    const unsigned ids[4] = { 1, 2, 16, 17 };
    wstring val[4];
    int best[4] = { 99, 99, 99, 99 };
    for (unsigned i = 0; i < count && 6 + (i + 1) * 12 <= len; i++) {
        const unsigned char* r = &t[6 + i * 12];
        unsigned platform = be16(r), id = be16(r + 6), slen = be16(r + 8), soff = strings + be16(r + 10);
        int k = 0;
        while (k < 4 && ids[k] != id) k++;
        if (k == 4 || soff + slen > len) continue;
        int rank = rankOf(platform, be16(r + 2), be16(r + 4));
        if (rank < 0 || rank >= best[k]) continue;
        wstring s = decode(t.data() + soff, slen, platform);
        if (s.empty()) continue;
        best[k] = rank;
        val[k] = s;
    }
    wstring family = val[2].empty() ? val[0] : val[2];
    wstring style = val[3].empty() ? val[1] : val[3];
    if (family.empty()) return false;
    if (style.empty()) style = L"Regular";
    out.family = toUtf8(family);
    out.style = toUtf8(style);
    return true;
}

// ключ повтора: нижний регистр без разделителей
static wstring dupKey(const Name& n) {
    wstring s = toWide(n.family) + toWide(n.style), k;
    for (wchar_t c : s) if (c != L' ' && c != L'-' && c != L'_' && c != L'.' && c != 0x00A0) k += c;
    if (!k.empty()) CharLowerBuffW(&k[0], (DWORD)k.size());
    return k;
}

static bool isFontFile(const wstring& p) {
    size_t n = p.size();
    return n > 4 && (!_wcsicmp(p.c_str() + n - 4, L".ttf") || !_wcsicmp(p.c_str() + n - 4, L".otf"));
}

static bool isZipFile(const wstring& p) {
    size_t n = p.size();
    return n > 4 && !_wcsicmp(p.c_str() + n - 4, L".zip");
}

// ---------- zip-архивы пользователя (только первый уровень) ----------
// Путь шрифта из архива: "D:\Fonts\pack.zip|inner/dir/Font.ttf" ("|" в путях Windows не бывает).
static size_t zipRead(void* opaque, mz_uint64 ofs, void* buf, size_t n) {
    return readAt((HANDLE)opaque, ofs, buf, n) ? n : 0;
}

// имя внутри архива: UTF-8 (по флагу или если байты на него похожи), иначе CP866
static wstring entryName(const mz_zip_archive_file_stat& st) {
    const char* s = st.m_filename;
    int len = (int)strlen(s);
    if (!len) return wstring();
    UINT cp = CP_UTF8;
    if (!(st.m_bit_flag & 0x800) && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, len, nullptr, 0)) cp = 866;
    int n = MultiByteToWideChar(cp, 0, s, len, nullptr, 0);
    wstring w(n > 0 ? n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(cp, 0, s, len, &w[0], n);
    for (wchar_t c : w) if (c < 0x20) return wstring();          // сломал бы fonts.tsv - такой не берём
    return w;
}

struct Zip {
    wstring path;
    HANDLE h = INVALID_HANDLE_VALUE;
    mz_zip_archive z;
    bool ok = false;
    std::map<wstring, mz_uint> index;             // имя шрифта внутри -> номер записи

    void close() {
        if (ok) mz_zip_reader_end(&z);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
        ok = false;
        index.clear();
        path.clear();
    }
    // false - не открылся: broken = сломан (а не слишком велик)
    bool open(const wstring& p, bool& broken) {
        close();
        path = p;
        broken = true;
        ULONGLONG size = 0;
        if (!fileInfo(p, nullptr, &size)) return false;
        if (size > ZIP_SRC_MAX) { broken = false; return false; }
        h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        memset(&z, 0, sizeof z);
        z.m_pRead = zipRead;
        z.m_pIO_opaque = h;
        ok = mz_zip_reader_init(&z, size, 0) != 0;
        if (!ok) return false;
        mz_uint n = mz_zip_reader_get_num_files(&z);
        for (mz_uint i = 0; i < n; i++) {
            mz_zip_archive_file_stat st;
            if (!mz_zip_reader_file_stat(&z, i, &st) || st.m_is_directory) continue;
            wstring name = entryName(st);
            if (isFontFile(name)) index.insert(std::make_pair(name, i));
        }
        return true;
    }
    // false - большой, пустой или не распаковался (пароль, повреждение)
    bool read(mz_uint i, string& data) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&z, i, &st) || !st.m_uncomp_size || st.m_uncomp_size > FILE_MAX) return false;
        data.resize((size_t)st.m_uncomp_size);
        return mz_zip_reader_extract_to_mem(&z, i, &data[0], data.size(), 0) != 0;
    }
    ~Zip() { close(); }
};

// файл на диске или запись внутри zip ("архив|имя"); from - открытый сейчас архив пользователя
static bool loadFont(Zip& from, const wstring& f, string& data) {
    size_t bar = f.find(L'|');
    if (bar == wstring::npos) {
        ULONGLONG size = 0;
        return fileInfo(f, nullptr, &size) && size && size <= FILE_MAX && readFile(f, data, FILE_MAX);
    }
    wstring arc = f.substr(0, bar);
    bool broken = false;
    if (from.path != arc) from.open(arc, broken);
    if (!from.ok) return false;
    auto it = from.index.find(f.substr(bar + 1));
    return it != from.index.end() && from.read(it->second, data);
}

// ключ отклонённого шрифта - содержимое: "crc32<TAB>размер"
static string contentKey(const string& data) {
    char b[48];
    sprintf_s(b, "%08lx\t%zu", mz_crc32(MZ_CRC32_INIT, (const unsigned char*)data.data(), data.size()), data.size());
    return b;
}

// ---------- ход работы ----------
struct Progress {
    wstring file;
    size_t done = 0, total = 0, found = 0, dups = 0, bad = 0, missing = 0;
    int listfile = 0, wait = 0;
    size_t sent = 0, files = 0, skipped = 0, bytes = 0, zipbytes = 0;      // отправка
    size_t rejected = 0, remembered = 0, known = 0, pending = 0;            // отклонённые сервером
    string reasons, uperror;
    ULONGLONG last = 0;

    // через временный файл, чтобы докер не прочитал половину; пока он читает, замена не проходит - повторяем
    bool write(const char* state, const char* error = "") {
        string b = string("{\"state\":\"") + state + "\"";
        auto num = [&b](const char* key, size_t v) { b += string(",\"") + key + "\":" + std::to_string(v); };
        auto str = [&b](const char* key, const string& v) { b += string(",\"") + key + "\":\"" + jsonEsc(v) + "\""; };
        num("done", done); num("total", total); num("found", found); num("dups", dups); num("bad", bad);
        num("missing", missing); num("listfile", listfile); num("wait", wait);
        num("sent", sent); num("files", files); num("skipped", skipped); num("bytes", bytes); num("zipbytes", zipbytes);
        num("rejected", rejected); num("remembered", remembered); num("known", known); num("pending", pending);
        str("reasons", reasons); str("uperror", uperror); str("error", error);
        b += "}";
        wstring tmp = file + L".tmp";
        // итог терять нельзя (докер ждал бы его до своего таймаута): повторяем до 10 с, промежуточный ход - до 1 с
        int tries = (!strcmp(state, "done") || !strcmp(state, "error")) ? 400 : 40;
        for (int i = 0; i < tries; i++) {
            if (writeFile(tmp, b.data(), b.size()) && MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
            Sleep(25);
        }
        return false;
    }
    void tick(const char* state = "scan") {
        ULONGLONG now = GetTickCount64();
        if (now - last >= 250) { last = now; write(state); }
    }
};

// ---------- откуда брать файлы ----------
static void installedFrom(HKEY root, const wstring& fontsDir, vector<wstring>& files) {
    HKEY k;
    if (RegOpenKeyExW(root, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts", 0, KEY_READ, &k) != ERROR_SUCCESS) return;
    for (DWORD i = 0;; i++) {
        wchar_t name[1024], val[2048];
        DWORD nn = 1024, sz = sizeof val - sizeof(wchar_t), type = 0;
        LONG r = RegEnumValueW(k, i, name, &nn, nullptr, &type, (LPBYTE)val, &sz);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) continue;
        val[sz / sizeof(wchar_t)] = 0;
        wstring p = val;
        if (type == REG_EXPAND_SZ) {
            wchar_t x[2048];
            DWORD n = ExpandEnvironmentStringsW(val, x, 2048);
            if (n > 0 && n <= 2048) p = x;
        }
        if (p.empty() || !isFontFile(p)) continue;
        bool full = (p.size() > 2 && p[1] == L':') || p.compare(0, 2, L"\\\\") == 0;
        if (!full) p = fontsDir + L"\\" + p;
        files.push_back(p);
    }
    RegCloseKey(k);
}

static void fromDir(const wstring& dir, bool sub, vector<wstring>& files, vector<wstring>& zips, Progress& pr) {
    vector<wstring> stack(1, dir);
    while (!stack.empty()) {
        wstring d = stack.back();
        stack.pop_back();
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            wstring p = d + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                // ссылки на папки не обходим: по ним легко зациклиться
                if (sub && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) stack.push_back(p);
            } else if (isFontFile(p)) files.push_back(p);
            else if (isZipFile(p)) zips.push_back(p);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        pr.tick();
    }
}

// ---------- сравнение с сервером ----------
static const wchar_t* MISSING_URL = L"https://ff.mrwoodman.by/api/missing";
static const size_t PORTION = 20000;             // больше сервер за раз не принимает
static const size_t LIST_MAX = 200;              // столько ещё показываем в докере списком
static const wchar_t* LIST_FILE = L"C:\\Temp\\woodfontlist.txt";

struct Font { Name name; string path; };

// запрос (WinHTTP, TLS 1.2): ctype == nullptr - GET без тела, иначе POST. false - нет связи.
// retryAfter - заголовок Retry-After в секундах (0 - нет).
static bool httpSend(const wchar_t* url, const wchar_t* ctype, const string& body, DWORD& status, string& resp, int& retryAfter,
                     const std::function<void(size_t)>& onSent = nullptr) {
    wchar_t host[256] = {}, path[1024] = {};
    URL_COMPONENTSW uc = {};
    uc.dwStructSize = sizeof uc;
    uc.lpszHostName = host; uc.dwHostNameLength = 255;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 1023;
    status = 0; retryAfter = 0; resp.clear();
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) return false;
    HINTERNET ses = upd::openSession(L"woodman-fonts/1.0");
    if (!ses) return false;
    DWORD protos = 0x00000800 | 0x00000200 | 0x00000080;           // TLS 1.2 | 1.1 | 1.0 (на Win7 TLS 1.2 надо включать явно)
    WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof protos);
    WinHttpSetTimeouts(ses, 15000, 15000, 60000, 90000);
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, ctype ? L"POST" : L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    wstring hdr = L"Accept: application/json";
    if (ctype) hdr = wstring(L"Content-Type: ") + ctype + L"\r\n" + hdr;
    bool ok = false;
    bool answered = false;
    if (req && WinHttpSendRequest(req, hdr.c_str(), (DWORD)-1, WINHTTP_NO_REQUEST_DATA, 0, (DWORD)body.size(), 0)) {
        for (size_t at = 0; at < body.size();) {                    // Content-Length задан выше, тело - порциями
            DWORD n = (DWORD)std::min<size_t>(body.size() - at, 1 << 18), w = 0;
            if (!WinHttpWriteData(req, body.data() + at, n, &w) || !w) break;   // сервер мог ответить раньше конца передачи
            at += w;
            if (onSent) onSent(at);
        }
        answered = WinHttpReceiveResponse(req, nullptr) != 0;
    }
    if (answered) {
        DWORD sz = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        DWORD ra = 0; sz = sizeof ra;
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_RETRY_AFTER | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &ra, &sz, WINHTTP_NO_HEADER_INDEX))
            retryAfter = (int)ra;
        ok = true;
        char buf[16384];
        for (;;) {
            DWORD n = 0;
            if (!WinHttpReadData(req, buf, sizeof buf, &n)) { ok = false; break; }
            if (n == 0) break;
            if (resp.size() + n > 16u * 1024 * 1024) { ok = false; break; }
            resp.append(buf, n);
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return ok;
}

// ждём секундами и пишем остаток в status.json, чтобы докер видел, что мы живы
static void pause(Progress& pr, const char* state, int sec) {
    for (; sec > 0; sec--) { pr.wait = sec; pr.write(state); Sleep(1000); }
    pr.wait = 0;
    pr.write(state);
}

// объекты массива key из ответа {"key":[{..},..]}
static bool parseArray(const string& j, const char* key, vector<string>& out) {
    size_t p = j.find(string("\"") + key + "\"");
    if (p == string::npos) return false;
    p = j.find('[', p);
    if (p == string::npos) return false;
    size_t start = 0;
    int depth = 0;
    bool str = false;
    for (p++; p < j.size(); p++) {
        char c = j[p];
        if (str) {
            if (c == '\\') p++;
            else if (c == '"') str = false;
        } else if (c == '"') str = true;
        else if (c == '{') { if (!depth++) start = p; }
        else if (c == '}') {
            if (!--depth) out.push_back(j.substr(start, p - start + 1));
        } else if (c == ']' && !depth) return true;
    }
    return false;
}

// ---------- отклонённые сервером ----------
static const wchar_t* STATUS_URL = L"https://ff.mrwoodman.by/api/upload/";
static const ULONGLONG CHECK_MS = 5 * 60 * 1000;          // столько ждём разбора архивов после отправки

static string field(const string& s) {                    // значение для строки tsv
    string o = s;
    for (char& c : o) if (c == '\t' || c == '\r' || c == '\n') c = ' ';
    return o;
}

static vector<string> fileLines(const wstring& file) {
    vector<string> lines;
    string text;
    if (!readFile(file, text, 64ULL << 20)) return lines;
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) text.erase(0, 3);
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == string::npos) end = text.size();
        string line = text.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) lines.push_back(line);
    }
    return lines;
}

static vector<string> splitTab(const string& s) {
    vector<string> r;
    for (size_t at = 0;;) {
        size_t t = s.find('\t', at);
        r.push_back(s.substr(at, t == string::npos ? string::npos : t - at));
        if (t == string::npos) return r;
        at = t + 1;
    }
}

// id идёт в адрес: чужой путь сервер карает блокировкой адреса, поэтому только \d{6}-[0-9a-f]{8} и подобное
static bool goodId(const string& id) {
    return id.size() >= 8 && id.size() <= 40 && id.find_first_not_of("0123456789abcdef-") == string::npos;
}

struct Rejected {
    wstring file, pendingFile;                // пусто - запоминать негде
    std::set<string> keys;                    // contentKey

    void load(const wstring& f) {
        if (f.empty()) return;
        file = f;
        pendingFile = f.substr(0, f.find_last_of(L"\\/") + 1) + L"myfonts_pending.tsv";
        for (const string& line : fileLines(file)) {
            vector<string> p = splitTab(line);
            if (p.size() >= 2) keys.insert(p[0] + "\t" + p[1]);
        }
    }
    bool has(const string& key) const { return keys.count(key) != 0; }
    void add(const string& key, const string& reason, const string& name) {
        if (!keys.insert(key).second) return;
        string line = key + "\t" + field(reason) + "\t" + field(name) + "\r\n";
        writeFile(file, line.data(), line.size(), true);
    }
    vector<string> pendingIds() const {
        vector<string> ids;
        std::set<string> seen;
        for (const string& line : fileLines(pendingFile)) {
            string id = line.substr(0, line.find('\t'));
            if (goodId(id) && seen.insert(id).second) ids.push_back(id);
        }
        return ids;
    }
    void forget(const string& id) {
        string left;
        for (const string& line : fileLines(pendingFile))
            if (line.compare(0, id.size() + 1, id + "\t") != 0) left += line + "\r\n";
        if (left.empty()) DeleteFileW(pendingFile.c_str());
        else writeFile(pendingFile, left.data(), left.size());
    }
};

// итог разбора одного архива; report - считать в status.json (архивы этой отправки)
static void applyUpload(Progress& pr, Rejected& rej, const string& id, const string& resp, bool report) {
    std::map<string, string> items;           // имя в архиве (нижний регистр) -> contentKey
    for (const string& line : fileLines(rej.pendingFile)) {
        vector<string> p = splitTab(line);
        if (p.size() >= 4 && p[0] == id) items[lower(p[1])] = p[2] + "\t" + p[3];
    }
    vector<string> objs;
    parseArray(resp, "rejected", objs);
    size_t kept = 0;
    for (const string& obj : objs) {
        string file, reason;
        shareJsonVal(obj, "file", file);
        shareJsonVal(obj, "reason", reason);
        auto it = items.find(lower(file));
        if (it == items.end()) it = items.find(lower(file.substr(file.find_last_of("/\\") + 1)));
        if (it == items.end()) continue;
        rej.add(it->second, reason, it->first);
        kept++;
        if (report && !reason.empty() && pr.reasons.find(reason) == string::npos
                && std::count(pr.reasons.begin(), pr.reasons.end(), ';') < 2)
            pr.reasons += (pr.reasons.empty() ? "" : "; ") + reason;
    }
    if (!report) return;
    string n;
    size_t all = shareJsonVal(resp, "rejected_n", n) ? (size_t)strtoul(n.c_str(), nullptr, 10) : objs.size();
    pr.rejected += all;
    pr.remembered += kept;
}

// Спрашиваем ожидающие архивы. waitMs == 0 - по разу каждый (дочитать старое), иначе повторяем, пока не кончатся
// или не выйдет время. mine - архивы этой отправки. Состояние "check" всё время обновляется, докер не считает нас мёртвыми.
static void checkPending(Progress& pr, Rejected& rej, vector<string> ids, const std::set<string>& mine, ULONGLONG waitMs) {
    if (ids.empty()) return;
    ULONGLONG until = GetTickCount64() + waitMs;
    size_t total = ids.size();
    int netFails = 0;
    pr.done = 0;
    pr.total = total;
    pr.write("check");
    for (;;) {
        for (size_t i = 0; i < ids.size();) {
            DWORD status = 0;
            string resp, state;
            int retry = 0;
            wstring url = STATUS_URL + toWide(ids[i]);
            bool ok = httpSend(url.c_str(), nullptr, string(), status, resp, retry);
            pr.bytes++;                                   // чтобы status.json менялся
            if (!ok) {
                if (++netFails >= (waitMs ? 5 : 1)) return;
                i++;
            } else {
                netFails = 0;
                shareJsonVal(resp, "state", state);
                bool finished = status == 200 && (state == "done" || state == "error");
                if (finished) {
                    bool report = mine.count(ids[i]) != 0;
                    applyUpload(pr, rej, ids[i], resp, report);
                    if (report && state == "error") shareJsonVal(resp, "error", pr.uperror);
                }
                if (finished || status == 404) {          // 404 - сервер перезапускался и забыл загрузку
                    rej.forget(ids[i]);
                    ids.erase(ids.begin() + i);
                } else if (status == 429) {
                    if (!waitMs) return;
                    pause(pr, "check", retry > 0 && retry <= 60 ? retry : 10);
                    i++;
                } else i++;
            }
            pr.done = total - ids.size();
            pr.write("check");
            if (!waitMs) Sleep(600);                      // лимит 120 в минуту вместе с /api/missing
            else for (int s = 0; s < 4; s++) { Sleep(1000); pr.bytes++; pr.write("check"); }
            if (waitMs && GetTickCount64() >= until) return;
        }
        if (!waitMs || ids.empty()) return;
    }
}

// missing - номера шрифтов из all, которых нет на сервере. false - ошибка уже записана в status.json.
static bool compare(Progress& pr, const vector<Font>& all, vector<size_t>& missing) {
    std::map<wstring, size_t> byKey;
    for (size_t i = 0; i < all.size(); i++) byKey[dupKey(all[i].name)] = i;
    std::set<size_t> hit;

    pr.done = 0;
    pr.total = all.size();
    pr.write("compare");
    size_t i = 0;
    while (i < all.size()) {
        string body = "{\"fonts\":[";
        size_t n = 0;
        for (; i + n < all.size() && n < PORTION && body.size() < (8u << 20); n++) {
            const Name& f = all[i + n].name;
            if (n) body += ",";
            body += "{\"family\":\"" + jsonEsc(f.family) + "\",\"style\":\"" + jsonEsc(f.style) + "\"}";
        }
        body += "]}";

        DWORD status = 0;
        string resp;
        for (int tryNo = 0;; tryNo++) {
            int retry = 0;
            if (!httpSend(MISSING_URL, L"application/json; charset=utf-8", body, status, resp, retry)) { pr.write("error", "net"); return false; }
            if ((status != 429 && status != 503) || tryNo >= 5) break;
            pause(pr, "compare", status == 503 ? 60 : (retry > 0 && retry <= 600 ? retry : 10));
        }
        if (status != 200) {
            char e[16];
            sprintf_s(e, "http%lu", status);
            pr.write("error", e);
            return false;
        }
        vector<string> got;
        if (!parseArray(resp, "missing", got)) { pr.write("error", "answer"); return false; }
        for (const string& obj : got) {
            Name g;
            shareJsonVal(obj, "family", g.family);
            shareJsonVal(obj, "style", g.style);
            auto it = byKey.find(dupKey(g));
            if (it != byKey.end()) hit.insert(it->second);
        }
        i += n;
        pr.done = i;
        pr.write("compare");
    }
    missing.assign(hit.begin(), hit.end());
    std::sort(missing.begin(), missing.end(), [&all](size_t a, size_t b) {
        wstring x = toWide(all[a].name.family + "\t" + all[a].name.style), y = toWide(all[b].name.family + "\t" + all[b].name.style);
        return _wcsicmp(x.c_str(), y.c_str()) < 0;
    });
    return true;
}

static string tsvLine(const Font& f) { return f.name.family + "\t" + f.name.style + "\t" + f.path + "\r\n"; }

static bool readList(const wstring& listFile, vector<wstring>& files, size_t& skipped);

// from - готовый список (woodfontlist.txt): проверяются только шрифты из него, без обхода папок
static int scan(bool installed, wstring dir, bool sub, bool cmp, const wstring& from, const wstring& rejFile, const wstring& out) {
    makeDirs(out);
    Progress pr;
    pr.file = out + L"\\status.json";
    wstring list = out + L"\\fonts.tsv", miss = out + L"\\missing.tsv";
    DeleteFileW(list.c_str());
    DeleteFileW(miss.c_str());
    if (!pr.write("scan")) return 1;

    vector<wstring> files, zips;
    if (installed) {
        wchar_t win[MAX_PATH];
        UINT n = GetSystemWindowsDirectoryW(win, MAX_PATH);
        wstring fontsDir = wstring(win, n < MAX_PATH ? n : 0) + L"\\Fonts";
        installedFrom(HKEY_LOCAL_MACHINE, fontsDir, files);
        installedFrom(HKEY_CURRENT_USER, fontsDir, files);
    }
    if (!dir.empty()) {
        while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();   // "D:\" -> "D:", дальше снова "D:\*"
        DWORD a = GetFileAttributesW((dir + L"\\").c_str());
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) { pr.write("error", "nodir"); return 1; }
        fromDir(dir, sub, files, zips, pr);
    }

    vector<wstring> listed;                                  // пути из списка, в том числе "архив|запись"
    if (!from.empty()) {
        size_t skipped = 0;
        if (!readList(from, listed, skipped) || listed.empty()) { pr.write("error", "nolist"); return 1; }
    }

    pr.total = files.size() + zips.size() + listed.size();
    std::set<wstring> paths, keys;
    string tsv;
    vector<Font> all;
    auto add = [&](const Src& src, const wstring& path) {
        Name n;
        if (!readName(src, n)) { pr.bad++; return; }
        if (!keys.insert(dupKey(n)).second) { pr.dups++; return; }
        all.push_back({ n, toUtf8(path) });
        tsv += tsvLine(all.back());
        pr.found++;
    };
    for (const wstring& f : files) {
        pr.done++;
        pr.tick();
        wstring low = f;
        if (!low.empty()) CharLowerBuffW(&low[0], (DWORD)low.size());
        if (!paths.insert(low).second) continue;             // тот же файл из реестра и из папки
        HANDLE h = CreateFileW(f.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) { pr.bad++; continue; }
        Src src;
        src.h = h;
        add(src, f);
        CloseHandle(h);
    }
    // архивы - после обычных файлов: при совпадении имён в список идёт файл, а не запись архива
    for (const wstring& f : zips) {
        pr.done++;
        pr.tick();
        Zip zip;
        bool broken = false;
        if (!zip.open(f, broken)) { if (broken) pr.bad++; continue; }
        for (const auto& e : zip.index) {
            string data;
            pr.bytes++;                                          // чтобы status.json менялся и на большом архиве
            pr.tick();
            if (!zip.read(e.second, data)) { pr.bad++; continue; }
            Src src;
            src.mem = &data;
            add(src, f + L"|" + e.first);
        }
    }
    Zip listZip;
    for (const wstring& f : listed) {
        pr.done++;
        pr.tick();
        string data;
        if (!loadFont(listZip, f, data)) { pr.bad++; continue; }
        Src src;
        src.mem = &data;
        add(src, f);
    }
    if (!writeFile(list, tsv.data(), tsv.size())) { pr.write("error", "write"); return 1; }

    if (cmp) {
        Rejected rej;
        rej.load(rejFile);
        if (!rej.file.empty()) checkPending(pr, rej, rej.pendingIds(), std::set<string>(), 0);
        vector<size_t> missing;
        if (!compare(pr, all, missing)) return 1;
        if (!rej.keys.empty()) {                              // отклонённые раньше не предлагаем
            vector<size_t> kept;
            Zip from;
            for (size_t k : missing) {
                string data;
                pr.bytes++;
                pr.tick("compare");
                if (loadFont(from, toWide(all[k].path), data) && rej.has(contentKey(data))) pr.rejected++;
                else kept.push_back(k);
            }
            missing.swap(kept);
        }
        pr.missing = missing.size();
        pr.listfile = missing.size() > LIST_MAX ? 1 : 0;
        // список для блокнота пишется всегда: по нему же идёт перепроверка (--list)
        string t = "\xEF\xBB\xBF";                               // BOM: чтобы блокнот на старых Windows не спутал кодировку
        for (size_t k : missing)
            t += all[k].name.family + " \xE2\x80\x94 " + all[k].name.style + "\t" + all[k].path + "\r\n";
        makeDirs(L"C:\\Temp");
        if (!writeFile(wstring(LIST_FILE), t.data(), t.size())) { pr.write("error", "write"); return 1; }
        if (!pr.listfile) {
            string rows;
            for (size_t k : missing) rows += tsvLine(all[k]);
            if (!writeFile(miss, rows.data(), rows.size())) { pr.write("error", "write"); return 1; }
        }
    }
    return pr.write("done") ? 0 : 1;
}

// ---------- отправка ----------
static const wchar_t* UPLOAD_URL = L"https://ff.mrwoodman.by/api/upload";
static const ULONGLONG ZIP_MAX = 90ULL << 20;       // сервер берёт до 100 МБ
static const ULONGLONG ZIP_RAW_MAX = 390ULL << 20;  // и до 400 МБ после распаковки
static const size_t ZIP_FILES = 2000;

// путь из строки списка (после последней табуляции); пусто - пустая строка
static wstring linePath(const string& line) {
    size_t tab = line.rfind('\t');
    wstring p = toWide(tab == string::npos ? line : line.substr(tab + 1));
    size_t a = p.find_first_not_of(L" \r\n\"");
    if (a == wstring::npos) return wstring();
    return p.substr(a, p.find_last_not_of(L" \r\n\"") - a + 1);
}

static wstring lowerW(wstring s) {
    if (!s.empty()) CharLowerBuffW(&s[0], (DWORD)s.size());
    return s;
}

static bool readList(const wstring& listFile, vector<wstring>& files, size_t& skipped) {
    string text;
    if (!readFile(listFile, text, 64ULL << 20)) return false;
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) text.erase(0, 3);
    std::set<wstring> seen;
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == string::npos) end = text.size();
        wstring p = linePath(text.substr(at, end - at));
        at = end + 1;
        if (p.empty()) continue;
        if (!isFontFile(p)) { skipped++; continue; }
        if (seen.insert(lowerW(p)).second) files.push_back(p);
    }
    return true;
}

// убрать из списка строки ушедших шрифтов, чтобы повторная отправка слала только остаток
static void removeSent(const wstring& listFile, const vector<wstring>& done) {
    string text, left;
    if (!readFile(listFile, text, 64ULL << 20)) return;
    std::set<wstring> gone;
    for (const wstring& p : done) gone.insert(lowerW(p));
    size_t at = 0;
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) { left = text.substr(0, 3); at = 3; }
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        end = end == string::npos ? text.size() : end + 1;
        string line = text.substr(at, end - at);
        at = end;
        wstring p = linePath(line);
        if (p.empty() || !gone.count(lowerW(p))) left += line;
    }
    wstring tmp = listFile + L".tmp";
    if (!writeFile(tmp, left.data(), left.size())) return;
    for (int i = 0; i < 80; i++) {
        if (MoveFileExW(tmp.c_str(), listFile.c_str(), MOVEFILE_REPLACE_EXISTING)) return;
        Sleep(25);
    }
}

// имя внутри архива: имя файла, при повторе - с номером
static string zipName(const wstring& path, std::set<wstring>& used) {
    wstring name = path.substr(path.find_last_of(L"\\\\/|") + 1);
    size_t dot = name.find_last_of(L'.');
    wstring stem = name.substr(0, dot), ext = dot == wstring::npos ? L"" : name.substr(dot);
    for (int n = 2;; n++) {
        wstring low = name;
        CharLowerBuffW(&low[0], (DWORD)low.size());
        if (used.insert(low).second) return toUtf8(name);
        name = stem + L"_" + std::to_wstring(n) + ext;
    }
}

struct Item { string name, key; };          // что легло в архив: имя в нём и contentKey

// один архив на сервер; false - ошибка уже записана в status.json
static bool upload(Progress& pr, const string& zip, const wstring& listFile, const vector<wstring>& inZip,
                   const vector<Item>& items, const Rejected& rej, std::set<string>& mine) {
    pr.zipbytes = zip.size();
    string resp;
    for (int tryNo = 0;; tryNo++) {
        DWORD status = 0;
        int retry = 0;
        pr.bytes = 0;
        pr.write("send");
        if (!httpSend(UPLOAD_URL, L"application/zip", zip, status, resp, retry,
                      [&pr](size_t n) { pr.bytes = n; pr.tick("send"); })) { pr.write("error", "net"); return false; }
        if (status >= 200 && status < 300) break;
        if ((status == 503 || status == 429) && tryNo < 30) {
            pause(pr, "send", status == 503 ? 60 : (retry > 0 && retry <= 600 ? retry : 20));
            continue;
        }
        char e[16];
        sprintf_s(e, "http%lu", status);
        pr.write("error", e);
        return false;
    }
    // сразу пишем, что ждёт разбора: переживёт и обрыв отправки, и перезапуск
    string id;
    if (!rej.file.empty() && shareJsonVal(resp, "upload_id", id) && goodId(id)) {
        string lines;
        for (const Item& it : items) lines += id + "\t" + field(it.name) + "\t" + it.key + "\r\n";
        if (writeFile(rej.pendingFile, lines.data(), lines.size(), true)) mine.insert(id);
    }
    removeSent(listFile, inZip);
    pr.sent++;
    pr.files += inZip.size();
    pr.write("pack");
    return true;
}

static int send(const wstring& listFile, const wstring& rejFile, const wstring& out) {
    makeDirs(out);
    Progress pr;
    pr.file = out + L"\\status.json";
    if (!pr.write("pack")) return 1;
    vector<wstring> files;
    if (!readList(listFile, files, pr.skipped)) { pr.write("error", "nolist"); return 1; }
    if (files.empty()) { pr.write("error", "nofiles"); return 1; }
    Rejected rej;
    rej.load(rejFile);
    if (!rej.file.empty()) checkPending(pr, rej, rej.pendingIds(), std::set<string>(), 0);
    pr.done = 0;
    pr.total = files.size();
    pr.write("pack");

    mz_zip_archive z;
    bool open = false;
    vector<wstring> inZip;                          // что лежит в текущем архиве
    vector<Item> items;
    vector<wstring> known;                          // отклонялись раньше: не шлём
    std::set<string> mine;                          // принятые в этот раз архивы
    ULONGLONG raw = 0;
    std::set<wstring> names;
    Zip from;                                       // zip пользователя, из которого берём сейчас

    auto flush = [&]() -> bool {                    // закрыть текущий архив и отправить
        void* mem = nullptr;
        size_t len = 0;
        bool ok = mz_zip_writer_finalize_heap_archive(&z, &mem, &len) != 0;
        string zip;
        if (ok) zip.assign((const char*)mem, len);
        if (mem) mz_free(mem);
        mz_zip_writer_end(&z);
        open = false;
        if (!ok) { pr.write("error", "zip"); return false; }
        // upload сам пишет "pack" после приёма; счётчик файлов на время отправки не трогаем
        return upload(pr, zip, listFile, inZip, items, rej, mine);
    };

    for (const wstring& f : files) {
        string data;
        if (!loadFont(from, f, data)) {
            pr.skipped++;
            pr.done++;
            pr.tick("pack");
            continue;
        }
        string key = contentKey(data);
        if (rej.has(key)) {
            known.push_back(f);
            pr.known++;
            pr.done++;
            pr.tick("pack");
            continue;
        }
        // с запасом: считаем, что новый файл не сожмётся
        if (open && (inZip.size() >= ZIP_FILES || z.m_archive_size + data.size() > ZIP_MAX || raw + data.size() > ZIP_RAW_MAX))
            if (!flush()) return 1;
        if (!open) {
            memset(&z, 0, sizeof z);
            if (!mz_zip_writer_init_heap(&z, 0, 1 << 20)) { pr.write("error", "zip"); return 1; }
            open = true;
            inZip.clear();
            items.clear();
            raw = 0;
            names.clear();
        }
        string name = zipName(f, names);
        if (!mz_zip_writer_add_mem(&z, name.c_str(), data.data(), data.size(), MZ_DEFAULT_LEVEL)) { pr.write("error", "zip"); return 1; }
        inZip.push_back(f);
        items.push_back({ name, key });
        raw += data.size();
        pr.done++;
        pr.tick("pack");
    }
    if (open && !flush()) return 1;
    if (!known.empty()) removeSent(listFile, known);
    if (!pr.sent && !pr.known) { pr.write("error", "nofiles"); return 1; }
    if (!mine.empty()) {
        // ждём разбора своих архивов; что не успеет - останется в myfonts_pending.tsv до следующего запуска
        checkPending(pr, rej, vector<string>(mine.begin(), mine.end()), mine, CHECK_MS);
        for (const string& id : rej.pendingIds()) if (mine.count(id)) pr.pending++;
    }
    return pr.write("done") ? 0 : 1;
}

static int run(int argc, wchar_t** argv) {
    wstring sub_cmd = argc > 2 ? argv[2] : L"", dir, out, list, rejected;
    bool installed = false, sub = false, cmp = false;
    for (int i = 3; i < argc; i++) {
        wstring a = argv[i];
        if (a == L"--installed") installed = true;
        else if (a == L"--compare") cmp = true;
        else if (a == L"--sub") sub = true;
        else if (a == L"--dir" && i + 1 < argc) dir = argv[++i];
        else if (a == L"--list" && i + 1 < argc) list = argv[++i];
        else if (a == L"--out" && i + 1 < argc) out = argv[++i];
        else if (a == L"--rejected" && i + 1 < argc) rejected = argv[++i];
    }
    if (sub_cmd == L"send" && !out.empty() && !list.empty()) return send(list, rejected, out);
    if (sub_cmd != L"scan" || out.empty() || (!installed && dir.empty() && list.empty())) {
        fprintf(stderr, "wood_server.exe fonts scan [--installed] [--dir <dir>] [--sub] [--list <file>] [--compare] [--rejected <file>] --out <dir>\n"
                        "wood_server.exe fonts send --list <file> [--rejected <file>] --out <dir>\n");
        return 2;
    }
    return scan(installed, dir, sub, cmp, list, rejected, out);
}

} // namespace fonts
