#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <winternl.h>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include "Shared.h"

using MonoBool = int;
using MonoProfilerHandle = void*;
using MonoMethod = void;
using MonoClass = void;
using MonoClassField = void;
using MonoObject = void;
using MonoProfilerCallContext = void;

using FnProfilerCreate = MonoProfilerHandle(__cdecl*)(void*);
using FnEnableContext = MonoBool(__cdecl*)();
using FnSetFilter = void(__cdecl*)(MonoProfilerHandle, int(__cdecl*)(void*, MonoMethod*));
using FnSetMethodLeave = void(__cdecl*)(MonoProfilerHandle, void(__cdecl*)(void*, MonoMethod*, MonoProfilerCallContext*));
using FnGetThis = void*(__cdecl*)(MonoProfilerCallContext*);
using FnFreeBuffer = void(__cdecl*)(void*);
using FnMethodGetClass = MonoClass*(__cdecl*)(MonoMethod*);
using FnMethodGetName = const char*(__cdecl*)(MonoMethod*);
using FnClassGetName = const char*(__cdecl*)(MonoClass*);
using FnClassGetParent = MonoClass*(__cdecl*)(MonoClass*);
using FnObjectGetClass = MonoClass*(__cdecl*)(MonoObject*);
using FnClassGetField = MonoClassField*(__cdecl*)(MonoClass*, const char*);
using FnClassGetMethod = MonoMethod*(__cdecl*)(MonoClass*, const char*, int);
using FnFieldGetValue = void(__cdecl*)(MonoObject*, MonoClassField*, void*);
using FnFieldSetValue = void(__cdecl*)(MonoObject*, MonoClassField*, void*);
using FnRuntimeInvoke = MonoObject*(__cdecl*)(MonoMethod*, void*, void**, MonoObject**);

struct MonoApi {
    HMODULE module{};
    FnProfilerCreate profilerCreate{};
    FnEnableContext enableContext{};
    FnSetFilter setFilter{};
    FnSetMethodLeave setMethodLeave{};
    FnGetThis getThis{};
    FnFreeBuffer freeBuffer{};
    FnMethodGetClass methodGetClass{};
    FnMethodGetName methodGetName{};
    FnClassGetName classGetName{};
    FnClassGetParent classGetParent{};
    FnObjectGetClass objectGetClass{};
    FnClassGetField classGetField{};
    FnClassGetMethod classGetMethod{};
    FnFieldGetValue fieldGetValue{};
    FnFieldSetValue fieldSetValue{};
    FnRuntimeInvoke runtimeInvoke{};
};

static MonoApi g_mono;
static MonoProfilerHandle g_profiler{};
static GKSharedState* g_shared{};
static HANDLE g_mapping{};
static HMODULE g_self{};
static volatile LONG g_initState = 0;

static bool BindMono(HMODULE module) {
    g_mono.module = module;
#define BIND(field, symbol) g_mono.field = reinterpret_cast<decltype(g_mono.field)>(GetProcAddress(module, symbol)); if (!g_mono.field) return false
    BIND(profilerCreate, "mono_profiler_create");
    BIND(enableContext, "mono_profiler_enable_call_context_introspection");
    BIND(setFilter, "mono_profiler_set_call_instrumentation_filter_callback");
    BIND(setMethodLeave, "mono_profiler_set_method_leave_callback");
    BIND(getThis, "mono_profiler_call_context_get_this");
    BIND(freeBuffer, "mono_profiler_call_context_free_buffer");
    BIND(methodGetClass, "mono_method_get_class");
    BIND(methodGetName, "mono_method_get_name");
    BIND(classGetName, "mono_class_get_name");
    BIND(classGetParent, "mono_class_get_parent");
    BIND(objectGetClass, "mono_object_get_class");
    BIND(classGetField, "mono_class_get_field_from_name");
    BIND(classGetMethod, "mono_class_get_method_from_name");
    BIND(fieldGetValue, "mono_field_get_value");
    BIND(fieldSetValue, "mono_field_set_value");
    BIND(runtimeInvoke, "mono_runtime_invoke");
#undef BIND
    return true;
}

static MonoClassField* FindField(MonoClass* klass, const char* name) {
    for (MonoClass* c = klass; c; c = g_mono.classGetParent(c)) {
        if (auto* f = g_mono.classGetField(c, name)) return f;
    }
    return nullptr;
}

static MonoMethod* FindMethod(MonoClass* klass, const char* name, int argc) {
    for (MonoClass* c = klass; c; c = g_mono.classGetParent(c)) {
        if (auto* m = g_mono.classGetMethod(c, name, argc)) return m;
    }
    return nullptr;
}

