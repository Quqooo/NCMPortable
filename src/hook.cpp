#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <psapi.h>
#include <wchar.h>
#include <string>
#include <vector>
#include <unordered_set>
#include <algorithm>
#include <cwctype>

namespace {

HMODULE g_selfModule = nullptr;
std::wstring g_rootDir;
std::wstring g_localDir;
std::wstring g_roamingDir;
std::wstring g_ncmExe;
std::wstring g_launcherExe;
std::wstring g_hookDllPath;
std::wstring g_bncmDllPath;
bool g_debugLog = false;
bool g_allowConsole = false;
bool g_allowUpdate = false;
CRITICAL_SECTION g_cs;
std::unordered_set<HMODULE> g_patchedModules;
std::unordered_set<HMODULE> g_patchedConsoleModules;

void LogLine(const std::wstring& msg) {
    if (!g_debugLog || g_rootDir.empty()) return;
    EnterCriticalSection(&g_cs);
    std::wstring logPath = g_rootDir + L"\\Data\\hook.log";
    HANDLE h = CreateFileW(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        std::wstring line = L"[PID " + std::to_wstring(GetCurrentProcessId()) + L"] " + msg + L"\r\n";
        int len = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(), nullptr, 0, nullptr, nullptr);
        if (len > 0) {
            std::string utf8(len, '\0');
            WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(), &utf8[0], len, nullptr, nullptr);
            DWORD written = 0;
            WriteFile(h, utf8.data(), (DWORD)utf8.size(), &written, nullptr);
        }
        CloseHandle(h);
    }
    LeaveCriticalSection(&g_cs);
}

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return (wchar_t)towlower(c); });
    return s;
}

bool ContainsI(const std::wstring& hay, const wchar_t* needle) {
    return ToLower(hay).find(needle) != std::wstring::npos;
}

std::wstring NormalizeSlashes(std::wstring s) {
    std::replace(s.begin(), s.end(), L'/', L'\\');
    std::wstring out;
    out.reserve(s.size());
    bool prevSlash = false;
    for (size_t i = 0; i < s.size(); ++i) {
        wchar_t c = s[i];
        if (c == L'\\') {
            if (!prevSlash || i == 1) out.push_back(c);
            prevSlash = true;
        } else {
            out.push_back(c);
            prevSlash = false;
        }
    }
    return out;
}

std::wstring StripQuotes(std::wstring s) {
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"') {
        s = s.substr(1, s.size() - 2);
    }
    return s;
}

bool IsPortableNcmExePath(LPCWSTR path) {
    if (!path || !path[0] || g_ncmExe.empty()) return false;
    std::wstring norm = ToLower(NormalizeSlashes(StripQuotes(path)));
    return norm == ToLower(g_ncmExe);
}

bool IsPortableLauncherPath(LPCWSTR path) {
    if (!path || !path[0] || g_launcherExe.empty()) return false;
    std::wstring norm = ToLower(NormalizeSlashes(StripQuotes(path)));
    return norm == ToLower(g_launcherExe);
}

std::wstring ExtractFirstToken(LPCWSTR cmdLine) {
    if (!cmdLine) return L"";
    const wchar_t* p = cmdLine;
    while (*p && iswspace(*p)) ++p;
    if (!*p) return L"";
    if (*p == L'"') {
        ++p;
        const wchar_t* start = p;
        while (*p && *p != L'"') ++p;
        return std::wstring(start, p - start);
    }
    const wchar_t* start = p;
    while (*p && !iswspace(*p)) ++p;
    return std::wstring(start, p - start);
}

bool ContainsPortableNcmExe(LPCWSTR text) {
    if (!text || !text[0] || g_ncmExe.empty()) return false;
    std::wstring norm = ToLower(NormalizeSlashes(text));
    return norm.find(ToLower(g_ncmExe)) != std::wstring::npos;
}

std::wstring ReplacePathNormalized(const std::wstring& input, const std::wstring& fromPath, const std::wstring& toPath) {
    if (input.empty() || fromPath.empty() || toPath.empty()) return input;
    std::wstring needleLower = ToLower(NormalizeSlashes(fromPath));
    // Build normalized lowercase string while mapping each char index back to input
    std::wstring normLower;
    std::vector<size_t> origStart;
    std::vector<size_t> origEnd;
    normLower.reserve(input.size());
    origStart.reserve(input.size());
    origEnd.reserve(input.size());
    for (size_t i = 0; i < input.size(); ) {
        wchar_t c = input[i];
        if (c == L'/' || c == L'\\') {
            size_t j = i + 1;
            while (j < input.size() && (input[j] == L'/' || input[j] == L'\\')) ++j;
            normLower.push_back(L'\\');
            origStart.push_back(i);
            origEnd.push_back(j);
            i = j;
        } else {
            normLower.push_back((wchar_t)towlower(c));
            origStart.push_back(i);
            origEnd.push_back(i + 1);
            ++i;
        }
    }
    std::wstring out;
    size_t normPos = 0;
    size_t rawPos = 0;
    while (true) {
        size_t found = normLower.find(needleLower, normPos);
        if (found == std::wstring::npos) {
            out.append(input, rawPos, std::wstring::npos);
            break;
        }
        size_t matchRawStart = origStart[found];
        size_t matchRawEnd = origEnd[found + needleLower.size() - 1];
        out.append(input, rawPos, matchRawStart - rawPos);
        out.append(toPath);
        normPos = found + needleLower.size();
        rawPos = matchRawEnd;
    }
    return out;
}

std::wstring ReplacePortableNcmExe(const std::wstring& input) {
    return ReplacePathNormalized(input, g_ncmExe, g_launcherExe);
}

std::wstring RestorePortableNcmExe(const std::wstring& input) {
    return ReplacePathNormalized(input, g_launcherExe, g_ncmExe);
}

bool EndsWithI(const std::wstring& s, const wchar_t* suffix) {
    std::wstring low = ToLower(s);
    while (!low.empty() && (low.back() == L'\\' || low.back() == L'/')) low.pop_back();
    std::wstring suf = ToLower(suffix);
    return low.size() >= suf.size() && low.compare(low.size() - suf.size(), suf.size(), suf) == 0;
}

bool IsRunSubKeyPath(LPCWSTR subKey) {
    if (!subKey || !subKey[0]) return false;
    std::wstring norm = NormalizeSlashes(subKey);
    return EndsWithI(norm, L"microsoft\\windows\\currentversion\\run");
}

bool IsRunRegistryKey(HKEY hKey) {
    if (!hKey) return false;
    using FnNtQueryKey = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static FnNtQueryKey pNtQueryKey = []() -> FnNtQueryKey {
        HMODULE hNt = GetModuleHandleW(L"ntdll.dll");
        return hNt ? reinterpret_cast<FnNtQueryKey>(GetProcAddress(hNt, "NtQueryKey")) : nullptr;
    }();
    if (!pNtQueryKey) return false;

    BYTE buf[1024] = {0};
    ULONG retLen = 0;
    // KeyNameInformation = 3
    if (pNtQueryKey(hKey, 3, buf, sizeof(buf), &retLen) != 0) return false;
    ULONG nameBytes = *reinterpret_cast<ULONG*>(buf);
    if (nameBytes == 0 || nameBytes + sizeof(ULONG) > sizeof(buf)) return false;
    std::wstring keyPath(reinterpret_cast<const wchar_t*>(buf + sizeof(ULONG)), nameBytes / sizeof(wchar_t));
    return EndsWithI(keyPath, L"\\software\\microsoft\\windows\\currentversion\\run") ||
           EndsWithI(keyPath, L"\\software\\wow6432node\\microsoft\\windows\\currentversion\\run");
}

