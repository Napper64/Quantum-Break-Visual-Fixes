// CutDiagnostics (diagnostics, off by default): while a timeline with camera events plays
// (TimelineInstanceState +0x774 != 0), logs every rendered frame's timeline time and camera
// position (with the camera manager's mode and cameras), camera shot events near their edges,
// cutscene camera applies, generic event starts, Morpheme seeks near clip edges, and a MARK
// line on F9. Each CINEMATIC start line names the cutscene's timeline, as used in
// [CutsceneDistortion] Timelines.

#include <cmath>
#include <cstdarg>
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

void FlushPoseLines();  // pose section below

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
    if (GetAsyncKeyState(VK_F9) & 1) {
        FlushPoseLines();
        Log("MARK (F9) at time %.3f", g_time);
    }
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

// --- Character poses (rend::BoneArrayWrapper, renderer exports) --------------------------
// During a cinematic, every pose the game sends (setBoneMatrices: a run of bones from `start`;
// setBoneMatrix: one bone) is compared with the previous one for that bone array. A bone that
// moves, relative to bone 0, much more than it usually does in one update is logged as a
// POSE JUMP, with the calling code. New bone arrays are logged once (POSE track) with their
// root position, to tell the characters apart.

struct BoneVector {
    const float* data;  // Matrix4x3 (12 floats) per bone
    size_t count;
};
using SetBoneMatricesFn = void (*)(void* wrapper, int start, const BoneVector* matrices);
using SetBoneMatricesExFn = void (*)(void* wrapper, int start, const BoneVector* matrices, int x);
using SetBoneMatrixFn = void (*)(void* wrapper, int index, const float* matrix);
SetBoneMatricesFn g_setBoneMatrices;
SetBoneMatricesExFn g_setBoneMatricesEx;
SetBoneMatrixFn g_setBoneMatrix;

constexpr int kMaxBones = 1024, kMaxPoseTracks = 64;
struct PoseTrack {
    void* wrapper;
    bool single;      // poses from setBoneMatrix (one bone) are tracked separately
    bool logged;
    int translation;  // 0: floats 9-11, 1: floats 3, 7, 11
    float root[3];
    float prev[kMaxBones][3];
    float usual[kMaxBones];
    unsigned seen[kMaxBones];
    bool corrected[kMaxBones];  // array track: bone is also set on its own
};
PoseTrack g_poses[kMaxPoseTracks];
int g_poseCount;
SRWLOCK g_poseLock = SRWLOCK_INIT;

bool CinematicActive() { return g_timeline && GetTickCount64() - g_timelineTick < kActiveMs; }

void Translation(const PoseTrack& t, const float* m, float out[3]) {
    if (t.translation == 0) {
        out[0] = m[9], out[1] = m[10], out[2] = m[11];
    } else {
        out[0] = m[3], out[1] = m[7], out[2] = m[11];
    }
}

PoseTrack* FindPose(void* wrapper, bool single, const float* firstMatrix) {
    for (int i = 0; i < g_poseCount; ++i) {
        if (g_poses[i].wrapper == wrapper && g_poses[i].single == single) return &g_poses[i];
    }
    if (g_poseCount >= kMaxPoseTracks) return nullptr;
    PoseTrack& t = g_poses[g_poseCount++];
    memset(&t, 0, sizeof t);
    t.wrapper = wrapper;
    t.single = single;
    // World positions are large; rotation entries are at most 1.
    const float a = fabsf(firstMatrix[9]) + fabsf(firstMatrix[10]) + fabsf(firstMatrix[11]);
    const float b = fabsf(firstMatrix[3]) + fabsf(firstMatrix[7]) + fabsf(firstMatrix[11]);
    t.translation = a >= b ? 0 : 1;
    return &t;
}

// Pose lines are kept in memory; F9 writes the ones from the last 4 seconds (before MARK).
struct PoseLine {
    ULONGLONG tick;
    char text[256];
};
constexpr unsigned kPoseRing = 32768;
constexpr ULONGLONG kPoseWindowMs = 4000;
PoseLine g_poseRing[kPoseRing];
unsigned long long g_poseNext, g_poseWritten;

// Call with g_poseLock held.
void PoseRec(const char* fmt, ...) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    PoseLine& line = g_poseRing[g_poseNext % kPoseRing];
    line.tick = GetTickCount64();
    const int n = snprintf(line.text, sizeof line.text, "%02u:%02u:%02u.%03u ", st.wHour,
                           st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line.text + n, sizeof line.text - n, fmt, ap);
    va_end(ap);
    ++g_poseNext;
}

