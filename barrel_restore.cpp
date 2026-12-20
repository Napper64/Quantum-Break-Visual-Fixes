// SyncBarrelRestore (B): exploded barrels and canisters are put back after their smoke and fire
// have rewound, not during it.
//
// Exploded barrels/canisters aren't in their frozen-time rewind group; only their smoke, fire,
// lights and sounds are. Their RewindingStutterObjectComponent (update 0x28D0D0) restores them
// on its own timer: when its timer passes 0.3 s (exe+0x1159938) it rebuilds a broken object
// with 0x4B36D0 (called at 0x28DEE6) and resets its damage component with 0x15A750 (called at
// 0x28DF10). That happens about 0.4 s into a 1.5 s smoke rewind, so the barrel is whole while
// its smoke is still rewinding.
//
// The component's return: in state 1 ([component+0x120]+0x164) its timer (+0x168) counts to
// 3.0 s (exe+0x1159868; EnableStutterRewinding sets it to 3.0 directly). The update that
// passes 3.0 captures the object's current pose as the start of the return and switches to
// state 2, the return animation (timer 0..0.3 s), then the rebuild above.
//
// While any rewind group is playing back (state 2 or 3 after the rewind recorder's playback
// update 0x2EAB00):
//  - the component update of a broken breakable that is about to start its return (state 1,
//    timer within one tick of 3.0) is skipped until the rewind has no more than the
//    animation's length (plus one tick) left. The return then starts from where the debris
//    is at that moment and plays over the end of the smoke's rewind;
//  - the two restore calls from that component path are held and run, in order, once the
//    playback has ended.
// Cars are rewound inside their group and don't use this path. Held calls run anyway after
// kMaxHoldMs.

#include "MinHook.h"
#include "common.h"

namespace {

constexpr uintptr_t kPlaybackUpdate = 0x2EAB00;
constexpr uintptr_t kResetObject = 0x4B36D0, kResetDamage = 0x15A750;
constexpr uintptr_t kComponentUpdate = 0x28D0D0;
constexpr uintptr_t kResetObjectReturn = 0x28DEEB, kResetDamageReturn = 0x28DF15;
const uint8_t kPlaybackUpdateBytes[] = {0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x5B, 0x20, 0x55,
                                        0x48, 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00};
const uint8_t kResetObjectBytes[] = {0x48, 0x89, 0x6C, 0x24, 0x18, 0x57, 0x48,
                                     0x83, 0xEC, 0x50, 0x48, 0x8B, 0xF9};
const uint8_t kResetDamageBytes[] = {0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7,
                                     0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF};
const uint8_t kComponentUpdateBytes[] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x48, 0x08, 0x55,
                                         0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55};
// The call sites themselves, so the return addresses are known to be these calls.
const uint8_t kResetObjectCall[] = {0xE8};   // at 0x28DEE6
const uint8_t kResetDamageCall[] = {0xE8};   // at 0x28DF10
constexpr size_t kGroups = 0x20, kGroupCount = 0x28;  // playback manager: entries, count
constexpr size_t kGroupSize = 0x80, kGroupState = 4, kGroupMode = 8;
constexpr size_t kGroupSpeed = 0x1C, kGroupPosition = 0x60;  // float, double
constexpr ULONGLONG kMaxHoldMs = 10000;
constexpr uintptr_t kReturnTime = 0x1159938;  // float: return animation length (0.3 s)
constexpr uintptr_t kReturnStart = 0x1159868;  // float: state-1 timer that starts it (3.0 s)
constexpr float kTick = 1.f / 30.f;
// Component fields (in the data at component+0x120).
constexpr size_t kComponentData = 0x120, kReturnState = 0x164, kReturnTimer = 0x168;
constexpr size_t kOwner = 0x150;
constexpr size_t kOwnerInstanceId = 0x94;
constexpr size_t kCollisionPackageSlot = 0x1F8;  // game object vtable: collision package

using GetObjectFn = void* (*)(void* manager, unsigned id);
using PackageQueryFn = bool (*)(const void* package);
using PackageCountFn = int (*)(const void* package);
void** g_objectManager;  // &GameObjectManager::sm_pInstance
GetObjectFn g_getObject;
PackageQueryFn g_isBroken;
PackageCountFn g_breakableCount;
float g_remaining;  // longest time left of a playing mode-0 rewind, seconds
unsigned g_paused;
bool g_lookupsOk;  // the engine/physics exports used by OwnerIsBroken were found

