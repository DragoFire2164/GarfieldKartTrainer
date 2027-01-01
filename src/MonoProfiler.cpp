#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <string>
#include "Shared.h"

using MonoBool = int;
using MonoProfilerHandle = void*;
using MonoMethod = void;
using MonoClass = void;
using MonoClassField = void;
using MonoObject = void;
using MonoProfilerCallContext = void;
using MonoGCHandle = uint32_t;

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
using FnGCHandleNew = MonoGCHandle(__cdecl*)(MonoObject*, MonoBool);
using FnGCHandleGetTarget = MonoObject*(__cdecl*)(MonoGCHandle);
using FnGCHandleFree = void(__cdecl*)(MonoGCHandle);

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
    FnGCHandleNew gchandleNew{};
    FnGCHandleGetTarget gchandleGetTarget{};
    FnGCHandleFree gchandleFree{};
};

static MonoApi g_mono;
static MonoProfilerHandle g_profiler{};
static GKSharedState* g_shared{};
static HANDLE g_mapping{};
static HANDLE g_armedEvent{};
static SRWLOCK g_stateLock = SRWLOCK_INIT;
static MonoGCHandle g_playerKartHandle{};
static MonoGCHandle g_playerGearboxHandle{};
static MonoClassField* g_boostChargeField{};
static bool g_speedWasOn{};

struct FloatFieldState {
    const char* name;
    MonoClassField* field{};
    float original{};
    bool available{};
};

static FloatFieldState g_speedFields[] = {
    {"MaxSpeed"},
    {"MaxAcceleration"},
    {"m_fDifficultyMaxSpeed"},
    {"m_SlowedDownMaxSpeed"},
    {"m_SlowedDownAcceleration"},
    {"m_BoostSpeedUp"},
    {"m_BoostAcceleration"}
};

static void WriteLog(const std::wstring& message) {
    wchar_t appData[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"APPDATA", appData, _countof(appData));
    if (!n || n >= _countof(appData)) return;
    const std::wstring directory = std::wstring(appData) + L"\\GarfieldKartTrainer";
    CreateDirectoryW(directory.c_str(), nullptr);
    const std::wstring path = directory + L"\\trainer.log";
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(file, &size) && size.QuadPart == 0) {
        const wchar_t bom = 0xFEFF; DWORD written{};
        WriteFile(file, &bom, sizeof(bom), &written, nullptr);
    }
    SYSTEMTIME now{}; GetLocalTime(&now);
    wchar_t line[2048]{};
    _snwprintf_s(line, _countof(line), _TRUNCATE,
        L"[%04u-%02u-%02u %02u:%02u:%02u] PROFILER: %s\r\n",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, message.c_str());
    DWORD written{};
    WriteFile(file, line, static_cast<DWORD>(wcslen(line) * sizeof(wchar_t)), &written, nullptr);
    CloseHandle(file);
}

static void SignalReady() {
    if (g_armedEvent) {
        SetEvent(g_armedEvent);
        return;
    }
    wchar_t mapName[96]{}, eventName[96]{};
    MakeSharedNames(GetCurrentProcessId(), mapName, _countof(mapName), eventName, _countof(eventName));
    HANDLE eventHandle = OpenEventW(EVENT_MODIFY_STATE, FALSE, eventName);
    if (eventHandle) { SetEvent(eventHandle); CloseHandle(eventHandle); }
}

static void SetFailure(LONG error, LONG stage, const wchar_t* message) {
    WriteLog(message ? message : L"Initialization failed.");
    if (g_shared) {
        InterlockedExchange(&g_shared->lastError, error);
        InterlockedExchange(&g_shared->initStage, stage);
        InterlockedExchange(&g_shared->status, -1);
    }
    SignalReady();
}

static bool OpenSharedState() {
    wchar_t mapName[96]{}, eventName[96]{};
    MakeSharedNames(GetCurrentProcessId(), mapName, _countof(mapName), eventName, _countof(eventName));
    g_mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mapName);
    if (!g_mapping) return false;
    g_shared = static_cast<GKSharedState*>(
        MapViewOfFile(g_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(GKSharedState)));
    if (!g_shared) return false;
    if (g_shared->version != GK_SHARED_VERSION) return false;
    g_armedEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE, eventName);
    return g_armedEvent != nullptr;
}