bool IsNcmAutoStartValueName(LPCWSTR valueName) {
    if (!valueName || !valueName[0]) return false;
    std::wstring low = ToLower(valueName);
    if (low == L"ncmportable" || low.find(L"_ncmportable") != std::wstring::npos) return false;
    return low.find(L"cloudmusic") != std::wstring::npos ||
           low.find(L"orpheus") != std::wstring::npos ||
           low.find(L"netease") != std::wstring::npos;
}

std::wstring MapAutoStartValueName(LPCWSTR valueName) {
    if (ToLower(valueName) == L"cloudmusic") return L"NCMPortable";
    return std::wstring(valueName) + L"_NCMPortable";
}

bool ContainsAsciiI(const char* hay, const char* needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char* p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

bool IsBlockedUpdateUrlA(const char* url) {
    if (!url || !url[0]) return false;
    return ContainsAsciiI(url, "/pc/upgrade/") ||
           ContainsAsciiI(url, "/pc/package/download") ||
           ContainsAsciiI(url, "/client/upgrade/") ||
           ContainsAsciiI(url, "cloudmusic_setup");
}

bool IsBlockedUpdateUrlW(LPCWSTR url) {
    if (!url || !url[0]) return false;
    std::wstring low = ToLower(url);
    return low.find(L"/pc/upgrade/") != std::wstring::npos ||
           low.find(L"/pc/package/download") != std::wstring::npos ||
           low.find(L"/client/upgrade/") != std::wstring::npos ||
           low.find(L"cloudmusic_setup") != std::wstring::npos;
}

bool IsBlockedUpdaterProcess(LPCWSTR appName, LPCWSTR cmdLine) {
    std::wstring target;
    if (appName && appName[0]) {
        target = StripQuotes(appName);
    } else if (cmdLine && cmdLine[0]) {
        target = ExtractFirstToken(cmdLine);
    }
    if (target.empty()) return false;
    std::wstring norm = ToLower(NormalizeSlashes(target));
    // 放行自身便携启动器、管理器及当前版本的 cloudmusic.exe / reporter / util
    if (IsPortableLauncherPath(norm.c_str()) || IsPortableNcmExePath(norm.c_str())) return false;
    if (!g_rootDir.empty()) {
        std::wstring mgrLower = ToLower(NormalizeSlashes(g_rootDir + L"\\NCMPortableManager.exe"));
        if (norm == mgrLower) return false;
    }

    size_t slash = norm.find_last_of(L'\\');
    std::wstring fileName = (slash == std::wstring::npos) ? norm : norm.substr(slash + 1);
    if (fileName.size() < 4 || fileName.substr(fileName.size() - 4) != L".exe") return false;

    // 1. 匹配官方安装包/更新器命名
    if (fileName.find(L"neteasecloudmusic") != std::wstring::npos ||
        fileName.find(L"cloudmusic_setup") != std::wstring::npos ||
        (fileName.find(L"cloudmusic") != std::wstring::npos &&
         (fileName.find(L"setup") != std::wstring::npos ||
          fileName.find(L"update") != std::wstring::npos ||
          fileName.find(L"upgrade") != std::wstring::npos ||
          fileName.find(L"install") != std::wstring::npos))) {
        return true;
    }
    // 2. 位于便携 Data 目录 Temp / Update 缓存中的可执行安装程序
    if (!g_localDir.empty()) {
        std::wstring localLower = ToLower(NormalizeSlashes(g_localDir));
        if (norm.rfind(localLower, 0) == 0 &&
            (norm.find(L"\\temp\\") != std::wstring::npos || norm.find(L"\\update\\") != std::wstring::npos)) {
            return true;
        }
    }
    return false;
}

bool ShouldIsolateSyncName(LPCWSTR name) {
    if (!name || !name[0]) return false;
    std::wstring s(name);
    if (ContainsI(s, L"_ncmportable")) return false;
    return ContainsI(s, L"orpheus") || ContainsI(s, L"cloudmusic") ||
           ContainsI(s, L"netease") || ContainsI(s, L"betterncm");
}

std::wstring MakeIsolatedName(LPCWSTR name) {
    return std::wstring(name) + L"_NCMPortable";
}

bool IsPortableProcess(DWORD pid) {
    if (pid == GetCurrentProcessId()) return true;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t buf[MAX_PATH * 2] = {0};
    DWORD size = MAX_PATH * 2;
    bool ok = QueryFullProcessImageNameW(h, 0, buf, &size) != 0;
    CloseHandle(h);
    if (!ok) return false;
    std::wstring procPath = ToLower(buf);
    std::wstring rootLower = ToLower(g_rootDir);
    return !rootLower.empty() && procPath.rfind(rootLower, 0) == 0;
}

// ── Original function pointers ─────────────────────────────────────────────
using FnCreateMutexW = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, LPCWSTR);
using FnCreateMutexExW = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
using FnOpenMutexW = HANDLE(WINAPI*)(DWORD, BOOL, LPCWSTR);
using FnCreateEventW = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCWSTR);
using FnOpenEventW = HANDLE(WINAPI*)(DWORD, BOOL, LPCWSTR);
using FnFindWindowW = HWND(WINAPI*)(LPCWSTR, LPCWSTR);
using FnFindWindowExW = HWND(WINAPI*)(HWND, HWND, LPCWSTR, LPCWSTR);
using FnSHGetKnownFolderPath = HRESULT(WINAPI*)(REFKNOWNFOLDERID, DWORD, HANDLE, PWSTR*);
using FnSHGetFolderPathW = HRESULT(WINAPI*)(HWND, int, HANDLE, DWORD, LPWSTR);
using FnCreateProcessW = BOOL(WINAPI*)(LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES,
                                       BOOL, DWORD, LPVOID, LPCWSTR, LPSTARTUPINFOW, LPPROCESS_INFORMATION);
