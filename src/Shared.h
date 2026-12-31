#pragma once
#include <Windows.h>
#include <stdio.h>

static constexpr DWORD GK_SHARED_VERSION = 3;
enum : LONG {
    GK_CHEAT_SPEED = 1 << 0,
    GK_CHEAT_FREEZE_AI = 1 << 1,
    GK_CHEAT_BOOST = 1 << 2
};

struct GKSharedState {
    DWORD version;
    volatile LONG flags;
    volatile LONG status;             // 0=starting, 1=armed, 2=profiling, -1=error
    volatile LONG profilerReady;
    volatile LONG playerTicks;
    volatile LONG aiTicks;
    volatile LONG boostTicks;
    volatile LONG gearboxTicks;
    volatile LONG kartTicks;
    volatile LONG lastError;
    volatile LONG initStage;           // 0=not started, 1=worker, 2=path, 3=loading Mono, 4=Mono loaded, 5=API bind, 6=context, 7=profiler, 8=callbacks
    wchar_t monoRuntimePath[MAX_PATH];
};

inline void MakeSharedNames(DWORD pid, wchar_t* mapping, size_t mappingCount,
                            wchar_t* readyEvent, size_t eventCount) {
    _snwprintf_s(mapping, mappingCount, _TRUNCATE, L"Local\\GKT_State_%lu", pid);
    _snwprintf_s(readyEvent, eventCount, _TRUNCATE, L"Local\\GKT_Armed_%lu", pid);
}
