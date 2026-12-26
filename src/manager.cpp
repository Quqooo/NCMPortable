#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <gdiplus.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <unordered_map>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "portable_config.h"

namespace {

constexpr int IDR_LAUNCHER_EXE = 101;
constexpr int IDR_HOOK_DLL = 102;
constexpr int IDR_7Z_EXE = 103;
constexpr int IDR_7Z_DLL = 104;
constexpr int IDR_7Z_LICENSE = 105;

constexpr UINT WM_APP_LOG = WM_APP + 1;
constexpr UINT WM_APP_PROGRESS = WM_APP + 2;
constexpr UINT WM_APP_TASK_DONE = WM_APP + 3;
constexpr UINT WM_APP_ONLINE_READY = WM_APP + 4;

enum ControlId : int {
    IDC_EDIT_DIR = 1001,
    IDC_BTN_BROWSE_DIR,
    IDC_BTN_OPEN_DIR,
    IDC_LIST_VERSIONS,
    IDC_BTN_ACTIVATE,
    IDC_BTN_LAUNCH_ACTIVE,
    IDC_BTN_LAUNCH_SELECTED,
    IDC_BTN_DELETE_VER,
    IDC_BTN_REPAIR_BNCM,
    IDC_COMBO_ONLINE,
    IDC_BTN_REFRESH_ONLINE,
    IDC_BTN_LOAD_ALL_HISTORY,
    IDC_EDIT_CUSTOM_URL,
    IDC_BTN_BROWSE_LOCAL,
    IDC_CHK_AUTO_BNCM,
    IDC_COMBO_MIRROR,
    IDC_BTN_INSTALL,
    IDC_BTN_CANCEL,
    IDC_PROGRESS,
    IDC_STATIC_STATUS,
    IDC_EDIT_LOG,
};

struct OnlineVersion {
    std::wstring version;
    std::wstring url;       // 空表示需从 winget-pkgs yaml 解析
    std::wstring note;
};

struct InstalledVersionInfo {
    std::wstring version;
    std::wstring dir;
    bool isActive = false;
    bool hasBetterNcm = false;
};

struct AppState {
    HWND hwnd = nullptr;
    HFONT font = nullptr;
    HFONT fontBold = nullptr;
    HFONT fontTitle = nullptr;
    HFONT fontSub = nullptr;
    HFONT fontSmall = nullptr;
    HBRUSH brushBg = nullptr;
    HBRUSH brushCard = nullptr;
    HBRUSH brushLog = nullptr;
    ULONG_PTR gdiplusToken = 0;
    float dpiScale = 1.0f;

    int progressPct = 0;
    std::wstring statusText = L"就绪";
    std::unordered_map<HWND, int> btnStyles;
    std::unordered_map<HWND, bool> btnHover;

    std::wstring targetDir;
    std::vector<InstalledVersionInfo> installed;
    std::vector<OnlineVersion> onlineVersions;

    std::atomic<bool> busy{false};
    std::atomic<bool> cancelRequested{false};
    std::thread worker;
    std::thread catalogThread;
    std::mutex onlineMu;
    std::vector<OnlineVersion> pendingOnline;
    std::wstring pendingOnlineMsg;
};

AppState g_app;

int S(int px) {
    return static_cast<int>(px * g_app.dpiScale + 0.5f);
}

std::wstring ToLowerW(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    return s;
}

std::wstring TrimW(std::wstring s) {
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    return s;
}

std::wstring TrimTrailingSlash(std::wstring s) {
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    return s;
}

std::wstring GetSelfExePath() {
    wchar_t buf[MAX_PATH * 2] = {0};
    GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
    return buf;
}

std::wstring GetDirName(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : path.substr(0, pos);
}

std::wstring ReadPeFileVersion(const std::wstring& exePath) {
    DWORD dummy = 0;
    DWORD sz = GetFileVersionInfoSizeW(exePath.c_str(), &dummy);
    if (sz == 0) return L"";
    std::vector<BYTE> buf(sz);
    if (!GetFileVersionInfoW(exePath.c_str(), 0, sz, buf.data())) return L"";

    // 优先读取 StringFileInfo 中的文本版本号（避免 205680 这类大构建号在 16 位 VS_FIXEDFILEINFO 中溢出截断）
    struct LangAndCodePage { WORD lang; WORD cp; };
    LangAndCodePage* trans = nullptr;
    UINT transLen = 0;
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation",
                       reinterpret_cast<LPVOID*>(&trans), &transLen) &&
        trans && transLen >= sizeof(LangAndCodePage)) {
        const wchar_t* keys[] = {L"FileVersion", L"ProductVersion"};
        for (const auto* k : keys) {
            wchar_t sub[128];
            swprintf(sub, 128, L"\\StringFileInfo\\%04x%04x\\%ls", trans[0].lang, trans[0].cp, k);
            wchar_t* strVal = nullptr;
            UINT strLen = 0;
            if (VerQueryValueW(buf.data(), sub, reinterpret_cast<LPVOID*>(&strVal), &strLen) &&
                strVal && strLen > 0) {
                std::wstring v = TrimW(strVal);
                std::replace(v.begin(), v.end(), L',', L'.');
                v.erase(std::remove_if(v.begin(), v.end(), iswspace), v.end());
                if (!v.empty()) return v;
            }
        }
    }

    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &len) || !ffi) return L"";
    wchar_t ver[64];
    swprintf(ver, 64, L"%u.%u.%u.%u",
             HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
             HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS));
    return ver;
}

std::wstring ExtractVersionFromText(const std::wstring& text) {
    // 只读取文件名，不把上级目录或查询参数当作版本。
    auto base = text.substr(0, text.find_first_of(L"?#"));
    auto slash = base.find_last_of(L"\\/");
    if (slash != std::wstring::npos || base != text)
        return ExtractVersionFromText(base.substr(slash + 1));
    // 匹配形如 3.1.45.205680 的四段版本号
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != L'3' || i + 6 >= text.size() || text[i + 1] != L'.') continue;
        size_t j = i;
        int dots = 0;
        bool ok = true;
        int segLen = 0;
        while (j < text.size()) {
            wchar_t c = text[j];
            if (c >= L'0' && c <= L'9') {
                ++segLen;
                ++j;
            } else if (c == L'.' && dots < 3) {
                if (segLen == 0) { ok = false; break; }
                ++dots;
                segLen = 0;
                ++j;
            } else {
                break;
            }
        }
        if (ok && dots == 3 && segLen > 0) {
            return text.substr(i, j - i);
        }
    }
    return L"";
}

bool CompareVersionDesc(const std::wstring& a, const std::wstring& b) {
    auto parse = [](const std::wstring& s) {
        std::vector<int> v;
        size_t start = 0;
        while (start < s.size()) {
            size_t dot = s.find(L'.', start);
            std::wstring part = (dot == std::wstring::npos) ? s.substr(start) : s.substr(start, dot - start);
            try { v.push_back(std::stoi(part)); } catch (...) { v.push_back(0); }
            if (dot == std::wstring::npos) break;
            start = dot + 1;
        }
        while (v.size() < 4) v.push_back(0);
        return v;
    };
    return parse(a) > parse(b);
}

bool SafeRoot(const std::wstring& dir) {
    wchar_t full[MAX_PATH];
    DWORD n = GetFullPathNameW(dir.c_str(), MAX_PATH, full, nullptr);
    if (n <= 3 || n >= MAX_PATH || full[1] != L':' || _wcsicmp(dir.c_str(), full) != 0 ||
        dir.find(L':', 2) != std::wstring::npos || dir.find(L".\\") != std::wstring::npos ||
        dir.find(L" \\") != std::wstring::npos || dir.back() == L'.' || dir.back() == L' ') return false;
    for (auto child : {L"\\versions", L"\\tools\\7z", L"\\tools\\_downloads", L"\\BetterNCM",
                       L"\\Data", L"\\portable.json", L"\\NCMPortable.exe", L"\\NCMPortableManager.exe",
                       L"\\NCMPortableHook.dll", L"\\BetterNCM\\BetterNCMII.dll"})
        if (!ncmp::PlainPath(dir + child)) return false;
    return true;
}

// 对临时目录和版本目录进行预检，拒绝跨越联接点及无法枚举的目录。
bool PlainTree(const std::wstring& dir) {
    if (!ncmp::PlainPath(dir)) return false;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    bool ok = true;
    do {
        std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !PlainTree(dir + L"\\" + name))) {
            ok = false;
            break;
        }
    } while (FindNextFileW(h, &fd));
    ok = ok && GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(h);
    return ok;
}

bool DeleteDirectoryRecursive(const std::wstring& dir) {
    if (!ncmp::PlainPath(dir)) return false;
    if (!ncmp::DirExistsW(dir)) return true;
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            std::wstring full = dir + L"\\" + name;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                DeleteDirectoryRecursive(full);
            } else {
                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL);
    return RemoveDirectoryW(dir.c_str()) != FALSE;
}

// 只检测版本目录里的运行实例，不强制结束任何进程。
std::vector<DWORD> FindPortableProcessesInDir(const std::wstring& targetDir) {
    std::vector<DWORD> pids;
    std::wstring prefix = ToLowerW(TrimTrailingSlash(targetDir)) + L"\\versions\\";
    DWORD selfPid = GetCurrentProcessId();

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return {0};

    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == selfPid || pe.th32ProcessID == 0) continue;
            HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (!hp) continue;
            wchar_t pathBuf[MAX_PATH * 2] = {0};
            DWORD len = MAX_PATH * 2;
            if (QueryFullProcessImageNameW(hp, 0, pathBuf, &len)) {
                std::wstring img = ToLowerW(pathBuf);
                if (img.compare(0, prefix.size(), prefix) == 0) {
                    pids.push_back(pe.th32ProcessID);
                }
            }
            CloseHandle(hp);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pids;
}

bool CanModify(const std::wstring& dir, std::wstring& err) {
    if (!SafeRoot(dir)) err = L"请选择专用的本地绝对目录，不能使用盘符根目录或目录联接。";
    else if (!FindPortableProcessesInDir(dir).empty()) err = L"请先退出该便携目录中正在运行的网易云及其子进程。";
    else return true;
    return false;
}

// 同一安装目录只允许一个写入者，进程退出后由系统释放。
struct InstallLock {
    HANDLE handle = INVALID_HANDLE_VALUE;
    bool acquire(const std::wstring& dir, std::wstring& err) {
        if (!CanModify(dir, err)) return false;
        ncmp::EnsureDirRecursive(dir);
        auto path = dir + L"\\.ncmp.lock";
        if (ncmp::PlainPath(path))
            handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                 FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (handle != INVALID_HANDLE_VALUE) return true;
        err = L"目录正在使用或不可写";
        return false;
    }
    ~InstallLock() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};

// ── 资源释放：把内嵌的 NCMPortable.exe 与 NCMPortableHook.dll 写入目标目录 ──
bool ExtractEmbeddedResourceToFile(int resId, const std::wstring& destPath) {
    HRSRC hRes = FindResourceW(nullptr, MAKEINTRESOURCEW(resId), RT_RCDATA);
    if (!hRes) return false;
    HGLOBAL hData = LoadResource(nullptr, hRes);
    if (!hData) return false;
    DWORD sz = SizeofResource(nullptr, hRes);
    const void* ptr = LockResource(hData);
    if (!ptr || sz == 0) return false;

    return ncmp::AtomicWrite(destPath, ptr, sz);
}

