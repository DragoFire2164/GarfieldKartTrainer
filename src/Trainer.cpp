#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <TlHelp32.h>
#include <CommDlg.h>
#include <ShlObj.h>
#include <Shellapi.h>
#include <Psapi.h>
#include <filesystem>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>
#include <sstream>
#include "Shared.h"

#pragma comment(lib, "Comdlg32.lib")
#pragma comment(lib, "Gdi32.lib")
#pragma comment(lib, "Shell32.lib")
#pragma comment(lib, "Psapi.lib")

namespace fs = std::filesystem;
static HINSTANCE g_instance{};
static HWND g_window{}, g_pathEdit{}, g_status{}, g_detail{}, g_features{}, g_launchButton{};
static HWND g_cheatButtons[3]{}, g_browseButton{}, g_resetButton{}, g_logButton{};
static HBRUSH g_editBrush{}, g_panelBrush{};
static HFONT g_fontBody{}, g_fontSmall{}, g_fontTitle{}, g_fontButton{};
static std::wstring g_logFile, g_lastStatus;
static LONG g_lastDrawnFlags = -1;
static HANDLE g_gameProcess{}, g_mapping{}, g_armedEvent{};
static GKSharedState* g_shared{};
static DWORD g_gamePid{};
static DWORD g_injectFailureStep{};
static DWORD g_injectWinError{};
static bool g_hidden{};
static std::wstring g_configFile;
static constexpr int ID_PATH = 1001;
static constexpr int ID_BROWSE = 1002;
static constexpr int ID_LAUNCH = 1003;
static constexpr int ID_SPEED_BUTTON = 1010;
static constexpr int ID_FREEZE_BUTTON = 1011;
static constexpr int ID_BOOST_BUTTON = 1012;
static constexpr int ID_RESET = 1013;
static constexpr int ID_LOG = 1014;
static constexpr int HK_SPEED = 1;
static constexpr int HK_FREEZE = 2;
static constexpr int HK_BOOST = 3;
static constexpr int HK_RESET = 4;
static constexpr int HK_OVERLAY = 6;

static std::wstring GetConfigFile() {
    wchar_t appData[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", appData, _countof(appData));
    fs::path dir = n ? fs::path(appData) / L"GarfieldKartTrainer" : fs::temp_directory_path() / L"GarfieldKartTrainer";
    std::error_code ec; fs::create_directories(dir, ec);
    g_logFile = (dir / L"trainer.log").wstring();
    return (dir / L"settings.ini").wstring();
}

static void Log(const std::wstring& message) {
    if (g_logFile.empty()) return;
    HANDLE file = CreateFileW(g_logFile.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(file, &size) && size.QuadPart == 0) {
        const wchar_t bom = 0xFEFF; DWORD written{};
        WriteFile(file, &bom, sizeof(bom), &written, nullptr);
    }
    SYSTEMTIME now{}; GetLocalTime(&now);
    wchar_t line[2048]{};
    _snwprintf_s(line, _countof(line), _TRUNCATE, L"[%04u-%02u-%02u %02u:%02u:%02u] %s\r\n",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, message.c_str());
    DWORD written{};
    WriteFile(file, line, static_cast<DWORD>(wcslen(line) * sizeof(wchar_t)), &written, nullptr);
    CloseHandle(file);
}

static void SetDetails(const std::wstring& value) {
    if (g_detail) SetWindowTextW(g_detail, value.c_str());
}

static void RefreshControls() {
    if (g_window) InvalidateRect(g_window, nullptr, FALSE);
    for (HWND button : g_cheatButtons) if (button) InvalidateRect(button, nullptr, FALSE);
}

static std::wstring GetSelectedPath() {
    wchar_t value[MAX_PATH * 4]{};
    GetWindowTextW(g_pathEdit, value, _countof(value));
    return value;
}

static void SetStatus(const std::wstring& value) {
    if (value != g_lastStatus) { Log(L"STATUS: " + value); g_lastStatus = value; }
    if (g_status) SetWindowTextW(g_status, value.c_str());
}

static std::wstring ProcessModulePath(HANDLE process, const wchar_t* moduleName) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetProcessId(process));
    if (snapshot == INVALID_HANDLE_VALUE) return {};
    MODULEENTRY32W entry{}; entry.dwSize = sizeof(entry);
    std::wstring result;
    if (Module32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szModule, moduleName) == 0) { result = entry.szExePath; break; }
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return result;
}