using FnShellExecuteW = HINSTANCE(WINAPI*)(HWND, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, INT);
using FnShellExecuteExW = BOOL(WINAPI*)(SHELLEXECUTEINFOW*);
using FnLoadLibraryW = HMODULE(WINAPI*)(LPCWSTR);
using FnLoadLibraryExW = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
using FnLoadLibraryA = HMODULE(WINAPI*)(LPCSTR);
using FnLoadLibraryExA = HMODULE(WINAPI*)(LPCSTR, HANDLE, DWORD);
using FnWriteFile = BOOL(WINAPI*)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
using FnWriteConsoleA = BOOL(WINAPI*)(HANDLE, const VOID*, DWORD, LPDWORD, LPVOID);
using FnWriteConsoleW = BOOL(WINAPI*)(HANDLE, const VOID*, DWORD, LPDWORD, LPVOID);
using FnRegSetValueExW = LSTATUS(WINAPI*)(HKEY, LPCWSTR, DWORD, DWORD, const BYTE*, DWORD);
using FnRegQueryValueExW = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
using FnRegGetValueW = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPCWSTR, DWORD, LPDWORD, PVOID, LPDWORD);
using FnRegDeleteValueW = LSTATUS(WINAPI*)(HKEY, LPCWSTR);
using FnCurlEasySetopt = int(*)(void*, int, void*);
using FnCronetUrlRequestInitWithParams = int(*)(void*, void*, const char*, void*, void*, void*);
using FnWinHttpOpenRequest = void*(WINAPI*)(void*, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR*, DWORD);

FnCreateMutexW RealCreateMutexW = CreateMutexW;
FnCreateMutexExW RealCreateMutexExW = CreateMutexExW;
FnOpenMutexW RealOpenMutexW = OpenMutexW;
FnCreateEventW RealCreateEventW = CreateEventW;
FnOpenEventW RealOpenEventW = OpenEventW;
FnFindWindowW RealFindWindowW = FindWindowW;
FnFindWindowExW RealFindWindowExW = FindWindowExW;
FnSHGetKnownFolderPath RealSHGetKnownFolderPath = SHGetKnownFolderPath;
FnSHGetFolderPathW RealSHGetFolderPathW = SHGetFolderPathW;
FnCreateProcessW RealCreateProcessW = CreateProcessW;
FnShellExecuteW RealShellExecuteW = ShellExecuteW;
FnShellExecuteExW RealShellExecuteExW = ShellExecuteExW;
FnLoadLibraryW RealLoadLibraryW = LoadLibraryW;
FnLoadLibraryExW RealLoadLibraryExW = LoadLibraryExW;
FnLoadLibraryA RealLoadLibraryA = LoadLibraryA;
FnLoadLibraryExA RealLoadLibraryExA = LoadLibraryExA;
FnWriteFile RealWriteFile = WriteFile;
FnWriteConsoleA RealWriteConsoleA = WriteConsoleA;
FnWriteConsoleW RealWriteConsoleW = WriteConsoleW;
FnRegSetValueExW RealRegSetValueExW = RegSetValueExW;
FnRegQueryValueExW RealRegQueryValueExW = RegQueryValueExW;
FnRegGetValueW RealRegGetValueW = RegGetValueW;
FnRegDeleteValueW RealRegDeleteValueW = RegDeleteValueW;
FnCurlEasySetopt RealCurlEasySetopt = nullptr;
FnCronetUrlRequestInitWithParams RealCronetUrlRequestInitWithParams = nullptr;
FnWinHttpOpenRequest RealWinHttpOpenRequest = nullptr;

void PatchModuleIAT(HMODULE hMod);
void PatchAllTargetModules();

// ── Hooked implementations ─────────────────────────────────────────────────
HANDLE WINAPI HookCreateMutexW(LPSECURITY_ATTRIBUTES sa, BOOL initOwner, LPCWSTR name) {
    if (ShouldIsolateSyncName(name)) {
        auto iso = MakeIsolatedName(name);
        LogLine(L"CreateMutexW isolated: " + std::wstring(name) + L" -> " + iso);
        return RealCreateMutexW(sa, initOwner, iso.c_str());
    }
    return RealCreateMutexW(sa, initOwner, name);
}

HANDLE WINAPI HookCreateMutexExW(LPSECURITY_ATTRIBUTES sa, LPCWSTR name, DWORD flags, DWORD access) {
    if (ShouldIsolateSyncName(name)) {
        auto iso = MakeIsolatedName(name);
        LogLine(L"CreateMutexExW isolated: " + std::wstring(name) + L" -> " + iso);
        return RealCreateMutexExW(sa, iso.c_str(), flags, access);
    }
    return RealCreateMutexExW(sa, name, flags, access);
}

HANDLE WINAPI HookOpenMutexW(DWORD access, BOOL inherit, LPCWSTR name) {
    if (ShouldIsolateSyncName(name)) {
        auto iso = MakeIsolatedName(name);
        return RealOpenMutexW(access, inherit, iso.c_str());
    }
    return RealOpenMutexW(access, inherit, name);
}

HANDLE WINAPI HookCreateEventW(LPSECURITY_ATTRIBUTES sa, BOOL manualReset, BOOL initState, LPCWSTR name) {
    if (ShouldIsolateSyncName(name)) {
        auto iso = MakeIsolatedName(name);
        LogLine(L"CreateEventW isolated: " + std::wstring(name) + L" -> " + iso);
        return RealCreateEventW(sa, manualReset, initState, iso.c_str());
    }
    return RealCreateEventW(sa, manualReset, initState, name);
}

HANDLE WINAPI HookOpenEventW(DWORD access, BOOL inherit, LPCWSTR name) {
    if (ShouldIsolateSyncName(name)) {
        auto iso = MakeIsolatedName(name);
        return RealOpenEventW(access, inherit, iso.c_str());
    }
    return RealOpenEventW(access, inherit, name);
}

bool IsNcmWindowQuery(LPCWSTR cls, LPCWSTR title) {
    if (cls && !IS_INTRESOURCE(cls)) {
        if (ContainsI(cls, L"orpheus") || ContainsI(cls, L"cloudmusic")) return true;
    }
    if (title && !IS_INTRESOURCE(title)) {
        if (ContainsI(title, L"网易云音乐") || ContainsI(title, L"cloudmusic")) return true;
    }
    return false;
}

HWND WINAPI HookFindWindowW(LPCWSTR cls, LPCWSTR title) {
    HWND hwnd = RealFindWindowW(cls, title);
    if (hwnd && IsNcmWindowQuery(cls, title)) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (!IsPortableProcess(pid)) {
            LogLine(L"FindWindowW blocked external NCM window pid=" + std::to_wstring(pid));
            // 继续枚举查找属于当前便携目录的同类窗口
            HWND cur = nullptr;
            while ((cur = RealFindWindowExW(nullptr, cur, cls, title)) != nullptr) {
                DWORD cpid = 0;
                GetWindowThreadProcessId(cur, &cpid);
                if (IsPortableProcess(cpid)) return cur;
            }
            return nullptr;
        }
    }
    return hwnd;
}

HWND WINAPI HookFindWindowExW(HWND parent, HWND childAfter, LPCWSTR cls, LPCWSTR title) {
    HWND hwnd = RealFindWindowExW(parent, childAfter, cls, title);
    if (!parent && hwnd && IsNcmWindowQuery(cls, title)) {
        while (hwnd) {
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (IsPortableProcess(pid)) return hwnd;
            LogLine(L"FindWindowExW skipped external NCM window pid=" + std::to_wstring(pid));
            hwnd = RealFindWindowExW(parent, hwnd, cls, title);
        }
    }
    return hwnd;
}