bool DeployPortableRuntime(const std::wstring& targetDir, std::wstring& errOut) {
    ncmp::EnsureDirRecursive(targetDir);
    ncmp::EnsureDirRecursive(targetDir + L"\\versions");
    ncmp::EnsureDirRecursive(targetDir + L"\\Data\\Local");
    ncmp::EnsureDirRecursive(targetDir + L"\\Data\\Roaming");
    ncmp::EnsureDirRecursive(targetDir + L"\\BetterNCM");

    std::wstring launcherPath = targetDir + L"\\NCMPortable.exe";
    std::wstring hookPath = targetDir + L"\\NCMPortableHook.dll";
    if (!ExtractEmbeddedResourceToFile(IDR_LAUNCHER_EXE, launcherPath) ||
        !ExtractEmbeddedResourceToFile(IDR_HOOK_DLL, hookPath)) {
        errOut = L"无法更新便携组件，请检查权限或退出网易云";
        return false;
    }

    // 若管理器自身不在目标目录，复制一份到目标目录方便日后直接切换版本
    std::wstring selfPath = GetSelfExePath();
    std::wstring destMgr = targetDir + L"\\NCMPortableManager.exe";
    if (ToLowerW(selfPath) != ToLowerW(destMgr)) {
        auto tmp = destMgr + L".tmp-" + std::to_wstring(GetCurrentProcessId());
        if (!CopyFileW(selfPath.c_str(), tmp.c_str(), TRUE)) {
            errOut = L"复制管理器失败";
            return false;
        }
        if (!MoveFileExW(tmp.c_str(), destMgr.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(tmp.c_str());
            errOut = L"替换管理器失败";
            return false;
        }
    }
    return true;
}

// ── WinHTTP 简易客户端（支持代理、重定向、进度、取消） ─────────────────────
using ProgressFn = std::function<void(uint64_t downloaded, uint64_t total)>;

bool ParseUrlW(const std::wstring& url, std::wstring& host, INTERNET_PORT& port,
               std::wstring& path, bool& isHttps) {
    URL_COMPONENTS uc = {};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256] = {0};
    wchar_t pathBuf[2048] = {0};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) return false;
    host = hostBuf;
    port = uc.nPort;
    path = pathBuf;
    if (path.empty()) path = L"/";
    isHttps = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    return true;
}

bool HttpRequestCore(const std::wstring& url, std::string* outStr, const std::wstring* outFilePath,
                     const ProgressFn& onProgress, std::atomic<bool>* cancelFlag, std::wstring& errOut) {
    std::wstring host, path;
    INTERNET_PORT port = 0;
    bool isHttps = true;
    if (!ParseUrlW(url, host, port, path, isHttps)) {
        errOut = L"无效的 URL：" + url;
        return false;
    }

    if (!isHttps) { errOut = L"下载仅支持 HTTPS"; return false; }
    HINTERNET hSession = WinHttpOpen(L"NCMPortableManager/1.0",
                                     WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) {
        hSession = WinHttpOpen(L"NCMPortableManager/1.0",
                               WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!hSession) {
        errOut = L"WinHTTP 初始化失败";
        return false;
    }

    WinHttpSetTimeouts(hSession, 15000, 15000, 30000, 30000);
    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), port, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        errOut = L"连接服务器失败：" + host;
        return false;
    }

    DWORD reqFlags = isHttps ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags);
    if (!hReq) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        errOut = L"创建 HTTP 请求失败";
        return false;
    }

    bool ok = false;
    HANDLE hFile = INVALID_HANDLE_VALUE;
    std::wstring tmpPath;

    do {
        if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(hReq, nullptr)) {
            errOut = L"网络请求失败，错误码：" + std::to_wstring(GetLastError());
            break;
        }

        DWORD statusCode = 0;
        DWORD statusSz = sizeof(statusCode);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSz, WINHTTP_NO_HEADER_INDEX);
        if (statusCode != 200) {
            errOut = L"HTTP 状态码异常：" + std::to_wstring(statusCode);
            break;
        }

        uint64_t totalBytes = 0;
        wchar_t lenBuf[64] = {0};
        DWORD lenSz = sizeof(lenBuf);
        bool hasLength = WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                lenBuf, &lenSz, WINHTTP_NO_HEADER_INDEX);
        if (hasLength) {
            totalBytes = _wcstoui64(lenBuf, nullptr, 10);
        }

        if (outFilePath) {
            tmpPath = *outFilePath + L".part-" + std::to_wstring(GetCurrentProcessId());
            hFile = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile == INVALID_HANDLE_VALUE) {
                errOut = L"无法创建临时文件：" + tmpPath;
                break;
            }
        }
        if (outStr) outStr->clear();

        std::vector<char> buf(65536);
        uint64_t downloaded = 0;
        bool readOk = true;
        while (true) {
            if (cancelFlag && cancelFlag->load()) {
                errOut = L"用户已取消操作";
                readOk = false;
                break;
            }
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hReq, &avail)) {
                errOut = L"读取响应数据失败";
                readOk = false;
                break;
            }
            if (avail == 0) break;
            DWORD toRead = (std::min)(avail, static_cast<DWORD>(buf.size()));
            DWORD got = 0;
            if (!WinHttpReadData(hReq, buf.data(), toRead, &got) || got == 0) {
                errOut = L"读取下载内容失败";
                readOk = false;
                break;
            }

            if (hFile != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                if (!WriteFile(hFile, buf.data(), got, &written, nullptr) || written != got) {
                    errOut = L"写入磁盘失败";
                    readOk = false;
                    break;
                }
            }
            if (outStr) outStr->append(buf.data(), got);
            downloaded += got;
            if (onProgress) onProgress(downloaded, totalBytes);
        }

        if (hFile != INVALID_HANDLE_VALUE) {
            CloseHandle(hFile);
            hFile = INVALID_HANDLE_VALUE;
        }
        if (readOk && (!downloaded || (hasLength && totalBytes != downloaded))) {
            readOk = false;
            errOut = L"下载内容为空或长度不符";
        }
        if (!readOk) {
            if (!tmpPath.empty()) DeleteFileW(tmpPath.c_str());
            break;
        }
        if (outFilePath) {
            if (!MoveFileExW(tmpPath.c_str(), outFilePath->c_str(), MOVEFILE_REPLACE_EXISTING)) {
                DeleteFileW(tmpPath.c_str());
                errOut = L"保存下载文件失败";
                break;
            }
        }
        ok = true;
    } while (false);

    if (hFile != INVALID_HANDLE_VALUE) CloseHandle(hFile);
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

bool HttpGetString(const std::wstring& url, std::string& out, std::wstring& errOut) {
    return HttpRequestCore(url, &out, nullptr, nullptr, nullptr, errOut);
}

bool HttpDownloadFile(const std::wstring& url, const std::wstring& destPath,
                      const ProgressFn& onProgress, std::atomic<bool>* cancelFlag, std::wstring& errOut) {
    return HttpRequestCore(url, nullptr, &destPath, onProgress, cancelFlag, errOut);
}

// ── 运行隐藏命令行子进程（用于 7z 解包） ─────────────────────────────────────
bool RunHiddenProcess(const std::wstring& cmdLine, const std::wstring& workDir,
                      std::atomic<bool>* cancelFlag, DWORD& exitCodeOut, std::wstring& errOut) {
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};

    std::wstring mutableCmd = cmdLine;
    BOOL ok = CreateProcessW(
        nullptr,
        &mutableCmd[0],
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        workDir.empty() ? nullptr : workDir.c_str(),
        &si,
        &pi
    );
    if (!ok) {
        errOut = L"启动解压进程失败，错误码：" + std::to_wstring(GetLastError());
        return false;
    }

    while (true) {
        DWORD w = WaitForSingleObject(pi.hProcess, 150);
        if (w == WAIT_OBJECT_0) break;
        if (cancelFlag && cancelFlag->load()) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            errOut = L"用户已取消操作";
            return false;
        }
    }
    GetExitCodeProcess(pi.hProcess, &exitCodeOut);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// ── 预设与在线网易云 3.x x64 版本目录 ─────────────────────────────────────────
std::vector<OnlineVersion> GetBuiltinPresetVersions() {
    return {
        {L"3.1.45.205680", L"https://d8.music.126.net/dmusic2/NeteaseCloudMusic_Music_official_3.1.45.205680_64.exe", L"内置推荐"},
        {L"3.1.44.205670", L"https://d8.music.126.net/dmusic2/NeteaseCloudMusic_Music_official_3.1.44.205670_64.exe", L"历史版本"},
        {L"3.1.43.205627", L"https://d8.music.126.net/dmusic2/NeteaseCloudMusic_Music_official_3.1.43.205627_64.exe", L"历史版本"},
        {L"3.1.42.205594", L"https://d8.music.126.net/dmusic2/NeteaseCloudMusic_Music_official_3.1.42.205594_64.exe", L"历史版本"},
        {L"3.1.41.205529", L"https://d8.music.126.net/dmusic2/NeteaseCloudMusic_Music_official_3.1.41.205529_64.exe", L"历史版本"},
        {L"3.1.29.205104", L"https://d8.music.126.net/dmusic2/NeteaseCloudMusic_Music_official_3.1.29.205104_64.exe", L"历史版本"},
        {L"3.1.14.204222", L"https://d1.music.126.net/dmusic/NeteaseCloudMusic_Music_official_3.1.14.204222_64.exe", L"历史版本"},
        {L"3.0.17.203079", L"https://d1.music.126.net/dmusic/NeteaseCloudMusic_Music_official_3.0.17.203079_64.exe", L"3.0 历史"},
        {L"3.0.1.201499",  L"https://d1.music.126.net/dmusic/NeteaseCloudMusic_Music_official_3.0.1.201499_64.exe",  L"3.0 早期"},
    };
}

bool FetchOfficialLatestVersion(OnlineVersion& out, std::wstring& errOut) {
    std::string body;
    if (!HttpGetString(L"https://music.163.com/api/pc/package/download/latest", body, errOut)) {
        return false;
    }
    std::string appVer = ncmp::ExtractJsonString(body, "appVer");
    std::string buildVer = ncmp::ExtractJsonString(body, "buildVer");
    std::string dlUrl = ncmp::ExtractJsonString(body, "downloadUrl");
    if (appVer.empty() || dlUrl.empty()) {
        errOut = L"官方接口返回格式异常";
        return false;
    }
    // 官方接口默认返回 _32.exe，转换为官方 x64 包
    size_t pos32 = dlUrl.rfind("_32.exe");
    if (pos32 != std::string::npos) {
        dlUrl.replace(pos32, 7, "_64.exe");
    }
    out.version = ncmp::Utf8ToWide(buildVer.empty() ? appVer : (appVer + "." + buildVer));
    out.url = ncmp::Utf8ToWide(dlUrl);
    out.note = L"官方最新";
    return true;
}

bool FetchWingetHistoryVersions(std::vector<std::wstring>& versionsOut, std::wstring& errOut) {
    std::string body;
    if (!HttpGetString(L"https://api.github.com/repos/microsoft/winget-pkgs/contents/manifests/n/NetEase/CloudMusic",
                       body, errOut)) {
        return false;
    }
    versionsOut.clear();
    size_t pos = 0;
    while ((pos = body.find("\"name\"", pos)) != std::string::npos) {
        size_t colon = body.find(':', pos + 6);
        if (colon == std::string::npos) break;
        size_t q1 = body.find('"', colon + 1);
        if (q1 == std::string::npos) break;
        size_t q2 = body.find('"', q1 + 1);
        if (q2 == std::string::npos) break;
        std::string name = body.substr(q1 + 1, q2 - q1 - 1);
        pos = q2 + 1;
        if (name.size() >= 7 && name.compare(0, 2, "3.") == 0) {
            versionsOut.push_back(ncmp::Utf8ToWide(name));
        }
    }
    std::sort(versionsOut.begin(), versionsOut.end(), CompareVersionDesc);
    return !versionsOut.empty();
}

