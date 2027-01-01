#pragma once
#include <Windows.h>
#include <stdio.h>

static constexpr DWORD GK_SHARED_VERSION = 4;

enum : LONG {
    GK_CHEAT_SPEED = 1 << 0,
    GK_CHEAT_FREEZE_AI = 1 << 1,
    GK_CHEAT_BOOST = 1 << 2
};

struct GKSharedState {
    DWORD version;
    volatile LONG flags;
    volatile LONG status;             // 0=starting, 1=profiler initializing, 2=ready, -1=error
    volatile LONG profilerReady;
    volatile LONG playerTicks;
    volatile LONG aiTicks;
    volatile LONG boostTicks;
    volatile LONG gearboxTicks;
    volatile LONG kartTicks;
    volatile LONG lastError;
    volatile LONG initStage;          // 0=none, 1=entry, 2=API bind, 3=context, 4=callbacks, 5=ready
};

inline void MakeSharedNames(DWORD pid, wchar_t* mapping, size_t mappingCount,
                            wchar_t* readyEvent, size_t eventCount) {
    _snwprintf_s(mapping, mappingCount, _TRUNCATE, L"Local\\GKT_State_%lu", pid);
    _snwprintf_s(readyEvent, eventCount, _TRUNCATE, L"Local\\GKT_Armed_%lu", pid);
}
