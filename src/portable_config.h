#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <string>
#include <vector>

namespace ncmp {

inline bool ValidVersion(const std::wstring& v) {
    if (v.rfind(L"3.", 0) != 0) return false;
    unsigned dots = 0, digits = 0;
    for (auto c : v) {
        if (c == L'.' && digits) { ++dots; digits = 0; }
        else if (c < L'0' || c > L'9' || ++digits > 9) return false;
    }
    return dots == 3 && digits;
}

inline bool HasNonAscii(const std::wstring& s) {
    for (wchar_t c : s) {
        if (c > 0x7F) return true;
    }
    return false;
}

inline bool PlainPath(std::wstring path) {
    for (;;) {
        DWORD a = GetFileAttributesW(path.c_str());
        if (a == INVALID_FILE_ATTRIBUTES) {
            DWORD e = GetLastError();
            if (e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND) return false;
        } else if (a & FILE_ATTRIBUTE_REPARSE_POINT) return false;
        auto pos = path.find_last_of(L"\\/");
        if (pos == std::wstring::npos || pos <= 2) return true;
        path.resize(pos);
    }
}

struct PortableConfig {
    std::wstring activeVersion;
    int cdpPort = 0;
    bool autoBetterNcm = true;
    std::wstring bncmMirror = L"github";  // "ghproxy" | "github"
};

inline std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), &out[0], n, nullptr, nullptr);
    return out;
}

inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &out[0], n);
    return out;
}

inline bool FileExistsW(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

inline bool DirExistsW(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

inline void EnsureDirRecursive(const std::wstring& dir) {
    if (dir.empty() || DirExistsW(dir)) return;
    size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos && pos > 2) {
        EnsureDirRecursive(dir.substr(0, pos));
    }
    CreateDirectoryW(dir.c_str(), nullptr);
}

inline std::string ReadTextFileUtf8(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 4 * 1024 * 1024) {
        CloseHandle(h);
        return {};
    }
    std::string buf(static_cast<size_t>(sz.QuadPart), '\0');
    DWORD got = 0;
    BOOL ok = ReadFile(h, &buf[0], static_cast<DWORD>(buf.size()), &got, nullptr);
    CloseHandle(h);
    if (!ok) return {};
    buf.resize(got);
    return buf;
}

// 同目录写入并刷盘，替换失败时原文件仍可用。
inline bool AtomicWrite(const std::wstring& path, const void* data, DWORD size) {
    const auto tmp = path + L".tmp-" + std::to_wstring(GetCurrentProcessId());
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(h, data, size, &written, nullptr) && written == size && FlushFileBuffers(h);
    CloseHandle(h);
    if (ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    DeleteFileW(tmp.c_str());
    return false;
}

inline std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c >= 0x20) out.push_back(static_cast<char>(c));
                break;
        }
    }
    return out;
}

inline std::string ExtractJsonString(const std::string& json, const std::string& key) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return {};
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return {};
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
    if (pos >= json.size() || json[pos] != '"') return {};
    ++pos;
    std::string out;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '"') break;
        if (c == '\\' && pos < json.size()) {
            char next = json[pos++];
            switch (next) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                default: out.push_back(next); break;
            }
        } else {
            out.push_back(c);
        }
    }
    return out;
}

inline int ExtractJsonInt(const std::string& json, const std::string& key, int fallback) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return fallback;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return fallback;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (pos >= json.size()) return fallback;
    try {
        return std::stoi(json.substr(pos));
    } catch (...) {
        return fallback;
    }
}

inline bool ExtractJsonBool(const std::string& json, const std::string& key, bool fallback) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return fallback;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return fallback;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (json.compare(pos, 4, "true") == 0) return true;
    if (json.compare(pos, 5, "false") == 0) return false;
    return fallback;
}

inline PortableConfig LoadPortableConfig(const std::wstring& rootDir) {
    PortableConfig cfg;
    std::string raw = ReadTextFileUtf8(rootDir + L"\\portable.json");
    if (raw.empty()) return cfg;
    cfg.activeVersion = Utf8ToWide(ExtractJsonString(raw, "activeVersion"));
    cfg.cdpPort = ExtractJsonInt(raw, "cdpPort", 0);
    if (cfg.cdpPort < 1024 || cfg.cdpPort > 65535) cfg.cdpPort = 0;
    cfg.autoBetterNcm = ExtractJsonBool(raw, "autoBetterNcm", true);
    std::string mirror = ExtractJsonString(raw, "bncmMirror");
    if (mirror == "github" || mirror == "ghproxy") {
        cfg.bncmMirror = Utf8ToWide(mirror);
    }
    return cfg;
}

inline bool SavePortableConfig(const std::wstring& rootDir, const PortableConfig& cfg) {
    EnsureDirRecursive(rootDir);
    std::string json = "{\n"
        "  \"activeVersion\": \"" + JsonEscape(WideToUtf8(cfg.activeVersion)) + "\",\n"
        "  \"cdpPort\": " + std::to_string(cfg.cdpPort) + ",\n"
        "  \"autoBetterNcm\": " + std::string(cfg.autoBetterNcm ? "true" : "false") + ",\n"
        "  \"bncmMirror\": \"" + JsonEscape(WideToUtf8(cfg.bncmMirror)) + "\"\n"
        "}\n";
    return AtomicWrite(rootDir + L"\\portable.json", json.data(), static_cast<DWORD>(json.size()));
}

inline std::vector<std::wstring> ListInstalledVersions(const std::wstring& rootDir) {
    std::vector<std::wstring> out;
    std::wstring verRoot = rootDir + L"\\versions";
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW((verRoot + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        std::wstring name = fd.cFileName;
        if (!ValidVersion(name) || !PlainPath(verRoot + L"\\" + name + L"\\cloudmusic.exe")) continue;
        if (FileExistsW(verRoot + L"\\" + name + L"\\cloudmusic.exe")) {
            out.push_back(name);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

// 解析当前应启动的网易云版本目录：
// 1. 优先使用显式传入的 overrideVersion（如 --version 3.1.44.205670）
// 2. 其次使用 portable.json 中的 activeVersion
// 3. 若不存在则尝试 versions\ 下最后一个已安装版本
inline std::wstring ResolveActiveAppDir(const std::wstring& rootDir, const PortableConfig& cfg,
                                        const std::wstring& overrideVersion = L"") {
    if (!overrideVersion.empty()) {
        std::wstring cand = rootDir + L"\\versions\\" + overrideVersion;
        if (ValidVersion(overrideVersion) && PlainPath(cand + L"\\cloudmusic.exe") &&
            FileExistsW(cand + L"\\cloudmusic.exe")) return cand;
        return L"";
    }
    if (ValidVersion(cfg.activeVersion)) {
        std::wstring cand = rootDir + L"\\versions\\" + cfg.activeVersion;
        if (PlainPath(cand + L"\\cloudmusic.exe") && FileExistsW(cand + L"\\cloudmusic.exe")) return cand;
    }
    auto installed = ListInstalledVersions(rootDir);
    if (!installed.empty()) {
        return rootDir + L"\\versions\\" + installed.back();
    }
    return L"";
}

}  // namespace ncmp