bool ResolveWingetInstallerUrl(const std::wstring& version, const std::wstring& mirror,
                               std::wstring& urlOut, std::wstring& errOut) {
    std::wstring rawUrl = L"https://raw.githubusercontent.com/microsoft/winget-pkgs/master/manifests/n/NetEase/CloudMusic/" +
                          version + L"/NetEase.CloudMusic.installer.yaml";
    std::vector<std::wstring> urls;
    if (mirror == L"ghproxy") {
        urls.push_back(L"https://gh-proxy.org/" + rawUrl);
        urls.push_back(rawUrl);
    } else {
        urls.push_back(rawUrl);
    }
    std::string yaml;
    bool got = false;
    for (const auto& u : urls) {
        if (HttpGetString(u, yaml, errOut)) { got = true; break; }
    }
    if (!got) return false;

    size_t x64Pos = yaml.find("Architecture: x64");
    if (x64Pos == std::string::npos) {
        errOut = L"该版本清单中未找到 x64 安装包";
        return false;
    }
    size_t urlPos = yaml.find("InstallerUrl:", x64Pos);
    if (urlPos == std::string::npos) {
        errOut = L"解析 InstallerUrl 失败";
        return false;
    }
    urlPos += 13;
    while (urlPos < yaml.size() && (yaml[urlPos] == ' ' || yaml[urlPos] == '\t')) ++urlPos;
    size_t endPos = yaml.find_first_of("\r\n", urlPos);
    std::string found = yaml.substr(urlPos, endPos == std::string::npos ? std::string::npos : endPos - urlPos);
    urlOut = TrimW(ncmp::Utf8ToWide(found));
    return !urlOut.empty();
}

// ── 优先释放内嵌绿色 7z.exe + 7z.dll（零网络依赖、零注册表写入） ───────────────
using LogFn = std::function<void(const std::wstring&)>;

bool Ensure7zTool(const std::wstring& targetDir, const LogFn& log,
                  const ProgressFn&, std::atomic<bool>*,
                  std::wstring& sevenZipExeOut, std::wstring& errOut) {
    std::wstring toolDir = targetDir + L"\\tools\\7z";
    std::wstring localExe = toolDir + L"\\7z.exe";
    std::wstring localDll = toolDir + L"\\7z.dll";
    if (!ncmp::PlainPath(localExe) || !ncmp::PlainPath(localDll)) { errOut = L"解包工具路径无效"; return false; }
    ncmp::EnsureDirRecursive(toolDir);
    if (ExtractEmbeddedResourceToFile(IDR_7Z_LICENSE, toolDir + L"\\License.txt") &&
        ExtractEmbeddedResourceToFile(IDR_7Z_EXE, localExe) &&
        ExtractEmbeddedResourceToFile(IDR_7Z_DLL, localDll)) {
        log(L"已释放内置 7-Zip 26.06 及许可文件。");
        sevenZipExeOut = localExe;
        return true;
    }
    errOut = L"释放内置 7z 解压组件失败";
    return false;
}

// ── 下载并安装 BetterNCM 1.3.4 x64（主动注入模式：置于 BetterNCM\BetterNCMII.dll，不放 msimg32.dll） ──
bool VerifiedCore(const std::wstring& path) {
    constexpr BYTE expected[] = {
        0xa7,0xc7,0x7a,0xf4,0x18,0xd7,0x94,0x0e,0x63,0xfa,0xa5,0x8e,0xa0,0x36,0xfb,0xa1,
        0xf4,0xba,0xad,0x49,0x79,0x47,0x10,0x9e,0xa5,0x2e,0xd7,0x8c,0x8e,0x86,0x60,0x8f
    };
    auto bytes = ncmp::ReadTextFileUtf8(path);
    if (bytes.size() != 1204224) return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
    BYTE digest[32]{};
    auto status = BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(bytes.data()),
                             static_cast<ULONG>(bytes.size()), digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(alg, 0);
    return status >= 0 && !memcmp(digest, expected, sizeof(expected));
}