static bool BindMono(HMODULE module) {
    g_mono.module = module;
#define BIND(field, symbol) \
    g_mono.field = reinterpret_cast<decltype(g_mono.field)>(GetProcAddress(module, symbol)); \
    if (!g_mono.field) return false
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
    BIND(gchandleNew, "mono_gchandle_new");
    BIND(gchandleGetTarget, "mono_gchandle_get_target");
    BIND(gchandleFree, "mono_gchandle_free");
#undef BIND
    return true;
}

static MonoClassField* FindField(MonoClass* klass, const char* name) {
    for (MonoClass* c = klass; c; c = g_mono.classGetParent(c)) {
        if (auto* field = g_mono.classGetField(c, name)) return field;
    }
    return nullptr;
}

static MonoMethod* FindMethod(MonoClass* klass, const char* name, int argc) {
    for (MonoClass* c = klass; c; c = g_mono.classGetParent(c)) {
        if (auto* method = g_mono.classGetMethod(c, name, argc)) return method;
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

static MonoObject* GetHandleTarget(MonoGCHandle handle) {
    return handle ? g_mono.gchandleGetTarget(handle) : nullptr;
}

static void ReplaceHandle(MonoGCHandle& handle, MonoObject* object) {
    if (GetHandleTarget(handle) == object) return;
    MonoGCHandle replacement = object ? g_mono.gchandleNew(object, 0) : 0;
    if (handle) g_mono.gchandleFree(handle);
    handle = replacement;
}

static void SetFloatField(MonoObject* object, MonoClassField* field, float value) {
    if (object && field) g_mono.fieldSetValue(object, field, &value);
}

static bool ReadFloatField(MonoObject* object, MonoClassField* field, float& value) {
    if (!object || !field) return false;
    g_mono.fieldGetValue(object, field, &value);
    return true;
}

static void CaptureSpeedFields(MonoObject* gearbox) {
    MonoClass* klass = g_mono.objectGetClass(gearbox);
    for (auto& state : g_speedFields) {
        state.field = FindField(klass, state.name);
        state.available = ReadFloatField(gearbox, state.field, state.original);
    }
}

static void ApplySpeed(MonoObject* gearbox, bool enabled) {
    if (!gearbox) return;
    MonoObject* previous = GetHandleTarget(g_playerGearboxHandle);
    if (gearbox != previous) {
        if (previous && g_speedWasOn) {
            for (auto& state : g_speedFields)
                if (state.available) SetFloatField(previous, state.field, state.original);
        }
        ReplaceHandle(g_playerGearboxHandle, gearbox);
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
    if (!method) return 0;
    const char* methodName = g_mono.methodGetName(method);
    if (!methodName) return 0;
    MonoClass* klass = g_mono.methodGetClass(method);
    const char* className = klass ? g_mono.classGetName(klass) : nullptr;
    if (!className) return 0;

    const bool update = std::strcmp(methodName, "Update") == 0;
    const bool fixedUpdate = std::strcmp(methodName, "FixedUpdate") == 0;
    const bool frameMethod = update || fixedUpdate;
    const bool aiClass = std::strcmp(className, "GkRacingAI") == 0 ||
                         std::strcmp(className, "RacingAI") == 0;
    const bool wanted =
        (std::strcmp(className, "KartHumanController") == 0 && frameMethod) ||
        (aiClass && frameMethod) ||
        (std::strcmp(className, "KartArcadeGearBox") == 0 && update) ||
        (std::strcmp(className, "Kart") == 0 && frameMethod);
    return wanted ? ((1 << 3) | (1 << 4)) : 0; // LEAVE | LEAVE_CONTEXT
}

static void ApplyBoostCharge(MonoObject* kart) {
    if (!kart) return;
    if (!g_boostChargeField)
        g_boostChargeField = FindField(g_mono.objectGetClass(kart), "m_boostAmountCharged");
    SetFloatField(kart, g_boostChargeField, 1.0f);
    if (g_shared) InterlockedIncrement(&g_shared->boostTicks);
}

static void HandlePlayerUpdate(MonoObject* controller) {
    AcquireSRWLockExclusive(&g_stateLock);
    if (g_shared) InterlockedIncrement(&g_shared->playerTicks);
    const LONG flags = g_shared ? InterlockedCompareExchange(&g_shared->flags, 0, 0) : 0;
    MonoObject* kart = Invoke0(controller, "GetKart");
    if (kart) {
        ReplaceHandle(g_playerKartHandle, kart);
        MonoObject* gearbox = Invoke0(kart, "GetGearBox");
        ApplySpeed(gearbox, (flags & GK_CHEAT_SPEED) != 0);
        if (flags & GK_CHEAT_BOOST) ApplyBoostCharge(kart);
    }
    ReleaseSRWLockExclusive(&g_stateLock);
}

static void HandleGearboxUpdate(MonoObject* gearbox) {
    AcquireSRWLockExclusive(&g_stateLock);
    if (g_shared) InterlockedIncrement(&g_shared->gearboxTicks);
    if (gearbox && gearbox == GetHandleTarget(g_playerGearboxHandle)) {
        const LONG flags = g_shared ? InterlockedCompareExchange(&g_shared->flags, 0, 0) : 0;
        ApplySpeed(gearbox, (flags & GK_CHEAT_SPEED) != 0);
    }
    ReleaseSRWLockExclusive(&g_stateLock);
}

static void HandleKartUpdate(MonoObject* kart) {
    AcquireSRWLockExclusive(&g_stateLock);
    if (g_shared) InterlockedIncrement(&g_shared->kartTicks);
    if (kart && kart == GetHandleTarget(g_playerKartHandle)) {
        const LONG flags = g_shared ? InterlockedCompareExchange(&g_shared->flags, 0, 0) : 0;
        if (flags & GK_CHEAT_BOOST) ApplyBoostCharge(kart);
    }
    ReleaseSRWLockExclusive(&g_stateLock);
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
    if (MonoMethod* method = FindMethod(vehicleClass, "SetWheelSpeedMS", 1)) {
        MonoObject* exception = nullptr;
        g_mono.runtimeInvoke(method, vehicle, args, &exception);
    }
    if (MonoMethod* method = FindMethod(vehicleClass, "SetWheelAccelMSS", 1)) {
        MonoObject* exception = nullptr;
        g_mono.runtimeInvoke(method, vehicle, args, &exception);
    }
}

static void __cdecl MethodLeave(void*, MonoMethod* method, MonoProfilerCallContext* context) {
    if (!method || !context) return;
    void* thisBuffer = g_mono.getThis(context);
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

extern "C" __declspec(dllexport) void __cdecl mono_profiler_init_gktrainer(const char* desc) {
    (void)desc;
    WriteLog(L"Unity loaded mono-profiler-gktrainer.dll through -monoProfiler gktrainer.");

    if (!OpenSharedState()) {
        SetFailure(10, 1, L"Could not open trainer shared memory/event or version mismatch.");
        return;
    }
    InterlockedExchange(&g_shared->status, 1);
    InterlockedExchange(&g_shared->initStage, 1);

    HMODULE mono = GetModuleHandleW(L"mono-2.0-bdwgc.dll");
    if (!mono) mono = GetModuleHandleW(L"mono-2.0-sgen.dll");
    if (!mono || !BindMono(mono)) {
        SetFailure(11, 2, L"Could not bind required Mono profiler/reflection/GC-handle exports.");
        return;
    }
    InterlockedExchange(&g_shared->initStage, 2);

    // Unity invokes mono_profiler_init_gktrainer from its -monoProfiler startup
    // path, before managed code runs. Mono documents profiler creation,
    // call-context enablement, and filter installation as startup-only APIs.
    if (!g_mono.enableContext()) {
        SetFailure(12, 3, L"Mono refused call-context introspection; profiler startup was too late.");
        return;
    }
    g_profiler = g_mono.profilerCreate(nullptr);
    if (!g_profiler) {
        SetFailure(13, 3, L"mono_profiler_create returned null.");
        return;
    }

    g_mono.setFilter(g_profiler, CallFilter);
    g_mono.setMethodLeave(g_profiler, MethodLeave);

    InterlockedExchange(&g_shared->profilerReady, 1);
    InterlockedExchange(&g_shared->initStage, 5);
    InterlockedExchange(&g_shared->status, 2);
    WriteLog(L"Mono profiler callbacks registered before managed game code.");
    SignalReady();
}
