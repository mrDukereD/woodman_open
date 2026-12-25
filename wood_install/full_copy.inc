// ---------------- Полная копия (перенос на другой компьютер, переустановка Windows) ----------------
// Копия - обычная папка woodman_copy_<дата>, по составу как релиз, поэтому установщик запускается прямо из неё:
//   wood_install.exe, wpanel\ (установленный докер), settings\ (%APPDATA%\wpanel), docs\ (<Документы>\woodman),
//   templates\ (папка из val_template_path, если она не внутри <Документы>\woodman), manifest.txt (kind=full, прежние пути).
// manifest.txt пишется ПОСЛЕДНИМ: нет его - копия не дописана и к восстановлению не предлагается.
// Восстановление: wpanel и settings заменяются (текущее сначала уходит в копию before_restore), docs и templates дополняются:
// ничего не удаляется, файл новее копии остаётся. Прежние пути (Документы, профиль, Addons, шаблоны) в настройках меняются на новые.
// Подключается в main.cpp перед разделом Dialog.

struct FcStat {
    unsigned long long bytes = 0;
    int files = 0;
    std::vector<std::wstring> failed;
};

struct FullJob {
    std::wstring addons, label;
    std::wstring dir;                  // папка копии
    std::wstring parent;               // куда её класть (копирование)
    std::wstring templ;                // папка шаблонов; пусто - отдельно не копируется
    std::wstring templSetting;         // значение val_template_path
    std::wstring err;                  // текст ошибки (rc != 0)
    FcStat total;                      // скопированное; failed - только docs и templates, сбой докера и настроек = ошибка
    std::vector<std::wstring> missing; // восстановление: пути из настроек, которых на этом компьютере нет
};

typedef bool (*FcSkipFn)(const std::wstring& rel, const wchar_t* name, bool isDir);

static std::wstring FcFill(const wchar_t* key, const std::wstring& a0, const std::wstring& a1 = L"")
{
    std::wstring s = T(key);
    size_t p = s.find(L"{1}");
    if (p != std::wstring::npos) s.replace(p, 3, a1);
    p = s.find(L"{0}");
    if (p != std::wstring::npos) s.replace(p, 3, a0);
    return s;
}

// Один вид пути: обратные слэши без повторов, без слэша на конце ("C:\" остаётся как "C:")
static std::wstring FcNorm(const std::wstring& in)
{
    std::wstring r;
    for (wchar_t c : in) {
        if (c == L'/') c = L'\\';
        if (c == L'\\' && r.size() > 1 && r.back() == L'\\') continue;
        r.push_back(c);
    }
    while (!r.empty() && (r.back() == L'\\' || r.back() == L' ')) r.pop_back();
    return r;
}

// \\?\ : папка копии длиннее исходной, и файлы у предела MAX_PATH иначе не скопировались бы
static std::wstring FcLong(const std::wstring& p)
{
    if (p.compare(0, 4, L"\\\\?\\") == 0) return p;
    if (p.compare(0, 2, L"\\\\") == 0) return L"\\\\?\\UNC\\" + p.substr(2);
    return L"\\\\?\\" + p;
}

static bool FcExists(const std::wstring& p)
{
    return !p.empty() && GetFileAttributesW(FcLong(p).c_str()) != INVALID_FILE_ATTRIBUTES;
}

// p - это root или лежит внутри него
static bool FcInside(const std::wstring& p, const std::wstring& root)
{
    const std::wstring a = FcNorm(p) + L"\\", b = FcNorm(root) + L"\\";
    if (b.size() < 2 || a.size() < b.size()) return false;
    return CompareStringOrdinal(a.c_str(), (int)b.size(), b.c_str(), (int)b.size(), TRUE) == CSTR_EQUAL;
}