static uintptr_t RemoteLdrLoadDllAddress(HANDLE process) {
    HMODULE localNtdll = GetModuleHandleW(L"ntdll.dll");
    const uintptr_t localBase = reinterpret_cast<uintptr_t>(localNtdll);
    const uintptr_t localProc = localNtdll
        ? reinterpret_cast<uintptr_t>(GetProcAddress(localNtdll, "LdrLoadDll")) : 0;
    if (!localBase || !localProc) return 0;

    // A CREATE_SUSPENDED process has not run its user-mode loader yet, so
    // Toolhelp/PSAPI module enumeration is expected to return an empty list.
    // Native x64 Windows processes map the system ntdll image at the same
    // system-wide address. Verify that the target has the same image and code
    // bytes before using the local export address in the remote process.
    IMAGE_DOS_HEADER remoteDos{};
    SIZE_T read = 0;
    if (!ReadProcessMemory(process, reinterpret_cast<const void*>(localBase),
                           &remoteDos, sizeof(remoteDos), &read) ||
        read != sizeof(remoteDos) || remoteDos.e_magic != IMAGE_DOS_SIGNATURE ||
        remoteDos.e_lfanew <= 0 || remoteDos.e_lfanew > 0x100000) return 0;

    DWORD signature = 0;
    if (!ReadProcessMemory(process,
            reinterpret_cast<const void*>(localBase + static_cast<uintptr_t>(remoteDos.e_lfanew)),
            &signature, sizeof(signature), &read) ||
        read != sizeof(signature) || signature != IMAGE_NT_SIGNATURE) return 0;

    BYTE localCode[16]{}, remoteCode[16]{};
    std::memcpy(localCode, reinterpret_cast<const void*>(localProc), sizeof(localCode));
    if (!ReadProcessMemory(process, reinterpret_cast<const void*>(localProc),
                           remoteCode, sizeof(remoteCode), &read) ||
        read != sizeof(remoteCode) || std::memcmp(localCode, remoteCode, sizeof(localCode)) != 0)
        return 0;
    return localProc;
}
#pragma pack(push, 1)
struct RemoteUnicodeString64 {
    USHORT length;
    USHORT maximumLength;
    ULONG padding;
    ULONGLONG buffer;
};
#pragma pack(pop)
static_assert(sizeof(RemoteUnicodeString64) == 16, "Unexpected x64 UNICODE_STRING layout");

static bool InjectBootstrap(HANDLE process, const std::wstring& dllPath) {
    g_injectFailureStep = 0;
    g_injectWinError = 0;
    if (dllPath.empty() || dllPath.size() > 30000) {
        g_injectFailureStep = 1; g_injectWinError = ERROR_INVALID_PARAMETER; return false;
    }

    const uintptr_t remoteLdrLoadDll = RemoteLdrLoadDllAddress(process);
    if (!remoteLdrLoadDll) {
        g_injectFailureStep = 2;
        g_injectWinError = GetLastError() ? GetLastError() : ERROR_MOD_NOT_FOUND;
        return false;
    }

    // The initial game thread is suspended. A tiny x64 stub invokes ntdll's
    // LdrLoadDll directly, avoiding the need for kernel32/LoadLibraryW to have
    // been initialized in the target process yet.
    std::vector<BYTE> code = {
        0x48, 0x83, 0xEC, 0x28,             // sub rsp, 28h (x64 shadow space/alignment)
        0x48, 0x31, 0xC9,                   // xor rcx, rcx (SearchPath = nullptr)
        0x48, 0x31, 0xD2,                   // xor rdx, rdx (DllCharacteristics = nullptr)
        0x49, 0xB8,                         // mov r8, imm64 (UNICODE_STRING*)
        0,0,0,0,0,0,0,0,
        0x49, 0xB9,                         // mov r9, imm64 (module handle output*)
        0,0,0,0,0,0,0,0,
        0x48, 0xB8,                         // mov rax, imm64 (LdrLoadDll)
        0,0,0,0,0,0,0,0,
        0xFF, 0xD0,                         // call rax
        0x48, 0x83, 0xC4, 0x28,             // add rsp, 28h
        0xC3                                // ret
    };

    constexpr SIZE_T codeCapacity = 64;
    const SIZE_T unicodeOffset = codeCapacity;
    const SIZE_T pathOffset = unicodeOffset + sizeof(RemoteUnicodeString64);
    const SIZE_T pathBytes = (dllPath.size() + 1) * sizeof(wchar_t);
    const SIZE_T moduleOutOffset = pathOffset + pathBytes;
    const SIZE_T totalBytes = moduleOutOffset + sizeof(ULONGLONG);

    BYTE* remoteBlock = static_cast<BYTE*>(VirtualAllocEx(
        process, nullptr, totalBytes, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!remoteBlock) {
        g_injectFailureStep = 3; g_injectWinError = GetLastError(); return false;
    }

    const uintptr_t remoteBase = reinterpret_cast<uintptr_t>(remoteBlock);
    const uintptr_t remoteUnicode = remoteBase + unicodeOffset;
    const uintptr_t remotePath = remoteBase + pathOffset;
    const uintptr_t remoteModuleOut = remoteBase + moduleOutOffset;
    auto write64 = [&code](SIZE_T offset, ULONGLONG value) {
        std::memcpy(code.data() + offset, &value, sizeof(value));
    };
    write64(12, remoteUnicode);
    write64(22, remoteModuleOut);
    write64(32, remoteLdrLoadDll);

    RemoteUnicodeString64 unicode{};
    unicode.length = static_cast<USHORT>(dllPath.size() * sizeof(wchar_t));
    unicode.maximumLength = static_cast<USHORT>(pathBytes);
    unicode.buffer = remotePath;
    const ULONGLONG emptyModule = 0;
    SIZE_T written{};

    bool wrote = WriteProcessMemory(process, remoteBlock, code.data(), code.size(), &written) && written == code.size();
    wrote = wrote && WriteProcessMemory(process, remoteBlock + unicodeOffset, &unicode, sizeof(unicode), &written) && written == sizeof(unicode);
    wrote = wrote && WriteProcessMemory(process, remoteBlock + pathOffset, dllPath.c_str(), pathBytes, &written) && written == pathBytes;
    wrote = wrote && WriteProcessMemory(process, remoteBlock + moduleOutOffset, &emptyModule, sizeof(emptyModule), &written) && written == sizeof(emptyModule);
    if (!wrote || !FlushInstructionCache(process, remoteBlock, code.size())) {
        g_injectFailureStep = 4; g_injectWinError = GetLastError();
        VirtualFreeEx(process, remoteBlock, 0, MEM_RELEASE); return false;
    }

    HANDLE remoteThread = CreateRemoteThread(process, nullptr, 0,
        reinterpret_cast<LPTHREAD_START_ROUTINE>(remoteBlock), nullptr, 0, nullptr);
    if (!remoteThread) {
        g_injectFailureStep = 5; g_injectWinError = GetLastError();
        VirtualFreeEx(process, remoteBlock, 0, MEM_RELEASE); return false;
    }

    const DWORD waitResult = WaitForSingleObject(remoteThread, 20000);
    if (waitResult != WAIT_OBJECT_0) {
        g_injectFailureStep = 6; g_injectWinError = (waitResult == WAIT_FAILED) ? GetLastError() : WAIT_TIMEOUT;
        CloseHandle(remoteThread);
        // Caller terminates the process; keep the remote block valid until then.
        return false;
    }

    DWORD ntStatusBits = 0;
    const bool gotExit = GetExitCodeThread(remoteThread, &ntStatusBits) != FALSE;
    CloseHandle(remoteThread);
    ULONGLONG remoteModule = 0;
    SIZE_T read = 0;
    const bool gotModule = ReadProcessMemory(process, remoteBlock + moduleOutOffset, &remoteModule,
                                              sizeof(remoteModule), &read) && read == sizeof(remoteModule);
    VirtualFreeEx(process, remoteBlock, 0, MEM_RELEASE);
    if (!gotExit || static_cast<LONG>(ntStatusBits) < 0 || !gotModule || remoteModule == 0) {
        g_injectFailureStep = 7;
        g_injectWinError = gotExit ? static_cast<DWORD>(ntStatusBits) : GetLastError();
        return false;
    }

    const std::wstring loadedPath = ProcessModulePath(process, L"GarfieldKartBootstrap.dll");
    if (loadedPath.empty()) {
        g_injectFailureStep = 8; g_injectWinError = ERROR_MOD_NOT_FOUND; return false;
    }
    return true;
}

static bool CreateSharedObjects(DWORD pid, const std::wstring& monoRuntimePath) {
    wchar_t mappingName[96], eventName[96];
    MakeSharedNames(pid, mappingName, _countof(mappingName), eventName, _countof(eventName));
    g_mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(GKSharedState), mappingName);
    if (!g_mapping) return false;
    g_shared = static_cast<GKSharedState*>(MapViewOfFile(g_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(GKSharedState)));
    if (!g_shared) return false;
    ZeroMemory(g_shared, sizeof(*g_shared));
    g_shared->version = GK_SHARED_VERSION;
    if (monoRuntimePath.empty() || monoRuntimePath.size() >= _countof(g_shared->monoRuntimePath)) return false;
    wcsncpy_s(g_shared->monoRuntimePath, monoRuntimePath.c_str(), _TRUNCATE);
    g_armedEvent = CreateEventW(nullptr, TRUE, FALSE, eventName);
    return g_armedEvent != nullptr;
}