using PlaybackUpdateFn = void (*)(void* manager);
using ResetObjectFn = void (*)(void* object, void* state);
using ResetDamageFn = void (*)(void* component);
using ComponentUpdateFn = void (*)(void* component);
PlaybackUpdateFn g_playbackUpdate;
ResetObjectFn g_resetObject;
ResetDamageFn g_resetDamage;
ComponentUpdateFn g_componentUpdate;

struct Held {
    bool isObject;
    void* target;  // object (reset) or damage component
    void* state;   // reset's second argument
};
Held g_held[64];
unsigned g_heldCount;
ULONGLONG g_heldSince;
bool g_playing;  // a rewind group was playing back at the last playback update
bool g_releasing;
unsigned g_logged;

void LogLimited(const char* what, unsigned count) {
    if (g_logged < 40) {
        ++g_logged;
        Log("Barrel restore: %s (%u held).", what, count);
    }
}

void ReleaseHeld(const char* why) {
    if (!g_heldCount || g_releasing) return;
    g_releasing = true;
    const unsigned count = g_heldCount;
    for (unsigned i = 0; i < count; ++i) {
        const Held& h = g_held[i];
        if (h.isObject) {
            g_resetObject(h.target, h.state);
        } else {
            g_resetDamage(h.target);
        }
    }
    g_heldCount = 0;
    g_releasing = false;
    LogLimited(why, count);
}

void MaybeRelease() {
    if (!g_heldCount) return;
    if (!g_playing) {
        ReleaseHeld("rewind ended, restored held objects");
    } else if (GetTickCount64() - g_heldSince > kMaxHoldMs) {
        ReleaseHeld("rewind still playing after 10 s, restored held objects anyway");
    }
}

bool Hold(bool isObject, void* target, void* state) {
    if (g_heldCount >= 64) return false;
    if (!g_heldCount) g_heldSince = GetTickCount64();
    g_held[g_heldCount++] = {isObject, target, state};
    LogLimited(isObject ? "holding an exploded object's restore until its rewind ends"
                        : "holding its damage reset",
               g_heldCount);
    return true;
}

void PlaybackUpdate(void* manager) {
    g_playbackUpdate(manager);
    bool playing = false;
    float remaining = 0.f;
    uint8_t* groups = Field<uint8_t*>(manager, kGroups);
    const uint64_t count = Field<uint64_t>(manager, kGroupCount);
    for (uint64_t i = 0; groups && i < count; ++i) {
        const uint8_t* group = groups + i * kGroupSize;
        const int state = Field<int>(group, kGroupState);
        if (state != 2 && state != 3) continue;
        playing = true;
        const float speed = Field<float>(group, kGroupSpeed);
        if (Field<int>(group, kGroupMode) == 0 && speed > 0.f) {
            const float left = static_cast<float>(Field<double>(group, kGroupPosition)) / speed;
            if (left > remaining) remaining = left;
        }
    }
    g_playing = playing;
    g_remaining = playing ? remaining : 0.f;
    if (!playing) g_paused = 0;
    MaybeRelease();
}

// True if the component's owner is a broken breakable (an exploded barrel or canister).
bool OwnerIsBroken(const uint8_t* data) {
    const uint8_t* owner = Field<const uint8_t*>(data, kOwner);
    void* manager = g_objectManager ? *g_objectManager : nullptr;
    if (!owner || !manager) return false;
    void* object = g_getObject(manager, Field<unsigned>(owner, kOwnerInstanceId));
    if (!object) return false;
    using PackageFn = void* (*)(void* object);
    PackageFn getPackage = (*reinterpret_cast<PackageFn**>(object))[kCollisionPackageSlot / 8];
    const void* package = getPackage(object);
    return package && g_isBroken(package) && g_breakableCount(package) > 0;
}

// True while an exploded object's return animation should wait for the smoke rewind.
bool WaitForRewind(void* component) {
    if (!g_playing) return false;
    const uint8_t* data = Field<const uint8_t*>(component, kComponentData);
    if (!data || Field<int>(data, kReturnState) != 1) return false;
    const float returnStart = *reinterpret_cast<const float*>(Abs(kReturnStart));
    if (Field<float>(data, kReturnTimer) < returnStart - kTick) return false;
    const float returnTime = *reinterpret_cast<const float*>(Abs(kReturnTime));
    if (g_remaining <= returnTime + kTick) return false;
    if (!OwnerIsBroken(data)) return false;
    if (g_paused++ == 0) {
        Log("Barrel restore: holding an exploded object's return until %.2f s of the rewind "
            "are left (%.2f s now).",
            returnTime, g_remaining);
    }
    return true;
}