HRESULT WINAPI HookSHGetKnownFolderPath(REFKNOWNFOLDERID rfid, DWORD flags, HANDLE token, PWSTR* ppszPath) {
    if (ppszPath) {
        std::wstring target;
        if (IsEqualGUID(rfid, FOLDERID_LocalAppData) && !g_localDir.empty()) {
            target = g_localDir;
        } else if (IsEqualGUID(rfid, FOLDERID_RoamingAppData) && !g_roamingDir.empty()) {
            target = g_roamingDir;
        }
        if (!target.empty()) {
            size_t bytes = (target.size() + 1) * sizeof(wchar_t);
            PWSTR mem = (PWSTR)CoTaskMemAlloc(bytes);
            if (!mem) return E_OUTOFMEMORY;
            memcpy(mem, target.c_str(), bytes);
            *ppszPath = mem;
            return S_OK;
        }
    }
    return RealSHGetKnownFolderPath(rfid, flags, token, ppszPath);
}

HRESULT WINAPI HookSHGetFolderPathW(HWND hwnd, int csidl, HANDLE token, DWORD flags, LPWSTR pszPath) {
    if (pszPath) {
        int base = csidl & ~CSIDL_FLAG_MASK;
        std::wstring target;
        if (base == CSIDL_LOCAL_APPDATA && !g_localDir.empty()) {
            target = g_localDir;
        } else if (base == CSIDL_APPDATA && !g_roamingDir.empty()) {
            target = g_roamingDir;
        }
        if (!target.empty() && target.size() < MAX_PATH) {
            wcscpy_s(pszPath, MAX_PATH, target.c_str());
            return S_OK;
        }
    }
    return RealSHGetFolderPathW(hwnd, csidl, token, flags, pszPath);
}

bool InjectDllIntoProcess(HANDLE hProcess, const std::wstring& dllPath) {
    if (dllPath.empty()) return false;
    size_t bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    LPVOID remoteMem = VirtualAllocEx(hProcess, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteMem) return false;
    if (!WriteProcessMemory(hProcess, remoteMem, dllPath.c_str(), bytes, nullptr)) {
        VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);
        return false;
    }
    HMODULE hK32 = GetModuleHandleW(L"kernel32.dll");
    auto pLoadLibraryW = (LPTHREAD_START_ROUTINE)GetProcAddress(hK32, "LoadLibraryW");
    HANDLE hThread = CreateRemoteThread(hProcess, nullptr, 0, pLoadLibraryW, remoteMem, 0, nullptr);
    if (!hThread) {
        VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);
        return false;
    }
    DWORD code = 0;
    const bool done = WaitForSingleObject(hThread, 8000) == WAIT_OBJECT_0;
    const bool loaded = done && GetExitCodeThread(hThread, &code) && code != 0;
    CloseHandle(hThread);
    if (done) VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);
    return loaded;
}