// The game's set-one-bone helper (+0x4D5C50, calls setBoneMatrix); records its caller so pose
// lines name the system that set the bone.
constexpr uintptr_t kSetOneBone = 0x4D5C50;
const uint8_t kSetOneBoneBytes[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74,
                                    0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20};
using SetOneBoneFn = void (*)(void* object, int index, const float* matrix);
SetOneBoneFn g_setOneBone;
thread_local void* t_boneCaller;

void SetOneBone(void* object, int index, const float* matrix) {
    t_boneCaller = __builtin_return_address(0);
    g_setOneBone(object, index, matrix);
    t_boneCaller = nullptr;
}

void NotePose(void* wrapper, int start, const float* matrices, size_t count, bool single,
              void* ret) {
    if (!matrices || !count || start < 0 || !CinematicActive()) return;
    AcquireSRWLockExclusive(&g_poseLock);
    PoseTrack* t = FindPose(wrapper, single, matrices);
    if (t) {
        if (start == 0) {
            Translation(*t, matrices, t->root);
        } else if (single) {
            // Single bones are measured against the array track's root.
            for (int i = 0; i < g_poseCount; ++i) {
                if (g_poses[i].wrapper == wrapper && !g_poses[i].single) {
                    memcpy(t->root, g_poses[i].root, sizeof t->root);
                }
            }
        }
        if (!t->logged) {
            t->logged = true;
            float extent = 0.f;  // furthest bone from the root: shows the units
            for (size_t k = 0; k < count; ++k) {
                float q[3];
                Translation(*t, matrices + 12 * k, q);
                const float dx = q[0] - t->root[0], dy = q[1] - t->root[1], dz = q[2] - t->root[2];
                extent = fmaxf(extent, sqrtf(dx * dx + dy * dy + dz * dz));
            }
            PoseRec("POSE track t=%.3f wrapper %p %s bones %zu from %d root (%.2f, %.2f, %.2f) "
                "extent %.3f from exe+0x%llX",
                g_time, wrapper, single ? "single" : "array", count, start, t->root[0],
                t->root[1], t->root[2], extent,
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(ret) - Abs(0)));
        }
        // One line per update with jumps: count, and the three largest.
        int jumped = 0;
        int top[3] = {-1, -1, -1};
        float topD[3] = {0.f, 0.f, 0.f};
        float topP[3][3] = {};
        for (size_t k = 0; k < count && start + static_cast<int>(k) < kMaxBones; ++k) {
            const int bone = start + static_cast<int>(k);
            float p[3];
            Translation(*t, matrices + 12 * k, p);
            for (int c = 0; c < 3; ++c) p[c] -= t->root[c];
            if (t->seen[bone]) {
                const float dx = p[0] - t->prev[bone][0], dy = p[1] - t->prev[bone][1],
                            dz = p[2] - t->prev[bone][2];
                const float d = sqrtf(dx * dx + dy * dy + dz * dz);
                if (t->seen[bone] > 10 && d > 0.02f && d > 8.f * t->usual[bone]) {
                    ++jumped;
                    for (int r = 0; r < 3; ++r) {
                        if (d > topD[r]) {
                            for (int q = 2; q > r; --q) {
                                topD[q] = topD[q - 1], top[q] = top[q - 1];
                                memcpy(topP[q], topP[q - 1], sizeof topP[q]);
                            }
                            topD[r] = d, top[r] = bone;
                            memcpy(topP[r], p, sizeof p);
                            break;
                        }
                    }
                }
                t->usual[bone] = 0.9f * t->usual[bone] + 0.1f * d;
            }
            // Every update of a bone that is also set on its own: its position from the
            // correction (SET, with the caller) and from the animation pose (ANIM).
            if (single) {
                for (int i = 0; i < g_poseCount; ++i) {
                    if (g_poses[i].wrapper == wrapper && !g_poses[i].single) {
                        g_poses[i].corrected[bone] = true;
                    }
                }
                PoseRec("POSE SET F%u t=%.3f wrapper %p bone %d at (%.3f, %.3f, %.3f) from "
                        "exe+0x%llX",
                        g_frame, g_time, wrapper, bone, p[0], p[1], p[2],
                        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(ret) - Abs(0)));
            } else if (t->corrected[bone]) {
                PoseRec("POSE ANIM F%u t=%.3f wrapper %p bone %d at (%.3f, %.3f, %.3f)", g_frame,
                        g_time, wrapper, bone, p[0], p[1], p[2]);
            }
            t->prev[bone][0] = p[0], t->prev[bone][1] = p[1], t->prev[bone][2] = p[2];
            ++t->seen[bone];
        }
        if (jumped) {
            char list[192] = "";
            for (int r = 0, n = 0; r < 3 && top[r] >= 0; ++r) {
                n += snprintf(list + n, sizeof list - n, " %d:%.3f(%.2f,%.2f,%.2f)", top[r],
                              topD[r], topP[r][0], topP[r][1], topP[r][2]);
            }
            PoseRec("POSE JUMP F%u t=%.3f wrapper %p %s from exe+0x%llX: %d of %zu bones;%s",
                g_frame, g_time, wrapper, single ? "single" : "array",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(ret) - Abs(0)),
                jumped, count, list);
        }
    }
    ReleaseSRWLockExclusive(&g_poseLock);
}

