// LightDiagnostics (diagnostics, off by default): logs changes to lights, to find why a scene
// sometimes keeps lights on that should be off. Hooks renderer exports only:
//  - Point/Spot/SunLightWrapper::setIntensity (colour * intensity; 0 is off)
//  - LightWrapper::setPrimarySpace (light added to a scene space, or removed when null)
//  - PointLightWrapper::setMatrix, SpotLightWrapper::setLightToWorld (light position)
//  - TonemapWrapper::setColorGradingLUTBlend (colour grading blend)
//  - UmbraEnvironment::setGateState / setGateGameProperties (occlusion gates: open hides
//    nothing, closed hides what's behind the gate), EnvironmentMap::use (reflection map)
//  - the game's time of day (SetTime calls, jumps, blends) and the auto-exposure range
//  - every level script command that runs (first 20 runs each), and the sky texture hacks
//  - the renderer's world simulation inputs: sky, atmosphere, sun/moon light and multiplier
// Each line has the light's world position (stable across runs, unlike its address) and the
// game code that made the change, so a good run and a bad run can be compared. Repeated
// identical values aren't logged again. F7 writes a MARK line.

#include <cmath>
#include <cstdio>
#include <cstring>

#include "MinHook.h"
#include "common.h"

namespace {

constexpr unsigned kMaxLines = 30000;
constexpr int kMaxLights = 4096;

struct LightState {
    const void* light;
    float pos[3];
    bool havePos;
    float intensity[3];
    bool haveIntensity;
    const void* space;
    bool haveSpace;
};
LightState g_lights[kMaxLights];
int g_lightCount;
unsigned g_lines;
float g_lutBlend = -1.f;
SRWLOCK g_lock = SRWLOCK_INIT;

LightState* Find(const void* light) {
    for (int i = g_lightCount - 1; i >= 0; --i) {
        if (g_lights[i].light == light) return &g_lights[i];
    }
    if (g_lightCount >= kMaxLights) return nullptr;
    LightState& s = g_lights[g_lightCount++];
    memset(&s, 0, sizeof s);
    s.light = light;
    return &s;
}

unsigned long long Caller(void* ret) {
    const uintptr_t at = reinterpret_cast<uintptr_t>(ret);
    const uintptr_t base = Abs(0);
    return at >= base && at < base + GameImageSize() ? at - base : 0;
}

bool CanLog() { return g_lines < kMaxLines && ++g_lines; }

void PosText(const LightState& s, char* out, size_t size) {
    if (s.havePos) {
        snprintf(out, size, "(%.2f, %.2f, %.2f)", s.pos[0], s.pos[1], s.pos[2]);
    } else {
        snprintf(out, size, "(position not set yet)");
    }
}

// --- Hooks ---------------------------------------------------------------------------

using SetVectorFn = void (*)(void* light, const float* value);
using SetMatrixFn = void (*)(void* light, const float* matrix);
using SetSpaceFn = void (*)(void* light, void* space);
using SetFloatFn = void (*)(void* tonemap, float value);
SetVectorFn g_pointIntensity, g_spotIntensity, g_sunIntensity;
SetMatrixFn g_pointMatrix, g_spotMatrix;
SetSpaceFn g_setSpace;
SetFloatFn g_lutBlendFn;

// True if the intensity changed by more than 2%, or the light turned on or off.
bool Changed(const float* before, const float* after) {
    float magBefore = 0.f, magAfter = 0.f, diff = 0.f;
    for (int c = 0; c < 3; ++c) {
        magBefore = fmaxf(magBefore, fabsf(before[c]));
        magAfter = fmaxf(magAfter, fabsf(after[c]));
        diff = fmaxf(diff, fabsf(after[c] - before[c]));
    }
    if ((magBefore == 0.f) != (magAfter == 0.f)) return true;
    return diff > 0.02f * fmaxf(magBefore, magAfter);
}

void NoteIntensity(const char* kind, void* light, const float* v, void* ret) {
    if (!v) return;
    AcquireSRWLockExclusive(&g_lock);
    LightState* s = Find(light);
    if (s && (!s->haveIntensity || Changed(s->intensity, v))) {
        memcpy(s->intensity, v, sizeof s->intensity);
        s->haveIntensity = true;
        if (CanLog()) {
            char pos[64];
            PosText(*s, pos, sizeof pos);
            Log("LIGHT %s intensity (%.3f, %.3f, %.3f) at %s light %p from exe+0x%llX", kind,
                v[0], v[1], v[2], pos, light, Caller(ret));
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void NoteMatrix(void* light, const float* m) {
    if (!m) return;
    // World positions are large; rotation entries are at most 1.
    const float a = fabsf(m[9]) + fabsf(m[10]) + fabsf(m[11]);
    const float b = fabsf(m[3]) + fabsf(m[7]) + fabsf(m[11]);
    const float p[3] = {a >= b ? m[9] : m[3], a >= b ? m[10] : m[7], m[11]};
    AcquireSRWLockExclusive(&g_lock);
    if (LightState* s = Find(light)) {
        if (!s->havePos && (s->haveIntensity || s->haveSpace) && CanLog()) {
            Log("LIGHT %p is at (%.2f, %.2f, %.2f)", light, p[0], p[1], p[2]);
        }
        memcpy(s->pos, p, sizeof s->pos);
        s->havePos = true;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void PointIntensity(void* light, const float* v) {
    NoteIntensity("point", light, v, __builtin_return_address(0));
    g_pointIntensity(light, v);
}
void SpotIntensity(void* light, const float* v) {
    NoteIntensity("spot", light, v, __builtin_return_address(0));
    g_spotIntensity(light, v);
}
void SunIntensity(void* light, const float* v) {
    NoteIntensity("sun", light, v, __builtin_return_address(0));
    g_sunIntensity(light, v);
}
void PointMatrix(void* light, const float* m) {
    NoteMatrix(light, m);
    g_pointMatrix(light, m);
}
void SpotMatrix(void* light, const float* m) {
    NoteMatrix(light, m);
    g_spotMatrix(light, m);
}

void SetSpace(void* light, void* space) {
    void* ret = __builtin_return_address(0);
    AcquireSRWLockExclusive(&g_lock);
    LightState* s = Find(light);
    if (s && (!s->haveSpace || s->space != space)) {
        const bool added = space != nullptr;
        s->space = space;
        s->haveSpace = true;
        if (CanLog()) {
            char pos[64];
            PosText(*s, pos, sizeof pos);
            Log("LIGHT %s at %s light %p from exe+0x%llX", added ? "added to scene" : "removed",
                pos, light, Caller(ret));
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_setSpace(light, space);
}

void LutBlend(void* tonemap, float value) {
    AcquireSRWLockExclusive(&g_lock);
    if (fabsf(value - g_lutBlend) > 0.01f && CanLog()) {
        g_lutBlend = value;
        Log("TONEMAP colour grading blend %.3f from exe+0x%llX", value,
            Caller(__builtin_return_address(0)));
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_lutBlendFn(tonemap, value);
}

// Occlusion gates (doors that hide what's behind them) and environment maps.
using GateStateFn = void (*)(void* env, unsigned gate, bool open, bool other);
using GatePropsFn = void (*)(void* env, unsigned gate, const float* matrix, const float* size);
using EnvUseFn = void (*)(void* map);
GateStateFn g_gateState;
GatePropsFn g_gateProps;
EnvUseFn g_envUse;
constexpr unsigned kMaxGates = 8192;
signed char g_gateOpen[kMaxGates];  // 0 unknown, 1 closed, 2 open; plus 4 if `other` set
bool g_gateProp[kMaxGates];
const void* g_lastEnvMap;

void GateState(void* env, unsigned gate, bool open, bool other) {
    const signed char value = static_cast<signed char>((open ? 2 : 1) | (other ? 4 : 0));
    AcquireSRWLockExclusive(&g_lock);
    const bool known = gate < kMaxGates;
    if ((!known || g_gateOpen[gate] != value) && CanLog()) {
        Log("GATE %u %s (second flag %d) from exe+0x%llX", gate, open ? "open" : "closed",
            other ? 1 : 0, Caller(__builtin_return_address(0)));
    }
    if (known) g_gateOpen[gate] = value;
    ReleaseSRWLockExclusive(&g_lock);
    g_gateState(env, gate, open, other);
}

void GateProps(void* env, unsigned gate, const float* m, const float* size) {
    AcquireSRWLockExclusive(&g_lock);
    if (gate < kMaxGates && !g_gateProp[gate] && m && size && CanLog()) {
        g_gateProp[gate] = true;
        Log("GATE %u placed at (%.2f, %.2f, %.2f) size (%.2f, %.2f, %.2f) from exe+0x%llX",
            gate, m[9], m[10], m[11], size[0], size[1], size[2],
            Caller(__builtin_return_address(0)));
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_gateProps(env, gate, m, size);
}

void EnvUse(void* map) {
    AcquireSRWLockExclusive(&g_lock);
    if (map != g_lastEnvMap && CanLog()) {
        g_lastEnvMap = map;
        Log("ENVMAP %p in use from exe+0x%llX", map, Caller(__builtin_return_address(0)));
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_envUse(map);
}

// Time of day. SetTime(hours, minutes, seconds, blend seconds) at +0x497230: called with 12:00
// at engine setup (+0x469584) and by the level script command "SetTime" (+0x498052). The
// object is the static TimeOfDay at +0x1182E40: +0x08 current time (seconds of the day,
// double), +0x20/+0x28 blend start/target, +0x30 blend speed, +0x34 blend progress (0-1).
constexpr uintptr_t kSetTime = 0x497230;
constexpr uint8_t kSetTimeBytes[] = {0x48, 0x83, 0xEC, 0x58, 0xF2, 0x0F, 0x10, 0x0D};
constexpr uintptr_t kTimeOfDay = 0x1182E40;
using SetTimeFn = void (*)(void* tod, int hours, int minutes, int seconds, float blend);
SetTimeFn g_setTime;
volatile bool g_timeReady;

const char* SetTimeSource(unsigned long long caller) {
    if (caller == 0x469589) return "engine setup";
    if (caller == 0x498057) return "level script SetTime";
    return "other";
}

void ResetPerLoad();  // defined below the command and world simulation state

void SetTime(void* tod, int hours, int minutes, int seconds, float blend) {
    const unsigned long long caller = Caller(__builtin_return_address(0));
    if (caller == 0x469589) ResetPerLoad();  // engine setup: a new load starts
    Log("TIME SetTime %02d:%02d:%02d blend %.2f s from %s (exe+0x%llX), time was %.0f s",
        hours, minutes, seconds, blend, SetTimeSource(caller), caller,
        Field<double>(tod, 0x08));
    g_setTime(tod, hours, minutes, seconds, blend);
    g_timeReady = true;
}

void Clock(double seconds, char* out, size_t size) {
    const int s = static_cast<int>(seconds);
    snprintf(out, size, "%02d:%02d:%02d", s / 3600 % 24, s / 60 % 60, s % 60);
}

// Watches the time of day and the auto-exposure range for changes.
void WatchTime() {
    static double lastTime = -1;
    static float lastProgress = -1, lastMin = -1, lastMax = -1;
    static bool lastAuto, haveAuto;
    static float* expMin;
    static float* expMax;
    static bool* autoExp;
    if (!expMin) {
        HMODULE rend = GetModuleHandleW(L"renderer_x64_f.dll");
        if (!rend) return;
        expMin = reinterpret_cast<float*>(
            GetProcAddress(rend, "?AutoExposureMin@RenderParams@rend@@2MA"));
        expMax = reinterpret_cast<float*>(
            GetProcAddress(rend, "?AutoExposureMax@RenderParams@rend@@2MA"));
        autoExp = reinterpret_cast<bool*>(
            GetProcAddress(rend, "?AutoExposure@RenderOptions@rend@@2_NA"));
        if (!expMin || !expMax || !autoExp) return;
    }
    if (*expMin != lastMin || *expMax != lastMax || !haveAuto || *autoExp != lastAuto) {
        lastMin = *expMin;
        lastMax = *expMax;
        lastAuto = *autoExp;
        haveAuto = true;
        Log("EXPOSURE auto %s, range %.3f to %.3f", lastAuto ? "on" : "off", lastMin, lastMax);
    }
    if (!g_timeReady) return;
    const void* tod = reinterpret_cast<const void*>(Abs(kTimeOfDay));
    const double now = Field<double>(tod, 0x08);
    const float progress = Field<float>(tod, 0x34);
    // Log jumps (over a minute of game time) and the start and end of blends.
    const bool blending = progress > 0.f && progress < 1.f;
    const bool wasBlending = lastProgress > 0.f && lastProgress < 1.f;
    if (fabs(now - lastTime) > 60.0 || blending != wasBlending) {
        char clock[16], from[16], to[16];
        Clock(now, clock, sizeof clock);
        Clock(Field<double>(tod, 0x20), from, sizeof from);
        Clock(Field<double>(tod, 0x28), to, sizeof to);
        Log("TIME now %s (%.0f s), blend %s -> %s progress %.2f", clock, now, from, to,
            progress);
        lastTime = now;
    }
    lastProgress = progress;
}

// Level script commands. Every command is matched by name with +0x39EEC0 (command, name),
// which returns true on a match, so a match means that command is running. The first
// kPerCommand runs of each command are logged. Sky hacks: AnssiSkyHack(object, 4 names) at
// +0x4B38C0 swaps textures on an object; ClearAllAnssiSkyHacks at +0x4B2340 undoes them.
constexpr uintptr_t kCommandIs = 0x39EEC0;
constexpr uint8_t kCommandIsBytes[] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x09};
constexpr uintptr_t kSkyHack = 0x4B38C0;
constexpr uint8_t kSkyHackBytes[] = {0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55};
constexpr uintptr_t kClearSkyHacks = 0x4B2340;
constexpr uint8_t kClearSkyHacksBytes[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x57};
constexpr int kPerCommand = 20;
constexpr int kMaxCommands = 1024;
using CommandIsFn = bool (*)(void* command, const char* name);
using SkyHackFn = void (*)(void* self, const char* a, const char* b, const char* c,
                           const char* d);
using ClearSkyHacksFn = void (*)();
CommandIsFn g_commandIs;
SkyHackFn g_skyHack;
ClearSkyHacksFn g_clearSkyHacks;
const char* g_commandNames[kMaxCommands];
int g_commandRuns[kMaxCommands];
int g_commandCount;

bool CommandIs(void* command, const char* name) {
    const bool match = g_commandIs(command, name);
    if (!match) return false;
    const unsigned long long caller = Caller(__builtin_return_address(0));
    AcquireSRWLockExclusive(&g_lock);
    int i = 0;
    while (i < g_commandCount && g_commandNames[i] != name) ++i;
    if (i == g_commandCount && g_commandCount < kMaxCommands) {
        g_commandNames[g_commandCount++] = name;
    }
    if (i < kMaxCommands && ++g_commandRuns[i] <= kPerCommand && CanLog()) {
        Log("SCRIPT %s (run %d, from exe+0x%llX)", name, g_commandRuns[i], caller);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return true;
}

const char* Text(const char* s) { return s ? s : "(null)"; }

void SkyHack(void* self, const char* a, const char* b, const char* c, const char* d) {
    Log("SKY AnssiSkyHack on object %u: \"%s\" \"%s\" \"%s\" \"%s\"",
        Field<unsigned>(self, 0xCC), Text(a), Text(b), Text(c), Text(d));
    g_skyHack(self, a, b, c, d);
}

void ClearSkyHacks() {
    Log("SKY ClearAllAnssiSkyHacks (from exe+0x%llX)", Caller(__builtin_return_address(0)));
    g_clearSkyHacks();
}

bool HookGame(uintptr_t offset, const uint8_t* bytes, size_t size, void* detour,
              void** original, const char* name) {
    if (BytesMatch(offset, bytes, size) && CreateHook(offset, detour, original, name) &&
        MH_EnableHook(reinterpret_cast<void*>(Abs(offset))) == MH_OK) {
        return true;
    }
    Log("Light diagnostics: %s hook NOT installed (bytes differ).", name);
    return false;
}

// The renderer's WorldSimulationInterfaceWrapper (vtable at renderer +0x38F1F0): how the game
// hands the sky, atmosphere and sun/moon light to the renderer. Methods named from the
// renderer's own labels, matched to slots by argument type (slot 0x38 is confirmed by the
// game's SetSunMoonIntensityMultiplier code). Each value is logged when it changes.
using WsFloatFn = void (*)(void* self, float value);
using WsPtrFn = void (*)(void* self, const void* value);
using WsBoolFn = void (*)(void* self, bool value);
using WsUpdateFn = void (*)(void* self, float a, float b, float c, float d);
WsFloatFn g_wsTimeOfDay, g_wsSunMoon;
WsPtrFn g_wsAtmosphere, g_wsSkyMesh, g_wsDirIntensity, g_wsDirDirection;
WsBoolFn g_wsDirEnable;
WsUpdateFn g_wsUpdate;
struct WsState {
    float timeOfDay = -1, sunMoon = -1, update[2] = {-1, -1};
    float atmosphere[12], dirIntensity[3] = {-1, -1, -1}, dirDirection[3] = {9, 9, 9};
    const void* atmospherePtr;
    const void* skyMesh;
    int dirEnable = -1;
    bool haveAtmosphere;
} g_ws;

bool Moved(float a, float b, float tolerance) { return fabsf(a - b) > tolerance; }

void WsTimeOfDay(void* self, float value) {
    AcquireSRWLockExclusive(&g_lock);
    if (Moved(value, g_ws.timeOfDay, 0.01f) && CanLog()) {
        g_ws.timeOfDay = value;
        Log("WORLD setTimeOfDay %.3f", value);
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_wsTimeOfDay(self, value);
}

void WsSunMoon(void* self, float value) {
    AcquireSRWLockExclusive(&g_lock);
    if (Moved(value, g_ws.sunMoon, 0.001f) && CanLog()) {
        g_ws.sunMoon = value;
        Log("WORLD setSunMoonIntensityMultiplier %.3f", value);
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_wsSunMoon(self, value);
}

void WsAtmosphere(void* self, const void* value) {
    AcquireSRWLockExclusive(&g_lock);
    if (value && (!g_ws.haveAtmosphere || value != g_ws.atmospherePtr ||
                  memcmp(value, g_ws.atmosphere, sizeof g_ws.atmosphere) != 0)) {
        memcpy(g_ws.atmosphere, value, sizeof g_ws.atmosphere);
        g_ws.atmospherePtr = value;
        g_ws.haveAtmosphere = true;
        const float* f = g_ws.atmosphere;
        if (CanLog()) {
            Log("WORLD setAtmosphericCondition %p: %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f "
                "%.3f %.3f %.3f %.3f", value, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7],
                f[8], f[9], f[10], f[11]);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_wsAtmosphere(self, value);
}

void WsSkyMesh(void* self, const void* value) {
    AcquireSRWLockExclusive(&g_lock);
    if (value != g_ws.skyMesh && CanLog()) {
        g_ws.skyMesh = value;
        Log("WORLD setSkyMesh %p", value);
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_wsSkyMesh(self, value);
}

void WsDirEnable(void* self, bool value) {
    AcquireSRWLockExclusive(&g_lock);
    if (g_ws.dirEnable != (value ? 1 : 0) && CanLog()) {
        g_ws.dirEnable = value ? 1 : 0;
        Log("WORLD setEnableDirectionalLight %d", value ? 1 : 0);
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_wsDirEnable(self, value);
}

void NoteVector(const char* what, float* last, const void* value, float tolerance) {
    if (!value) return;
    const float* v = static_cast<const float*>(value);
    AcquireSRWLockExclusive(&g_lock);
    if ((Moved(v[0], last[0], tolerance) || Moved(v[1], last[1], tolerance) ||
         Moved(v[2], last[2], tolerance)) && CanLog()) {
        memcpy(last, v, 3 * sizeof(float));
        Log("WORLD %s (%.3f, %.3f, %.3f)", what, v[0], v[1], v[2]);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void WsDirIntensity(void* self, const void* value) {
    NoteVector("setDirectionalLightIntensity", g_ws.dirIntensity, value, 0.01f);
    g_wsDirIntensity(self, value);
}

void WsDirDirection(void* self, const void* value) {
    NoteVector("setDirectionalLightDirection", g_ws.dirDirection, value, 0.05f);
    g_wsDirDirection(self, value);
}

// a = game time, b = frame time, c and d come from the game's world object (+0x193B0/B4).
void WsUpdate(void* self, float a, float b, float c, float d) {
    AcquireSRWLockExclusive(&g_lock);
    if ((Moved(c, g_ws.update[0], 0.01f) || Moved(d, g_ws.update[1], 0.01f)) && CanLog()) {
        g_ws.update[0] = c;
        g_ws.update[1] = d;
        Log("WORLD updateSimulation values %.3f %.3f (game time %.1f)", c, d, a);
    }
    ReleaseSRWLockExclusive(&g_lock);
    g_wsUpdate(self, a, b, c, d);
}

// Each load logs its commands and world simulation values afresh, so loads can be compared.
void ResetPerLoad() {
    AcquireSRWLockExclusive(&g_lock);
    memset(g_commandRuns, 0, sizeof g_commandRuns);
    g_ws = WsState{};
    ReleaseSRWLockExclusive(&g_lock);
    Log("--- new load: script command counts and world simulation values reset ---");
}

int HookWorldSimulation() {
    HMODULE rend = GetModuleHandleW(L"renderer_x64_f.dll");
    if (!rend) return 0;
    const uint8_t floatArg[] = {0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x10};
    const uint8_t ptrArg[] = {0x48, 0x89, 0x54, 0x24, 0x10};
    const uint8_t boolArg[] = {0x88, 0x54, 0x24, 0x10};
    const uint8_t refArg[] = {0x48, 0x83, 0xEC, 0x38, 0x4C, 0x8B, 0x41, 0x10};
    const uint8_t updateArg[] = {0xF3, 0x0F, 0x11, 0x5C, 0x24, 0x20};
    struct {
        uintptr_t rva;
        const uint8_t* bytes;
        size_t size;
        void* detour;
        void** original;
    } hooks[] = {
        {0x2A3B10, floatArg, sizeof floatArg, reinterpret_cast<void*>(WsTimeOfDay),
         reinterpret_cast<void**>(&g_wsTimeOfDay)},
        {0x2A3960, ptrArg, sizeof ptrArg, reinterpret_cast<void*>(WsAtmosphere),
         reinterpret_cast<void**>(&g_wsAtmosphere)},
        {0x2A3AB0, ptrArg, sizeof ptrArg, reinterpret_cast<void*>(WsSkyMesh),
         reinterpret_cast<void**>(&g_wsSkyMesh)},
        {0x2A3AE0, floatArg, sizeof floatArg, reinterpret_cast<void*>(WsSunMoon),
         reinterpret_cast<void**>(&g_wsSunMoon)},
        {0x2A39F0, boolArg, sizeof boolArg, reinterpret_cast<void*>(WsDirEnable),
         reinterpret_cast<void**>(&g_wsDirEnable)},
        {0x2A39C0, refArg, sizeof refArg, reinterpret_cast<void*>(WsDirIntensity),
         reinterpret_cast<void**>(&g_wsDirIntensity)},
        {0x2A3990, refArg, sizeof refArg, reinterpret_cast<void*>(WsDirDirection),
         reinterpret_cast<void**>(&g_wsDirDirection)},
        {0x2A3B40, updateArg, sizeof updateArg, reinterpret_cast<void*>(WsUpdate),
         reinterpret_cast<void**>(&g_wsUpdate)},
    };
    int ok = 0;
    for (auto& h : hooks) {
        void* target = reinterpret_cast<char*>(rend) + h.rva;
        if (memcmp(target, h.bytes, h.size) == 0 &&
            MH_CreateHook(target, h.detour, h.original) == MH_OK &&
            MH_EnableHook(target) == MH_OK) {
            ++ok;
        } else {
            Log("Light diagnostics: world simulation hook at renderer+0x%llX NOT installed.",
                static_cast<unsigned long long>(h.rva));
        }
    }
    return ok;
}

DWORD WINAPI MarkKey(LPVOID) {
    for (int tick = 0;; ++tick) {
        if (GetAsyncKeyState(VK_F7) & 1) {
            Log("MARK (F7)");
            if (g_timeReady) {
                char clock[16];
                Clock(Field<double>(reinterpret_cast<const void*>(Abs(kTimeOfDay)), 0x08),
                      clock, sizeof clock);
                Log("TIME at mark: %s", clock);
            }
        }
        if (tick % 5 == 0) WatchTime();
        Sleep(20);
    }
}

}  // namespace

bool InstallLightDiagnostics() {
    HMODULE rend = GetModuleHandleW(L"renderer_x64_f.dll");
    struct {
        const char* name;
        void* detour;
        void** original;
    } hooks[] = {
        {"?setIntensity@PointLightWrapper@rend@@QEAAXAEBV?$Vector3Template@M@m@@@Z",
         reinterpret_cast<void*>(PointIntensity), reinterpret_cast<void**>(&g_pointIntensity)},
        {"?setIntensity@SpotLightWrapper@rend@@QEAAXAEBV?$Vector3Template@M@m@@@Z",
         reinterpret_cast<void*>(SpotIntensity), reinterpret_cast<void**>(&g_spotIntensity)},
        {"?setIntensity@SunLightWrapper@rend@@QEAAXAEBV?$Vector3Template@M@m@@@Z",
         reinterpret_cast<void*>(SunIntensity), reinterpret_cast<void**>(&g_sunIntensity)},
        {"?setMatrix@PointLightWrapper@rend@@QEAAXAEBV?$Matrix4x3Template@M@m@@@Z",
         reinterpret_cast<void*>(PointMatrix), reinterpret_cast<void**>(&g_pointMatrix)},
        {"?setLightToWorld@SpotLightWrapper@rend@@QEAAXAEBV?$Matrix4x3Template@M@m@@@Z",
         reinterpret_cast<void*>(SpotMatrix), reinterpret_cast<void**>(&g_spotMatrix)},
        {"?setPrimarySpace@LightWrapper@rend@@QEAAXPEAVSpaceInterfaceWrapper@2@@Z",
         reinterpret_cast<void*>(SetSpace), reinterpret_cast<void**>(&g_setSpace)},
        {"?setColorGradingLUTBlend@TonemapWrapper@rend@@QEAAXM@Z",
         reinterpret_cast<void*>(LutBlend), reinterpret_cast<void**>(&g_lutBlendFn)},
        {"?setGateState@UmbraEnvironment@rend@@QEAAXI_N0@Z",
         reinterpret_cast<void*>(GateState), reinterpret_cast<void**>(&g_gateState)},
        {"?setGateGameProperties@UmbraEnvironment@rend@@QEAAXIAEBV?$Matrix4x3Template@M@m@@"
         "AEBV?$Vector3Template@M@4@@Z",
         reinterpret_cast<void*>(GateProps), reinterpret_cast<void**>(&g_gateProps)},
        {"?use@EnvironmentMap@rend@@QEAAXXZ",
         reinterpret_cast<void*>(EnvUse), reinterpret_cast<void**>(&g_envUse)},
    };
    int ok = 0;
    for (auto& h : hooks) {
        void* target = rend ? reinterpret_cast<void*>(GetProcAddress(rend, h.name)) : nullptr;
        if (target && MH_CreateHook(target, h.detour, h.original) == MH_OK &&
            MH_EnableHook(target) == MH_OK) {
            ++ok;
        } else {
            Log("Light diagnostics: could not hook %s", h.name);
        }
    }
    const int game =
        HookGame(kSetTime, kSetTimeBytes, sizeof kSetTimeBytes,
                 reinterpret_cast<void*>(SetTime), reinterpret_cast<void**>(&g_setTime),
                 "time of day") +
        HookGame(kCommandIs, kCommandIsBytes, sizeof kCommandIsBytes,
                 reinterpret_cast<void*>(CommandIs), reinterpret_cast<void**>(&g_commandIs),
                 "script command") +
        HookGame(kSkyHack, kSkyHackBytes, sizeof kSkyHackBytes,
                 reinterpret_cast<void*>(SkyHack), reinterpret_cast<void**>(&g_skyHack),
                 "sky hack") +
        HookGame(kClearSkyHacks, kClearSkyHacksBytes, sizeof kClearSkyHacksBytes,
                 reinterpret_cast<void*>(ClearSkyHacks),
                 reinterpret_cast<void**>(&g_clearSkyHacks), "clear sky hacks");
    Log("Light diagnostics: %d of 4 game hooks installed.", game);
    Log("Light diagnostics: %d of 8 world simulation hooks installed.", HookWorldSimulation());
    if (!ok) return false;
    if (HANDLE t = CreateThread(nullptr, 0, MarkKey, nullptr, 0, nullptr)) CloseHandle(t);
    Log("Light diagnostics: %d of %d hooks. F7 writes a MARK line.", ok,
        static_cast<int>(sizeof hooks / sizeof hooks[0]));
    return true;
}