BOOL WINAPI HookCreateProcessW(LPCWSTR appName, LPWSTR cmdLine, LPSECURITY_ATTRIBUTES procAttr,
                               LPSECURITY_ATTRIBUTES threadAttr, BOOL inherit, DWORD flags,
                               LPVOID env, LPCWSTR curDir, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi) {
    if (g_debugLog) {
        LogLine(L"CreateProcessW app=" + std::wstring(appName ? appName : L"<null>") +
                L" cmd=" + std::wstring(cmdLine ? cmdLine : L"<null>"));
    }
    if (!g_allowUpdate && IsBlockedUpdaterProcess(appName, cmdLine)) {
        LogLine(L"CreateProcessW blocked updater: " + std::wstring(appName ? appName : (cmdLine ? cmdLine : L"")));
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    bool hasType = cmdLine && ContainsI(cmdLine, L"--type=");
    if (!hasType && !g_rootDir.empty() && !g_launcherExe.empty()) {
        std::wstring firstTok = ExtractFirstToken(cmdLine);
        if (IsPortableNcmExePath(appName) || IsPortableNcmExePath(firstTok.c_str())) {
            std::wstring newCmd = cmdLine ? ReplacePortableNcmExe(cmdLine) : (L"\"" + g_launcherExe + L"\"");
            LogLine(L"CreateProcessW redirected main cloudmusic.exe -> NCMPortable.exe: " + newCmd);
            return RealCreateProcessW(
                g_launcherExe.c_str(),
                &newCmd[0],
                procAttr,
                threadAttr,
                inherit,
                flags,
                env,
                g_rootDir.c_str(),
                si,
                pi
            );
        }
        if (cmdLine && ContainsPortableNcmExe(cmdLine)) {
            std::wstring newCmd = ReplacePortableNcmExe(cmdLine);
            LogLine(L"CreateProcessW rewrote cmdLine cloudmusic.exe -> NCMPortable.exe: " + newCmd);
            return RealCreateProcessW(
                appName,
                &newCmd[0],
                procAttr,
                threadAttr,
                inherit,
                flags,
                env,
                curDir,
                si,
                pi
            );
        }
    }

    bool callerSuspended = (flags & CREATE_SUSPENDED) != 0;
    // 只向同目录便携树内的子进程注入 Hook（如 cloudmusic 渲染/GPU 进程），跳过启动器自身
    std::wstring checkStr;
    if (appName) checkStr += appName;
    if (cmdLine) { checkStr += L" "; checkStr += cmdLine; }
    bool isLauncher = IsPortableLauncherPath(appName) || IsPortableLauncherPath(ExtractFirstToken(cmdLine).c_str());
    bool isChildPortable = !isLauncher && !g_rootDir.empty() && ContainsI(checkStr, ToLower(g_rootDir).c_str());

    DWORD newFlags = isChildPortable ? (flags | CREATE_SUSPENDED) : flags;
    BOOL ok = RealCreateProcessW(appName, cmdLine, procAttr, threadAttr, inherit, newFlags, env, curDir, si, pi);
    if (ok && isChildPortable && pi && pi->hProcess) {
        // 仅注入同架构 (x64) 子进程：先注入便携隔离 Hook，再按需主动注入 BetterNCMII.dll
        BOOL isWow64 = FALSE;
        if (!IsWow64Process(pi->hProcess, &isWow64) || !isWow64) {
            if (!InjectDllIntoProcess(pi->hProcess, g_hookDllPath)) {
                TerminateProcess(pi->hProcess, ERROR_DLL_INIT_FAILED);
                CloseHandle(pi->hThread);
                CloseHandle(pi->hProcess);
                *pi = {};
                SetLastError(ERROR_DLL_INIT_FAILED);
                return FALSE;
            }
            if (!g_bncmDllPath.empty() && !ContainsI(checkStr, L"cloudmusic_reporter")) {
                InjectDllIntoProcess(pi->hProcess, g_bncmDllPath);
            }
        }
        if (!callerSuspended && pi->hThread) {
            ResumeThread(pi->hThread);
        }
    }
    return ok;
}

HINSTANCE WINAPI HookShellExecuteW(HWND hwnd, LPCWSTR lpOperation, LPCWSTR lpFile,
                                   LPCWSTR lpParameters, LPCWSTR lpDirectory, INT nShowCmd) {
    if (!g_allowUpdate && IsBlockedUpdaterProcess(lpFile, lpParameters)) {
        LogLine(L"ShellExecuteW blocked updater: " + std::wstring(lpFile ? lpFile : L""));
        SetLastError(ERROR_ACCESS_DENIED);
        return reinterpret_cast<HINSTANCE>(SE_ERR_ACCESSDENIED);
    }
    bool hasType = lpParameters && ContainsI(lpParameters, L"--type=");
    if (!hasType && !g_rootDir.empty() && !g_launcherExe.empty()) {
        if (IsPortableNcmExePath(lpFile)) {
            LogLine(L"ShellExecuteW redirected cloudmusic.exe -> NCMPortable.exe");
            return RealShellExecuteW(hwnd, lpOperation, g_launcherExe.c_str(), lpParameters, g_rootDir.c_str(), nShowCmd);
        }
        if (lpParameters && ContainsPortableNcmExe(lpParameters)) {
            std::wstring newParams = ReplacePortableNcmExe(lpParameters);
            LogLine(L"ShellExecuteW rewrote params cloudmusic.exe -> NCMPortable.exe: " + newParams);
            return RealShellExecuteW(hwnd, lpOperation, lpFile, newParams.c_str(), lpDirectory, nShowCmd);
        }
    }
    return RealShellExecuteW(hwnd, lpOperation, lpFile, lpParameters, lpDirectory, nShowCmd);
}

BOOL WINAPI HookShellExecuteExW(SHELLEXECUTEINFOW* pExecInfo) {
    if (g_debugLog && pExecInfo) {
        LogLine(L"ShellExecuteExW file=" + std::wstring(pExecInfo->lpFile ? pExecInfo->lpFile : L"<null>") +
                L" params=" + std::wstring(pExecInfo->lpParameters ? pExecInfo->lpParameters : L"<null>"));
    }
    if (!g_allowUpdate && pExecInfo && IsBlockedUpdaterProcess(pExecInfo->lpFile, pExecInfo->lpParameters)) {
        LogLine(L"ShellExecuteExW blocked updater: " + std::wstring(pExecInfo->lpFile ? pExecInfo->lpFile : L""));
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    if (pExecInfo && !g_rootDir.empty() && !g_launcherExe.empty()) {
        bool hasType = pExecInfo->lpParameters && ContainsI(pExecInfo->lpParameters, L"--type=");
        if (!hasType && IsPortableNcmExePath(pExecInfo->lpFile)) {
            SHELLEXECUTEINFOW copy = *pExecInfo;
            copy.lpFile = g_launcherExe.c_str();
            copy.lpDirectory = g_rootDir.c_str();
            LogLine(L"ShellExecuteExW redirected cloudmusic.exe -> NCMPortable.exe");
            BOOL ok = RealShellExecuteExW(&copy);
            pExecInfo->hInstApp = copy.hInstApp;
            pExecInfo->hProcess = copy.hProcess;
            return ok;
        }
        if (!hasType && pExecInfo->lpParameters && ContainsPortableNcmExe(pExecInfo->lpParameters)) {
            SHELLEXECUTEINFOW copy = *pExecInfo;
            std::wstring newParams = ReplacePortableNcmExe(pExecInfo->lpParameters);
            copy.lpParameters = newParams.c_str();
            LogLine(L"ShellExecuteExW rewrote params cloudmusic.exe -> NCMPortable.exe: " + newParams);
            BOOL ok = RealShellExecuteExW(&copy);
            pExecInfo->hInstApp = copy.hInstApp;
            pExecInfo->hProcess = copy.hProcess;
            return ok;
        }
    }
    return RealShellExecuteExW(pExecInfo);
}

bool ShouldPatchModule(HMODULE hMod, LPCWSTR hintName) {
    if (!hMod || hMod == g_selfModule) return false;
    if (hintName && (ContainsI(hintName, L"cloudmusic") || ContainsI(hintName, L"libcef") ||
                     ContainsI(hintName, L"msimg32") || ContainsI(hintName, L"betterncm"))) {
        return true;
    }
    if (!g_rootDir.empty()) {
        wchar_t modPath[MAX_PATH * 2] = {0};
        if (GetModuleFileNameW(hMod, modPath, MAX_PATH * 2)) {
            if (ToLower(modPath).rfind(ToLower(g_rootDir), 0) == 0) {
                return true;
            }
        }
    }
    return false;
}

HMODULE WINAPI HookLoadLibraryW(LPCWSTR libFileName) {
    HMODULE h = RealLoadLibraryW(libFileName);
    if (h) {
        if (ShouldPatchModule(h, libFileName)) {
            PatchAllTargetModules();
        }
    }
    return h;
}

HMODULE WINAPI HookLoadLibraryExW(LPCWSTR libFileName, HANDLE hFile, DWORD flags) {
    HMODULE h = RealLoadLibraryExW(libFileName, hFile, flags);
    if (h && !(flags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)) &&
        ShouldPatchModule(h, libFileName)) {
        PatchAllTargetModules();
    }
    return h;
}

HMODULE WINAPI HookLoadLibraryA(LPCSTR libFileName) {
    HMODULE h = RealLoadLibraryA(libFileName);
    if (h && ShouldPatchModule(h, nullptr)) {
        PatchAllTargetModules();
    }
    return h;
}

HMODULE WINAPI HookLoadLibraryExA(LPCSTR libFileName, HANDLE hFile, DWORD flags) {
    HMODULE h = RealLoadLibraryExA(libFileName, hFile, flags);
    if (h && !(flags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)) &&
        ShouldPatchModule(h, nullptr)) {
        PatchAllTargetModules();
    }
    return h;
}

// 过滤控制台输出中的 ASCII BEL (0x07) 响铃字节：
// 保留 BetterNCM 控制台窗口（「打开控制台」正常可用），同时防止 AegisSDK 等静态/动态 CRT 模块
// 将含 0x07 的原始二进制密文写入 CONOUT$ 触发 conhost.exe 系统警告音。
BOOL WINAPI HookWriteFile(HANDLE hFile, LPCVOID lpBuffer, DWORD nNumberOfBytesToWrite,
                          LPDWORD lpNumberOfBytesWritten, LPOVERLAPPED lpOverlapped) {
    if (!g_allowConsole && lpBuffer && nNumberOfBytesToWrite > 0 && !lpOverlapped &&
        hFile != nullptr && hFile != INVALID_HANDLE_VALUE) {
        DWORD mode = 0;
        if (GetConsoleMode(hFile, &mode)) {
            const BYTE* p = static_cast<const BYTE*>(lpBuffer);
            if (memchr(p, 0x07, nNumberOfBytesToWrite) != nullptr) {
                std::vector<BYTE> clean(p, p + nNumberOfBytesToWrite);
                for (BYTE& b : clean) {
                    if (b == 0x07) b = ' ';
                }
                return RealWriteFile(hFile, clean.data(), nNumberOfBytesToWrite,
                                     lpNumberOfBytesWritten, lpOverlapped);
            }
        }
    }
    return RealWriteFile(hFile, lpBuffer, nNumberOfBytesToWrite, lpNumberOfBytesWritten, lpOverlapped);
}

