#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <TlHelp32.h>
#include <CommDlg.h>
#include <ShlObj.h>
#include <Psapi.h>
#include <filesystem>
#include <algorithm>
#include <string>
#include <vector>
#include <sstream>
#include "Shared.h"

#pragma comment(lib, "Comdlg32.lib")
#pragma comment(lib, "Shell32.lib")
#pragma comment(lib, "Psapi.lib")

namespace fs = std::filesystem;
static HINSTANCE g_instance{};
static HWND g_window{}, g_pathEdit{}, g_status{}, g_features{}, g_launchButton{};
static HANDLE g_gameProcess{}, g_mapping{}, g_armedEvent{};
static GKSharedState* g_shared{};
static DWORD g_gamePid{};
static bool g_hidden{};
static std::wstring g_configFile;
static constexpr int ID_PATH = 1001;
static constexpr int ID_BROWSE = 1002;
static constexpr int ID_LAUNCH = 1003;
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
    return (dir / L"settings.ini").wstring();
}

static std::wstring GetSelectedPath() {
    wchar_t value[MAX_PATH * 4]{};
    GetWindowTextW(g_pathEdit, value, _countof(value));
    return value;
}

static void SetStatus(const std::wstring& value) {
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

static uintptr_t RemoteLoadLibraryAddress(HANDLE process) {
    auto localProc = reinterpret_cast<uintptr_t>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
    if (!localProc) return 0;
    HMODULE localOwner{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(localProc), &localOwner)) return 0;
    wchar_t ownerPath[MAX_PATH]{};
    if (!GetModuleFileNameW(localOwner, ownerPath, _countof(ownerPath))) return 0;
    const wchar_t* ownerName = wcsrchr(ownerPath, L'\\');
    ownerName = ownerName ? ownerName + 1 : ownerPath;

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetProcessId(process));
    if (snapshot == INVALID_HANDLE_VALUE) return 0;
    MODULEENTRY32W entry{}; entry.dwSize = sizeof(entry);
    uintptr_t remoteBase = 0;
    if (Module32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szModule, ownerName) == 0) {
                remoteBase = reinterpret_cast<uintptr_t>(entry.modBaseAddr);
                break;
            }
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    if (!remoteBase) return 0;
    const uintptr_t rva = localProc - reinterpret_cast<uintptr_t>(localOwner);
    return remoteBase + rva;
}