static bool FcMkdirs(const std::wstring& p)
{
    DWORD a = GetFileAttributesW(FcLong(p).c_str());
    if (a != INVALID_FILE_ATTRIBUTES) return (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    size_t cut = p.find_last_of(L'\\');
    if (cut == std::wstring::npos || cut < 3) {
        if (cut != 2) return false;            // "X:\папка": выше только корень диска
    }
    else if (!FcMkdirs(p.substr(0, cut))) return false;
    return CreateDirectoryW(FcLong(p).c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}

// Обход папки. dst пустой - только посчитать размер. keepNewer - не трогать файл, который новее копии (запас 2 с: точность FAT).
// Сбой одного файла обход не прерывает, путь попадает в failed.
static void FcTree(const std::wstring& src, const std::wstring& dst, const std::wstring& rel, FcSkipFn skip, bool keepNewer, FcStat& st)
{
    if (!dst.empty() && !FcMkdirs(dst)) { st.failed.push_back(src); LogLine(L"ERROR: full copy - cannot create " + dst); return; }
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(FcLong(src + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) { st.failed.push_back(src); LogLine(L"ERROR: full copy - cannot read " + src); return; }
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const std::wstring r = rel.empty() ? std::wstring(fd.cFileName) : rel + L"\\" + fd.cFileName;
        if (skip && skip(r, fd.cFileName, isDir)) continue;
        const std::wstring s = src + L"\\" + fd.cFileName;
        const std::wstring d = dst.empty() ? std::wstring() : dst + L"\\" + fd.cFileName;
        if (isDir) { FcTree(s, d, r, skip, keepNewer, st); continue; }
        const unsigned long long size = ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        if (!dst.empty()) {
            const std::wstring ld = FcLong(d);
            WIN32_FILE_ATTRIBUTE_DATA a{};
            if (GetFileAttributesExW(ld.c_str(), GetFileExInfoStandard, &a)) {
                if (keepNewer) {
                    ULARGE_INTEGER td, ts;
                    td.LowPart = a.ftLastWriteTime.dwLowDateTime; td.HighPart = a.ftLastWriteTime.dwHighDateTime;
                    ts.LowPart = fd.ftLastWriteTime.dwLowDateTime; ts.HighPart = fd.ftLastWriteTime.dwHighDateTime;
                    if (td.QuadPart > ts.QuadPart + 20000000ULL) continue;
                }
                if (a.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(ld.c_str(), a.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
            }
            if (!CopyFileW(FcLong(s).c_str(), ld.c_str(), FALSE)) {
                LogLine(L"ERROR: full copy - err " + std::to_wstring(GetLastError()) + L": " + s + L" -> " + d);
                st.failed.push_back(s);
                continue;
            }
        }
        st.files++;
        st.bytes += size;
    } while (FindNextFileW(h, &fd));
    const DWORD fe = GetLastError();
    FindClose(h);
    if (fe != ERROR_NO_MORE_FILES) { st.failed.push_back(src); LogLine(L"ERROR: full copy - listing failed (err " + std::to_wstring(fe) + L"): " + src); }
}

static bool FcSkipWpanel(const std::wstring&, const wchar_t* name, bool isDir)
{
    return isDir && _wcsicmp(name, L".git") == 0;
}
// update\ - скачанный архив обновления
static bool FcSkipSettings(const std::wstring& rel, const wchar_t*, bool isDir)
{
    return isDir && _wcsicmp(rel.c_str(), L"update") == 0;
}
// Журналы, сессии окон и привязанное к компьютеру: докер создаёт это сам при запуске окна
static bool FcSkipDocs(const std::wstring&, const wchar_t* name, bool isDir)
{
    if (isDir) return false;
    return PathMatchSpecW(name, L"*.log;*.log.old;*.session;license.dat;share_auth.txt;update.done") != FALSE;
}

static std::wstring FcFolder(int csidl)
{
    wchar_t p[MAX_PATH]{};
    if (FAILED(SHGetFolderPathW(nullptr, csidl, nullptr, SHGFP_TYPE_CURRENT, p))) return L"";
    return FcNorm(p);
}
static std::wstring FcDocs() { return FcFolder(CSIDL_PERSONAL); }

static bool FcReadBytes(const std::wstring& path, std::string& out)
{
    std::ifstream f(path.c_str(), std::ios::binary);
    if (!f) return false;
    out.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return !f.bad();
}

// Файлы dir\*.<ext>
static std::vector<std::wstring> FcFiles(const std::wstring& dir, const wchar_t* mask)
{
    std::vector<std::wstring> r;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\" + mask).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return r;
    do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) r.push_back(dir + L"\\" + fd.cFileName); } while (FindNextFileW(h, &fd));
    FindClose(h);
    return r;
}

// Значение ключа из settings.txt и settings\*.txt (при дубле побеждает второй - как в LoadCfg в VBA)
static std::wstring FcSetting(const std::wstring& st, const wchar_t* key)
{
    std::vector<std::wstring> files = FcFiles(st + L"\\settings", L"*.txt");
    files.insert(files.begin(), st + L"\\settings.txt");
    std::wstring v;
    for (const auto& f : files) {
        auto kv = ParseKv(ReadTextFileUtf8(f));
        auto it = kv.find(key);
        if (it != kv.end() && !it->second.empty()) v = it->second;
    }
    return v;
}

// ---- замена прежних путей на новые ----
typedef std::vector<std::pair<std::wstring, std::wstring>> FcMap;   // прежний -> новый, оба со слэшем на конце

static void FcMapAdd(FcMap& m, const std::wstring& from, const std::wstring& to)
{
    const std::wstring a = FcNorm(from), b = FcNorm(to);
    if (a.size() < 3 || b.empty()) return;
    m.push_back({a + L"\\", b + L"\\"});
}

static std::wstring FcMapPath(const FcMap& m, const std::wstring& path)
{
    const std::wstring p = FcNorm(path);
    const std::pair<std::wstring, std::wstring>* best = nullptr;
    for (const auto& e : m)
        if (FcInside(p, e.first) && (!best || e.first.size() > best->first.size())) best = &e;
    if (!best) return p;
    return FcNorm(best->second + (p.size() >= best->first.size() ? p.substr(best->first.size()) : L""));
}

// Правка байтами, а не через Unicode: файл в другой кодировке остаётся целым. Путь в настройках бывает записан тремя способами:
// C:\a\ , C:\\a\\ (JSON) и C:/a/. На каждом месте берётся самый длинный прежний путь, заменённое повторно не просматривается.
static void FcRemapFile(const std::wstring& path, const FcMap& m)
{
    std::string t;
    if (!FcReadBytes(path, t) || t.empty()) return;
    std::vector<std::pair<std::string, std::string>> pat;
    static const wchar_t* kSep[] = { L"\\", L"\\\\", L"/" };
    for (const auto& e : m)
        for (const wchar_t* sep : kSep) {
            std::wstring a, b;
            for (wchar_t c : e.first) { if (c == L'\\') a += sep; else a += c; }
            for (wchar_t c : e.second) { if (c == L'\\') b += sep; else b += c; }
            pat.push_back({WideToUtf8(a), WideToUtf8(b)});
        }
    std::stable_sort(pat.begin(), pat.end(), [](const auto& x, const auto& y) { return x.first.size() > y.first.size(); });

    std::string out;
    out.reserve(t.size());
    bool changed = false;
    for (size_t i = 0; i < t.size();) {
        const std::pair<std::string, std::string>* hit = nullptr;
        for (const auto& p : pat)
            if (t.size() - i >= p.first.size() && _strnicmp(t.data() + i, p.first.data(), p.first.size()) == 0) { hit = &p; break; }
        if (!hit) { out.push_back(t[i++]); continue; }
        if (t.compare(i, hit->first.size(), hit->second) != 0) changed = true;
        out += hit->second;
        i += hit->first.size();
    }
    if (!changed) return;
    std::ofstream f(path.c_str(), std::ios::binary | std::ios::trunc);
    f.write(out.data(), (std::streamsize)out.size());
    f.close();
    LogLine((f ? L"INFO: paths updated: " : L"ERROR: cannot write ") + path);
}

static std::wstring FcSizeStr(unsigned long long b)
{
    return std::to_wstring((b + 1048575ULL) / 1048576ULL) + L" MB";
}

static std::wstring FcList(const std::vector<std::wstring>& v, size_t limit)
{
    std::wstring s;
    for (size_t i = 0; i < v.size() && i < limit; i++) s += L"\n  " + v[i];
    if (v.size() > limit) s += L"\n  ... (" + std::to_wstring(v.size()) + L")";
    return s;
}

// ---- копирование (фоновый поток) ----
static int FullCopyCore(FullJob& j)
{
    const std::wstring wp = j.addons + L"\\wpanel", st = SettingsPath(), docs = FcDocs();
    const std::wstring wd = docs.empty() ? L"" : docs + L"\\woodman";
    const bool haveSt = FcExists(st), haveDocs = FcExists(wd), haveTp = FcExists(j.templ);

    FcStat need;
    FcTree(wp, L"", L"", FcSkipWpanel, false, need);
    if (haveSt) FcTree(st, L"", L"", FcSkipSettings, false, need);
    if (haveDocs) FcTree(wd, L"", L"", FcSkipDocs, false, need);
    if (haveTp) FcTree(j.templ, L"", L"", nullptr, false, need);
    ULARGE_INTEGER avail{};
    // запас: установщик, manifest и потери на кластерах
    const unsigned long long want = need.bytes + need.files * 4096ULL + 8ULL * 1048576ULL;
    if (GetDiskFreeSpaceExW((j.parent + L"\\").c_str(), &avail, nullptr, nullptr) && avail.QuadPart < want) {
        j.err = FcFill(L"FullNoSpace", FcSizeStr(want));
        return 10;
    }

    j.dir = j.parent + L"\\woodman_copy_" + MakeTimestampFolderName();
    LogLine(L"Full copy to: " + j.dir);
    FcStat hard;
    FcTree(wp, j.dir + L"\\wpanel", L"", FcSkipWpanel, false, hard);
    if (hard.failed.empty() && haveSt) FcTree(st, j.dir + L"\\settings", L"", FcSkipSettings, false, hard);
    if (hard.failed.empty()) {
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (!CopyFileW(exe, FcLong(j.dir + L"\\wood_install.exe").c_str(), FALSE)) hard.failed.push_back(exe);
    }
    if (hard.failed.empty()) {
        if (haveDocs) FcTree(wd, j.dir + L"\\docs", L"", FcSkipDocs, false, j.total);
        if (haveTp) FcTree(j.templ, j.dir + L"\\templates", L"", nullptr, false, j.total);
        SYSTEMTIME t{}; GetLocalTime(&t);
        wchar_t date[64]{};
        swprintf(date, _countof(date), L"%04d-%02d-%02d %02d:%02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        const std::wstring m = std::wstring(L"kind=full\ndate=") + date + L"\nold_version=" + ReadVersionFromFile(wp + L"\\js\\sys.js") +
            L"\naddons=" + j.addons + L"\nlabel=" + j.label + L"\ndocs=" + docs + L"\nappdata=" + FcNorm(GetAppData()) +
            L"\nprofile=" + FcFolder(CSIDL_PROFILE) + L"\ntemplates=" + j.templSetting + L"\n";
        if (!WriteTextFileUtf8(j.dir + L"\\manifest.txt", m)) hard.failed.push_back(j.dir + L"\\manifest.txt");
    }
    if (!hard.failed.empty()) {
        DeleteIfExists(j.dir);          // свою же недописанную папку
        j.err = FcFill(L"FullCopyFailed", FcList(hard.failed, 5));
        return 8;
    }
    j.total.bytes += hard.bytes;
    j.total.files += hard.files;
    LogLine(L"Full copy done, files: " + std::to_wstring(j.total.files) + L", failed: " + std::to_wstring(j.total.failed.size()));
    return 0;
}

// ---- восстановление (фоновый поток) ----
// Папка назначения заменяется целиком; не вышло - возвращаем прежнее из копии before_restore
static bool FcReplaceDir(const std::wstring& src, const std::wstring& dst, const std::wstring& pre, std::wstring& err)
{
    FcStat s;
    DeleteIfExists(dst);
    if (FcExists(dst)) s.failed.push_back(dst);
    else FcTree(src, dst, L"", nullptr, false, s);
    if (s.failed.empty()) return true;
    bool back = false;
    if (FcExists(pre)) {
        DeleteIfExists(dst);
        back = CopyDirRecursive(pre, dst);
        LogLine(std::wstring(L"Full restore rollback ") + (back ? L"ok: " : L"FAILED: ") + dst);
    }
    err = FcFill(L"FullRestoreFailed", FcList(s.failed, 5));
    if (!back && FcExists(pre)) err += L"\n" + pre;      // откат не вышел: показываем, где лежит прежнее
    return false;
}

static int FullRestoreCore(FullJob& j)
{
    auto kv = ParseKv(ReadTextFileUtf8(j.dir + L"\\manifest.txt"));
    const std::wstring wp = j.addons + L"\\wpanel", st = SettingsPath(), docs = FcDocs();
    const bool haveSt = FcExists(j.dir + L"\\settings") && !st.empty();
    LogLine(L"Full restore from: " + j.dir + L" to " + wp);

    std::wstring pre;
    if (MakeBackup(L"before_restore", j.addons, haveSt, j.label, L"", &pre) < 0) { j.err = T(L"RestoreNoCurrentCopy"); return 5; }
    if (!FcReplaceDir(j.dir + L"\\wpanel", wp, pre.empty() ? L"" : pre + L"\\wpanel", j.err)) return 8;
    if (haveSt && !FcReplaceDir(j.dir + L"\\settings", st, pre.empty() ? L"" : pre + L"\\settings", j.err)) return 8;

    FcMap m;
    FcMapAdd(m, kv[L"docs"], docs);
    FcMapAdd(m, kv[L"appdata"], GetAppData());
    FcMapAdd(m, kv[L"profile"], FcFolder(CSIDL_PROFILE));
    if (!kv[L"addons"].empty()) FcMapAdd(m, kv[L"addons"] + L"\\wpanel", wp);

    if (FcExists(j.dir + L"\\docs") && !docs.empty()) FcTree(j.dir + L"\\docs", docs + L"\\woodman", L"", nullptr, true, j.total);
    if (FcExists(j.dir + L"\\templates") && !docs.empty()) {
        // прежнее место (с учётом нового профиля); такого диска нет - Документы\wp_sampes, как у докера по умолчанию
        std::wstring to = FcMapPath(m, kv[L"templates"]);
        if (to.size() < 4 || !FcMkdirs(to)) to = docs + L"\\wp_sampes";
        FcTree(j.dir + L"\\templates", to, L"", nullptr, true, j.total);
        FcMapAdd(m, kv[L"templates"], to);
    }

    if (haveSt) {
        std::vector<std::wstring> files;
        for (const wchar_t* sub : { L"", L"\\settings", L"\\GBX", L"\\postproc" })
            for (const wchar_t* mask : { L"*.txt", L"*.json" })
                for (const auto& f : FcFiles(st + sub, mask)) files.push_back(f);
        for (const auto& f : files) FcRemapFile(f, m);

        for (const auto& e : ParseKv(ReadTextFileUtf8(st + L"\\settings.txt"))) {
            const std::wstring& v = e.second;
            if (v.size() < 4 || v.size() >= MAX_PATH || !iswalpha(v[0]) || v[1] != L':' || v[2] != L'\\' || FcInside(v, L"C:\\Temp")) continue;
            const std::wstring p = FcNorm(v);
            if (!FcExists(p) && std::find(j.missing.begin(), j.missing.end(), p) == j.missing.end()) j.missing.push_back(p);
        }
    }

    const int ver = FindCorelVerFor(j.addons);
    if (ver >= 17) DisableVBADelay(ver);
    SetBrowserEmulation();
    FixCssContentType();
    LogLine(L"Full restore done, failed: " + std::to_wstring(j.total.failed.size()));
    return 0;
}

// ---- окно ----
static int FcRunWithProgress(HWND hDlg, const wchar_t* busyKey, std::function<int()> work)
{
    InstallJob job;
    job.work = work;
    job.busy = T(busyKey);
    if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_PROGRESS), hDlg, ProgressDlgProc, (LPARAM)&job) == -1)
        return work();
    return job.rc;
}