static void CloseSharedObjects() {
    if (g_shared) { UnmapViewOfFile(g_shared); g_shared = nullptr; }
    if (g_mapping) { CloseHandle(g_mapping); g_mapping = nullptr; }
    if (g_armedEvent) { CloseHandle(g_armedEvent); g_armedEvent = nullptr; }
}

static std::vector<wchar_t> BuildGameEnvironment() {
    std::vector<std::wstring> entries;
    LPWCH current = GetEnvironmentStringsW();
    if (current) {
        for (const wchar_t* p = current; *p; p += wcslen(p) + 1) {
            const wchar_t* keyStart = p;
            const wchar_t* eq = wcschr(p + (p[0] == L'=' ? 1 : 0), L'=');
            const std::wstring key = eq ? std::wstring(keyStart, eq) : std::wstring(p);
            if (_wcsicmp(key.c_str(), L"SteamAppId") != 0 &&
                _wcsicmp(key.c_str(), L"SteamGameId") != 0) {
                entries.emplace_back(p);
            }
        }
        FreeEnvironmentStringsW(current);
    }
    entries.emplace_back(L"SteamAppId=1085510");
    entries.emplace_back(L"SteamGameId=1085510");

    std::sort(entries.begin(), entries.end(), [](const std::wstring& a, const std::wstring& b) {
        const size_t aEq = a.find(L'=');
        const size_t bEq = b.find(L'=');
        const std::wstring aKey = a.substr(0, aEq);
        const std::wstring bKey = b.substr(0, bEq);
        const int keyCompare = _wcsicmp(aKey.c_str(), bKey.c_str());
        if (keyCompare != 0) return keyCompare < 0;
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });

    std::vector<wchar_t> block;
    for (const auto& entry : entries) {
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

static fs::path FindMonoRuntime(const fs::path& gameExe) {
    const fs::path gameDir = gameExe.parent_path();
    const fs::path runtimeRelative =
        fs::path(L"MonoBleedingEdge") / L"EmbedRuntime" / L"mono-2.0-bdwgc.dll";

    const fs::path namedData = gameDir / (gameExe.stem().wstring() + L"_Data") / runtimeRelative;
    std::error_code ec;
    if (fs::is_regular_file(namedData, ec)) return namedData;

    // Unity sometimes uses a data-folder name that differs slightly from the EXE.
    ec.clear();
    for (fs::directory_iterator it(gameDir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) continue;
        const std::wstring folder = it->path().filename().wstring();
        if (folder.size() >= 5 && folder.compare(folder.size() - 5, 5, L"_Data") == 0) {
            const fs::path candidate = it->path() / runtimeRelative;
            ec.clear();
            if (fs::is_regular_file(candidate, ec)) return candidate;
        }
        ec.clear();
    }

    const fs::path besideData = gameDir / runtimeRelative;
    ec.clear();
    if (fs::is_regular_file(besideData, ec)) return besideData;
    return {};
}

static bool LaunchGame() {
    if (g_gameProcess && WaitForSingleObject(g_gameProcess, 0) == WAIT_TIMEOUT) {
        SetStatus(L"Game is already running through this trainer.");
        return false;
    }
    const std::wstring path = GetSelectedPath();
    Log(L"Launch requested: " + path);
    if (path.empty() || !fs::exists(path)) {
        MessageBoxW(g_window, L"Select Garfield Kart Furious Racing.exe first.", L"Garfield Kart Trainer", MB_ICONWARNING);
        return false;
    }
    if (_wcsicmp(fs::path(path).filename().c_str(), L"Garfield Kart Furious Racing.exe") != 0) {
        if (MessageBoxW(g_window, L"The selected file is not named Garfield Kart Furious Racing.exe. Launch it anyway?",
                        L"Check game executable", MB_ICONQUESTION | MB_YESNO) != IDYES) return false;
    }

    const fs::path monoRuntime = FindMonoRuntime(fs::path(path));
    if (monoRuntime.empty()) {
        MessageBoxW(g_window,
            L"Could not find mono-2.0-bdwgc.dll under the game's *_Data\\MonoBleedingEdge\\EmbedRuntime folder. Verify the game files.",
            L"Mono runtime not found", MB_ICONERROR);
        SetStatus(L"Mono runtime DLL not found in the Unity game data folder.");
        return false;
    }

    wchar_t selfPath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, selfPath, _countof(selfPath));
    fs::path dllPath = fs::path(selfPath).parent_path() / L"GarfieldKartBootstrap.dll";
    if (!fs::exists(dllPath)) {
        MessageBoxW(g_window, L"GarfieldKartBootstrap.dll is missing. Keep it beside the trainer EXE.",
                    L"Trainer files missing", MB_ICONERROR);
        return false;
    }

    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring command = L"\"" + path + L"\"";
    std::vector<wchar_t> mutableCommand(command.begin(), command.end());
    mutableCommand.push_back(L'\0');
    const std::wstring workingDir = fs::path(path).parent_path().wstring();
    std::vector<wchar_t> environment = BuildGameEnvironment();
    // Let Windows finish the initial loader setup. The bootstrap is injected
    // immediately after process creation and preloads the game's Mono runtime.
    DWORD creationFlags = CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED;
    if (!CreateProcessW(path.c_str(), mutableCommand.data(), nullptr, nullptr, FALSE, creationFlags,
                        environment.data(), workingDir.c_str(), &si, &pi)) {
        std::wstringstream ss; ss << L"Windows could not start the game. Error: " << GetLastError();
        SetStatus(ss.str()); return false;
    }

    g_gamePid = pi.dwProcessId;
    g_gameProcess = pi.hProcess;
    if (!CreateSharedObjects(g_gamePid, monoRuntime.wstring())) {
        TerminateProcess(pi.hProcess, 1); CloseHandle(pi.hThread); CloseSharedObjects();
        CloseHandle(pi.hProcess); g_gameProcess = nullptr;
        SetStatus(L"Could not create trainer shared memory."); return false;
    }
    if (!InjectBootstrap(pi.hProcess, dllPath.wstring())) {
        TerminateProcess(pi.hProcess, 1); CloseHandle(pi.hThread); CloseSharedObjects();
        CloseHandle(pi.hProcess); g_gameProcess = nullptr;
        std::wstringstream error;
        error << L"Bootstrap injection failed (step " << g_injectFailureStep
              << L", Windows error " << g_injectWinError << L"). Game was closed.";
        Log(error.str()); SetStatus(error.str()); return false;
    }
    // Keep Unity's entry thread suspended until Mono's profiler is installed.
    const DWORD initWait = WaitForSingleObject(g_armedEvent, 15000);
    const DWORD waitError = (initWait == WAIT_FAILED) ? GetLastError() : 0;
    Log(L"Pre-start profiler wait result: " + std::to_wstring(initWait) +
        L", Windows error: " + std::to_wstring(waitError));

    const LONG initStatus = InterlockedCompareExchange(&g_shared->status, 0, 0);
    const LONG stage = InterlockedCompareExchange(&g_shared->initStage, 0, 0);
    const LONG error = InterlockedCompareExchange(&g_shared->lastError, 0, 0);

    // Resume even when profiler setup fails, so the user can still play normally.
    if (ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
        const DWORD resumeError = GetLastError();
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseSharedObjects();
        CloseHandle(pi.hProcess); g_gameProcess = nullptr;
        SetStatus(L"Could not resume game process. Windows error: " + std::to_wstring(resumeError));
        return false;
    }
    CloseHandle(pi.hThread);
    WritePrivateProfileStringW(L"Game", L"Path", path.c_str(), g_configFile.c_str());
    SetWindowTextW(g_launchButton, L"GAME LAUNCHED");

    if (initWait != WAIT_OBJECT_0) {
        SetStatus(L"PROFILER STARTUP WAIT FAILED — GAME STARTED");
        SetDetails(L"Wait result " + std::to_wstring(initWait) + L", stage " +
                   std::to_wstring(stage) + L", error " + std::to_wstring(error) +
                   L". Open Log for diagnostics.");
    } else if (initStatus == 2) {
        SetStatus(L"MONO PROFILER READY — START AN OFFLINE RACE");
        Log(L"Bootstrap loaded and Mono profiler initialized before game startup.");
    } else if (initStatus < 0) {
        SetStatus(L"PROFILER STARTUP ERROR — CODE " + std::to_wstring(error));
        SetDetails(L"Startup stage " + std::to_wstring(stage) + L". Open Log for diagnostics.");
        Log(L"Profiler startup error " + std::to_wstring(error) + L", stage " + std::to_wstring(stage));
    } else {
        SetStatus(L"GAME LAUNCHED — PROFILER NOT CONFIRMED");
        SetDetails(L"Bootstrap stage " + std::to_wstring(stage) + L". Open Log for diagnostics.");
        Log(L"Bootstrap DLL loaded but profiler readiness was not confirmed.");
    }
    return true;
}

static void BrowseGame() {
    wchar_t path[MAX_PATH * 4]{};
    OPENFILENAMEW ofn{}; ofn.lStructSize = sizeof(ofn); ofn.hwndOwner = g_window;
    ofn.lpstrFilter = L"Garfield Kart executable\0Garfield Kart Furious Racing.exe\0Executables\0*.exe\0All files\0*.*\0\0";
    ofn.lpstrFile = path; ofn.nMaxFile = _countof(path); ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    ofn.lpstrTitle = L"Select Garfield Kart Furious Racing.exe";
    if (GetOpenFileNameW(&ofn)) SetWindowTextW(g_pathEdit, path);
}

static void ToggleCheat(LONG bit) {
    if (!g_shared) { SetStatus(L"Launch the game through this trainer first."); return; }
    InterlockedXor(&g_shared->flags, bit);
}

static std::wstring MakeFeatureText() {
    LONG flags = g_shared ? InterlockedCompareExchange(&g_shared->flags, 0, 0) : 0;
    auto state = [flags](LONG bit) { return (flags & bit) ? L"ON" : L"OFF"; };
    std::wstringstream ss;
    ss << L"F1  Speed x2: " << state(GK_CHEAT_SPEED) << L"\r\n"
       << L"F2  Freeze AI: " << state(GK_CHEAT_FREEZE_AI) << L"\r\n"
       << L"F3  Unlimited boost: " << state(GK_CHEAT_BOOST) << L"\r\n"
       << L"F4  Reset all cheats\r\nF6  Hide / show trainer";
    return ss.str();
}

static LONG CurrentFlags() {
    return g_shared ? InterlockedCompareExchange(&g_shared->flags, 0, 0) : 0;
}

static void UpdateUi() {
    if (!g_gameProcess) {
        SetDetails(L"Select Launch Game to start a session. Hotkeys are global.");
        const LONG flags = CurrentFlags();
        if (flags != g_lastDrawnFlags) { g_lastDrawnFlags = flags; RefreshControls(); }
        return;
    }
    DWORD exitCode{};
    if (!GetExitCodeProcess(g_gameProcess, &exitCode) || exitCode != STILL_ACTIVE) {
        SetStatus(L"GAME CLOSED");
        SetDetails(L"Select Launch Game to start another session.");
        SetWindowTextW(g_launchButton, L"LAUNCH GAME");
        CloseHandle(g_gameProcess); g_gameProcess = nullptr;
        CloseSharedObjects();
        g_lastDrawnFlags = -1;
        RefreshControls();
        return;
    }
    if (!g_shared) return;
    const LONG state = InterlockedCompareExchange(&g_shared->status, 0, 0);
    if (state < 0) {
        const LONG error = InterlockedCompareExchange(&g_shared->lastError, 0, 0);
        const LONG stage = InterlockedCompareExchange(&g_shared->initStage, 0, 0);
        SetStatus(L"PROFILER INITIALIZATION ERROR — CODE " + std::to_wstring(error));
        SetDetails(L"Startup stage " + std::to_wstring(stage) + L". Open Log for diagnostics.");
    } else if (state == 0 || state == 1) {
        const LONG stage = InterlockedCompareExchange(&g_shared->initStage, 0, 0);
        SetStatus(L"GAME RUNNING — WAITING FOR MONO PROFILER");
        SetDetails(L"Bootstrap stage " + std::to_wstring(stage) + L". Game remains open while it initializes.");
    } else if (state == 2) {
        const LONG player = InterlockedCompareExchange(&g_shared->playerTicks, 0, 0);
        const LONG ai = InterlockedCompareExchange(&g_shared->aiTicks, 0, 0);
        const LONG gearbox = InterlockedCompareExchange(&g_shared->gearboxTicks, 0, 0);
        const LONG kart = InterlockedCompareExchange(&g_shared->kartTicks, 0, 0);
        const LONG boost = InterlockedCompareExchange(&g_shared->boostTicks, 0, 0);
        SetStatus(player > 0 ? L"HOOKS ACTIVE — PLAYER CONTROLLER DETECTED" :
                               L"PROFILER READY — ENTER AN OFFLINE RACE");
        std::wstringstream details;
        details << L"Player " << player << L"   AI " << ai << L"   Gearbox " << gearbox
                << L"   Kart " << kart << L"   Boost " << boost;
        SetDetails(details.str());
    }
    const LONG flags = CurrentFlags();
    if (flags != g_lastDrawnFlags) { g_lastDrawnFlags = flags; RefreshControls(); }
}

static void HandleHotkey(int id) {
    switch (id) {
    case HK_SPEED: ToggleCheat(GK_CHEAT_SPEED); break;
    case HK_FREEZE: ToggleCheat(GK_CHEAT_FREEZE_AI); break;
    case HK_BOOST: ToggleCheat(GK_CHEAT_BOOST); break;
    case HK_RESET: if (g_shared) InterlockedExchange(&g_shared->flags, 0); break;
    case HK_OVERLAY:
        g_hidden = !g_hidden;
        if (g_hidden) ShowWindow(g_window, SW_HIDE);
        else { ShowWindow(g_window, SW_SHOWNOACTIVATE); SetWindowPos(g_window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); }
        break;
    }
    UpdateUi();
}

static constexpr COLORREF C_BG = RGB(13, 16, 22);
static constexpr COLORREF C_PANEL = RGB(22, 28, 37);
static constexpr COLORREF C_PANEL2 = RGB(29, 36, 47);
static constexpr COLORREF C_ON = RGB(58, 43, 31);
static constexpr COLORREF C_TEXT = RGB(239, 242, 247);
static constexpr COLORREF C_MUTED = RGB(143, 154, 171);
static constexpr COLORREF C_ACCENT = RGB(255, 157, 67);
static constexpr COLORREF C_GREEN = RGB(100, 211, 153);
static constexpr COLORREF C_BORDER = RGB(49, 59, 73);

static void DrawRound(HDC dc, const RECT& rc, COLORREF fill, COLORREF border, int radius = 9) {
    HBRUSH brush = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ oldBrush = SelectObject(dc, brush), oldPen = SelectObject(dc, pen);
    RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);
    SelectObject(dc, oldBrush); SelectObject(dc, oldPen);
    DeleteObject(brush); DeleteObject(pen);
}