static MonoObject* Invoke0(MonoObject* object, const char* methodName) {
    if (!object) return nullptr;
    MonoClass* klass = g_mono.objectGetClass(object);
    MonoMethod* method = FindMethod(klass, methodName, 0);
    if (!method) return nullptr;
    MonoObject* exception = nullptr;
    MonoObject* result = g_mono.runtimeInvoke(method, object, nullptr, &exception);
    return exception ? nullptr : result;
}

static void SetFloatField(MonoObject* object, MonoClassField* field, float value) {
    if (object && field) g_mono.fieldSetValue(object, field, &value);
}

static bool ReadFloatField(MonoObject* object, MonoClassField* field, float& value) {
    if (!object || !field) return false;
    g_mono.fieldGetValue(object, field, &value);
    return true;
}

struct FloatFieldState {
    const char* name;
    MonoClassField* field{};
    float original{};
    bool available{};
};

static MonoObject* g_lastPlayerGearbox{};
static MonoObject* g_lastPlayerKart{};
static MonoClassField* g_boostChargeField{};
static bool g_speedWasOn{};
static FloatFieldState g_speedFields[] = {
    {"MaxSpeed"},
    {"MaxAcceleration"},
    {"m_fDifficultyMaxSpeed"},
    {"m_SlowedDownMaxSpeed"},
    {"m_SlowedDownAcceleration"},
    {"m_BoostSpeedUp"},
    {"m_BoostAcceleration"}
};

static void CaptureSpeedFields(MonoObject* gearbox) {
    MonoClass* klass = g_mono.objectGetClass(gearbox);
    for (auto& state : g_speedFields) {
        state.field = FindField(klass, state.name);
        state.available = ReadFloatField(gearbox, state.field, state.original);
    }
}

static void ApplySpeed(MonoObject* gearbox, bool enabled) {
    if (!gearbox) return;
    if (gearbox != g_lastPlayerGearbox) {
        // A kart swap can leave the previous gearbox holding doubled values.
        // Restore its captured fields before switching the tracked player kart.
        if (g_lastPlayerGearbox && g_speedWasOn) {
            for (auto& state : g_speedFields)
                if (state.available) SetFloatField(g_lastPlayerGearbox, state.field, state.original);
        }
        g_lastPlayerGearbox = gearbox;
        g_speedWasOn = false;
    }
    if (enabled && !g_speedWasOn) CaptureSpeedFields(gearbox);
    if (!enabled && g_speedWasOn) {
        for (auto& state : g_speedFields)
            if (state.available) SetFloatField(gearbox, state.field, state.original);
    } else if (enabled) {
        for (auto& state : g_speedFields)
            if (state.available) SetFloatField(gearbox, state.field, state.original * 2.0f);
    }
    g_speedWasOn = enabled;
}

static int __cdecl CallFilter(void*, MonoMethod* method) {
    if (!method || !g_mono.methodGetClass || !g_mono.methodGetName) return 0;
    const char* methodName = g_mono.methodGetName(method);
    if (!methodName) return 0;
    MonoClass* klass = g_mono.methodGetClass(method);
    const char* className = klass ? g_mono.classGetName(klass) : nullptr;
    if (!className) return 0;

    const bool isUpdate = std::strcmp(methodName, "Update") == 0;
    const bool isFixedUpdate = std::strcmp(methodName, "FixedUpdate") == 0;
    const bool isFrameMethod = isUpdate || isFixedUpdate;
    const bool isAiClass = std::strcmp(className, "GkRacingAI") == 0 ||
                           std::strcmp(className, "RacingAI") == 0;
    const bool shouldInstrument =
        (std::strcmp(className, "KartHumanController") == 0 && isFrameMethod) ||
        (isAiClass && isFrameMethod) ||
        (std::strcmp(className, "KartArcadeGearBox") == 0 && isUpdate) ||
        (std::strcmp(className, "Kart") == 0 && isFrameMethod);
    return shouldInstrument ? ((1 << 3) | (1 << 4)) : 0; // LEAVE | LEAVE_CONTEXT
}

static void ApplyBoostCharge(MonoObject* kart) {
    if (!kart) return;
    if (!g_boostChargeField)
        g_boostChargeField = FindField(g_mono.objectGetClass(kart), "m_boostAmountCharged");
    SetFloatField(kart, g_boostChargeField, 1.0f);
    if (g_shared) InterlockedIncrement(&g_shared->boostTicks);
}

static void HandlePlayerUpdate(MonoObject* controller) {
    if (g_shared) InterlockedIncrement(&g_shared->playerTicks);
    const LONG flags = g_shared ? InterlockedCompareExchange(&g_shared->flags, 0, 0) : 0;
    MonoObject* kart = Invoke0(controller, "GetKart");
    if (!kart) return;

    g_lastPlayerKart = kart;
    MonoObject* gearbox = Invoke0(kart, "GetGearBox");
    ApplySpeed(gearbox, (flags & GK_CHEAT_SPEED) != 0);
    if (flags & GK_CHEAT_BOOST) ApplyBoostCharge(kart);
}

