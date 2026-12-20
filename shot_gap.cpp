// A: clean cutscene shot changes when cinematics run uncapped (FixShotCuts).
//
// Uncapped (timeline mode 1), the timeline runs at 30 ticks a second. Each tick, characters,
// props, dialogue and nested timelines start and stop by the integer frame (+0x614). Camera and
// curve (light, focus) events are sampled every rendered frame at lerp(previous, current), which
// trails that frame by up to one frame. Two problems followed at every cut:
//
// 1. A one-tick gap. CameraTimelineEvent evaluate (+0x101D10) applied a shot only while
//    start <= time < end (end = start + length - 1) and ended it at time >= end, while the next
//    shot starts at end + 1. With fractional time no shot drove the camera for one tick (a
//    frozen, wrong pose). Three byte patches make each shot cover start <= time < end + 1.
// 2. The camera ran a tick behind the scene. On the tick a new shot started, the camera still
//    showed the old shot while the scene was already set up for the new one. Shot sync: for
//    camera and curve events, once the timeline's integer frame has reached a shot boundary
//    (the event's start, or end + 1), the sampled time is raised to that boundary, so the
//    camera and lights switch on the same tick as everything else. This is applied to the
//    evaluate call and to the "active at this time?" check (vtable slot 15) the phase
//    dispatcher (+0x2E51C0) makes before it; A0's curve wrapper calls SyncShotTime too.
//    Within a shot the time is unchanged, so motion stays smooth; at 30 FPS the sampled time
//    already equals the frame, so nothing changes.
//
// With patch 1 a shot ends one frame later than the game made it. When a cutscene stops, the
// game evaluates each shot still running once more at that shot's last frame (start + length
// - 1), which ends it; with the patch that time no longer ends a shot, its end step never ran,
// and the player was left without weapons after the cutscene (act 1 part 3, act 2 part 2).
// So a shot on its last frame is evaluated at start + length, ending it as without the patch,
// when its timeline isn't playing (state +0x1D8 not 1 or 2; a stopped timeline is reset to 0)
// or is on its own last frame (length +0x624, minus 1). Playing shots keep the extra frame.

#include "MinHook.h"
#include "common.h"

