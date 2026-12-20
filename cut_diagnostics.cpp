// CutDiagnostics (diagnostics, off by default): while a timeline with camera events plays
// (TimelineInstanceState +0x774 != 0), logs every rendered frame's timeline time and camera
// position (with the camera manager's mode and cameras), camera shot events near their edges,
// cutscene camera applies, generic event starts, Morpheme seeks near clip edges, and a MARK
// line on F9. Each CINEMATIC start line names the cutscene's timeline, as used in
// [CutsceneDistortion] Timelines.

#include <cmath>
#include <cstdio>
#include <cstring>

#include "MinHook.h"
#include "common.h"

namespace {

constexpr size_t kTimelineCameraEvents = 0x774;  // byte: camera events present
constexpr size_t kTimelineTime = 0x614;          // float, frames
constexpr ULONGLONG kActiveMs = 200;             // timeline counts as playing this long

// m::View +0x10: camera matrix, 4 rows x 3 doubles; rows 0-2 rotation, row 3 position.
constexpr size_t kViewMatrix = 0x10;
// Camera manager globals: the mode it switches on each frame, and its camera objects
// (+0x11763D0 is the CinematicCamera). Each camera holds its m::PerspectiveView at +0x10.
constexpr uintptr_t kCameraMode = 0x11763F0;  // int, 0-6
constexpr uintptr_t kCameras = 0x11763C0;     // 5 camera object pointers
constexpr int kCameraCount = 5;
constexpr size_t kCameraView = 0x10;
// A rendered frame is marked as a cut when the camera jumps this far or turns this much.
constexpr float kCutMove = 300.f;   // metres
constexpr float kCutTurn = 0.765f;  // largest rotation-element change (45 degrees)

constexpr const char* kRenderWorld =
    "?renderWorld@RendererInterfaceWrapper@rend@@QEAAXAEBVView@m@@AEAVSpaceInterfaceWrapper@2@"
    "1AEBV?$Vector3Template@M@4@@Z";

using RenderWorldFn = void (*)(void* self, const void* view, void* space, void* space2,
                               const float* position);

RenderWorldFn g_renderWorld;

// Render-thread state.
double g_last[12];
bool g_haveLast;

// Timeline state (written on the game thread; racy reads are fine for logging).
void* volatile g_timeline;
volatile float g_time;
volatile ULONGLONG g_timelineTick;
bool g_active;
unsigned g_frame;

// Timeline observer (shared timeline update hook, game thread).
void OnTimeline(void* timeline) {
    if (Field<uint8_t>(timeline, kTimelineCameraEvents)) {
        g_timeline = timeline;
        g_time = Field<float>(timeline, kTimelineTime);
        g_timelineTick = GetTickCount64();
    }
}

// CameraTimelineEvent evaluate(event, phase, time): phase 1 begin, 2 apply, 0 end. Event
// frames: start +0x08, length +0x0C. The hook is owned by shot_gap.cpp; this module observes
// it (after shot sync, so `time` is what the game sees).
void CameraEventEvaluate(void* event, int phase, float time) {
    if (!event) return;
    const int start = Field<int>(event, 0x08);
    const int length = Field<int>(event, 0x0C);
    // With FixShotCuts the begin/apply/end limit is end + 1 (the patched evaluate).
    constexpr uint8_t kGapClosedBytes[] = {0x8D, 0x50, 0x00};
    static const bool gapsClosed = BytesMatch(0x101DE9, kGapClosedBytes, sizeof kGapClosedBytes);
    const int end = (length > 0 ? start + length - 1 : start) + (gapsClosed ? 1 : 0);
    // Only near the event's edges, so the log stays readable.
    if (time >= start - 1.f && time <= end + 1.f && (time < start + 1.f || time > end - 2.f)) {
        const char* what = "";
        if (phase == 2) what = (time >= start && time < end) ? " APPLIES" : " skipped";
        if (phase == 1) {
            what = (time >= start && time < end && Field<uint8_t>(event, 0xE0)) ? " BEGINS" : "";
        }
        if (phase == 0) what = (time >= end && Field<uint8_t>(event, 0xE1)) ? " ENDS" : "";
        Log("EVENT t=%.3f time=%.3f phase=%d event=%p frames %d-%d%s", g_time, time, phase,
            event, start, end, what);
    }
}

// Cutscene camera apply(controller, clip-local time); called by phase 2 via 0x1010C0.
constexpr uintptr_t kCameraApply = 0x3AAC80;
constexpr uint8_t kCameraApplyBytes[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20,
                                         0xF3, 0x0F, 0x11, 0x49, 0x7C};
using CameraApplyFn = void (*)(void* controller, float time);
CameraApplyFn g_cameraApply;

void CameraApply(void* controller, float time) {
    Log("APPLY t=%.3f local=%.3f", g_time, time);
    g_cameraApply(controller, time);
}

// Generic per-tick event start/stop (character animation, hide, particle, sound... events):
// TimelineEvent::check (+0x2CF380, per tick) and ::update (+0x2CF290). Logs every change of
// the event's active flag (+0x30) with its class vtable, frames and the timeline's frames.
constexpr uintptr_t kEventCheck = 0x2CF380;
constexpr uintptr_t kEventUpdate = 0x2CF290;
constexpr uintptr_t kMorphemeUpdate = 0x1F9B70;  // MorphemeAnimationTimelineEvent seek(time)
constexpr uint8_t kEventCheckBytes[] = {0x40, 0x53, 0x48, 0x83, 0xEC,
                                        0x30, 0x48, 0x8B, 0x41, 0x28};
constexpr uint8_t kEventUpdateBytes[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0xD9};
constexpr uint8_t kMorphemeUpdateBytes[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x83, 0x79, 0x38};
using EventCheckFn = void (*)(void* event);
using EventUpdateFn = void (*)(void* event, float previous, float current);
using MorphemeUpdateFn = void (*)(void* event, float time);
EventCheckFn g_eventCheck;
EventUpdateFn g_eventUpdate;
MorphemeUpdateFn g_morphemeUpdate;

void* EventTimeline(void* event) {
    void* track = Field<void*>(event, 0x28);
    return track ? Field<void*>(track, 0x40) : nullptr;
}

void NoteEventChange(void* event, bool before, const char* via, float time) {
    const bool after = Field<uint8_t>(event, 0x30) != 0;
    if (after == before) return;
    const int start = Field<int>(event, 0x08);
    const int length = Field<int>(event, 0x0C);
    void* timeline = EventTimeline(event);
    const float cur = timeline ? Field<float>(timeline, 0x614) : -1.f;
    const float prev = timeline ? Field<float>(timeline, 0x618) : -1.f;
    const int mode = timeline ? Field<int>(timeline, 0x1D8) : -1;
    Log("GEVENT t=%.3f %s via %s class +0x%llX event %p frames %d-%d timeline cur=%.3f "
        "prev=%.3f mode=%d time=%.3f",
        g_time, after ? "BEGIN" : "END", via,
        static_cast<unsigned long long>(VTable(event) - Abs(0)), event, start,
        length > 0 ? start + length - 1 : start, cur, prev, mode, time);
}

void EventCheck(void* event) {
    const bool before = event && Field<uint8_t>(event, 0x30) != 0;
    g_eventCheck(event);
    if (event) NoteEventChange(event, before, "check", -1.f);
}

void EventUpdate(void* event, float previous, float current) {
    const bool before = event && Field<uint8_t>(event, 0x30) != 0;
    g_eventUpdate(event, previous, current);
    if (event) NoteEventChange(event, before, "update", current);
}

void MorphemeUpdate(void* event, float time) {
    if (event) {
        const int start = Field<int>(event, 0x08);
        const int length = Field<int>(event, 0x0C);
        const int end = length > 0 ? start + length - 1 : start;
        void* timeline = EventTimeline(event);
        const float cur = timeline ? Field<float>(timeline, 0x614) : -1.f;
        if (cur <= start + 1.f || cur >= end - 1.f) {
            Log("MORPHEME t=%.3f seek event %p frames %d-%d time=%.3f", g_time, event, start,
                end, time);
        }
    }
    g_morphemeUpdate(event, time);
}

void HookIfBytes(uintptr_t offset, const uint8_t* bytes, size_t size, void* detour,
                 void** original, const char* name) {
    if (BytesMatch(offset, bytes, size) && CreateHook(offset, detour, original, name) &&
        MH_EnableHook(reinterpret_cast<void*>(Abs(offset))) == MH_OK) {
        return;
    }
    Log("Diagnostics: %s logging unavailable.", name);
}

void Diagnose(const double* m, float move, float turn) {
    const ULONGLONG now = GetTickCount64();
    const bool active = g_timeline && now - g_timelineTick < kActiveMs;
    if (active != g_active) {
        g_active = active;
        if (active) {
            char name[128];
            TimelineName(g_timeline, name, sizeof name);
            Log("CINEMATIC start (time %.2f) timeline %p name '%s'.", g_time, g_timeline, name);
        } else {
            Log("CINEMATIC end.");
        }
    }
    if (GetAsyncKeyState(VK_F9) & 1) Log("MARK (F9) at time %.3f", g_time);
    if (!active) return;
    // Camera manager mode, and where each global camera's View is ("=" if it is the one rendered).
    const int mode = Field<int>(reinterpret_cast<void*>(Abs(kCameraMode)), 0);
    char cams[256];
    int len = 0;
    for (int i = 0; i < kCameraCount; ++i) {
        void* camera = Field<void*>(reinterpret_cast<void*>(Abs(kCameras)), i * 8);
        void* view = camera ? Field<void*>(camera, kCameraView) : nullptr;
        if (!view) {
            len += snprintf(cams + len, sizeof cams - len, " c%d=-", i);
            continue;
        }
        const double* p =
            reinterpret_cast<const double*>(static_cast<char*>(view) + kViewMatrix) + 9;
        if (p[0] == m[9] && p[1] == m[10] && p[2] == m[11]) {
            len += snprintf(cams + len, sizeof cams - len, " c%d==", i);
        } else {
            len += snprintf(cams + len, sizeof cams - len, " c%d=(%.2f, %.2f, %.2f)", i, p[0],
                            p[1], p[2]);
        }
    }
    const bool cut = move > kCutMove || turn > kCutTurn;
    Log("F%u t=%.3f cam=(%.3f, %.3f, %.3f) moved=%.3f turn=%.3f mode=%d%s%s", ++g_frame, g_time,
        m[9], m[10], m[11], move, turn, mode, cams, cut ? "  <-- CUT" : "");
}

void RenderWorld(void* self, const void* view, void* space, void* space2, const float* position) {
    if (view) {
        double m[12];
        memcpy(m, static_cast<const char*>(view) + kViewMatrix, sizeof m);
        float move = 0.f;
        float turn = 0.f;
        if (g_haveLast) {
            const double dx = m[9] - g_last[9], dy = m[10] - g_last[10], dz = m[11] - g_last[11];
            move = static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz));
            for (int i = 0; i < 9; ++i) {
                turn = std::fmax(turn, static_cast<float>(std::fabs(m[i] - g_last[i])));
            }
        }
        Diagnose(m, move, turn);
        memcpy(g_last, m, sizeof m);
        g_haveLast = true;
    }
    g_renderWorld(self, view, space, space2, position);
}