static void HandleGearboxUpdate(MonoObject* gearbox) {
    if (g_shared) InterlockedIncrement(&g_shared->gearboxTicks);
    if (!gearbox || gearbox != g_lastPlayerGearbox) return;
    const LONG flags = g_shared ? InterlockedCompareExchange(&g_shared->flags, 0, 0) : 0;
    ApplySpeed(gearbox, (flags & GK_CHEAT_SPEED) != 0);
}

static void HandleKartUpdate(MonoObject* kart) {
    if (g_shared) InterlockedIncrement(&g_shared->kartTicks);
    if (!kart || kart != g_lastPlayerKart) return;
    const LONG flags = g_shared ? InterlockedCompareExchange(&g_shared->flags, 0, 0) : 0;
    if (flags & GK_CHEAT_BOOST) ApplyBoostCharge(kart);
}

static void ZeroVectorProperty(MonoObject* target, const char* setter) {
    if (!target) return;
    MonoMethod* method = FindMethod(g_mono.objectGetClass(target), setter, 1);
    if (!method) return;
    float zeroVector[3] = {0.0f, 0.0f, 0.0f};
    void* args[1] = {zeroVector};
    MonoObject* exception = nullptr;
    g_mono.runtimeInvoke(method, target, args, &exception);
}

static void HandleAIUpdate(MonoObject* ai) {
    if (!g_shared) return;
    InterlockedIncrement(&g_shared->aiTicks);
    const LONG flags = InterlockedCompareExchange(&g_shared->flags, 0, 0);
    if (!(flags & GK_CHEAT_FREEZE_AI)) return;

    MonoObject* vehicle = Invoke0(ai, "get_Vehicle");
    if (!vehicle) return;

    MonoClass* vehicleClass = g_mono.objectGetClass(vehicle);
    MonoClassField* bodyField = FindField(vehicleClass, "m_rigidbody");
    MonoObject* body = nullptr;
    if (bodyField) g_mono.fieldGetValue(vehicle, bodyField, &body);
    ZeroVectorProperty(body, "set_velocity");
    ZeroVectorProperty(body, "set_angularVelocity");

    const float zero = 0.0f;
    void* args[1] = {const_cast<float*>(&zero)};
    if (MonoMethod* m = FindMethod(vehicleClass, "SetWheelSpeedMS", 1)) {
        MonoObject* ex = nullptr; g_mono.runtimeInvoke(m, vehicle, args, &ex);
    }
    if (MonoMethod* m = FindMethod(vehicleClass, "SetWheelAccelMSS", 1)) {
        MonoObject* ex = nullptr; g_mono.runtimeInvoke(m, vehicle, args, &ex);
    }
}

static void __cdecl MethodLeave(void*, MonoMethod* method, MonoProfilerCallContext* context) {
    if (!method || !context) return;
    void* thisBuffer = g_mono.getThis(context);
    // Call-context introspection returns an allocated buffer containing the object reference.
    MonoObject* instance = thisBuffer ? *reinterpret_cast<MonoObject**>(thisBuffer) : nullptr;
    if (instance) {
        MonoClass* klass = g_mono.methodGetClass(method);
        const char* className = klass ? g_mono.classGetName(klass) : nullptr;
        if (className && std::strcmp(className, "KartHumanController") == 0) {
            HandlePlayerUpdate(instance);
        } else if (className && (std::strcmp(className, "GkRacingAI") == 0 ||
                                std::strcmp(className, "RacingAI") == 0)) {
            HandleAIUpdate(instance);
        } else if (className && std::strcmp(className, "KartArcadeGearBox") == 0) {
            HandleGearboxUpdate(instance);
        } else if (className && std::strcmp(className, "Kart") == 0) {
            HandleKartUpdate(instance);
        }
    }
    if (thisBuffer) g_mono.freeBuffer(thisBuffer);
}