namespace {

struct Patch {
    uintptr_t offset;
    uint8_t original[3];
    uint8_t patched[3];
    size_t size;
};

const Patch kPatches[] = {
    {0x101D98, {0xFF, 0xC8}, {0x66, 0x90}, 2},              // begin: dec eax -> nop
    {0x101DE9, {0x8D, 0x50, 0xFF}, {0x8D, 0x50, 0x00}, 3},  // apply: lea edx,[rax-1] -> [rax]
    {0x101E5B, {0x8D, 0x51, 0xFF}, {0x8D, 0x51, 0x00}, 3},  // end: lea edx,[rcx-1] -> [rcx]
};

constexpr uintptr_t kCameraEventEvaluate = 0x101D10;
constexpr uint8_t kCameraEventEvaluateBytes[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48,
                                                 0x89, 0x74, 0x24, 0x10, 0x57};
constexpr uintptr_t kTimelineVTable = 0xB044A8;     // TimelineInstanceState
constexpr uintptr_t kCameraEventVTable = 0xAADBD8;  // CameraTimelineEvent
constexpr uintptr_t kCurveEventVTable = 0xAB90D8;   // CurveTimelineEvent
constexpr uintptr_t kCameraIsActive = 0x1018B0;     // their vtable slot 15
constexpr uintptr_t kCurveIsActive = 0x147780;
constexpr size_t kIsActiveSlot = 15;
constexpr size_t kEventStart = 0x08;
constexpr size_t kEventLength = 0x0C;
constexpr size_t kEventTrack = 0x28;
constexpr size_t kTrackTimeline = 0x40;
constexpr size_t kTimelineFrame = 0x614;  // float, integer frame of this tick
constexpr size_t kTimelineLength = 0x624;  // int, frames (the frame stops at length - 1)
constexpr size_t kTimelineState = 0x1D8;   // int: 1 playing, 2 paused; 0/3 once stopped

using CameraEventEvaluateFn = void (*)(void* event, int phase, float time);
using IsActiveFn = bool (*)(void* event, float time);
CameraEventEvaluateFn g_cameraEventEvaluate;
IsActiveFn g_cameraIsActive;
IsActiveFn g_curveIsActive;
bool g_cameraEventHooked;
bool g_shotSync;
// Temporary test switches ([ShotCuts] in the ini, default on): camera shot start / end synced.
bool g_syncCameraStart = true, g_syncCameraEnd = true;
// Temporary test ([ShotCuts] KeepCameraAtCuts, default off): at a cut where the next shot on
// the same track starts on the same tick, skip the old shot's camera release (0x101500, called
// only from the end step 0x101B00), so the new shot's camera replaces it with no moment
// without a cinematic camera.
constexpr uintptr_t kReleaseCamera = 0x101500;
const uint8_t kReleaseCameraBytes[] = {0x48, 0x8B, 0x05};  // mov rax, [rip+...]
constexpr size_t kTrackEvents = 0x00, kTrackEventCount = 0x08;
using ReleaseCameraFn = void (*)(void* entity);
ReleaseCameraFn g_releaseCamera;
bool g_keepCameraAtCuts;
bool g_skipRelease;  // set during an end step at a cut with a following shot
unsigned g_keptCameras;

void ReleaseCamera(void* entity) {
    if (g_skipRelease) {
        if (++g_keptCameras <= 20) Log("Shot cuts test: kept the camera at a cut.");
        return;
    }
    g_releaseCamera(entity);
}

// True if another camera event on `event`'s track starts at frame `frame`.
bool NextShotStartsAt(void* event, int frame) {
    void* track = Field<void*>(event, 0x28);
    if (!track) return false;
    void** events = Field<void**>(track, kTrackEvents);
    const size_t count = Field<size_t>(track, kTrackEventCount);
    for (size_t i = 0; events && i < count && i < 4096; ++i) {
        void* other = events[i];
        if (other && other != event && VTable(other) == Abs(0xAADBD8) &&
            Field<int>(other, 0x08) == frame) {
            return true;
        }
    }
    return false;
}
unsigned g_syncs;
unsigned g_finalEnds;

void* EventTimeline(void* event) {
    void* track = Field<void*>(event, kEventTrack);
    return track ? Field<void*>(track, kTrackTimeline) : nullptr;
}

// A shot on its last frame (start + length - 1) whose timeline isn't playing, or is on its
// own last frame: returns start + length so the (patched) end check fires. Otherwise time.
float EndFinalShot(void* event, float time) {
    const int start = Field<int>(event, kEventStart);
    const int length = Field<int>(event, kEventLength);
    if (length <= 0) return time;
    const float end = static_cast<float>(start + length);
    if (time < end - 1.f || time >= end) return time;
    void* timeline = EventTimeline(event);
    if (!timeline || VTable(timeline) != Abs(kTimelineVTable)) return time;
    const int state = Field<int>(timeline, kTimelineState);
    const int timelineLength = Field<int>(timeline, kTimelineLength);
    const bool stopped = state != 1 && state != 2;
    const bool onLastFrame = timelineLength > 0 && start + length >= timelineLength &&
                             time >= static_cast<float>(timelineLength - 1);
    if (!stopped && !onLastFrame) return time;
    if (++g_finalEnds <= 20) {
        Log("Shot cuts: shot %p frames %d-%d ends on its last frame (%s).", event, start,
            start + length - 1, stopped ? "cutscene stopped" : "timeline's last frame");
    }
    return end;
}

void CameraEventEvaluate(void* event, int phase, float time) {
    if (event && g_shotSync) time = EndFinalShot(event, time);
    const float raw = time;
    time = SyncShotTime(event, time);
    // Test: an end step moved onto the cut tick, with the next shot starting at that frame.
    const int after = event ? Field<int>(event, 0x08) + Field<int>(event, 0x0C) : 0;
    g_skipRelease = g_keepCameraAtCuts && event && phase == 0 && raw < time &&
                    time == static_cast<float>(after) && NextShotStartsAt(event, after);
    if (g_cameraEventObserver) g_cameraEventObserver(event, phase, time);
    g_cameraEventEvaluate(event, phase, time);
    g_skipRelease = false;
}

bool CameraIsActive(void* event, float time) {
    return g_cameraIsActive(event, SyncShotTime(event, time));
}

bool CurveIsActive(void* event, float time) {
    return g_curveIsActive(event, SyncShotTime(event, time));
}

bool WrapIsActive(uintptr_t vtable, uintptr_t expected, void* wrapper, IsActiveFn* original) {
    const uintptr_t slot = vtable + kIsActiveSlot * 8;
    const uintptr_t target = Abs(expected);
    if (!BytesMatch(slot, reinterpret_cast<const uint8_t*>(&target), sizeof target)) return false;
    *original = reinterpret_cast<IsActiveFn>(target);
    return WritePointer(slot, wrapper);
}

}  // namespace

CameraEventObserver g_cameraEventObserver;