bool InstallBetterNcmCore(const std::wstring& targetDir, const std::wstring& versionDir,
                          const std::wstring& mirror, bool forceRedownload,
                          const LogFn& log, const ProgressFn& onProgress,
                          std::atomic<bool>* cancelFlag, std::wstring& errOut) {
    std::wstring bncmDir = targetDir + L"\\BetterNCM";
    ncmp::EnsureDirRecursive(bncmDir);
    std::wstring destDll = bncmDir + L"\\BetterNCMII.dll";

    if (forceRedownload || !ncmp::FileExistsW(destDll)) {
        std::wstring ghUrl = L"https://github.com/std-microblock/chromatic/releases/download/1.3.4/BetterNCMII.dll";
        std::vector<std::wstring> urls;
        if (mirror == L"ghproxy") {
            urls.push_back(L"https://gh-proxy.org/" + ghUrl);
            urls.push_back(ghUrl);
        } else {
            urls.push_back(ghUrl);
        }
        bool ok = false;
        for (const auto& u : urls) {
            log(L"正在下载 BetterNCM 1.3.4 (x64)：" + u);
            auto candidate = destDll + L".candidate-" + std::to_wstring(GetCurrentProcessId());
            if (HttpDownloadFile(u, candidate, onProgress, cancelFlag, errOut)) {
                if (!VerifiedCore(candidate)) errOut = L"BetterNCM SHA-256 校验失败";
                else if (cancelFlag && cancelFlag->load()) errOut = L"已取消下载";
                else if (MoveFileExW(candidate.c_str(), destDll.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                    ok = true;
                    break;
                } else errOut = L"替换 BetterNCM 失败";
                DeleteFileW(candidate.c_str());
            }
            if (cancelFlag && cancelFlag->load()) return false;
            if (u != urls.back()) log(L"镜像下载失败，尝试 GitHub 官方源");
        }
        if (!ok) {
            errOut = L"下载 BetterNCM 失败：" + errOut;
            return false;
        }
    } else {
        log(L"已存在 BetterNCM\\BetterNCMII.dll，将由启动器主动注入（不写入 msimg32.dll）。");
    }

    // 清理版本目录中可能残留的旧式 msimg32.dll，避免触发网易云 CheckThirdPluginHook 文件名检测
    if (!versionDir.empty()) {
        std::wstring legacyMsimg = versionDir + L"\\msimg32.dll";
        if (ncmp::FileExistsW(legacyMsimg)) {
            DeleteFileW(legacyMsimg.c_str());
        }
    }
    return true;
}

// 将子目录内容递归合并移动到目标目录（同名文件覆盖）
bool MergeDirectoryInto(const std::wstring& srcDir, const std::wstring& dstDir) {
    ncmp::EnsureDirRecursive(dstDir);
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW((srcDir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool allOk = true;
    do {
        std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        std::wstring srcPath = srcDir + L"\\" + name;
        std::wstring dstPath = dstDir + L"\\" + name;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!ncmp::DirExistsW(dstPath)) {
                if (!MoveFileW(srcPath.c_str(), dstPath.c_str())) {
                    if (!MergeDirectoryInto(srcPath, dstPath)) allOk = false;
                }
            } else {
                if (!MergeDirectoryInto(srcPath, dstPath)) allOk = false;
            }
        } else {
            if (!MoveFileExW(srcPath.c_str(), dstPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
                allOk = false;
            }
        }
    } while (FindNextFileW(h, &fd));
    allOk = allOk && GetLastError() == ERROR_NO_MORE_FILES;
    FindClose(h);
    return allOk && RemoveDirectoryW(srcDir.c_str());
}

// 查找并整理待安装目录中的 cloudmusic.exe 根目录：
// 1. 兼容直接解包在根目录的情况；
// 2. 兼容网易云 3.x NSIS 安装包将主程序与 DLL 放在 redist_packages\ 子目录、而 package\/resource\/locales\ 留在根目录的情况（合并提升）；
// 3. 兼容手动打包的 .7z 含单层外包目录的情况。
std::wstring PrepareCloudMusicRoot(const std::wstring& stagingDir, const LogFn& log) {
    DeleteDirectoryRecursive(stagingDir + L"\\$PLUGINSDIR");
    DeleteDirectoryRecursive(stagingDir + L"\\$TEMP");
    DeleteFileW((stagingDir + L"\\Uninstall.exe").c_str());

    if (ncmp::FileExistsW(stagingDir + L"\\cloudmusic.exe")) return stagingDir;

    std::wstring subWithExe;
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW((stagingDir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            std::wstring sub = stagingDir + L"\\" + name;
            if (ncmp::FileExistsW(sub + L"\\cloudmusic.exe")) {
                subWithExe = sub;
                break;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (subWithExe.empty()) return L"";

    // 若同级存在网易云资源目录（package / resource / locales / swiftshader），必须合并到 stagingDir 而不能丢弃同级资源
    bool hasSiblingResources = ncmp::DirExistsW(stagingDir + L"\\package") ||
                               ncmp::DirExistsW(stagingDir + L"\\resource") ||
                               ncmp::DirExistsW(stagingDir + L"\\locales") ||
                               ncmp::DirExistsW(stagingDir + L"\\swiftshader");
    if (hasSiblingResources) {
        log(L"检测到 NSIS 分离目录结构，正在合并主程序与资源目录...");
        if (!MergeDirectoryInto(subWithExe, stagingDir)) return L"";
        return ncmp::FileExistsW(stagingDir + L"\\cloudmusic.exe") ? stagingDir : L"";
    }
    return subWithExe;
}

// 同步系统新版 VC++ 运行库（修复网易云自带旧版 msvcp140.dll 14.34 与 BetterNCM 1.3.4 std::mutex ABI 冲突）
void SyncSystemVcRuntimeDlls(const std::wstring& versionDir, const LogFn& log) {
    wchar_t sysDir[MAX_PATH] = {0};
    if (!GetSystemDirectoryW(sysDir, MAX_PATH)) return;
    const wchar_t* dlls[] = {
        L"msvcp140.dll", L"msvcp140_1.dll", L"msvcp140_2.dll",
        L"vcruntime140.dll", L"vcruntime140_1.dll"
    };
    int updated = 0;
    for (const auto* name : dlls) {
        std::wstring sysPath = std::wstring(sysDir) + L"\\" + name;
        std::wstring dstPath = versionDir + L"\\" + name;
        if (!ncmp::FileExistsW(sysPath) || !ncmp::FileExistsW(dstPath)) continue;
        std::wstring sysVer = ReadPeFileVersion(sysPath);
        std::wstring dstVer = ReadPeFileVersion(dstPath);
        if (!sysVer.empty() && !dstVer.empty() && CompareVersionDesc(sysVer, dstVer)) {
            if (CopyFileW(sysPath.c_str(), dstPath.c_str(), FALSE)) {
                ++updated;
            }
        }
    }
    if (updated > 0) {
        log(L"已同步系统新版 VC++ 运行库（" + std::to_wstring(updated) + L" 个 DLL），避免 BetterNCM 兼容崩溃。");
    }
}

// ── 核心安装流水线（支持在线 URL 或本地安装包导入） ───────────────────────────
bool IsAmd64Exe(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    IMAGE_DOS_HEADER dos{};
    IMAGE_NT_HEADERS64 nt{};
    DWORD got = 0;
    bool ok = ReadFile(h, &dos, sizeof(dos), &got, nullptr) && got == sizeof(dos) &&
        dos.e_magic == IMAGE_DOS_SIGNATURE && dos.e_lfanew > 0 &&
        SetFilePointer(h, dos.e_lfanew, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
        ReadFile(h, &nt, sizeof(nt), &got, nullptr) && got == sizeof(nt) &&
        nt.Signature == IMAGE_NT_SIGNATURE && nt.FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 &&
        !(nt.FileHeader.Characteristics & IMAGE_FILE_DLL) && nt.OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    CloseHandle(h);
    return ok;
}

bool RunInstallPipeline(const std::wstring& targetDir,
                        const std::wstring& preferredVersion,
                        const std::wstring& downloadUrl,
                        const std::wstring& localArchivePath,
                        bool needResolveWingetUrl,
                        bool installBetterNcm,
                        const std::wstring& mirror,
                        const LogFn& log,
                        const ProgressFn& onProgress,
                        std::atomic<bool>* cancelFlag,
                        std::wstring& installedVersionOut,
                        std::wstring& errOut) {
    log(L"目标目录：" + targetDir);
    InstallLock lock;
    if (!lock.acquire(targetDir, errOut)) return false;
    if (!preferredVersion.empty() && !ncmp::ValidVersion(preferredVersion)) {
        errOut = L"安装版本号无效";
        return false;
    }

    ncmp::EnsureDirRecursive(targetDir + L"\\versions");
    std::wstring sevenZipExe;
    if (!Ensure7zTool(targetDir, log, onProgress, cancelFlag, sevenZipExe, errOut)) return false;

    std::wstring archivePath = localArchivePath;
    std::wstring tmpDownloadPath;

    if (archivePath.empty()) {
        std::wstring finalUrl = downloadUrl;
        if (finalUrl.empty() && needResolveWingetUrl && !preferredVersion.empty()) {
            log(L"正在解析版本 " + preferredVersion + L" 的官方 x64 下载链接...");
            if (!ResolveWingetInstallerUrl(preferredVersion, mirror, finalUrl, errOut)) return false;
        }
        if (finalUrl.empty()) {
            errOut = L"未提供有效的安装包下载链接";
            return false;
        }

        std::wstring dlDir = targetDir + L"\\tools\\_downloads";
        ncmp::EnsureDirRecursive(dlDir);
        std::wstring fname = preferredVersion.empty() ? L"ncm_installer.exe" : (L"NeteaseCloudMusic_" + preferredVersion + L"_64.exe");
        tmpDownloadPath = dlDir + L"\\" + fname;

        log(L"正在下载网易云安装包：" + finalUrl);
        if (!HttpDownloadFile(finalUrl, tmpDownloadPath, onProgress, cancelFlag, errOut)) {
            return false;
        }
        archivePath = tmpDownloadPath;
    } else {
        log(L"使用本地安装包：" + archivePath);
    }

    std::wstring stagingDir = targetDir + L"\\versions\\_staging_" + std::to_wstring(GetTickCount64());
    if (!CreateDirectoryW(stagingDir.c_str(), nullptr)) {
        if (!tmpDownloadPath.empty()) DeleteFileW(tmpDownloadPath.c_str());
        errOut = L"无法创建临时解包目录";
        return false;
    }

    log(L"正在静默解包网易云安装包（不写入系统注册表）...");
    onProgress(0, 0);
    DWORD exitCode = 0;
    std::wstring cmd = L"\"" + sevenZipExe + L"\" x \"" + archivePath + L"\" -o\"" + stagingDir + L"\" -y";
    bool ran = RunHiddenProcess(cmd, stagingDir, cancelFlag, exitCode, errOut);
    if (!tmpDownloadPath.empty()) DeleteFileW(tmpDownloadPath.c_str());

    if (!ran || exitCode != 0) {
        DeleteDirectoryRecursive(stagingDir);
        if (errOut.empty()) errOut = L"7z 解包失败，退出码：" + std::to_wstring(exitCode);
        return false;
    }

    if (!PlainTree(stagingDir)) {
        errOut = L"安装包包含目录联接或不可访问的文件";
        DeleteDirectoryRecursive(stagingDir);
        return false;
    }
    std::wstring ncmRoot = PrepareCloudMusicRoot(stagingDir, log);
    if (ncmRoot.empty()) {
        DeleteDirectoryRecursive(stagingDir);
        errOut = L"解包完成但未找到 cloudmusic.exe，请确认这是有效的网易云 3.x 安装包";
        return false;
    }

    const auto exe = ncmRoot + L"\\cloudmusic.exe";
    DWORD binType = 0;
    if (!GetBinaryTypeW(exe.c_str(), &binType) || binType != SCS_64BIT_BINARY || !IsAmd64Exe(exe)) {
        DeleteDirectoryRecursive(stagingDir);
        errOut = L"主程序不是有效的 64 位 Windows 程序";
        return false;
    }
    for (auto file : {L"\\cloudmusic.dll", L"\\package\\orpheus.ntpk", L"\\locales\\zh-CN.pak"}) {
        WIN32_FILE_ATTRIBUTE_DATA attr{};
        if (!GetFileAttributesExW((ncmRoot + file).c_str(), GetFileExInfoStandard, &attr) ||
            (attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !(attr.nFileSizeHigh || attr.nFileSizeLow)) {
            errOut = std::wstring(L"缺少必要组件或文件为空：") + file;
            DeleteDirectoryRecursive(stagingDir);
            return false;
        }
    }
    auto detectedVer = ReadPeFileVersion(exe);
    if (!preferredVersion.empty() && preferredVersion != detectedVer) {
        errOut = L"请求版本 " + preferredVersion + L" 与实际版本 " + detectedVer + L" 不符";
        DeleteDirectoryRecursive(stagingDir);
        return false;
    }
    if (!ncmp::ValidVersion(detectedVer)) {
        errOut = L"无效的网易云 3.x 版本号";
        DeleteDirectoryRecursive(stagingDir);
        return false;
    }
    std::wstring finalVerDir = targetDir + L"\\versions\\" + detectedVer;
    const bool existing = ncmp::DirExistsW(finalVerDir);
    const auto backup = stagingDir + L"_previous";
    auto cancelled = [&] { return cancelFlag && cancelFlag->load(); };
    if (existing && ncmp::PlainPath(finalVerDir + L"\\cloudmusic.exe")) {
        HANDLE probe = CreateFileW((finalVerDir + L"\\cloudmusic.exe").c_str(), DELETE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (probe == INVALID_HANDLE_VALUE) {
            errOut = L"原版本缺少主程序或文件正被占用";
            DeleteDirectoryRecursive(stagingDir);
            return false;
        }
        CloseHandle(probe);
    }
    if (!ncmp::PlainPath(finalVerDir) || (existing && !PlainTree(finalVerDir))) {
        errOut = L"原版本目录包含联接或不可访问的文件";
        DeleteDirectoryRecursive(stagingDir);
        return false;
    }
    auto destDll = targetDir + L"\\BetterNCM\\BetterNCMII.dll";
    if (installBetterNcm && ncmp::FileExistsW(destDll) && !VerifiedCore(destDll)) {
        errOut = L"已有 BetterNCM 与官方 1.3.4 不一致，请先备份并使用修复功能";
        DeleteDirectoryRecursive(stagingDir);
        return false;
    }
    SyncSystemVcRuntimeDlls(ncmRoot, log);
    if ((installBetterNcm || ncmp::FileExistsW(targetDir + L"\\BetterNCM\\BetterNCMII.dll")) &&
        CompareVersionDesc(L"14.40.0.0", ReadPeFileVersion(ncmRoot + L"\\msvcp140.dll"))) {
        errOut = L"BetterNCM 需要 VC++ x64 运行库 14.40 或更高版本，请先更新系统运行库再安装。";
        DeleteDirectoryRecursive(stagingDir);
        return false;
    }
    if (cancelled() || (installBetterNcm && !InstallBetterNcmCore(targetDir, ncmRoot, mirror, false,
            log, onProgress, cancelFlag, errOut)) || cancelled() ||
            !CanModify(targetDir, errOut) || !DeployPortableRuntime(targetDir, errOut)) {
        if (cancelled()) errOut = L"已取消安装";
        DeleteDirectoryRecursive(stagingDir);
        return false;
    }

    auto cfg = ncmp::LoadPortableConfig(targetDir);
    cfg.activeVersion = detectedVer;
    cfg.autoBetterNcm = installBetterNcm;
    cfg.bncmMirror = mirror;
    if (existing && !MoveFileW(finalVerDir.c_str(), backup.c_str())) {
        errOut = L"无法备份原版本，请关闭占用文件的程序";
        DeleteDirectoryRecursive(stagingDir);
        return false;
    }
    bool moved = MoveFileW(ncmRoot.c_str(), finalVerDir.c_str()) != FALSE;
    if (!moved || cancelled() || !ncmp::SavePortableConfig(targetDir, cfg)) {
        errOut = !moved ? L"移动新版本失败" : cancelled() ? L"已取消安装" : L"写入配置失败";
        if (moved && !MoveFileW(finalVerDir.c_str(), ncmRoot.c_str()))
            errOut += L"；无法移走新版本";
        if (existing && !MoveFileW(backup.c_str(), finalVerDir.c_str()))
            errOut += L"；请手动恢复原版本：" + backup;
        DeleteDirectoryRecursive(stagingDir);
        return false;
    }
    if (ncmRoot != stagingDir) DeleteDirectoryRecursive(stagingDir);
    if (existing && !DeleteDirectoryRecursive(backup)) log(L"旧版本备份待清理：" + backup);

    installedVersionOut = detectedVer;
    log(L"安装完成！已自动切换当前激活版本为：" + detectedVer);
    return true;
}

// ── UI 辅助与刷新 ────────────────────────────────────────────────────────────
void PostLog(const std::wstring& msg) {
    if (!g_app.hwnd) return;
    auto* copy = new std::wstring(msg);
    PostMessageW(g_app.hwnd, WM_APP_LOG, 0, reinterpret_cast<LPARAM>(copy));
}

void PostProgress(uint64_t done, uint64_t total) {
    if (!g_app.hwnd) return;
    int pct = -1;
    if (total > 0) {
        pct = static_cast<int>((std::min<uint64_t>(done, total) * 100ULL) / total);
    }
    auto* label = new std::wstring();
    if (total > 0) {
        wchar_t buf[128];
        swprintf(buf, 128, L"%.1f MB / %.1f MB (%d%%)",
                 static_cast<double>(done) / 1048576.0,
                 static_cast<double>(total) / 1048576.0, pct);
        *label = buf;
    } else if (done > 0) {
        wchar_t buf[64];
        swprintf(buf, 64, L"已下载 %.1f MB...", static_cast<double>(done) / 1048576.0);
        *label = buf;
    } else {
        *label = L"处理中...";
    }
    PostMessageW(g_app.hwnd, WM_APP_PROGRESS, static_cast<WPARAM>(pct), reinterpret_cast<LPARAM>(label));
}

void AppendLogToUi(const std::wstring& line) {
    HWND hEdit = GetDlgItem(g_app.hwnd, IDC_EDIT_LOG);
    if (!hEdit) return;
    int len = GetWindowTextLengthW(hEdit);
    SendMessageW(hEdit, EM_SETSEL, len, len);
    std::wstring text = line + L"\r\n";
    SendMessageW(hEdit, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(text.c_str()));
}

std::wstring GetTargetDirFromUi() {
    wchar_t buf[MAX_PATH * 2] = {0};
    GetDlgItemTextW(g_app.hwnd, IDC_EDIT_DIR, buf, MAX_PATH * 2);
    std::wstring dir = TrimTrailingSlash(TrimW(buf));
    std::replace(dir.begin(), dir.end(), L'/', L'\\');
    return dir;
}

std::wstring GetSelectedMirrorFromUi() {
    HWND hCombo = GetDlgItem(g_app.hwnd, IDC_COMBO_MIRROR);
    int idx = static_cast<int>(SendMessageW(hCombo, CB_GETCURSEL, 0, 0));
    return (idx == 1) ? L"github" : L"ghproxy";
}

void SetControlsEnabled(bool enabled) {
    const int ids[] = {
        IDC_EDIT_DIR, IDC_BTN_BROWSE_DIR, IDC_BTN_ACTIVATE, IDC_BTN_LAUNCH_ACTIVE,
        IDC_BTN_LAUNCH_SELECTED, IDC_BTN_DELETE_VER, IDC_BTN_REPAIR_BNCM,
        IDC_COMBO_ONLINE, IDC_BTN_REFRESH_ONLINE, IDC_BTN_LOAD_ALL_HISTORY,
        IDC_EDIT_CUSTOM_URL, IDC_BTN_BROWSE_LOCAL, IDC_CHK_AUTO_BNCM, IDC_COMBO_MIRROR, IDC_BTN_INSTALL
    };
    for (int id : ids) {
        if (HWND h = GetDlgItem(g_app.hwnd, id)) EnableWindow(h, enabled ? TRUE : FALSE);
    }
    if (HWND hCancel = GetDlgItem(g_app.hwnd, IDC_BTN_CANCEL)) {
        EnableWindow(hCancel, enabled ? FALSE : TRUE);
    }
}

void RefreshInstalledVersionsUi() {
    g_app.targetDir = GetTargetDirFromUi();
    g_app.installed.clear();

    ncmp::PortableConfig cfg = ncmp::LoadPortableConfig(g_app.targetDir);
    auto vers = ncmp::ListInstalledVersions(g_app.targetDir);
    std::sort(vers.begin(), vers.end(), CompareVersionDesc);

    bool hasDirectBncm = ncmp::FileExistsW(g_app.targetDir + L"\\BetterNCM\\BetterNCMII.dll");
    for (const auto& v : vers) {
        InstalledVersionInfo info;
        info.version = v;
        info.dir = g_app.targetDir + L"\\versions\\" + v;
        info.isActive = (ToLowerW(v) == ToLowerW(cfg.activeVersion));
        info.hasBetterNcm = hasDirectBncm;
        g_app.installed.push_back(std::move(info));
    }

    HWND hList = GetDlgItem(g_app.hwnd, IDC_LIST_VERSIONS);
    ListView_DeleteAllItems(hList);
    for (size_t i = 0; i < g_app.installed.size(); ++i) {
        const auto& it = g_app.installed[i];
        LVITEMW lvi = {};
        lvi.mask = LVIF_TEXT;
        lvi.iItem = static_cast<int>(i);
        std::wstring col0 = it.version;
        lvi.pszText = &col0[0];
        ListView_InsertItem(hList, &lvi);

        std::wstring status = it.isActive ? L"★ 当前激活" : L"已安装";
        ListView_SetItemText(hList, static_cast<int>(i), 1, &status[0]);

        std::wstring bncm = hasDirectBncm ? L"主动注入" : L"未安装";
        ListView_SetItemText(hList, static_cast<int>(i), 2, &bncm[0]);

        std::wstring dirText = it.dir;
        ListView_SetItemText(hList, static_cast<int>(i), 3, &dirText[0]);
    }
}

void PopulateOnlineCombo() {
    HWND hCombo = GetDlgItem(g_app.hwnd, IDC_COMBO_ONLINE);
    SendMessageW(hCombo, CB_RESETCONTENT, 0, 0);
    for (const auto& ov : g_app.onlineVersions) {
        std::wstring label = ov.version;
        if (!ov.note.empty()) label += L"  [" + ov.note + L"]";
        SendMessageW(hCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    }
    if (!g_app.onlineVersions.empty()) {
        SendMessageW(hCombo, CB_SETCURSEL, 0, 0);
    }
}

void StartFetchOnlineCatalog(bool includeAllWinget) {
    if (g_app.catalogThread.joinable()) g_app.catalogThread.join();
    g_app.catalogThread = std::thread([includeAllWinget]() {
        std::vector<OnlineVersion> list = GetBuiltinPresetVersions();
        std::wstring msg;
        OnlineVersion latest;
        std::wstring err;
        if (FetchOfficialLatestVersion(latest, err)) {
            bool found = false;
            for (auto& item : list) {
                if (item.version == latest.version) {
                    item.url = latest.url;
                    item.note = L"官方最新";
                    found = true;
                    break;
                }
            }
            if (!found) list.insert(list.begin(), latest);
            msg = L"已获取官方最新版本：" + latest.version;
        } else {
            msg = L"获取官方最新接口失败（已使用内置清单）：" + err;
        }

        if (includeAllWinget) {
            std::vector<std::wstring> allVers;
            std::wstring wErr;
            if (FetchWingetHistoryVersions(allVers, wErr)) {
                for (const auto& v : allVers) {
                    bool exists = false;
                    for (const auto& item : list) {
                        if (item.version == v) { exists = true; break; }
                    }
                    if (!exists) {
                        list.push_back({v, L"", L"winget 历史"});
                    }
                }
                std::sort(list.begin(), list.end(), [](const OnlineVersion& a, const OnlineVersion& b) {
                    return CompareVersionDesc(a.version, b.version);
                });
                msg = L"已加载全部 3.x 历史版本，共 " + std::to_wstring(list.size()) + L" 个版本";
            } else {
                msg += L"；拉取全部历史失败：" + wErr;
            }
        }

        {
            std::lock_guard<std::mutex> lk(g_app.onlineMu);
            g_app.pendingOnline = std::move(list);
            g_app.pendingOnlineMsg = msg;
        }
        if (g_app.hwnd) PostMessageW(g_app.hwnd, WM_APP_ONLINE_READY, 0, 0);
    });
}

int GetSelectedInstalledIndex() {
    HWND hList = GetDlgItem(g_app.hwnd, IDC_LIST_VERSIONS);
    return ListView_GetNextItem(hList, -1, LVNI_SELECTED);
}

bool AcquireUiLock(InstallLock& lock, const std::wstring& dir) {
    std::wstring err;
    if (lock.acquire(dir, err)) return true;
    MessageBoxW(g_app.hwnd, err.c_str(), L"操作已取消", MB_ICONWARNING);
    return false;
}

void HandleActivateSelected() {
    int idx = GetSelectedInstalledIndex();
    if (idx < 0 || idx >= static_cast<int>(g_app.installed.size())) {
        MessageBoxW(g_app.hwnd, L"请先在列表中选择一个已安装的版本。", L"提示", MB_OK | MB_ICONINFORMATION);
        return;
    }
    const auto& info = g_app.installed[static_cast<size_t>(idx)];
    std::wstring dir = GetTargetDirFromUi();
    InstallLock lock;
    if (!AcquireUiLock(lock, dir)) return;

    std::wstring err;
    if (!DeployPortableRuntime(dir, err)) { MessageBoxW(g_app.hwnd, err.c_str(), L"切换失败", MB_ICONERROR); return; }
    ncmp::PortableConfig cfg = ncmp::LoadPortableConfig(dir);
    cfg.activeVersion = info.version;
    if (!ncmp::SavePortableConfig(dir, cfg)) { MessageBoxW(g_app.hwnd, L"保存配置失败", L"切换失败", MB_ICONERROR); return; }
    AppendLogToUi(L"已切换当前激活版本为：" + info.version);
    RefreshInstalledVersionsUi();
}

void HandleLaunchVersion(bool useSelected) {
    std::wstring dir = GetTargetDirFromUi();
    std::wstring launcher = dir + L"\\NCMPortable.exe";
    if (!SafeRoot(dir)) { MessageBoxW(g_app.hwnd, L"无效的便携目录", L"启动失败", MB_ICONERROR); return; }
    if (!ncmp::FileExistsW(launcher)) {
        std::wstring err;
        InstallLock lock;
        if (!AcquireUiLock(lock, dir)) return;
        if (!DeployPortableRuntime(dir, err)) {
            MessageBoxW(g_app.hwnd, (L"启动器不存在且释放失败：\n" + err).c_str(), L"错误", MB_OK | MB_ICONERROR);
            return;
        }
    }
    std::wstring args;
    if (useSelected) {
        int idx = GetSelectedInstalledIndex();
        if (idx < 0 || idx >= static_cast<int>(g_app.installed.size())) {
            MessageBoxW(g_app.hwnd, L"请先选择一个已安装的版本。", L"提示", MB_OK | MB_ICONINFORMATION);
            return;
        }
        const auto& info = g_app.installed[static_cast<size_t>(idx)];
        args = L"--version \"" + info.version + L"\"";
    }
    ShellExecuteW(g_app.hwnd, L"open", launcher.c_str(), args.empty() ? nullptr : args.c_str(), dir.c_str(), SW_SHOWNORMAL);
    AppendLogToUi(useSelected ? (L"已临时启动选中版本：" + args) : L"已启动当前激活版本的网易云。");
}

void HandleDeleteSelected() {
    int idx = GetSelectedInstalledIndex();
    if (idx < 0 || idx >= static_cast<int>(g_app.installed.size())) {
        MessageBoxW(g_app.hwnd, L"请先选择一个要删除的版本。", L"提示", MB_OK | MB_ICONINFORMATION);
        return;
    }
    const auto& info = g_app.installed[static_cast<size_t>(idx)];
    int r = MessageBoxW(
        g_app.hwnd,
        (L"确定要删除版本 " + info.version + L" 吗？\n（不会删除共享的 Data 与 BetterNCM 插件数据）").c_str(),
        L"确认删除",
        MB_YESNO | MB_ICONWARNING
    );
    if (r != IDYES) return;

    std::wstring dir = GetTargetDirFromUi();
    InstallLock lock;
    if (!AcquireUiLock(lock, dir)) return;

    const auto tomb = dir + L"\\versions\\_removed_" + std::to_wstring(GetTickCount64());
    if (info.dir != dir + L"\\versions\\" + info.version || !PlainTree(info.dir) || !MoveFileW(info.dir.c_str(), tomb.c_str())) {
        MessageBoxW(g_app.hwnd, L"删除失败，可能有文件正被占用。", L"错误", MB_OK | MB_ICONERROR);
        return;
    }

    ncmp::PortableConfig cfg = ncmp::LoadPortableConfig(dir);
    if (ToLowerW(cfg.activeVersion) == ToLowerW(info.version)) {
        auto rest = ncmp::ListInstalledVersions(dir);
        std::sort(rest.begin(), rest.end(), CompareVersionDesc);
        cfg.activeVersion = rest.empty() ? L"" : rest.front();
        if (!ncmp::SavePortableConfig(dir, cfg)) {
            auto msg = MoveFileW(tomb.c_str(), info.dir.c_str()) ? std::wstring(L"保存失败，已恢复原版本") :
                L"保存失败，请手动恢复：" + tomb;
            MessageBoxW(g_app.hwnd, msg.c_str(), L"删除失败", MB_ICONERROR);
            return;
        }
    }
    if (!DeleteDirectoryRecursive(tomb)) AppendLogToUi(L"待清理目录：" + tomb);
    AppendLogToUi(L"已删除版本：" + info.version);
    RefreshInstalledVersionsUi();
}

void HandleRepairBetterNcm() {
    if (g_app.busy) return;
    int idx = GetSelectedInstalledIndex();
    if (idx < 0 || idx >= static_cast<int>(g_app.installed.size())) {
        MessageBoxW(g_app.hwnd, L"请先在列表中选择一个已安装版本。", L"提示", MB_OK | MB_ICONINFORMATION);
        return;
    }
    std::wstring dir = GetTargetDirFromUi();
    InstalledVersionInfo targetInfo = g_app.installed[static_cast<size_t>(idx)];
    if (targetInfo.dir != dir + L"\\versions\\" + targetInfo.version || !ncmp::PlainPath(targetInfo.dir) ||
        CompareVersionDesc(L"14.40.0.0", ReadPeFileVersion(targetInfo.dir + L"\\msvcp140.dll"))) {
        MessageBoxW(g_app.hwnd, L"请检查版本目录并安装 VC++ x64 14.40 以上运行库，再重新安装此版本。", L"无法修复", MB_ICONERROR);
        return;
    }
    std::wstring mirror = GetSelectedMirrorFromUi();

    g_app.busy = true;
    g_app.cancelRequested = false;
    SetControlsEnabled(false);
    if (g_app.worker.joinable()) g_app.worker.join();
    g_app.worker = std::thread([dir, targetInfo, mirror]() {
        std::wstring err;
        InstallLock repairLock;
        bool ok = repairLock.acquire(dir, err) && InstallBetterNcmCore(
            dir, targetInfo.dir, mirror, true,
            PostLog, PostProgress, &g_app.cancelRequested, err);
        auto* msg = new std::wstring(ok ? (L"已更新 BetterNCM 1.3.4 (x64) 至主动注入模式（无 msimg32.dll）。") : err);
        PostMessageW(g_app.hwnd, WM_APP_TASK_DONE, ok ? 1 : 0, reinterpret_cast<LPARAM>(msg));
    });
}

void HandleStartInstall() {
    if (g_app.busy) return;
    std::wstring dir = GetTargetDirFromUi();
    if (dir.empty()) {
        MessageBoxW(g_app.hwnd, L"请先指定安装目录。", L"提示", MB_OK | MB_ICONWARNING);
        return;
    }

    wchar_t customBuf[2048] = {0};
    GetDlgItemTextW(g_app.hwnd, IDC_EDIT_CUSTOM_URL, customBuf, 2048);
    std::wstring customInput = TrimW(customBuf);

    std::wstring prefVer, dlUrl, localPath;
    bool needWingetResolve = false;

    if (!customInput.empty()) {
        if (customInput.compare(0, 8, L"https://") == 0) {
            dlUrl = customInput;
            prefVer = ExtractVersionFromText(customInput);
        } else if (ncmp::FileExistsW(customInput)) {
            localPath = customInput;
            prefVer = ExtractVersionFromText(customInput);
        } else {
            MessageBoxW(g_app.hwnd, L"手动输入既不是有效的 HTTPS 链接，也不是存在的本地文件路径。", L"输入错误", MB_OK | MB_ICONWARNING);
            return;
        }
    } else {
        HWND hCombo = GetDlgItem(g_app.hwnd, IDC_COMBO_ONLINE);
        int sel = static_cast<int>(SendMessageW(hCombo, CB_GETCURSEL, 0, 0));
        if (sel < 0 || sel >= static_cast<int>(g_app.onlineVersions.size())) {
            MessageBoxW(g_app.hwnd, L"请选择一个在线版本，或填写手动链接/本地安装包。", L"提示", MB_OK | MB_ICONWARNING);
            return;
        }
        const auto& ov = g_app.onlineVersions[static_cast<size_t>(sel)];
        prefVer = ov.version;
        dlUrl = ov.url;
        needWingetResolve = dlUrl.empty();
    }

    bool autoBncm = (IsDlgButtonChecked(g_app.hwnd, IDC_CHK_AUTO_BNCM) == BST_CHECKED);
    if (ncmp::HasNonAscii(dir)) {
        std::wstring warn = L"检测到安装目录包含中文或非 ASCII 字符：\n" + dir +
            L"\n\nBetterNCM 插件解压组件不支持中文路径，会导致插件商店（PluginMarket）及所有 .plugin 插件无法加载。\n"
            L"强烈建议改用纯英文路径（例如 D:\\NCMPortable）。\n\n是否仍要继续安装到此目录？";
        if (MessageBoxW(g_app.hwnd, warn.c_str(), L"路径兼容性提示", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
            return;
        }
    }
    std::wstring mirror = GetSelectedMirrorFromUi();

    g_app.busy = true;
    g_app.cancelRequested = false;
    SetControlsEnabled(false);
    g_app.progressPct = 0;
    g_app.statusText = L"准备中...";
    InvalidateRect(g_app.hwnd, nullptr, FALSE);

    if (g_app.worker.joinable()) g_app.worker.join();
    g_app.worker = std::thread([dir, prefVer, dlUrl, localPath, needWingetResolve, autoBncm, mirror]() {
        std::wstring installedVer, err;
        bool ok = RunInstallPipeline(
            dir, prefVer, dlUrl, localPath, needWingetResolve, autoBncm, mirror,
            PostLog, PostProgress, &g_app.cancelRequested, installedVer, err);
        auto* msg = new std::wstring(ok ? (L"版本 " + installedVer + L" 安装成功并已设为当前激活版本。") : err);
        PostMessageW(g_app.hwnd, WM_APP_TASK_DONE, ok ? 1 : 0, reinterpret_cast<LPARAM>(msg));
    });
}

void HandleBrowseDir() {
    BROWSEINFOW bi = {};
    bi.hwndOwner = g_app.hwnd;
    bi.lpszTitle = L"选择 NCMPortable 安装/管理目录";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (pidl) {
        wchar_t path[MAX_PATH * 2] = {0};
        if (SHGetPathFromIDListW(pidl, path)) {
            SetDlgItemTextW(g_app.hwnd, IDC_EDIT_DIR, path);
            RefreshInstalledVersionsUi();
            if (ncmp::HasNonAscii(path)) {
                AppendLogToUi(L"[警告] 目录含中文或非 ASCII 字符，BetterNCM 插件商店及 .plugin 插件将无法加载，建议改用纯英文路径。");
            }
        }
        CoTaskMemFree(pidl);
    }
}

void HandleBrowseLocalInstaller() {
    wchar_t fileBuf[MAX_PATH * 2] = {0};
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_app.hwnd;
    ofn.lpstrFilter = L"网易云安装包 (*.exe;*.7z)\0*.exe;*.7z\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = MAX_PATH * 2;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) {
        SetDlgItemTextW(g_app.hwnd, IDC_EDIT_CUSTOM_URL, fileBuf);
    }
}

enum FlatBtnStyle : int {
    BTN_SECONDARY = 0,
    BTN_PRIMARY = 1,
    BTN_SOFT_ACCENT = 2,
    BTN_DANGER = 3,
};

constexpr COLORREF CLR_CANVAS = RGB(244, 246, 249);
constexpr COLORREF CLR_CARD = RGB(255, 255, 255);
constexpr COLORREF CLR_LOG_BG = RGB(248, 250, 252);
constexpr COLORREF CLR_TEXT_MAIN = RGB(27, 32, 40);
constexpr COLORREF CLR_TEXT_MUTED = RGB(107, 114, 128);
constexpr COLORREF CLR_TEXT_LOG = RGB(51, 65, 85);

void AddRoundRectPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    float d = r * 2.0f;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void DrawRoundBox(Gdiplus::Graphics& g, float x, float y, float w, float h, float r,
                  Gdiplus::Color fill, Gdiplus::Color border, float borderW = 1.0f) {
    Gdiplus::GraphicsPath path;
    AddRoundRectPath(path, x, y, w, h, r);
    Gdiplus::SolidBrush br(fill);
    g.FillPath(&br, &path);
    if (borderW > 0.0f && border.GetA() > 0) {
        Gdiplus::Pen pen(border, borderW);
        g.DrawPath(&pen, &path);
    }
}

LRESULT CALLBACK FlatButtonSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                        UINT_PTR, DWORD_PTR) {
    switch (msg) {
        case WM_MOUSEMOVE: {
            if (!g_app.btnHover[hwnd]) {
                g_app.btnHover[hwnd] = true;
                TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            break;
        }
        case WM_MOUSELEAVE:
            g_app.btnHover[hwnd] = false;
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case WM_ERASEBKGND:
            return 1;
        case WM_NCDESTROY:
            g_app.btnHover.erase(hwnd);
            g_app.btnStyles.erase(hwnd);
            break;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void DrawFlatButton(const DRAWITEMSTRUCT* dis) {
    HWND hwnd = dis->hwndItem;
    RECT rc = dis->rcItem;
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    HDC memDc = CreateCompatibleDC(dis->hDC);
    HBITMAP bmp = CreateCompatibleBitmap(dis->hDC, w, h);
    HGDIOBJ oldBmp = SelectObject(memDc, bmp);

    Gdiplus::Graphics g(memDc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.Clear(Gdiplus::Color(255, 255, 255, 255));

    bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    bool pressed = (dis->itemState & ODS_SELECTED) != 0;
    bool hovered = !disabled && g_app.btnHover[hwnd];
    int style = g_app.btnStyles.count(hwnd) ? g_app.btnStyles[hwnd] : BTN_SECONDARY;

    Gdiplus::Color bg, border;
    COLORREF txtClr = CLR_TEXT_MAIN;

    if (disabled) {
        bg = Gdiplus::Color(255, 243, 245, 248);
        border = Gdiplus::Color(255, 229, 233, 239);
        txtClr = RGB(156, 163, 175);
    } else if (style == BTN_PRIMARY) {
        bg = pressed ? Gdiplus::Color(255, 190, 38, 38)
           : hovered ? Gdiplus::Color(255, 214, 48, 48)
                     : Gdiplus::Color(255, 232, 62, 62);
        border = bg;
        txtClr = RGB(255, 255, 255);
    } else if (style == BTN_SOFT_ACCENT) {
        bg = pressed ? Gdiplus::Color(255, 253, 218, 218)
           : hovered ? Gdiplus::Color(255, 254, 228, 228)
                     : Gdiplus::Color(255, 255, 242, 242);
        border = Gdiplus::Color(255, 245, 194, 194);
        txtClr = RGB(214, 48, 48);
    } else if (style == BTN_DANGER) {
        bg = pressed ? Gdiplus::Color(255, 254, 226, 226)
           : hovered ? Gdiplus::Color(255, 255, 241, 242)
                     : Gdiplus::Color(255, 255, 255, 255);
        border = Gdiplus::Color(255, 242, 198, 198);
        txtClr = RGB(207, 34, 46);
    } else {
        bg = pressed ? Gdiplus::Color(255, 230, 235, 242)
           : hovered ? Gdiplus::Color(255, 243, 246, 250)
                     : Gdiplus::Color(255, 255, 255, 255);
        border = hovered ? Gdiplus::Color(255, 196, 205, 218) : Gdiplus::Color(255, 216, 222, 230);
        txtClr = CLR_TEXT_MAIN;
    }

    DrawRoundBox(g, 0.5f, 0.5f, static_cast<float>(w) - 1.5f, static_cast<float>(h) - 1.5f,
                 static_cast<float>(S(6)), bg, border, 1.0f);

    wchar_t text[128] = {0};
    GetWindowTextW(hwnd, text, 128);
    SetBkMode(memDc, TRANSPARENT);
    SetTextColor(memDc, txtClr);
    HFONT f = (style == BTN_PRIMARY || style == BTN_SOFT_ACCENT) ? g_app.fontBold : g_app.font;
    HGDIOBJ oldFont = SelectObject(memDc, f);
    RECT trc = {0, 0, w, h};
    DrawTextW(memDc, text, -1, &trc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(memDc, oldFont);

    BitBlt(dis->hDC, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
    SelectObject(memDc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDc);
}

HWND MakeCtrl(const wchar_t* cls, const wchar_t* text, DWORD style, DWORD exStyle,
              int x, int y, int w, int h, HWND parent, int id, HFONT customFont = nullptr) {
    HWND ctrl = CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style,
                                S(x), S(y), S(w), S(h), parent,
                                reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                GetModuleHandleW(nullptr), nullptr);
    SendMessageW(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(customFont ? customFont : g_app.font), TRUE);
    return ctrl;
}

HWND MakeFlatBtn(const wchar_t* text, int x, int y, int w, int h, HWND parent, int id,
                 FlatBtnStyle style = BTN_SECONDARY) {
    HWND btn = MakeCtrl(L"BUTTON", text, BS_OWNERDRAW | WS_TABSTOP, 0, x, y, w, h, parent, id);
    g_app.btnStyles[btn] = style;
    SetWindowSubclass(btn, FlatButtonSubclassProc, 1, 0);
    return btn;
}

void PaintMainWindow(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT cr;
    GetClientRect(hwnd, &cr);
    int w = cr.right - cr.left;
    int h = cr.bottom - cr.top;

    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
    HGDIOBJ oldBmp = SelectObject(memDc, bmp);

    Gdiplus::Graphics g(memDc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.Clear(Gdiplus::Color(255, 244, 246, 249));

    const Gdiplus::Color cardFill(255, 255, 255, 255);
    const Gdiplus::Color cardBorder(255, 226, 232, 240);
    const Gdiplus::Color inputBorder(255, 212, 220, 230);
    const Gdiplus::Color logFill(255, 248, 250, 252);
    const float cardR = static_cast<float>(S(10));
    const float inputR = static_cast<float>(S(6));

    // 顶部品牌色点缀条
    DrawRoundBox(g, static_cast<float>(S(18)), static_cast<float>(S(17)),
                 static_cast<float>(S(4)), static_cast<float>(S(34)), static_cast<float>(S(2)),
                 Gdiplus::Color(255, 232, 62, 62), Gdiplus::Color(0, 0, 0, 0), 0.0f);

    // 卡片 1：便携版根目录
    DrawRoundBox(g, static_cast<float>(S(16)), static_cast<float>(S(64)),
                 static_cast<float>(S(748)), static_cast<float>(S(74)), cardR, cardFill, cardBorder);
    DrawRoundBox(g, static_cast<float>(S(30)), static_cast<float>(S(96)),
                 static_cast<float>(S(526)), static_cast<float>(S(30)), inputR, cardFill, inputBorder);

    // 卡片 2：已安装版本管理
    DrawRoundBox(g, static_cast<float>(S(16)), static_cast<float>(S(148)),
                 static_cast<float>(S(748)), static_cast<float>(S(212)), cardR, cardFill, cardBorder);
    DrawRoundBox(g, static_cast<float>(S(30)), static_cast<float>(S(182)),
                 static_cast<float>(S(720)), static_cast<float>(S(124)), inputR, cardFill, cardBorder);

    // 卡片 3：在线安装或导入新版本
    DrawRoundBox(g, static_cast<float>(S(16)), static_cast<float>(S(370)),
                 static_cast<float>(S(748)), static_cast<float>(S(154)), cardR, cardFill, cardBorder);
    DrawRoundBox(g, static_cast<float>(S(118)), static_cast<float>(S(440)),
                 static_cast<float>(S(512)), static_cast<float>(S(30)), inputR, cardFill, inputBorder);

    // 卡片 4：进度与运行日志
    DrawRoundBox(g, static_cast<float>(S(16)), static_cast<float>(S(534)),
                 static_cast<float>(S(748)), static_cast<float>(S(130)), cardR, cardFill, cardBorder);
    DrawRoundBox(g, static_cast<float>(S(30)), static_cast<float>(S(568)),
                 static_cast<float>(S(720)), static_cast<float>(S(84)), inputR, logFill, cardBorder);

    // 扁平胶囊进度条
    float barX = static_cast<float>(S(30));
    float barY = static_cast<float>(S(548));
    float barW = static_cast<float>(S(510));
    float barH = static_cast<float>(S(8));
    DrawRoundBox(g, barX, barY, barW, barH, barH * 0.5f,
                 Gdiplus::Color(255, 229, 234, 241), Gdiplus::Color(0, 0, 0, 0), 0.0f);
    if (g_app.progressPct > 0) {
        float fillW = (std::max)(barH, barW * static_cast<float>((std::min)(100, g_app.progressPct)) / 100.0f);
        DrawRoundBox(g, barX, barY, fillW, barH, barH * 0.5f,
                     Gdiplus::Color(255, 232, 62, 62), Gdiplus::Color(0, 0, 0, 0), 0.0f);
    }

    // 文本绘制（顶部标题、卡片标题、进度状态文本）
    SetBkMode(memDc, TRANSPARENT);
    auto drawTxt = [&](const wchar_t* txt, HFONT f, COLORREF clr, int x, int y, int tw, int th, UINT fmt = DT_LEFT | DT_VCENTER | DT_SINGLELINE) {
        HGDIOBJ oldF = SelectObject(memDc, f);
        SetTextColor(memDc, clr);
        RECT r = {S(x), S(y), S(x + tw), S(y + th)};
        DrawTextW(memDc, txt, -1, &r, fmt);
        SelectObject(memDc, oldF);
    };

    drawTxt(L"NCMPortable 多版本管理器", g_app.fontTitle, CLR_TEXT_MAIN, 32, 14, 340, 24);
    drawTxt(L"网易云音乐 3.x (x64) 便携安装与版本切换 · Data 与 BetterNCM 跨版本共享", g_app.fontSub, CLR_TEXT_MUTED, 32, 38, 680, 18);

    drawTxt(L"便携版根目录", g_app.fontBold, CLR_TEXT_MAIN, 30, 72, 200, 20);
    drawTxt(L"已安装版本（双击或点击按钮即可秒切当前版本）", g_app.fontBold, CLR_TEXT_MAIN, 30, 156, 460, 20);
    drawTxt(L"安装或导入网易云 3.x (x64) 新版本", g_app.fontBold, CLR_TEXT_MAIN, 30, 378, 360, 20);
    drawTxt(g_app.statusText.c_str(), g_app.fontSmall, CLR_TEXT_MUTED, 550, 542, 200, 20, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
    SelectObject(memDc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDc);
    EndPaint(hwnd, &ps);
}

void BuildUi(HWND hwnd) {
    // 1. 便携版根目录（输入框放于自绘圆角框内，无 3D 凹陷边）
    MakeCtrl(L"EDIT", g_app.targetDir.c_str(), ES_AUTOHSCROLL | WS_TABSTOP, 0, 38, 102, 510, 19, hwnd, IDC_EDIT_DIR);
    MakeFlatBtn(L"浏览...", 566, 96, 86, 30, hwnd, IDC_BTN_BROWSE_DIR, BTN_SECONDARY);
    MakeFlatBtn(L"打开目录", 660, 96, 90, 30, hwnd, IDC_BTN_OPEN_DIR, BTN_SECONDARY);

    // 2. 已安装版本列表与操作栏
    HWND hList = MakeCtrl(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP,
                          0, 32, 184, 716, 120, hwnd, IDC_LIST_VERSIONS);
    ListView_SetExtendedListViewStyle(hList, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    ListView_SetBkColor(hList, CLR_CARD);
    ListView_SetTextBkColor(hList, CLR_CARD);
    ListView_SetTextColor(hList, CLR_TEXT_MAIN);

    auto addCol = [&](int idx, const wchar_t* title, int width) {
        LVCOLUMNW col = {};
        col.mask = LVCF_TEXT | LVCF_WIDTH;
        col.pszText = const_cast<LPWSTR>(title);
        col.cx = S(width);
        ListView_InsertColumn(hList, idx, &col);
    };
    addCol(0, L"版本号", 160);
    addCol(1, L"状态", 104);
    addCol(2, L"BetterNCM", 102);
    addCol(3, L"安装路径", 332);

    MakeFlatBtn(L"设为当前版本", 30, 316, 134, 32, hwnd, IDC_BTN_ACTIVATE, BTN_SOFT_ACCENT);
    MakeFlatBtn(L"启动当前版本", 174, 316, 134, 32, hwnd, IDC_BTN_LAUNCH_ACTIVE, BTN_PRIMARY);
    MakeFlatBtn(L"临时启动选中", 318, 316, 134, 32, hwnd, IDC_BTN_LAUNCH_SELECTED, BTN_SECONDARY);
    MakeFlatBtn(L"更新 BetterNCM", 462, 316, 144, 32, hwnd, IDC_BTN_REPAIR_BNCM, BTN_SECONDARY);
    MakeFlatBtn(L"删除版本", 616, 316, 134, 32, hwnd, IDC_BTN_DELETE_VER, BTN_DANGER);

    // 3. 在线安装或导入新版本
    MakeCtrl(L"STATIC", L"在线版本", 0, 0, 30, 408, 82, 20, hwnd, 0);
    HWND hOnlineCombo = MakeCtrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 118, 404, 360, 220, hwnd, IDC_COMBO_ONLINE);
    // ComCtl32 v6 默认展开 30 项会导致 67+ 历史版本下拉框过高向上翻折遮挡界面，限制为最多 10 项可见
    SendMessageW(hOnlineCombo, 0x1701 /* CB_SETMINVISIBLE */, 10, 0);
    MakeFlatBtn(L"刷新最新", 488, 404, 106, 28, hwnd, IDC_BTN_REFRESH_ONLINE, BTN_SECONDARY);
    MakeFlatBtn(L"全部历史 (67+)", 602, 404, 148, 28, hwnd, IDC_BTN_LOAD_ALL_HISTORY, BTN_SECONDARY);

    MakeCtrl(L"STATIC", L"链接/本地", 0, 0, 30, 446, 82, 20, hwnd, 0);
    MakeCtrl(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, 0, 126, 446, 496, 19, hwnd, IDC_EDIT_CUSTOM_URL);
    SendDlgItemMessageW(hwnd, IDC_EDIT_CUSTOM_URL, EM_SETCUEBANNER, TRUE,
                        reinterpret_cast<LPARAM>(L"留空则使用上方在线版本；也可粘贴官方 .exe 链接或导入本地安装包"));
    MakeFlatBtn(L"导入本地包...", 638, 440, 112, 30, hwnd, IDC_BTN_BROWSE_LOCAL, BTN_SECONDARY);

    HWND hChk = MakeCtrl(L"BUTTON", L"自动安装 BetterNCM 1.3.4 (x64)", BS_AUTOCHECKBOX | WS_TABSTOP, 0, 30, 486, 236, 24, hwnd, IDC_CHK_AUTO_BNCM);
    ncmp::PortableConfig cfg = ncmp::LoadPortableConfig(g_app.targetDir);
    SendMessageW(hChk, BM_SETCHECK, cfg.autoBetterNcm ? BST_CHECKED : BST_UNCHECKED, 0);

    MakeCtrl(L"STATIC", L"GitHub 源", 0, 0, 276, 489, 76, 20, hwnd, 0);
    HWND hMirror = MakeCtrl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 0, 356, 485, 168, 120, hwnd, IDC_COMBO_MIRROR);
    SendMessageW(hMirror, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"GH-Proxy 国内镜像"));
    SendMessageW(hMirror, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"GitHub 官方直连"));
    SendMessageW(hMirror, CB_SETCURSEL, (cfg.bncmMirror == L"github") ? 1 : 0, 0);

    MakeFlatBtn(L"一键安装此版本", 536, 482, 134, 32, hwnd, IDC_BTN_INSTALL, BTN_PRIMARY);
    HWND hCancel = MakeFlatBtn(L"取消", 678, 482, 72, 32, hwnd, IDC_BTN_CANCEL, BTN_SECONDARY);
    EnableWindow(hCancel, FALSE);

    // 4. 日志区（无 3D 边，置于浅灰圆角容器内）
    MakeCtrl(L"EDIT", L"", ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY | WS_VSCROLL, 0,
             36, 574, 708, 72, hwnd, IDC_EDIT_LOG, g_app.fontSmall);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g_app.hwnd = hwnd;
            BuildUi(hwnd);
            g_app.onlineVersions = GetBuiltinPresetVersions();
            PopulateOnlineCombo();
            RefreshInstalledVersionsUi();
            AppendLogToUi(L"NCMPortable 多版本安装与管理器已就绪（仅支持网易云 3.x x64）。");
            StartFetchOnlineCatalog(false);
            return 0;
        }
        case WM_COMMAND: {
            int id = LOWORD(wp);
            int code = HIWORD(wp);
            if (id == IDC_EDIT_DIR && code == EN_KILLFOCUS) {
                RefreshInstalledVersionsUi();
                return 0;
            }
            switch (id) {
                case IDC_BTN_BROWSE_DIR: HandleBrowseDir(); break;
                case IDC_BTN_OPEN_DIR: {
                    std::wstring d = GetTargetDirFromUi();
                    ncmp::EnsureDirRecursive(d);
                    ShellExecuteW(hwnd, L"open", d.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    break;
                }
                case IDC_BTN_ACTIVATE: HandleActivateSelected(); break;
                case IDC_BTN_LAUNCH_ACTIVE: HandleLaunchVersion(false); break;
                case IDC_BTN_LAUNCH_SELECTED: HandleLaunchVersion(true); break;
                case IDC_BTN_DELETE_VER: HandleDeleteSelected(); break;
                case IDC_BTN_REPAIR_BNCM: HandleRepairBetterNcm(); break;
                case IDC_BTN_REFRESH_ONLINE:
                    AppendLogToUi(L"正在查询网易云官方最新版本...");
                    StartFetchOnlineCatalog(false);
                    break;
                case IDC_BTN_LOAD_ALL_HISTORY:
                    AppendLogToUi(L"正在从 winget-pkgs 拉取全部 3.x 历史版本列表...");
                    StartFetchOnlineCatalog(true);
                    break;
                case IDC_BTN_BROWSE_LOCAL: HandleBrowseLocalInstaller(); break;
                case IDC_BTN_INSTALL: HandleStartInstall(); break;
                case IDC_BTN_CANCEL:
                    g_app.cancelRequested = true;
                    AppendLogToUi(L"正在取消当前任务...");
                    break;
                default: break;
            }
            return 0;
        }
        case WM_NOTIFY: {
            auto* nm = reinterpret_cast<NMHDR*>(lp);
            if (nm && nm->idFrom == IDC_LIST_VERSIONS && nm->code == NM_DBLCLK && !g_app.busy) {
                HandleActivateSelected();
            }
            return 0;
        }
        case WM_APP_LOG: {
            auto* text = reinterpret_cast<std::wstring*>(lp);
            if (text) {
                AppendLogToUi(*text);
                delete text;
            }
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            PaintMainWindow(hwnd);
            return 0;
        case WM_DRAWITEM:
            DrawFlatButton(reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
            return TRUE;
        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            HWND ctrl = reinterpret_cast<HWND>(lp);
            if (GetDlgCtrlID(ctrl) == IDC_EDIT_LOG) {
                SetBkColor(hdc, CLR_LOG_BG);
                SetTextColor(hdc, CLR_TEXT_LOG);
                return reinterpret_cast<LRESULT>(g_app.brushLog);
            }
            SetBkColor(hdc, CLR_CARD);
            SetTextColor(hdc, CLR_TEXT_MUTED);
            return reinterpret_cast<LRESULT>(g_app.brushCard);
        }
        case WM_CTLCOLORBTN: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetBkColor(hdc, CLR_CARD);
            SetTextColor(hdc, CLR_TEXT_MAIN);
            return reinterpret_cast<LRESULT>(g_app.brushCard);
        }
        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetBkColor(hdc, CLR_CARD);
            SetTextColor(hdc, CLR_TEXT_MAIN);
            return reinterpret_cast<LRESULT>(g_app.brushCard);
        }
        case WM_APP_PROGRESS: {
            int pct = static_cast<int>(wp);
            auto* label = reinterpret_cast<std::wstring*>(lp);
            if (pct >= 0) g_app.progressPct = pct;
            if (label) {
                g_app.statusText = *label;
                delete label;
            }
            RECT progRc = {S(24), S(538), S(756), S(564)};
            InvalidateRect(hwnd, &progRc, FALSE);
            return 0;
        }
        case WM_APP_ONLINE_READY: {
            std::wstring msgText;
            {
                std::lock_guard<std::mutex> lk(g_app.onlineMu);
                g_app.onlineVersions = std::move(g_app.pendingOnline);
                msgText = g_app.pendingOnlineMsg;
            }
            PopulateOnlineCombo();
            if (!msgText.empty()) AppendLogToUi(msgText);
            return 0;
        }
        case WM_APP_TASK_DONE: {
            bool ok = (wp != 0);
            auto* msgText = reinterpret_cast<std::wstring*>(lp);
            g_app.busy = false;
            SetControlsEnabled(true);
            g_app.progressPct = ok ? 100 : 0;
            g_app.statusText = ok ? L"完成" : L"已中止/失败";
            InvalidateRect(hwnd, nullptr, FALSE);
            if (msgText) {
                AppendLogToUi((ok ? L"[成功] " : L"[失败] ") + *msgText);
                if (!ok && !g_app.cancelRequested) {
                    MessageBoxW(hwnd, msgText->c_str(), L"操作失败", MB_OK | MB_ICONERROR);
                }
                delete msgText;
            }
            RefreshInstalledVersionsUi();
            return 0;
        }
        case WM_CLOSE: {
            if (g_app.busy) {
                if (MessageBoxW(hwnd, L"任务正在进行中，确定要取消并退出吗？", L"确认退出", MB_YESNO | MB_ICONQUESTION) != IDYES) {
                    return 0;
                }
                g_app.cancelRequested = true;
            }
            DestroyWindow(hwnd);
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

// ── CLI 自动化模式（方便脚本调用与端到端测试） ────────────────────────────────
int RunCliMode(int argc, LPWSTR* argv) {
    std::wstring dir = L"D:\\NCMPortable";
    std::wstring installLocal;
    std::wstring switchVer;
    bool listOnly = false;
    bool autoBncm = true;
    std::wstring mirror = L"github";
    bool invalid = false;

    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--dir" && i + 1 < argc) dir = TrimTrailingSlash(argv[++i]);
        else if (a == L"--install-local" && i + 1 < argc) installLocal = argv[++i];
        else if (a == L"--switch" && i + 1 < argc) switchVer = argv[++i];
        else if (a == L"--list") listOnly = true;
        else if (a == L"--no-bncm") autoBncm = false;
        else if (a == L"--mirror" && i + 1 < argc) mirror = argv[++i];
        else invalid = true;
    }

    std::replace(dir.begin(), dir.end(), L'/', L'\\');
    dir = TrimTrailingSlash(dir);
    auto logStdout = [](const std::wstring& s) {
        HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD mode = 0, n = 0;
        auto line = s + L"\r\n";
        if (GetConsoleMode(out, &mode)) WriteConsoleW(out, line.data(), static_cast<DWORD>(line.size()), &n, nullptr);
        else {
            auto u8 = ncmp::WideToUtf8(line);
            WriteFile(out, u8.data(), static_cast<DWORD>(u8.size()), &n, nullptr);
        }
    };

    if (invalid || int(listOnly) + int(!installLocal.empty()) + int(!switchVer.empty()) != 1) {
        logStdout(L"ERROR: Invalid arguments");
        return 2;
    }
    if (mirror != L"ghproxy" && mirror != L"github") {
        logStdout(L"ERROR: Invalid mirror");
        return 2;
    }
    if (listOnly) {
        auto cfg = ncmp::LoadPortableConfig(dir);
        auto vers = ncmp::ListInstalledVersions(dir);
        logStdout(L"Active: " + (cfg.activeVersion.empty() ? L"(none)" : cfg.activeVersion));
        for (const auto& v : vers) {
            logStdout(L"  - " + v + (v == cfg.activeVersion ? L" [ACTIVE]" : L""));
        }
        return 0;
    }

    if (!switchVer.empty()) {
        InstallLock lock;
        std::wstring error;
        if (!ncmp::ValidVersion(switchVer)) { logStdout(L"ERROR: Invalid version"); return 2; }
        if (!lock.acquire(dir, error)) { logStdout(L"ERROR: " + error); return 2; }
        if (!ncmp::PlainPath(dir + L"\\versions\\" + switchVer + L"\\cloudmusic.exe") || !ncmp::FileExistsW(dir + L"\\versions\\" + switchVer + L"\\cloudmusic.exe")) {
            logStdout(L"ERROR: Version not installed: " + switchVer);
            return 2;
        }
        auto cfg = ncmp::LoadPortableConfig(dir);
        cfg.activeVersion = switchVer;
        if (!ncmp::SavePortableConfig(dir, cfg)) { logStdout(L"ERROR: Failed to save portable.json"); return 1; }
        logStdout(L"Switched activeVersion to: " + switchVer);
        return 0;
    }

    if (!installLocal.empty()) {
        wchar_t full[MAX_PATH];
        DWORD len = GetFullPathNameW(installLocal.c_str(), MAX_PATH, full, nullptr);
        if (!len || len >= MAX_PATH || !ncmp::FileExistsW(full)) {
            logStdout(L"ERROR: Invalid local installer");
            return 1;
        }
        installLocal = full;
        std::atomic<bool> cancel{false};
        std::wstring installedVer, err;
        bool ok = RunInstallPipeline(
            dir, ExtractVersionFromText(installLocal), L"", installLocal, false, autoBncm, mirror,
            logStdout, [](uint64_t, uint64_t) {}, &cancel, installedVer, err);
        if (!ok) {
            logStdout(L"ERROR: " + err);
            return 1;
        }
        logStdout(L"OK: installed " + installedVer);
        return 0;
    }
    return -1;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc > 1) {
        for (int i = 1; i < argc; ++i) {
            std::wstring a = argv[i];
            if (a == L"--install-local" || a == L"--switch" || a == L"--list") {
                HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
                if (!output || output == INVALID_HANDLE_VALUE) AttachConsole(ATTACH_PARENT_PROCESS);
                int code = RunCliMode(argc, argv);
                LocalFree(argv);
                return code;
            }
        }
    }
    if (argv) LocalFree(argv);

    // 确定默认目标目录：若自身位于已有便携目录（含 portable.json 或 versions），默认管理当前目录
    std::wstring selfDir = TrimTrailingSlash(GetDirName(GetSelfExePath()));
    if (ncmp::FileExistsW(selfDir + L"\\portable.json") ||
        ncmp::DirExistsW(selfDir + L"\\versions")) {
        g_app.targetDir = selfDir;
    } else {
        g_app.targetDir = L"D:\\NCMPortable";
    }

    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    Gdiplus::GdiplusStartupInput gdiInput;
    Gdiplus::GdiplusStartup(&g_app.gdiplusToken, &gdiInput, nullptr);

    HDC hdc = GetDC(nullptr);
    g_app.dpiScale = hdc ? (static_cast<float>(GetDeviceCaps(hdc, LOGPIXELSX)) / 96.0f) : 1.0f;
    if (hdc) ReleaseDC(nullptr, hdc);

    g_app.brushBg = CreateSolidBrush(CLR_CANVAS);
    g_app.brushCard = CreateSolidBrush(CLR_CARD);
    g_app.brushLog = CreateSolidBrush(CLR_LOG_BG);

    g_app.font = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    g_app.fontBold = CreateFontW(-S(13), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    g_app.fontTitle = CreateFontW(-S(18), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    g_app.fontSub = CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    g_app.fontSmall = CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hIcon = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                 GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
    wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = g_app.brushBg;
    wc.lpszClassName = L"NCMPortableManagerWindow";
    RegisterClassExW(&wc);

    RECT rc = {0, 0, S(780), S(680)};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&rc, style, FALSE);

    int winW = rc.right - rc.left;
    int winH = rc.bottom - rc.top;
    int scrW = GetSystemMetrics(SM_CXSCREEN);
    int scrH = GetSystemMetrics(SM_CYSCREEN);

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"NCMPortable 多版本管理器",
        style, (scrW - winW) / 2, (scrH - winH) / 2, winW, winH,
        nullptr, nullptr, hInst, nullptr);

    // Win11 标题栏颜色与窗口浅灰底色融合（DWMWA_CAPTION_COLOR = 35）
    COLORREF captionClr = CLR_CANVAS;
    DwmSetWindowAttribute(hwnd, 35, &captionClr, sizeof(captionClr));

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    g_app.cancelRequested = true;
    if (g_app.worker.joinable()) g_app.worker.join();
    if (g_app.catalogThread.joinable()) g_app.catalogThread.join();
    if (g_app.font) DeleteObject(g_app.font);
    if (g_app.fontBold) DeleteObject(g_app.fontBold);
    if (g_app.fontTitle) DeleteObject(g_app.fontTitle);
    if (g_app.fontSub) DeleteObject(g_app.fontSub);
    if (g_app.fontSmall) DeleteObject(g_app.fontSmall);
    if (g_app.brushBg) DeleteObject(g_app.brushBg);
    if (g_app.brushCard) DeleteObject(g_app.brushCard);
    if (g_app.brushLog) DeleteObject(g_app.brushLog);
    if (g_app.gdiplusToken) Gdiplus::GdiplusShutdown(g_app.gdiplusToken);
    return 0;
}