void SetBoneMatrices(void* wrapper, int start, const BoneVector* matrices) {
    if (matrices) {
        NotePose(wrapper, start, matrices->data, matrices->count, false,
                 __builtin_return_address(0));
    }
    g_setBoneMatrices(wrapper, start, matrices);
}

void SetBoneMatricesEx(void* wrapper, int start, const BoneVector* matrices, int x) {
    if (matrices) {
        NotePose(wrapper, start, matrices->data, matrices->count, false,
                 __builtin_return_address(0));
    }
    g_setBoneMatricesEx(wrapper, start, matrices, x);
}

void SetBoneMatrix(void* wrapper, int index, const float* matrix) {
    void* caller = t_boneCaller ? t_boneCaller : __builtin_return_address(0);
    NotePose(wrapper, index, matrix, 1, true, caller);
    g_setBoneMatrix(wrapper, index, matrix);
}

void FlushPoseLines() {
    AcquireSRWLockExclusive(&g_poseLock);
    const ULONGLONG now = GetTickCount64();
    unsigned long long first = g_poseWritten;
    if (g_poseNext - first > kPoseRing) first = g_poseNext - kPoseRing;
    while (first < g_poseNext && now - g_poseRing[first % kPoseRing].tick > kPoseWindowMs) ++first;
    Log("---- %llu pose lines from the last %llu s", g_poseNext - first, kPoseWindowMs / 1000);
    for (unsigned long long i = first; i < g_poseNext; ++i) {
        Log("  %s", g_poseRing[i % kPoseRing].text);
    }
    g_poseWritten = g_poseNext;
    ReleaseSRWLockExclusive(&g_poseLock);
}

void HookPoses() {
    void* oneBone = reinterpret_cast<void*>(Abs(kSetOneBone));
    if (!BytesMatch(kSetOneBone, kSetOneBoneBytes, sizeof kSetOneBoneBytes) ||
        MH_CreateHook(oneBone, reinterpret_cast<void*>(SetOneBone),
                      reinterpret_cast<void**>(&g_setOneBone)) != MH_OK ||
        MH_EnableHook(oneBone) != MH_OK) {
        Log("Diagnostics: set-one-bone caller logging unavailable.");
    }
    HMODULE rend = GetModuleHandleW(L"renderer_x64_f.dll");
    struct {
        const char* name;
        void* detour;
        void** original;
    } hooks[] = {
        {"?setBoneMatrices@BoneArrayWrapper@rend@@QEAAXHAEBV?$Vector@V?$Matrix4x3Template@M@m@@"
         "VHeapAllocator@r@@@r@@@Z",
         reinterpret_cast<void*>(SetBoneMatrices), reinterpret_cast<void**>(&g_setBoneMatrices)},
        {"?setBoneMatrices@BoneArrayWrapper@rend@@QEAAXHAEBV?$Vector@V?$Matrix4x3Template@M@m@@"
         "VHeapAllocator@r@@@r@@H@Z",
         reinterpret_cast<void*>(SetBoneMatricesEx),
         reinterpret_cast<void**>(&g_setBoneMatricesEx)},
        {"?setBoneMatrix@BoneArrayWrapper@rend@@QEAAXHAEBV?$Matrix4x3Template@M@m@@@Z",
         reinterpret_cast<void*>(SetBoneMatrix), reinterpret_cast<void**>(&g_setBoneMatrix)},
    };
    int ok = 0;
    for (auto& h : hooks) {
        void* target = rend ? reinterpret_cast<void*>(GetProcAddress(rend, h.name)) : nullptr;
        if (target && MH_CreateHook(target, h.detour, h.original) == MH_OK &&
            MH_EnableHook(target) == MH_OK) {
            ++ok;
        }
    }
    Log("Diagnostics: pose logging %s (%d of 3 hooks).", ok ? "on" : "unavailable", ok);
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
    HookPoses();
    Log("Diagnostics: logging every frame of cinematic timelines. Press F9 to mark a moment.");
    return true;
}