float SyncShotTime(void* event, float time) {
    if (!g_shotSync || !event) return time;
    void* track = Field<void*>(event, kEventTrack);
    void* timeline = track ? Field<void*>(track, kTrackTimeline) : nullptr;
    if (!timeline || VTable(timeline) != Abs(kTimelineVTable)) return time;
    const float frame = Field<float>(timeline, kTimelineFrame);
    const int start = Field<int>(event, kEventStart);
    const int length = Field<int>(event, kEventLength);
    const float begin = static_cast<float>(start);
    const float after = static_cast<float>(length > 0 ? start + length : start + 1);
    float synced = time;
    if (time < begin && begin <= frame) {
        synced = begin;  // shot started this tick
        if (!g_syncCameraStart && VTable(event) == Abs(kCameraEventVTable)) synced = time;
    } else if (time < after && after <= frame) {
        synced = after;  // shot ended this tick
        if (!g_syncCameraEnd && VTable(event) == Abs(kCameraEventVTable)) synced = time;
    }
    if (synced != time && start > 0 && ++g_syncs <= 40) {  // skip the cutscene's first frame
        Log("Shot sync: %s event %p frames %d-%.0f time %.3f -> %.3f (frame %.0f).",
            VTable(event) == Abs(kCurveEventVTable) ? "curve" : "camera", event, start,
            after - 1.f, time, synced, frame);
    }
    return synced;
}

bool EnsureCameraEventHook() {
    if (g_cameraEventHooked) return true;
    if (!BytesMatch(kCameraEventEvaluate, kCameraEventEvaluateBytes,
                    sizeof kCameraEventEvaluateBytes) ||
        !CreateHook(kCameraEventEvaluate, reinterpret_cast<void*>(CameraEventEvaluate),
                    reinterpret_cast<void**>(&g_cameraEventEvaluate), "camera event evaluate") ||
        MH_EnableHook(reinterpret_cast<void*>(Abs(kCameraEventEvaluate))) != MH_OK) {
        Log("Camera event evaluate: unexpected bytes or hook failed.");
        return false;
    }
    g_cameraEventHooked = true;
    return true;
}

bool InstallFixShotCuts() {
    for (const Patch& p : kPatches) {
        if (!BytesMatch(p.offset, p.original, p.size)) {
            Log("Shot cuts: unexpected bytes at +0x%llX; not installed.",
                static_cast<unsigned long long>(p.offset));
            return false;
        }
    }
    const uintptr_t cameraSlot = Abs(kCameraIsActive);
    const uintptr_t curveSlot = Abs(kCurveIsActive);
    if (!BytesMatch(kCameraEventVTable + kIsActiveSlot * 8,
                    reinterpret_cast<const uint8_t*>(&cameraSlot), sizeof cameraSlot) ||
        !BytesMatch(kCurveEventVTable + kIsActiveSlot * 8,
                    reinterpret_cast<const uint8_t*>(&curveSlot), sizeof curveSlot) ||
        !EnsureCameraEventHook()) {
        Log("Shot cuts: unexpected vtable slots or evaluate hook failed; not installed.");
        return false;
    }
    for (const Patch& p : kPatches) {
        if (!WriteCode(p.offset, p.patched, p.size)) {
            Log("Shot cuts: could not write +0x%llX.", static_cast<unsigned long long>(p.offset));
            return false;
        }
    }
    if (!WrapIsActive(kCameraEventVTable, kCameraIsActive, reinterpret_cast<void*>(CameraIsActive),
                      &g_cameraIsActive) ||
        !WrapIsActive(kCurveEventVTable, kCurveIsActive, reinterpret_cast<void*>(CurveIsActive),
                      &g_curveIsActive)) {
        Log("Shot cuts: could not wrap the 'is active' vtable slots.");
        return false;
    }
    g_shotSync = true;
    g_syncCameraStart = IniFloat("ShotCuts", "SyncShotStart", 1.f) != 0.f;
    g_syncCameraEnd = IniFloat("ShotCuts", "SyncShotEnd", 1.f) != 0.f;
    g_keepCameraAtCuts = IniFloat("ShotCuts", "KeepCameraAtCuts", 0.f) != 0.f;
    if (g_keepCameraAtCuts) {
        if (BytesMatch(kReleaseCamera, kReleaseCameraBytes, sizeof kReleaseCameraBytes) &&
            CreateHook(kReleaseCamera, reinterpret_cast<void*>(ReleaseCamera),
                       reinterpret_cast<void**>(&g_releaseCamera), "camera release") &&
            MH_EnableHook(reinterpret_cast<void*>(Abs(kReleaseCamera))) == MH_OK) {
            Log("Shot cuts test: KeepCameraAtCuts on.");
        } else {
            g_keepCameraAtCuts = false;
            Log("Shot cuts test: camera release hook failed; KeepCameraAtCuts off.");
        }
    }
    if (!g_syncCameraStart || !g_syncCameraEnd) {
        Log("Shot cuts test: camera shot start sync %s, end sync %s.",
            g_syncCameraStart ? "on" : "OFF", g_syncCameraEnd ? "on" : "OFF");
    }
    Log("Shot cuts: shots cover their last frame (3 patches); camera and curve shot changes "
        "synced to the tick (curves need UncapCinematics).");
    return true;
}
