#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <string>
#include <vector>

#include "portable_config.h"

namespace {

std::wstring GetDirOfExe() {
    wchar_t buf[MAX_PATH * 2] = {0};
    GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
    std::wstring path(buf);
    size_t pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : path.substr(0, pos);
}

bool InjectDll(HANDLE hProcess, const std::wstring& dllPath) {
    size_t bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    LPVOID mem = VirtualAllocEx(hProcess, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) return false;
    if (!WriteProcessMemory(hProcess, mem, dllPath.c_str(), bytes, nullptr)) {
        VirtualFreeEx(hProcess, mem, 0, MEM_RELEASE);
        return false;
    }
    HMODULE hK32 = GetModuleHandleW(L"kernel32.dll");
    auto pLoadLibraryW = (LPTHREAD_START_ROUTINE)GetProcAddress(hK32, "LoadLibraryW");
    HANDLE hThread = CreateRemoteThread(hProcess, nullptr, 0, pLoadLibraryW, mem, 0, nullptr);
    if (!hThread) {
        VirtualFreeEx(hProcess, mem, 0, MEM_RELEASE);
        return false;
    }
    DWORD code = 0;
    const bool done = WaitForSingleObject(hThread, 8000) == WAIT_OBJECT_0;
    const bool loaded = done && GetExitCodeThread(hThread, &code) && code != 0;
    CloseHandle(hThread);
    if (done) VirtualFreeEx(hProcess, mem, 0, MEM_RELEASE);
    return loaded;
}

std::wstring QuoteArgIfNeeded(const std::wstring& arg) {
    if (arg.find_first_of(L" \t\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    for (wchar_t c : arg) {
        if (c == L'"') out += L"\\\"";
        else out.push_back(c);
    }
    out.push_back(L'"');
    return out;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    std::wstring root = GetDirOfExe();
    std::wstring overrideVersion;
    bool openManager = false;
    std::wstring passThroughArgs;

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            std::wstring a = argv[i];
            if (a == L"--manage" || a == L"--manager") {
                openManager = true;
            } else if ((a == L"--version" || a == L"-v") && i + 1 < argc) {
                overrideVersion = argv[++i];
            } else {
                if (!passThroughArgs.empty()) passThroughArgs += L" ";
                passThroughArgs += QuoteArgIfNeeded(a);
            }
        }
        LocalFree(argv);
    }

    std::wstring managerExe = root + L"\\NCMPortableManager.exe";
    if (openManager && ncmp::FileExistsW(managerExe)) {
        ShellExecuteW(nullptr, L"open", managerExe.c_str(), nullptr, root.c_str(), SW_SHOWNORMAL);
        return 0;
    }

    if (ncmp::FileExistsW(root + L"\\.ncmp.lock")) {
        MessageBoxW(nullptr, L"管理器正在修改此安装，请稍后再试。", L"NCMPortable", MB_ICONWARNING);
        return 4;
    }
    ncmp::PortableConfig cfg = ncmp::LoadPortableConfig(root);
    std::wstring appDir = ncmp::ResolveActiveAppDir(root, cfg, overrideVersion);
    std::wstring ncmExe = appDir.empty() ? L"" : (appDir + L"\\cloudmusic.exe");
    std::wstring hookDll = root + L"\\NCMPortableHook.dll";
    std::wstring dataDir = root + L"\\Data";
    std::wstring localDir = dataDir + L"\\Local";
    std::wstring roamingDir = dataDir + L"\\Roaming";
    std::wstring bncmDir = root + L"\\BetterNCM";
    std::wstring bncmDll = bncmDir + L"\\BetterNCMII.dll";
    bool useDirectBncmInject = ncmp::FileExistsW(bncmDll);

    if (ncmExe.empty() || !ncmp::FileExistsW(ncmExe)) {
        // 若尚未安装任何版本且管理器存在，自动唤起安装/版本管理器
        if (overrideVersion.empty() && ncmp::FileExistsW(managerExe)) {
            ShellExecuteW(nullptr, L"open", managerExe.c_str(), nullptr, root.c_str(), SW_SHOWNORMAL);
            return 0;
        }
        std::wstring msg = L"未找到已安装的网易云版本。\n\n请先运行 NCMPortableManager.exe 安装或切换版本。";
        MessageBoxW(nullptr, msg.c_str(), L"NCMPortable", MB_OK | MB_ICONERROR);
        return 1;
    }

    if (useDirectBncmInject && ncmp::HasNonAscii(root) && passThroughArgs.find(L"--autostart") == std::wstring::npos) {
        std::wstring warn = L"检测到当前便携目录包含中文或非 ASCII 字符：\n" + root +
            L"\n\nBetterNCM 插件解压组件不支持中文路径，插件商店（PluginMarket）及 .plugin 插件将无法加载。\n"
            L"建议将整个便携目录移动到纯英文路径（例如 D:\\NCMPortable）。\n\n是否仍要继续启动？";
        if (MessageBoxW(nullptr, warn.c_str(), L"NCMPortable 路径提示", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
            return 0;
        }
    }

    ncmp::EnsureDirRecursive(dataDir);
    ncmp::EnsureDirRecursive(localDir);
    ncmp::EnsureDirRecursive(roamingDir);
    ncmp::EnsureDirRecursive(bncmDir);

    // 设置便携隔离环境变量（被子进程、NCMPortableHook.dll 及 BetterNCM 继承）
    SetEnvironmentVariableW(L"NCM_PORTABLE_ROOT", root.c_str());
    SetEnvironmentVariableW(L"NCM_PORTABLE_EXE", ncmExe.c_str());
    SetEnvironmentVariableW(L"NCM_PORTABLE_BNCM_DLL", useDirectBncmInject ? bncmDll.c_str() : L"");
    SetEnvironmentVariableW(L"NCM_PORTABLE_LOCAL", localDir.c_str());
    SetEnvironmentVariableW(L"NCM_PORTABLE_ROAMING", roamingDir.c_str());
    SetEnvironmentVariableW(L"LOCALAPPDATA", localDir.c_str());
    SetEnvironmentVariableW(L"APPDATA", roamingDir.c_str());
    SetEnvironmentVariableW(L"BETTERNCM_PROFILE", bncmDir.c_str());

    std::wstring cmd = L"\"" + ncmExe + L"\"";
    if (cfg.cdpPort) cmd += L" --remote-debugging-port=" + std::to_wstring(cfg.cdpPort);
    if (!passThroughArgs.empty()) {
        cmd += L" " + passThroughArgs;
    }

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};

    BOOL ok = CreateProcessW(
        ncmExe.c_str(),
        &cmd[0],
        nullptr,
        nullptr,
        FALSE,
        CREATE_SUSPENDED,
        nullptr,
        appDir.c_str(),
        &si,
        &pi
    );

    if (!ok) {
        MessageBoxW(nullptr, (L"启动网易云失败，错误码：" + std::to_wstring(GetLastError())).c_str(),
                    L"NCMPortable", MB_OK | MB_ICONERROR);
        return 2;
    }

    if (!ncmp::FileExistsW(hookDll) || !InjectDll(pi.hProcess, hookDll)) {
        TerminateProcess(pi.hProcess, 3);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        MessageBoxW(nullptr, L"便携隔离组件加载失败，请使用管理器修复后重试。", L"NCMPortable", MB_ICONERROR);
        return 3;
    }
    if (useDirectBncmInject && !InjectDll(pi.hProcess, bncmDll)) {
        MessageBoxW(nullptr, L"BetterNCM 加载失败，将继续启动便携网易云。", L"NCMPortable", MB_ICONWARNING);
    }

    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}