BOOL WINAPI HookWriteConsoleA(HANDLE hConsoleOutput, const VOID* lpBuffer, DWORD nNumberOfCharsToWrite,
                              LPDWORD lpNumberOfCharsWritten, LPVOID lpReserved) {
    if (!g_allowConsole && lpBuffer && nNumberOfCharsToWrite > 0) {
        const char* p = static_cast<const char*>(lpBuffer);
        if (memchr(p, '\x07', nNumberOfCharsToWrite) != nullptr) {
            std::vector<char> clean(p, p + nNumberOfCharsToWrite);
            for (char& c : clean) {
                if (c == '\x07') c = ' ';
            }
            return RealWriteConsoleA(hConsoleOutput, clean.data(), nNumberOfCharsToWrite,
                                     lpNumberOfCharsWritten, lpReserved);
        }
    }
    return RealWriteConsoleA(hConsoleOutput, lpBuffer, nNumberOfCharsToWrite,
                             lpNumberOfCharsWritten, lpReserved);
}

BOOL WINAPI HookWriteConsoleW(HANDLE hConsoleOutput, const VOID* lpBuffer, DWORD nNumberOfCharsToWrite,
                              LPDWORD lpNumberOfCharsWritten, LPVOID lpReserved) {
    if (!g_allowConsole && lpBuffer && nNumberOfCharsToWrite > 0) {
        const wchar_t* p = static_cast<const wchar_t*>(lpBuffer);
        bool hasBel = false;
        for (DWORD i = 0; i < nNumberOfCharsToWrite; ++i) {
            if (p[i] == L'\x07') {
                hasBel = true;
                break;
            }
        }
        if (hasBel) {
            std::vector<wchar_t> clean(p, p + nNumberOfCharsToWrite);
            for (wchar_t& c : clean) {
                if (c == L'\x07') c = L' ';
            }
            return RealWriteConsoleW(hConsoleOutput, clean.data(), nNumberOfCharsToWrite,
                                     lpNumberOfCharsWritten, lpReserved);
        }
    }
    return RealWriteConsoleW(hConsoleOutput, lpBuffer, nNumberOfCharsToWrite,
                             lpNumberOfCharsWritten, lpReserved);
}

// ── 开机自启注册表拦截（隔离键名并指向 NCMPortable.exe）──────────────────
LSTATUS WINAPI HookRegSetValueExW(HKEY hKey, LPCWSTR lpValueName, DWORD Reserved, DWORD dwType,
                                  const BYTE* lpData, DWORD cbData) {
    if (!g_ncmExe.empty() && !g_launcherExe.empty() &&
        IsNcmAutoStartValueName(lpValueName) && IsRunRegistryKey(hKey)) {
        std::wstring mapped = MapAutoStartValueName(lpValueName);
        if ((dwType == REG_SZ || dwType == REG_EXPAND_SZ) && lpData && cbData >= sizeof(wchar_t)) {
            size_t chars = cbData / sizeof(wchar_t);
            std::wstring val(reinterpret_cast<const wchar_t*>(lpData), chars);
            while (!val.empty() && val.back() == L'\0') val.pop_back();
            std::wstring rewritten = ReplacePortableNcmExe(val);
            LogLine(L"RegSetValueExW autostart: " + std::wstring(lpValueName) + L" -> " + mapped + L" = " + rewritten);
            DWORD newBytes = static_cast<DWORD>((rewritten.size() + 1) * sizeof(wchar_t));
            return RealRegSetValueExW(hKey, mapped.c_str(), Reserved, dwType,
                                      reinterpret_cast<const BYTE*>(rewritten.c_str()), newBytes);
        }
        return RealRegSetValueExW(hKey, mapped.c_str(), Reserved, dwType, lpData, cbData);
    }
    return RealRegSetValueExW(hKey, lpValueName, Reserved, dwType, lpData, cbData);
}

LSTATUS WINAPI HookRegQueryValueExW(HKEY hKey, LPCWSTR lpValueName, LPDWORD lpReserved, LPDWORD lpType,
                                    LPBYTE lpData, LPDWORD lpcbData) {
    if (!g_ncmExe.empty() && !g_launcherExe.empty() &&
        IsNcmAutoStartValueName(lpValueName) && IsRunRegistryKey(hKey)) {
        std::wstring mapped = MapAutoStartValueName(lpValueName);
        DWORD actualType = 0;
        DWORD actualSize = 0;
        LSTATUS st = RealRegQueryValueExW(hKey, mapped.c_str(), lpReserved, &actualType, nullptr, &actualSize);
        if (st != ERROR_SUCCESS) return st;
        if (actualType == REG_SZ || actualType == REG_EXPAND_SZ) {
            std::vector<BYTE> raw(actualSize + sizeof(wchar_t), 0);
            DWORD readSize = static_cast<DWORD>(raw.size());
            st = RealRegQueryValueExW(hKey, mapped.c_str(), lpReserved, &actualType, raw.data(), &readSize);
            if (st != ERROR_SUCCESS) return st;
            std::wstring val(reinterpret_cast<const wchar_t*>(raw.data()), readSize / sizeof(wchar_t));
            while (!val.empty() && val.back() == L'\0') val.pop_back();
            std::wstring restored = RestorePortableNcmExe(val);
            DWORD needBytes = static_cast<DWORD>((restored.size() + 1) * sizeof(wchar_t));
            if (lpType) *lpType = actualType;
            if (!lpData) {
                if (lpcbData) *lpcbData = needBytes;
                return ERROR_SUCCESS;
            }
            if (!lpcbData) return ERROR_INVALID_PARAMETER;
            if (*lpcbData < needBytes) {
                *lpcbData = needBytes;
                return ERROR_MORE_DATA;
            }
            memcpy(lpData, restored.c_str(), needBytes);
            *lpcbData = needBytes;
            return ERROR_SUCCESS;
        }
        return RealRegQueryValueExW(hKey, mapped.c_str(), lpReserved, lpType, lpData, lpcbData);
    }
    return RealRegQueryValueExW(hKey, lpValueName, lpReserved, lpType, lpData, lpcbData);
}