// Corel и окна просмотра держат файлы и дописывают настройки: ждём, пока закроют
static bool FcWaitClosed(HWND hDlg)
{
    for (;;) {
        for (auto& f : g_found) StopViewerServer(f.addonsPath + L"\\wpanel");
        const std::wstring locked = FindLockedAnyCorel();
        if (locked.empty()) return true;
        if (MessageBoxW(hDlg, FcFill(L"FilesInUseRetry", locked).c_str(), T(L"Title").c_str(), MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY) return false;
    }
}

static bool FcSelected(HWND hDlg, FullJob& j)
{
    int sel = (int)SendDlgItemMessageW(hDlg, IDC_LIST_PATHS, LB_GETCURSEL, 0, 0);
    if (sel == LB_ERR || sel < 0 || sel >= (int)g_found.size()) { ShowMsg(hDlg, T(L"SelectCorel"), MB_ICONWARNING); return false; }
    j.addons = FcNorm(g_found[sel].addonsPath);
    j.label = g_found[sel].label;
    return true;
}

static void DoFullCopy(HWND hDlg)
{
    FullJob j;
    if (!FcSelected(hDlg, j)) return;
    const std::wstring wp = j.addons + L"\\wpanel", st = SettingsPath(), docs = FcDocs();
    if (!FcExists(wp)) { ShowMsg(hDlg, FcFill(L"FullNoWpanel", wp), MB_ICONWARNING); return; }

    // Шаблоны: папку выбирает пользователь. Внутри Документы\woodman она уедет вместе с docs; слишком широкую
    // (корень диска, все Документы, профиль) не копируем и говорим об этом.
    std::wstring note;
    j.templSetting = FcNorm(FcSetting(st, L"val_template_path"));
    if (!j.templSetting.empty() && FcExists(j.templSetting) && !(!docs.empty() && FcInside(j.templSetting, docs + L"\\woodman"))) {
        const bool wide = j.templSetting.size() < 4 || (!docs.empty() && FcInside(docs, j.templSetting)) || FcInside(st, j.templSetting) ||
                          FcInside(FcFolder(CSIDL_WINDOWS), j.templSetting);
        if (wide) note = L"\n\n" + FcFill(L"FullTemplWide", j.templSetting);
        else j.templ = j.templSetting;
    }

    j.parent = FcNorm(BrowseForFolder(hDlg, L"FullPickDst"));
    if (j.parent.empty()) return;
    // внутрь того, что копируем, нельзя (копия копировала бы себя); в папку установщика - тоже: она может быть папкой релиза
    const std::wstring exeDir = FcNorm(GetExeDir());
    if (FcInside(j.parent, wp) || FcInside(j.parent, st) || (!docs.empty() && FcInside(j.parent, docs + L"\\woodman")) ||
        (!j.templ.empty() && FcInside(j.parent, j.templ)) || (exeDir.size() > 2 && FcInside(j.parent, exeDir))) {
        ShowMsg(hDlg, T(L"FullBadDst"), MB_ICONWARNING);
        return;
    }
    const std::wstring win = FcFolder(CSIDL_WINDOWS);
    if (win.size() > 2 && FcInside(j.parent, win.substr(0, 2)) &&
        MessageBoxW(hDlg, T(L"FullSystemDrive").c_str(), T(L"FullCopy").c_str(), MB_YESNO | MB_ICONWARNING) != IDYES) return;
    if (!FcWaitClosed(hDlg)) return;

    if (FcRunWithProgress(hDlg, L"FullCopying", [&j] { return FullCopyCore(j); }) != 0) {
        ShowMsg(hDlg, T(L"Error") + L" " + j.err, MB_ICONERROR);
        return;
    }
    if (!FcExists(j.dir + L"\\settings")) note += L"\n\n" + T(L"SettingsNotFound") + L" " + st;
    if (!j.total.failed.empty()) note += L"\n\n" + FcFill(L"FullSomeFailed", FcList(j.total.failed, 8));
    ShowMsg(hDlg, FcFill(L"FullCopyDone", j.dir, FcSizeStr(j.total.bytes)) + note, note.empty() ? MB_ICONINFORMATION : MB_ICONWARNING);
}

static bool FcIsFullCopy(const std::wstring& dir)
{
    if (dir.empty() || !FcExists(dir + L"\\wpanel")) return false;
    return ParseKv(ReadTextFileUtf8(dir + L"\\manifest.txt"))[L"kind"] == L"full";
}

static void DoFullRestore(HWND hDlg)
{
    FullJob j;
    if (!FcSelected(hDlg, j)) return;
    j.dir = FcNorm(GetExeDir());               // установщик запущен из самой копии
    if (!FcIsFullCopy(j.dir)) {
        j.dir = FcNorm(BrowseForFolder(hDlg, L"FullPickSrc"));
        if (j.dir.empty()) return;
        if (!FcIsFullCopy(j.dir)) {            // указали папку, в которой лежат копии: берём самую новую
            std::wstring best;
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW((j.dir + L"\\woodman_copy_*").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do { if (std::wstring(fd.cFileName) > best && FcIsFullCopy(j.dir + L"\\" + fd.cFileName)) best = fd.cFileName; } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
            if (best.empty()) { ShowMsg(hDlg, FcFill(L"FullNotCopy", j.dir), MB_ICONWARNING); return; }
            j.dir += L"\\" + best;
        }
    }
    const std::wstring wp = j.addons + L"\\wpanel", st = SettingsPath();
    if (FcInside(j.dir, wp) || FcInside(j.dir, st)) { ShowMsg(hDlg, FcFill(L"FullNotCopy", j.dir), MB_ICONWARNING); return; }
    for (const std::wstring& p : { wp, st })
        if (IsDirLink(p)) { ShowMsg(hDlg, FcFill(L"FullLinked", p), MB_ICONWARNING); return; }

    if (MessageBoxW(hDlg, FcFill(L"FullRestoreConfirm", j.dir, j.addons).c_str(), T(L"FullRestore").c_str(), MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    if (!FcWaitClosed(hDlg)) return;

    const int rc = FcRunWithProgress(hDlg, L"FullRestoring", [&j] { return FullRestoreCore(j); });
    RefreshDetectedList(hDlg);
    if (rc != 0) { ShowMsg(hDlg, T(L"Error") + L" " + j.err, MB_ICONERROR); return; }
    std::wstring msg = T(L"FullRestoreDone");
    if (!j.missing.empty()) msg += L"\n\n" + FcFill(L"FullMissingPaths", FcList(j.missing, 8));
    if (!j.total.failed.empty()) msg += L"\n\n" + FcFill(L"FullSomeFailed", FcList(j.total.failed, 8));
    ShowMsg(hDlg, msg, j.total.failed.empty() ? MB_ICONINFORMATION : MB_ICONWARNING);
}