bool HookRenderWorld() {
    HMODULE renderer = GetModuleHandleW(L"renderer_x64_f.dll");
    void* render = renderer ? reinterpret_cast<void*>(GetProcAddress(renderer, kRenderWorld))
                            : nullptr;
    if (!render) {
        Log("Diagnostics: renderer_x64_f.dll renderWorld export not found.");
        return false;
    }
    if (MH_CreateHook(render, reinterpret_cast<void*>(RenderWorld),
                      reinterpret_cast<void**>(&g_renderWorld)) != MH_OK ||
        MH_EnableHook(render) != MH_OK) {
        MH_RemoveHook(render);
        Log("Diagnostics: could not hook renderWorld.");
        return false;
    }
    return true;
}

}  // namespace

bool InstallCutDiagnostics() {
    if (GameImageSize() != kSupportedImageSize) {
        Log("Diagnostics: unsupported game build.");
        return false;
    }
    if (!HookRenderWorld() || !AddTimelineObserver(OnTimeline)) {
        Log("Diagnostics: hooks could not be enabled.");
        return false;
    }
    // Optional extras (each skipped if its bytes differ).
    if (EnsureCameraEventHook()) {
        g_cameraEventObserver = CameraEventEvaluate;
    } else {
        Log("Diagnostics: camera event logging unavailable.");
    }
    HookIfBytes(kCameraApply, kCameraApplyBytes, sizeof kCameraApplyBytes,
                reinterpret_cast<void*>(CameraApply), reinterpret_cast<void**>(&g_cameraApply),
                "cutscene camera apply");
    HookIfBytes(kEventCheck, kEventCheckBytes, sizeof kEventCheckBytes,
                reinterpret_cast<void*>(EventCheck), reinterpret_cast<void**>(&g_eventCheck),
                "event start check");
    HookIfBytes(kEventUpdate, kEventUpdateBytes, sizeof kEventUpdateBytes,
                reinterpret_cast<void*>(EventUpdate), reinterpret_cast<void**>(&g_eventUpdate),
                "event update");
    HookIfBytes(kMorphemeUpdate, kMorphemeUpdateBytes, sizeof kMorphemeUpdateBytes,
                reinterpret_cast<void*>(MorphemeUpdate),
                reinterpret_cast<void**>(&g_morphemeUpdate), "Morpheme seek");
    Log("Diagnostics: logging every frame of cinematic timelines. Press F9 to mark a moment.");
    return true;
}