LSTATUS WINAPI HookRegGetValueW(HKEY hKey, LPCWSTR lpSubKey, LPCWSTR lpValue, DWORD dwFlags,
                                LPDWORD pdwType, PVOID pvData, LPDWORD pcbData) {
    if (!g_ncmExe.empty() && !g_launcherExe.empty() && IsNcmAutoStartValueName(lpValue)) {
        bool isRun = (lpSubKey && lpSubKey[0]) ? IsRunSubKeyPath(lpSubKey) : IsRunRegistryKey(hKey);
        if (isRun) {
            std::wstring mapped = MapAutoStartValueName(lpValue);
            DWORD actualType = 0;
            DWORD actualSize = 0;
            LSTATUS st = RealRegGetValueW(hKey, lpSubKey, mapped.c_str(), dwFlags, &actualType, nullptr, &actualSize);
            if (st != ERROR_SUCCESS) return st;
            if (actualType == REG_SZ || actualType == REG_EXPAND_SZ) {
                std::vector<BYTE> raw(actualSize + sizeof(wchar_t), 0);
                DWORD readSize = static_cast<DWORD>(raw.size());
                st = RealRegGetValueW(hKey, lpSubKey, mapped.c_str(), dwFlags, &actualType, raw.data(), &readSize);
                if (st != ERROR_SUCCESS) return st;
                std::wstring val(reinterpret_cast<const wchar_t*>(raw.data()), readSize / sizeof(wchar_t));
                while (!val.empty() && val.back() == L'\0') val.pop_back();
                std::wstring restored = RestorePortableNcmExe(val);
                DWORD needBytes = static_cast<DWORD>((restored.size() + 1) * sizeof(wchar_t));
                if (pdwType) *pdwType = actualType;
                if (!pvData) {
                    if (pcbData) *pcbData = needBytes;
                    return ERROR_SUCCESS;
                }
                if (!pcbData) return ERROR_INVALID_PARAMETER;
                if (*pcbData < needBytes) {
                    *pcbData = needBytes;
                    return ERROR_MORE_DATA;
                }
                memcpy(pvData, restored.c_str(), needBytes);
                *pcbData = needBytes;
                return ERROR_SUCCESS;
            }
            return RealRegGetValueW(hKey, lpSubKey, mapped.c_str(), dwFlags, pdwType, pvData, pcbData);
        }
    }
    return RealRegGetValueW(hKey, lpSubKey, lpValue, dwFlags, pdwType, pvData, pcbData);
}

LSTATUS WINAPI HookRegDeleteValueW(HKEY hKey, LPCWSTR lpValueName) {
    if (!g_ncmExe.empty() && !g_launcherExe.empty() &&
        IsNcmAutoStartValueName(lpValueName) && IsRunRegistryKey(hKey)) {
        std::wstring mapped = MapAutoStartValueName(lpValueName);
        LogLine(L"RegDeleteValueW autostart: " + std::wstring(lpValueName) + L" -> " + mapped);
        return RealRegDeleteValueW(hKey, mapped.c_str());
    }
    return RealRegDeleteValueW(hKey, lpValueName);
}

// ── 更新检查网络拦截（阻止自动更新检查与安装包下载）────────────────────
constexpr const char* kBlockedUpdateUrl = "http://127.0.0.1:1/ncmportable-update-blocked";

int HookCurlEasySetopt(void* curl, int option, void* param) {
    if (!g_allowUpdate && option == 10002 /* CURLOPT_URL */ && param) {
        const char* url = static_cast<const char*>(param);
        if (IsBlockedUpdateUrlA(url)) {
            LogLine(L"curl_easy_setopt blocked update URL");
            return RealCurlEasySetopt ? RealCurlEasySetopt(curl, option, (void*)kBlockedUpdateUrl) : 0;
        }
    }
    return RealCurlEasySetopt ? RealCurlEasySetopt(curl, option, param) : 0;
}

int HookCronetUrlRequestInitWithParams(void* self, void* engine, const char* url,
                                       void* params, void* callback, void* executor) {
    if (!g_allowUpdate && url && IsBlockedUpdateUrlA(url)) {
        LogLine(L"Cronet_UrlRequest_InitWithParams blocked update URL");
        return RealCronetUrlRequestInitWithParams
                   ? RealCronetUrlRequestInitWithParams(self, engine, kBlockedUpdateUrl, params, callback, executor)
                   : 0;
    }
    return RealCronetUrlRequestInitWithParams
               ? RealCronetUrlRequestInitWithParams(self, engine, url, params, callback, executor)
               : 0;
}

void* WINAPI HookWinHttpOpenRequest(void* hConnect, LPCWSTR pwszVerb, LPCWSTR pwszObjectName,
                                    LPCWSTR pwszVersion, LPCWSTR pwszReferrer,
                                    LPCWSTR* ppwszAcceptTypes, DWORD dwFlags) {
    if (!g_allowUpdate && pwszObjectName && IsBlockedUpdateUrlW(pwszObjectName)) {
        LogLine(L"WinHttpOpenRequest blocked update path: " + std::wstring(pwszObjectName));
        SetLastError(12029 /* ERROR_WINHTTP_CANNOT_CONNECT */);
        return nullptr;
    }
    return RealWinHttpOpenRequest
               ? RealWinHttpOpenRequest(hConnect, pwszVerb, pwszObjectName, pwszVersion,
                                        pwszReferrer, ppwszAcceptTypes, dwFlags)
               : nullptr;
}

// ── IAT Patcher ────────────────────────────────────────────────────────────
struct HookEntry {
    const char* funcName;
    void* replacement;
    void** origOut;
};

const HookEntry kHooks[] = {
    {"CreateMutexW", (void*)&HookCreateMutexW, nullptr},
    {"CreateMutexExW", (void*)&HookCreateMutexExW, nullptr},
    {"OpenMutexW", (void*)&HookOpenMutexW, nullptr},
    {"CreateEventW", (void*)&HookCreateEventW, nullptr},
    {"OpenEventW", (void*)&HookOpenEventW, nullptr},
    {"FindWindowW", (void*)&HookFindWindowW, nullptr},
    {"FindWindowExW", (void*)&HookFindWindowExW, nullptr},
    {"SHGetKnownFolderPath", (void*)&HookSHGetKnownFolderPath, nullptr},
    {"SHGetFolderPathW", (void*)&HookSHGetFolderPathW, nullptr},
    {"CreateProcessW", (void*)&HookCreateProcessW, nullptr},
    {"ShellExecuteW", (void*)&HookShellExecuteW, nullptr},
    {"ShellExecuteExW", (void*)&HookShellExecuteExW, nullptr},
    {"LoadLibraryW", (void*)&HookLoadLibraryW, nullptr},
    {"LoadLibraryExW", (void*)&HookLoadLibraryExW, nullptr},
    {"LoadLibraryA", (void*)&HookLoadLibraryA, nullptr},
    {"LoadLibraryExA", (void*)&HookLoadLibraryExA, nullptr},
    {"WriteFile", (void*)&HookWriteFile, nullptr},
    {"WriteConsoleA", (void*)&HookWriteConsoleA, nullptr},
    {"WriteConsoleW", (void*)&HookWriteConsoleW, nullptr},
    {"RegSetValueExW", (void*)&HookRegSetValueExW, nullptr},
    {"RegQueryValueExW", (void*)&HookRegQueryValueExW, nullptr},
    {"RegGetValueW", (void*)&HookRegGetValueW, nullptr},
    {"RegDeleteValueW", (void*)&HookRegDeleteValueW, nullptr},
    {"curl_easy_setopt", (void*)&HookCurlEasySetopt, reinterpret_cast<void**>(&RealCurlEasySetopt)},
    {"Cronet_UrlRequest_InitWithParams", (void*)&HookCronetUrlRequestInitWithParams, reinterpret_cast<void**>(&RealCronetUrlRequestInitWithParams)},
    {"WinHttpOpenRequest", (void*)&HookWinHttpOpenRequest, reinterpret_cast<void**>(&RealWinHttpOpenRequest)},
};

