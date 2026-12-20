// HideCutsceneDistortion: no time-anomaly distortion in cutscenes where time isn't stopped.
//
// Some world objects (AnimatedObject, DynamicObject, KeyframedObject) have a distortion
// component that starts rend::GeometricDistortionWrapper distortions through a shared helper
// (+0x194630). In some cutscenes these were left running in the background although time isn't
// stopped there (the game only stops them when the cutscene ends). For the cutscenes listed in
// [CutsceneDistortion] Timelines, this stops every component distortion when the cutscene
// starts and blocks new ones until it ends. Everything else is untouched.

#include <cstring>

#include "MinHook.h"
#include "common.h"

namespace {

constexpr const char* kStartObj =
    "?startGeometricDistortion@GeometricDistortionWrapper@rend@@QEAAXPEAVObjectWrapper@2@MMM_"
    "NPEBD@Z";
constexpr const char* kStartPos =
    "?startGeometricDistortion@GeometricDistortionWrapper@rend@@QEAAX_KV?$Vector3Template@M@m@@MMM_"
    "NPEBD@Z";
constexpr const char* kStop =
    "?stopGeometricDistortion@GeometricDistortionWrapper@rend@@QEAAXPEAVObjectWrapper@2@_K@Z";
using StartObjFn = void (*)(void*, void*, float, float, float, bool, const char*);
using StartPosFn = void (*)(void*, uint64_t, const float*, float, float, float, bool, const char*);
using StopFn = void (*)(void*, void*, uint64_t);
StartObjFn g_startObj;
StartPosFn g_startPos;
StopFn g_stop;

// Distortions started from inside the object distortion component helper.
constexpr uintptr_t kComponentLo = 0x194630, kComponentHi = 0x194800;
constexpr size_t kTimelineCameraEvents = 0x774;  // byte: a cutscene (has camera events)
constexpr ULONGLONG kActiveMs = 200;             // timeline counts as playing this long

struct Tracked {
    void* object;
    uint64_t id;
};
Tracked g_tracked[128];
unsigned g_trackedCount;
void* g_wrapper;  // the GeometricDistortionWrapper the game uses
SRWLOCK g_lock = SRWLOCK_INIT;

char g_names[512];  // ini list, comma separated
void* g_listedTimeline;
volatile ULONGLONG g_listedTick;  // last update of a listed cutscene's timeline
void* g_checkedTimeline;
ULONGLONG g_checkedTick;
bool g_checkedListed;
unsigned g_blocked;

bool FromComponent(void* returnAddress) {
    const uintptr_t at = reinterpret_cast<uintptr_t>(returnAddress);
    return at >= Abs(kComponentLo) && at < Abs(kComponentHi);
}

bool Suppressing() { return GetTickCount64() - g_listedTick < kActiveMs; }

void Track(void* object, uint64_t id) {
    AcquireSRWLockExclusive(&g_lock);
    if (g_trackedCount < 128) g_tracked[g_trackedCount++] = {object, id};
    ReleaseSRWLockExclusive(&g_lock);
}

void Untrack(void* object, uint64_t id) {
    AcquireSRWLockExclusive(&g_lock);
    for (unsigned i = 0; i < g_trackedCount; ++i) {
        if (g_tracked[i].object == object && g_tracked[i].id == id) {
            g_tracked[i] = g_tracked[--g_trackedCount];
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void NoteBlocked() {
    if (++g_blocked <= 20) Log("Cutscene distortion: blocked a world-object distortion start.");
}

void StartObj(void* self, void* object, float a, float b, float c, bool flag, const char* tex) {
    g_wrapper = self;
    if (FromComponent(__builtin_return_address(0))) {
        if (Suppressing()) return NoteBlocked();
        Track(object, 0);
    }
    g_startObj(self, object, a, b, c, flag, tex);
}

void StartPos(void* self, uint64_t id, const float* pos, float a, float b, float c, bool flag,
              const char* tex) {
    g_wrapper = self;
    if (FromComponent(__builtin_return_address(0))) {
        if (Suppressing()) return NoteBlocked();
        Track(nullptr, id);
    }
    g_startPos(self, id, pos, a, b, c, flag, tex);
}

void Stop(void* self, void* object, uint64_t id) {
    Untrack(object, id);
    g_stop(self, object, id);
}

bool Listed(const char* name) {
    if (!name[0]) return false;
    const size_t len = strlen(name);
    for (const char* p = g_names; *p;) {
        while (*p == ',' || *p == ' ') ++p;
        const char* end = p;
        while (*end && *end != ',') ++end;
        const char* last = end;
        while (last > p && last[-1] == ' ') --last;
        if (static_cast<size_t>(last - p) == len && _strnicmp(p, name, len) == 0) return true;
        p = end;
    }
    return false;
}

// Game thread, after each timeline tick.
void OnTimeline(void* timeline) {
    if (!Field<uint8_t>(timeline, kTimelineCameraEvents)) return;
    const ULONGLONG now = GetTickCount64();
    // Look the name up when a timeline (re)starts; cache it while it keeps playing.
    if (timeline != g_checkedTimeline || now - g_checkedTick >= kActiveMs) {
        char name[128];
        TimelineName(timeline, name, sizeof name);
        g_checkedListed = Listed(name);
        g_checkedTimeline = timeline;
        if (g_checkedListed && !(timeline == g_listedTimeline && Suppressing())) {
            // Listed cutscene starting: stop the component distortions still running.
            Tracked copy[128];
            AcquireSRWLockExclusive(&g_lock);
            const unsigned n = g_trackedCount;
            memcpy(copy, g_tracked, n * sizeof copy[0]);
            g_trackedCount = 0;
            ReleaseSRWLockExclusive(&g_lock);
            if (g_wrapper) {
                for (unsigned i = 0; i < n; ++i) g_stop(g_wrapper, copy[i].object, copy[i].id);
            }
            Log("Cutscene distortion: '%s' started; stopped %u world-object distortions.", name,
                g_wrapper ? n : 0);
            g_listedTimeline = timeline;
        }
    }
    g_checkedTick = now;
    if (g_checkedListed) g_listedTick = now;
}

bool HookExport(HMODULE renderer, const char* name, void* detour, void** original) {
    void* target = renderer ? reinterpret_cast<void*>(GetProcAddress(renderer, name)) : nullptr;
    if (!target || MH_CreateHook(target, detour, original) != MH_OK) return false;
    if (MH_EnableHook(target) != MH_OK) {
        MH_RemoveHook(target);
        return false;
    }
    return true;
}

}  // namespace

bool InstallHideCutsceneDistortion() {
    GetPrivateProfileStringA("CutsceneDistortion", "Timelines", "", g_names, sizeof g_names,
                             IniPath());
    if (!g_names[0]) {
        Log("Cutscene distortion: no timelines listed in [CutsceneDistortion]; nothing to do.");
        return false;
    }
    HMODULE renderer = GetModuleHandleW(L"renderer_x64_f.dll");
    if (!HookExport(renderer, kStartObj, reinterpret_cast<void*>(StartObj),
                    reinterpret_cast<void**>(&g_startObj)) ||
        !HookExport(renderer, kStartPos, reinterpret_cast<void*>(StartPos),
                    reinterpret_cast<void**>(&g_startPos)) ||
        !HookExport(renderer, kStop, reinterpret_cast<void*>(Stop),
                    reinterpret_cast<void**>(&g_stop)) ||
        !AddTimelineObserver(OnTimeline)) {
        Log("Cutscene distortion: renderer distortion exports or timeline hook unavailable.");
        return false;
    }
    Log("Cutscene distortion: hiding world-object distortion in: %s", g_names);
    return true;
}