void ResetObject(void* object, void* state) {
    if (g_playing && !g_releasing &&
        reinterpret_cast<uintptr_t>(__builtin_return_address(0)) == Abs(kResetObjectReturn) &&
        Hold(true, object, state)) {
        return;
    }
    g_resetObject(object, state);
}

void ResetDamage(void* component) {
    if (g_playing && !g_releasing &&
        reinterpret_cast<uintptr_t>(__builtin_return_address(0)) == Abs(kResetDamageReturn) &&
        Hold(false, component, nullptr)) {
        return;
    }
    g_resetDamage(component);
}

void ComponentUpdate(void* component) {
    MaybeRelease();
    if (g_lookupsOk && WaitForRewind(component)) return;
    g_componentUpdate(component);
}

bool HookAt(uintptr_t offset, const uint8_t* bytes, size_t size, void* detour, void** original,
            const char* name) {
    if (!BytesMatch(offset, bytes, size)) {
        Log("Barrel restore: %s at +0x%llX doesn't match.", name,
            static_cast<unsigned long long>(offset));
        return false;
    }
    return CreateHook(offset, detour, original, name);
}

}  // namespace

bool InstallSyncBarrelRestore() {
    HMODULE rl = GetModuleHandleW(L"rl_x64_f.dll");
    HMODULE physics = GetModuleHandleW(L"physics_x64_f.dll");
    if (rl && physics) {
        g_objectManager = reinterpret_cast<void**>(
            GetProcAddress(rl, "?sm_pInstance@GameObjectManager@r@@1PEAV12@EA"));
        g_getObject = reinterpret_cast<GetObjectFn>(GetProcAddress(
            rl, "?getGameObjectForInstanceID@GameObjectManager@r@@QEBAPEAVGameObject@2@I@Z"));
        g_isBroken = reinterpret_cast<PackageQueryFn>(
            GetProcAddress(physics, "?isBroken@CollisionPackage@physics@@QEBA_NXZ"));
        g_breakableCount = reinterpret_cast<PackageCountFn>(GetProcAddress(
            physics, "?getBreakableRigidBodyCount@CollisionPackage@physics@@QEBAHXZ"));
    }
    g_lookupsOk = g_objectManager && g_getObject && g_isBroken && g_breakableCount;
    if (!g_lookupsOk) {
        Log("Barrel restore: engine lookups not found; the return animation won't be delayed.");
    }
    if (!BytesMatch(kResetObjectReturn - 5, kResetObjectCall, 1) ||
        !BytesMatch(kResetDamageReturn - 5, kResetDamageCall, 1)) {
        Log("Barrel restore: the component's restore calls aren't where expected.");
        return false;
    }
    if (!HookAt(kPlaybackUpdate, kPlaybackUpdateBytes, sizeof kPlaybackUpdateBytes,
                reinterpret_cast<void*>(PlaybackUpdate),
                reinterpret_cast<void**>(&g_playbackUpdate), "rewind playback update") ||
        !HookAt(kResetObject, kResetObjectBytes, sizeof kResetObjectBytes,
                reinterpret_cast<void*>(ResetObject), reinterpret_cast<void**>(&g_resetObject),
                "object reset") ||
        !HookAt(kResetDamage, kResetDamageBytes, sizeof kResetDamageBytes,
                reinterpret_cast<void*>(ResetDamage), reinterpret_cast<void**>(&g_resetDamage),
                "damage reset") ||
        !HookAt(kComponentUpdate, kComponentUpdateBytes, sizeof kComponentUpdateBytes,
                reinterpret_cast<void*>(ComponentUpdate),
                reinterpret_cast<void**>(&g_componentUpdate), "stutter rewind update")) {
        return false;
    }
    const uintptr_t hooked[] = {kPlaybackUpdate, kResetObject, kResetDamage, kComponentUpdate};
    for (uintptr_t offset : hooked) {
        if (MH_EnableHook(reinterpret_cast<void*>(Abs(offset))) != MH_OK) {
            Log("Barrel restore: could not enable the hook at +0x%llX.",
                static_cast<unsigned long long>(offset));
            return false;
        }
    }
    Log("Barrel restore: exploded objects are put back after their rewind ends.");
    return true;
}