const HookEntry kConsoleHooks[] = {
    {"WriteFile", (void*)&HookWriteFile, nullptr},
    {"WriteConsoleA", (void*)&HookWriteConsoleA, nullptr},
    {"WriteConsoleW", (void*)&HookWriteConsoleW, nullptr},
};

void PatchModuleIATWithTable(HMODULE hMod, const HookEntry* table, size_t count,
                             std::unordered_set<HMODULE>& patchedSet) {
    if (!hMod || hMod == g_selfModule) return;
    EnterCriticalSection(&g_cs);
    if (patchedSet.find(hMod) != patchedSet.end()) {
        LeaveCriticalSection(&g_cs);
        return;
    }
    patchedSet.insert(hMod);
    LeaveCriticalSection(&g_cs);
    if (g_debugLog) {
        wchar_t modPath[MAX_PATH * 2] = {0};
        GetModuleFileNameW(hMod, modPath, MAX_PATH * 2);
        LogLine(L"PatchModuleIAT: " + std::wstring(modPath));
    }
    auto base = reinterpret_cast<BYTE*>(hMod);
    auto dos = reinterpret_cast<PIMAGE_DOS_HEADER>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    auto nt = reinterpret_cast<PIMAGE_NT_HEADERS>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return;

    auto desc = reinterpret_cast<PIMAGE_IMPORT_DESCRIPTOR>(base + dir.VirtualAddress);
    for (; desc->Name; ++desc) {
        if (!desc->OriginalFirstThunk || !desc->FirstThunk) continue;
        auto origThunk = reinterpret_cast<PIMAGE_THUNK_DATA>(base + desc->OriginalFirstThunk);
        auto thunk = reinterpret_cast<PIMAGE_THUNK_DATA>(base + desc->FirstThunk);
        for (; origThunk->u1.AddressOfData; ++origThunk, ++thunk) {
            if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal)) continue;
            auto importByName = reinterpret_cast<PIMAGE_IMPORT_BY_NAME>(base + origThunk->u1.AddressOfData);
            const char* name = reinterpret_cast<const char*>(importByName->Name);
            for (size_t i = 0; i < count; ++i) {
                if (strcmp(name, table[i].funcName) == 0) {
                    DWORD oldProt = 0;
                    if (VirtualProtect(&thunk->u1.Function, sizeof(void*), PAGE_READWRITE, &oldProt)) {
                        void* curFn = reinterpret_cast<void*>(thunk->u1.Function);
                        if (table[i].origOut && *table[i].origOut == nullptr && curFn != table[i].replacement) {
                            *table[i].origOut = curFn;
                        }
                        thunk->u1.Function = reinterpret_cast<ULONG_PTR>(table[i].replacement);
                        VirtualProtect(&thunk->u1.Function, sizeof(void*), oldProt, &oldProt);
                    }
                    break;
                }
            }
        }
    }
}

void PatchModuleIAT(HMODULE hMod) {
    PatchModuleIATWithTable(hMod, kHooks, sizeof(kHooks) / sizeof(kHooks[0]), g_patchedModules);
}

void PatchAllTargetModules() {
    PatchModuleIAT(GetModuleHandleW(nullptr));
    const wchar_t* targets[] = {L"cloudmusic.dll", L"libcef.dll", L"msimg32.dll", L"BetterNCMII.dll", L"AegisSDK.dll"};
    for (const auto* name : targets) {
        if (HMODULE h = GetModuleHandleW(name)) {
            PatchModuleIAT(h);
        }
    }
    // 对系统 CRT 模块仅挂控制台写入过滤，兜底动态 UCRT / MSVCRT 的 stdout/stderr 输出
    if (!g_allowConsole) {
        const wchar_t* crtTargets[] = {L"ucrtbase.dll", L"msvcrt.dll"};
        for (const auto* name : crtTargets) {
            if (HMODULE h = GetModuleHandleW(name)) {
                PatchModuleIATWithTable(h, kConsoleHooks,
                                        sizeof(kConsoleHooks) / sizeof(kConsoleHooks[0]),
                                        g_patchedConsoleModules);
            }
        }
    }
    // 同时遍历当前已加载的所有便携目录内模块（防止 BetterNCM 或其他原生插件遗漏）
    DWORD needed = 0;
    HMODULE mods[512];
    if (EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) {
        DWORD count = (std::min)(needed / (DWORD)sizeof(HMODULE), (DWORD)512);
        for (DWORD i = 0; i < count; ++i) {
            if (ShouldPatchModule(mods[i], nullptr)) {
                PatchModuleIAT(mods[i]);
            }
        }
    }
}

DWORD WINAPI LatePatchWorker(LPVOID) {
    // 兜底极少数绕过 LoadLibrary* 延迟加载的模块
    const DWORD delaysMs[] = {500, 2000, 5000};
    for (DWORD ms : delaysMs) {
        Sleep(ms);
        PatchAllTargetModules();
    }
    return 0;
}

std::wstring GetEnvW(const wchar_t* name) {
    DWORD len = GetEnvironmentVariableW(name, nullptr, 0);
    if (!len) return L"";
    std::wstring val(len - 1, L'\0');
    GetEnvironmentVariableW(name, &val[0], len);
    return val;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_selfModule = hModule;
        DisableThreadLibraryCalls(hModule);
        InitializeCriticalSection(&g_cs);

        wchar_t dllBuf[MAX_PATH * 2] = {0};
        if (GetModuleFileNameW(hModule, dllBuf, MAX_PATH * 2)) {
            g_hookDllPath = dllBuf;
        }
        g_rootDir = GetEnvW(L"NCM_PORTABLE_ROOT");
        g_localDir = GetEnvW(L"NCM_PORTABLE_LOCAL");
        g_roamingDir = GetEnvW(L"NCM_PORTABLE_ROAMING");
        if (!g_rootDir.empty()) {
            g_ncmExe = GetEnvW(L"NCM_PORTABLE_EXE");
            g_launcherExe = g_rootDir + L"\\NCMPortable.exe";
            g_bncmDllPath = GetEnvW(L"NCM_PORTABLE_BNCM_DLL");
        }
        g_debugLog = GetEnvW(L"NCM_PORTABLE_DEBUG") == L"1";
        g_allowConsole = GetEnvW(L"NCM_PORTABLE_CONSOLE") == L"1";
        g_allowUpdate = GetEnvW(L"NCM_PORTABLE_ALLOW_UPDATE") == L"1";

        PatchAllTargetModules();
        HANDLE hTh = CreateThread(nullptr, 0, LatePatchWorker, nullptr, 0, nullptr);
        if (hTh) CloseHandle(hTh);
        LogLine(L"NCMPortableHook attached. root=" + g_rootDir);
    } else if (reason == DLL_PROCESS_DETACH) {
        DeleteCriticalSection(&g_cs);
    }
    return TRUE;
}