static void DrawLabel(HDC dc, const wchar_t* text, int x, int y, int w, int h,
                      COLORREF color, HFONT font, UINT format = DT_LEFT | DT_VCENTER | DT_SINGLELINE) {
    RECT rc{x, y, x + w, y + h};
    SetBkMode(dc, TRANSPARENT); SetTextColor(dc, color);
    HGDIOBJ old = font ? SelectObject(dc, font) : nullptr;
    DrawTextW(dc, text, -1, &rc, format);
    if (old) SelectObject(dc, old);
}

static LONG CurrentFlagsForPaint() {
    return g_shared ? InterlockedCompareExchange(&g_shared->flags, 0, 0) : 0;
}

static void PaintWindow(HWND hwnd) {
    PAINTSTRUCT ps{}; HDC dc = BeginPaint(hwnd, &ps);
    RECT client{}; GetClientRect(hwnd, &client);
    HBRUSH bg = CreateSolidBrush(C_BG); FillRect(dc, &client, bg); DeleteObject(bg);

    DrawRound(dc, RECT{18, 16, 602, 88}, C_PANEL, C_PANEL);
    DrawRound(dc, RECT{30, 29, 74, 73}, C_ACCENT, C_ACCENT, 8);
    DrawLabel(dc, L"GK", 30, 29, 44, 44, C_BG, g_fontTitle, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    DrawLabel(dc, L"GARFIELD KART", 88, 25, 280, 27, C_TEXT, g_fontTitle);
    DrawLabel(dc, L"FURIOUS RACING  /  EXTERNAL TRAINER", 89, 51, 330, 20, C_MUTED, g_fontSmall);
    DrawRound(dc, RECT{454, 39, 584, 65}, C_PANEL2, C_PANEL2);
    DrawLabel(dc, L"OFFLINE MODE", 454, 39, 130, 26, C_GREEN, g_fontSmall, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    DrawLabel(dc, L"GAME EXECUTABLE", 22, 101, 250, 20, C_MUTED, g_fontSmall);
    DrawLabel(dc, L"Select the installed game EXE. The trainer launches it with hooks ready.",
              22, 119, 560, 18, C_MUTED, g_fontSmall);
    DrawLabel(dc, L"SESSION STATUS", 22, 235, 240, 20, C_MUTED, g_fontSmall);
    DrawRound(dc, RECT{18, 257, 602, 333}, C_PANEL, C_BORDER);
    HBRUSH dot = CreateSolidBrush(g_gameProcess ? C_GREEN : C_ACCENT);
    RECT dotRc{32, 278, 42, 288}; FillRect(dc, &dotRc, dot); DeleteObject(dot);

    DrawLabel(dc, L"GAMEPLAY MODIFIERS", 22, 348, 250, 20, C_MUTED, g_fontSmall);
    DrawLabel(dc, L"Click a card or use its hotkey while the game is focused.",
              245, 348, 350, 20, C_MUTED, g_fontSmall, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    DrawLabel(dc, L"F6  HIDE / SHOW WINDOW", 22, 520, 390, 18, C_MUTED, g_fontSmall);
    EndPaint(hwnd, &ps);
}

static void DrawButton(const DRAWITEMSTRUCT* item) {
    if (!item || !item->hwndItem) return;
    HDC dc = item->hDC; RECT rc = item->rcItem;
    const int id = static_cast<int>(item->CtlID);
    const bool pressed = (item->itemState & ODS_SELECTED) != 0;
    if (id == ID_LAUNCH) {
        DrawRound(dc, rc, pressed ? RGB(222, 128, 48) : C_ACCENT, C_ACCENT, 9);
        DrawLabel(dc, L"LAUNCH GAME", rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                  C_BG, g_fontButton, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return;
    }
    if (id == ID_BROWSE || id == ID_RESET || id == ID_LOG) {
        wchar_t label[128]{}; GetWindowTextW(item->hwndItem, label, _countof(label));
        DrawRound(dc, rc, pressed ? C_ON : C_PANEL2, C_BORDER, 8);
        DrawLabel(dc, label, rc.left + 6, rc.top, rc.right - rc.left - 12, rc.bottom - rc.top,
                  id == ID_RESET ? C_TEXT : C_MUTED, g_fontButton, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return;
    }
    const LONG flags = CurrentFlagsForPaint();
    LONG bit{}; const wchar_t* key = L""; const wchar_t* title = L""; const wchar_t* sub = L"";
    if (id == ID_SPEED_BUTTON) { bit = GK_CHEAT_SPEED; key = L"F1"; title = L"SPEED x2"; sub = L"Double speed + acceleration"; }
    if (id == ID_FREEZE_BUTTON) { bit = GK_CHEAT_FREEZE_AI; key = L"F2"; title = L"FREEZE AI"; sub = L"Stop rival karts"; }
    if (id == ID_BOOST_BUTTON) { bit = GK_CHEAT_BOOST; key = L"F3"; title = L"FULL BOOST"; sub = L"Keep boost charge full"; }
    const bool enabled = (flags & bit) != 0;
    DrawRound(dc, rc, enabled ? C_ON : C_PANEL2, enabled ? C_ACCENT : C_BORDER, 9);
    DrawLabel(dc, key, rc.left + 13, rc.top + 7, 42, 18, C_ACCENT, g_fontButton);
    DrawLabel(dc, enabled ? L"ON" : L"OFF", rc.right - 58, rc.top + 7, 42, 18,
              enabled ? C_GREEN : C_MUTED, g_fontSmall, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    DrawLabel(dc, title, rc.left + 13, rc.top + 28, rc.right - rc.left - 26, 22, C_TEXT, g_fontButton);
    DrawLabel(dc, sub, rc.left + 13, rc.top + 52, rc.right - rc.left - 26, 17, C_MUTED, g_fontSmall);
}

static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        g_editBrush = CreateSolidBrush(C_PANEL2); g_panelBrush = CreateSolidBrush(C_PANEL);
        g_fontBody = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        g_fontSmall = CreateFontW(-12, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        g_fontTitle = CreateFontW(-21, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI Semibold");
        g_fontButton = CreateFontW(-14, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI Semibold");

        g_pathEdit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
            22, 143, 438, 36, hwnd, (HMENU)(INT_PTR)ID_PATH, g_instance, nullptr);
        g_browseButton = CreateWindowW(L"BUTTON", L"BROWSE", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
            470, 143, 126, 36, hwnd, (HMENU)(INT_PTR)ID_BROWSE, g_instance, nullptr);
        g_launchButton = CreateWindowW(L"BUTTON", L"LAUNCH GAME", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
            22, 190, 574, 42, hwnd, (HMENU)(INT_PTR)ID_LAUNCH, g_instance, nullptr);
        g_status = CreateWindowW(L"STATIC", L"READY — SELECT THE GAME EXECUTABLE",
            WS_CHILD | WS_VISIBLE | SS_LEFT, 53, 270, 530, 24, hwnd, nullptr, g_instance, nullptr);
        g_detail = CreateWindowW(L"STATIC", L"Launch the game here, then enter an offline race.",
            WS_CHILD | WS_VISIBLE | SS_LEFT, 53, 296, 530, 20, hwnd, nullptr, g_instance, nullptr);
        g_cheatButtons[0] = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
            22, 376, 181, 82, hwnd, (HMENU)(INT_PTR)ID_SPEED_BUTTON, g_instance, nullptr);
        g_cheatButtons[1] = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
            218, 376, 181, 82, hwnd, (HMENU)(INT_PTR)ID_FREEZE_BUTTON, g_instance, nullptr);
        g_cheatButtons[2] = CreateWindowW(L"BUTTON", L"", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
            414, 376, 182, 82, hwnd, (HMENU)(INT_PTR)ID_BOOST_BUTTON, g_instance, nullptr);
        g_resetButton = CreateWindowW(L"BUTTON", L"F4   RESET ALL MODIFIERS",
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 22, 472, 574, 36, hwnd, (HMENU)(INT_PTR)ID_RESET, g_instance, nullptr);
        g_logButton = CreateWindowW(L"BUTTON", L"OPEN LOG",
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 496, 518, 100, 28, hwnd, (HMENU)(INT_PTR)ID_LOG, g_instance, nullptr);

        SendMessageW(g_pathEdit, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
        SendMessageW(g_status, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
        SendMessageW(g_detail, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);
        SendMessageW(g_pathEdit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(10, 10));

        const bool hk1 = RegisterHotKey(hwnd, HK_SPEED, MOD_NOREPEAT, VK_F1) != FALSE;
        const bool hk2 = RegisterHotKey(hwnd, HK_FREEZE, MOD_NOREPEAT, VK_F2) != FALSE;
        const bool hk3 = RegisterHotKey(hwnd, HK_BOOST, MOD_NOREPEAT, VK_F3) != FALSE;
        const bool hk4 = RegisterHotKey(hwnd, HK_RESET, MOD_NOREPEAT, VK_F4) != FALSE;
        const bool hk6 = RegisterHotKey(hwnd, HK_OVERLAY, MOD_NOREPEAT, VK_F6) != FALSE;
        Log(L"Hotkeys registered: F1=" + std::to_wstring(hk1) + L" F2=" + std::to_wstring(hk2) +
            L" F3=" + std::to_wstring(hk3) + L" F4=" + std::to_wstring(hk4) + L" F6=" + std::to_wstring(hk6));
        if (!hk1 || !hk2 || !hk3 || !hk4 || !hk6)
            SetStatus(L"A HOTKEY IS ALREADY IN USE — USE THE BUTTONS OR OPEN THE LOG");

        SetTimer(hwnd, 1, 250, nullptr);
        wchar_t saved[MAX_PATH * 4]{};
        GetPrivateProfileStringW(L"Game", L"Path", L"", saved, _countof(saved), g_configFile.c_str());
        if (*saved) SetWindowTextW(g_pathEdit, saved);
        return 0;
    }
    case WM_PAINT: PaintWindow(hwnd); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wParam; SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, (HWND)lParam == g_status ? C_TEXT : C_MUTED);
        SetBkColor(dc, C_PANEL); return (LRESULT)g_panelBrush;
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)wParam; SetTextColor(dc, C_TEXT); SetBkColor(dc, C_PANEL2);
        return (LRESULT)g_editBrush;
    }
    case WM_DRAWITEM: DrawButton((const DRAWITEMSTRUCT*)lParam); return TRUE;
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case ID_BROWSE: BrowseGame(); break;
        case ID_LAUNCH: LaunchGame(); break;
        case ID_SPEED_BUTTON: ToggleCheat(GK_CHEAT_SPEED); break;
        case ID_FREEZE_BUTTON: ToggleCheat(GK_CHEAT_FREEZE_AI); break;
        case ID_BOOST_BUTTON: ToggleCheat(GK_CHEAT_BOOST); break;
        case ID_RESET: if (g_shared) InterlockedExchange(&g_shared->flags, 0); SetStatus(L"ALL MODIFIERS DISABLED"); break;
        case ID_LOG: ShellExecuteW(hwnd, L"open", g_logFile.c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
        }
        UpdateUi(); RefreshControls(); return 0;
    case WM_HOTKEY: HandleHotkey((int)wParam); return 0;
    case WM_TIMER: UpdateUi(); return 0;
    case WM_CLOSE:
        if (g_shared) InterlockedExchange(&g_shared->flags, 0);
        DestroyWindow(hwnd); return 0;
    case WM_DESTROY:
        KillTimer(hwnd, 1);
        UnregisterHotKey(hwnd, HK_SPEED); UnregisterHotKey(hwnd, HK_FREEZE);
        UnregisterHotKey(hwnd, HK_BOOST); UnregisterHotKey(hwnd, HK_RESET); UnregisterHotKey(hwnd, HK_OVERLAY);
        CloseSharedObjects();
        if (g_gameProcess) CloseHandle(g_gameProcess);
        if (g_editBrush) DeleteObject(g_editBrush); if (g_panelBrush) DeleteObject(g_panelBrush);
        if (g_fontBody) DeleteObject(g_fontBody); if (g_fontSmall) DeleteObject(g_fontSmall);
        if (g_fontTitle) DeleteObject(g_fontTitle); if (g_fontButton) DeleteObject(g_fontButton);
        PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    g_instance = instance;
    g_configFile = GetConfigFile();
    Log(L"Garfield Kart Trainer launched.");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc); wc.hInstance = instance; wc.lpfnWndProc = WindowProc;
    wc.lpszClassName = L"GarfieldKartTrainerWindowV2";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    if (!RegisterClassExW(&wc)) {
        Log(L"RegisterClassExW failed: " + std::to_wstring(GetLastError()));
        return 1;
    }
    g_window = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"Garfield Kart Trainer",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
        80, 80, 640, 600, nullptr, nullptr, instance, nullptr);
    if (!g_window) {
        Log(L"CreateWindowExW failed: " + std::to_wstring(GetLastError()));
        return 2;
    }
    ShowWindow(g_window, show); UpdateWindow(g_window);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message); DispatchMessageW(&message);
    }
    return (int)message.wParam;
}