static void InitializeMono(HMODULE module) {
    if (InterlockedCompareExchange(&g_initState, 1, 0) != 0) return;
    if (g_shared) InterlockedExchange(&g_shared->initStage, 5);
    if (!BindMono(module)) {
        InterlockedExchange(&g_initState, -1);
        if (g_shared) { InterlockedExchange(&g_shared->status, -1); InterlockedExchange(&g_shared->lastError, 1); }
        return;
    }
    if (g_shared) InterlockedExchange(&g_shared->initStage, 6);
    g_profiler = g_mono.profilerCreate(nullptr);
    if (!g_profiler) {
        InterlockedExchange(&g_initState, -1);
        if (g_shared) { InterlockedExchange(&g_shared->status, -1); InterlockedExchange(&g_shared->lastError, 3); }
        return;
    }
    if (!g_mono.enableContext()) {
        InterlockedExchange(&g_initState, -1);
        if (g_shared) { InterlockedExchange(&g_shared->status, -1); InterlockedExchange(&g_shared->lastError, 2); }
        return;
    }
    if (g_shared) InterlockedExchange(&g_shared->initStage, 7);
    g_mono.setFilter(g_profiler, CallFilter);
    g_mono.setMethodLeave(g_profiler, MethodLeave);
    if (g_shared) InterlockedExchange(&g_shared->initStage, 8);
    InterlockedExchange(&g_initState, 2);
    if (g_shared) {
        InterlockedExchange(&g_shared->profilerReady, 1);
        InterlockedExchange(&g_shared->status, 2);
    }
}

static void SignalArmedEvent() {
    wchar_t mapName[96], eventName[96];
    MakeSharedNames(GetCurrentProcessId(), mapName, sizeof(mapName) / sizeof(mapName[0]),
                    eventName, sizeof(eventName) / sizeof(eventName[0]));
    HANDLE armed = OpenEventW(EVENT_MODIFY_STATE, FALSE, eventName);
    if (armed) { SetEvent(armed); CloseHandle(armed); }
}

static DWORD WINAPI InitWorker(void*) {
    if (g_shared) {
        InterlockedExchange(&g_shared->status, 1);
        InterlockedExchange(&g_shared->initStage, 1);
    }

    // Mono may already be loaded by Unity. Otherwise load it from the game's
    // normal Unity data directory, then attach the profiler.
    wchar_t monoPath[MAX_PATH]{};
    if (g_shared && g_shared->monoRuntimePath[0]) {
        wcsncpy_s(monoPath, g_shared->monoRuntimePath, _TRUNCATE);
    }
    if (g_shared) InterlockedExchange(&g_shared->initStage, 2);
    if (!monoPath[0]) {
        if (g_shared) {
            InterlockedExchange(&g_shared->lastError, 6);
            InterlockedExchange(&g_shared->status, -1);
        }
        SignalArmedEvent();
        return 0;
    }

    wchar_t runtimeDirectory[MAX_PATH]{};
    wcsncpy_s(runtimeDirectory, monoPath, _TRUNCATE);
    if (wchar_t* separator = wcsrchr(runtimeDirectory, L'\\')) {
        *separator = L'\0';
        SetDllDirectoryW(runtimeDirectory);
    }

    if (g_shared) InterlockedExchange(&g_shared->initStage, 3);

    // Load the game's exact embedded Mono DLL before Unity starts its managed
    // runtime. The trainer injects this bootstrap immediately after process
    // creation; registering the profiler before mono_jit_init_version lets
    // Mono instrument gameplay methods when they are first JIT-compiled.
    // Loading the same DLL by its absolute game-data path does not create a
    // second runtime: Unity subsequently uses the already loaded module.
    HMODULE mono = GetModuleHandleW(L"mono-2.0-bdwgc.dll");
    if (!mono) mono = LoadLibraryW(monoPath);
    if (!mono) {
        const DWORD error = GetLastError();
        if (g_shared) {
            InterlockedExchange(&g_shared->lastError, error ? (LONG)error : ERROR_MOD_NOT_FOUND);
            InterlockedExchange(&g_shared->initStage, 9);
            InterlockedExchange(&g_shared->status, -1);
        }
        SignalArmedEvent();
        return 0;
    }

    if (g_shared) InterlockedExchange(&g_shared->initStage, 4);
    InitializeMono(mono);
    SignalArmedEvent();
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = instance;
        DisableThreadLibraryCalls(instance);
        wchar_t mapName[96], eventName[96];
        MakeSharedNames(GetCurrentProcessId(), mapName, sizeof(mapName) / sizeof(mapName[0]), eventName, sizeof(eventName) / sizeof(eventName[0]));
        g_mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mapName);
        if (g_mapping) g_shared = static_cast<GKSharedState*>(MapViewOfFile(g_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(GKSharedState)));
        if (g_shared && g_shared->version != GK_SHARED_VERSION) {
            InterlockedExchange(&g_shared->lastError, 8);
            InterlockedExchange(&g_shared->status, -1);
            SignalArmedEvent();
            return TRUE;
        }
        HANDLE thread = CreateThread(nullptr, 0, InitWorker, nullptr, 0, nullptr);
        if (thread) {
            CloseHandle(thread);
        } else {
            if (g_shared) {
                InterlockedExchange(&g_shared->lastError, 7);
                InterlockedExchange(&g_shared->status, -1);
            }
            SignalArmedEvent();
        }
    }
    return TRUE;
}