static bool InjectBootstrap(HANDLE process, const std::wstring& dllPath) {
    const SIZE_T bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    void* remoteString = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteString) return false;
    SIZE_T written{};
    bool ok = WriteProcessMemory(process, remoteString, dllPath.c_str(), bytes, &written) && written == bytes;
    if (!ok) { VirtualFreeEx(process, remoteString, 0, MEM_RELEASE); return false; }

    uintptr_t remoteLoadLibrary = RemoteLoadLibraryAddress(process);
    if (!remoteLoadLibrary) { VirtualFreeEx(process, remoteString, 0, MEM_RELEASE); return false; }
    HANDLE remoteThread = CreateRemoteThread(process, nullptr, 0,
        reinterpret_cast<LPTHREAD_START_ROUTINE>(remoteLoadLibrary), remoteString, 0, nullptr);
    if (!remoteThread) { VirtualFreeEx(process, remoteString, 0, MEM_RELEASE); return false; }
    const DWORD waitResult = WaitForSingleObject(remoteThread, 15000);
    CloseHandle(remoteThread);
    if (waitResult != WAIT_OBJECT_0) {
        // The caller terminates the suspended game process on failure. Leave the
        // remote string allocated until process exit if LoadLibrary may still use it.
        return false;
    }
    ok = !ProcessModulePath(process, L"GarfieldKartBootstrap.dll").empty();
    VirtualFreeEx(process, remoteString, 0, MEM_RELEASE);
    return ok;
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
    DWORD creationFlags = CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT;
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
        SetStatus(L"Bootstrap injection failed. Game was closed safely."); return false;
    }
    DWORD wait = WaitForSingleObject(g_armedEvent, 15000);
    const LONG initStatus = g_shared ? InterlockedCompareExchange(&g_shared->status, 0, 0) : -1;
    if (wait != WAIT_OBJECT_0 || initStatus != 2) {
        const LONG error = g_shared ? InterlockedCompareExchange(&g_shared->lastError, 0, 0) : -1;
        TerminateProcess(pi.hProcess, 1); CloseHandle(pi.hThread); CloseSharedObjects();
        CloseHandle(pi.hProcess); g_gameProcess = nullptr;
        std::wstringstream ss;
        ss << L"Mono profiler initialization failed (code " << error << L"). Game closed safely.";
        SetStatus(ss.str());
        return false;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    WritePrivateProfileStringW(L"Game", L"Path", path.c_str(), g_configFile.c_str());
    SetWindowTextW(g_launchButton, L"Game launched");
    SetStatus(L"Mono profiler ready. Start an offline race.");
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

static void UpdateUi() {
    if (g_features) SetWindowTextW(g_features, MakeFeatureText().c_str());
    if (!g_gameProcess) return;
    DWORD exitCode{};
    if (!GetExitCodeProcess(g_gameProcess, &exitCode) || exitCode != STILL_ACTIVE) {
        SetStatus(L"Game closed.");
        SetWindowTextW(g_launchButton, L"Launch Game");
        CloseHandle(g_gameProcess); g_gameProcess = nullptr;
        CloseSharedObjects();
        return;
    }
    if (!g_shared) return;
    LONG state = InterlockedCompareExchange(&g_shared->status, 0, 0);
    if (state < 0) {
        std::wstringstream ss; ss << L"Profiler initialization error (" << InterlockedCompareExchange(&g_shared->lastError, 0, 0) << L").";
        SetStatus(ss.str());
    } else if (state == 1) {
        SetStatus(L"Bootstrap armed. Waiting for Mono runtime...");
    } else if (state == 2) {
        LONG player = InterlockedCompareExchange(&g_shared->playerTicks, 0, 0);
        LONG ai = InterlockedCompareExchange(&g_shared->aiTicks, 0, 0);
        LONG gearbox = InterlockedCompareExchange(&g_shared->gearboxTicks, 0, 0);
        LONG kart = InterlockedCompareExchange(&g_shared->kartTicks, 0, 0);
        if (player > 0) {
            std::wstringstream ss;
            ss << L"Hooks active | P:" << player << L" AI:" << ai
               << L" Gear:" << gearbox << L" Kart:" << kart;
            SetStatus(ss.str());
        } else {
            SetStatus(L"Profiler active. Start an offline race to activate hooks.");
        }
    }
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

static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        CreateWindowW(L"STATIC", L"GARFIELD KART  /  EXTERNAL TRAINER", WS_CHILD | WS_VISIBLE, 16, 14, 390, 24, hwnd, nullptr, g_instance, nullptr);
        CreateWindowW(L"STATIC", L"Game executable", WS_CHILD | WS_VISIBLE, 16, 52, 110, 22, hwnd, nullptr, g_instance, nullptr);
        g_pathEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 16, 76, 320, 25, hwnd, (HMENU)ID_PATH, g_instance, nullptr);
        CreateWindowW(L"BUTTON", L"Browse", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 345, 76, 70, 25, hwnd, (HMENU)ID_BROWSE, g_instance, nullptr);
        g_launchButton = CreateWindowW(L"BUTTON", L"Launch Game", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 16, 113, 399, 32, hwnd, (HMENU)ID_LAUNCH, g_instance, nullptr);
        g_status = CreateWindowW(L"STATIC", L"Select the game executable and launch it here.", WS_CHILD | WS_VISIBLE, 16, 156, 399, 36, hwnd, nullptr, g_instance, nullptr);
        g_features = CreateWindowW(L"STATIC", L"F1  Speed x2: OFF\r\nF2  Freeze AI: OFF\r\nF3  Unlimited boost: OFF\r\nF4  Reset all cheats\r\nF6  Hide / show trainer",
                                  WS_CHILD | WS_VISIBLE, 16, 198, 399, 100, hwnd, nullptr, g_instance, nullptr);
        RegisterHotKey(hwnd, HK_SPEED, MOD_NOREPEAT, VK_F1);
        RegisterHotKey(hwnd, HK_FREEZE, MOD_NOREPEAT, VK_F2);
        RegisterHotKey(hwnd, HK_BOOST, MOD_NOREPEAT, VK_F3);
        RegisterHotKey(hwnd, HK_RESET, MOD_NOREPEAT, VK_F4);
        RegisterHotKey(hwnd, HK_OVERLAY, MOD_NOREPEAT, VK_F6);
        SetTimer(hwnd, 1, 250, nullptr);
        wchar_t saved[MAX_PATH * 4]{};
        GetPrivateProfileStringW(L"Game", L"Path", L"", saved, _countof(saved), g_configFile.c_str());
        if (*saved) SetWindowTextW(g_pathEdit, saved);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == ID_BROWSE) BrowseGame();
        else if (LOWORD(wParam) == ID_LAUNCH) LaunchGame();
        return 0;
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
        PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    g_instance = instance;
    g_configFile = GetConfigFile();
    WNDCLASSEXW wc{}; wc.cbSize = sizeof(wc); wc.hInstance = instance; wc.lpfnWndProc = WindowProc;
    wc.lpszClassName = L"GarfieldKartTrainerWindow"; wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1); wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    if (!RegisterClassExW(&wc)) return 1;
    g_window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName,
        L"Garfield Kart Trainer", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        80, 80, 450, 390, nullptr, nullptr, instance, nullptr);
    if (!g_window) return 2;
    ShowWindow(g_window, show); UpdateWindow(g_window);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) { TranslateMessage(&message); DispatchMessageW(&message); }
    return (int)message.wParam;
}
