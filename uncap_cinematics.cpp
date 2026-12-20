// A0: uncap in-engine cinematics, and keep camera depth of field from sticking afterwards.
//
// Same behaviour as QuantumBreakCinematicUnlock (https://github.com/omouren/
// quantum-break-cinematic-unlock, MIT), reimplemented on MinHook:
//  1/2. The two forced-cinematic-mode renewal branches (`cmp byte [rcx+0x774],0 / je`,
//       +0x774 counts camera events) become unconditional jumps: removes the 30 FPS cap.
//  3.   CurveTimelineEvent's interpolation callback (vtable slot 16) is wrapped: for camera
//       focus curves (target type 0x2B CameraEntityState, subtype 2) a pending cleanup is
//       deferred while inside the curve, and a stopped timeline cannot re-apply the curve.
//  4.   The timeline stop routine is hooked: afterwards the engine's own cleanup (+0x147810)
//       runs for camera focus curves still pending, so depth of field ends with the scene.

#include "MinHook.h"
#include "common.h"

namespace {

// Game offsets (RVA) for the supported Steam build.
constexpr uint32_t kImageSize = 0x1316000;
constexpr uintptr_t kForcedModeCheck1 = 0x2DACB1;  // cmp byte ptr [rcx+0x774],0 ; je +0x11
constexpr uintptr_t kForcedModeCheck2 = 0x2DBCBF;
constexpr uintptr_t kJumpInCheck = 7;               // the `je` (74) byte inside each check
constexpr uintptr_t kTimelineStop = 0x2DBE40;
constexpr uintptr_t kCurveInterpolate = 0x147930;
constexpr uintptr_t kCurveCleanup = 0x147810;
constexpr uintptr_t kCurveVTable = 0xAB90D8;        // CurveTimelineEvent
constexpr uintptr_t kTimelineVTable = 0xB044A8;     // TimelineInstanceState
constexpr uintptr_t kInterpolateSlot = kCurveVTable + 16 * 8;

constexpr uint8_t kForcedModeCheckBytes[] = {0x80, 0xB9, 0x74, 0x07, 0x00, 0x00, 0x00, 0x74, 0x11};
constexpr uint8_t kTimelineStopBytes[] = {0x48, 0x8B, 0xC4, 0x57, 0x48, 0x81,
                                          0xEC, 0x80, 0x01, 0x00, 0x00};
constexpr uint8_t kCurveInterpolateBytes[] = {0x83, 0xFA, 0x02, 0x75, 0x5B};
constexpr uint8_t kCurveCleanupBytes[] = {0x40, 0x53, 0x48, 0x83, 0xEC,
                                          0x30, 0x83, 0x79, 0x38, 0x02};
constexpr uint8_t kJe = 0x74;
constexpr uint8_t kJmpShort = 0xEB;

constexpr int kCameraTargetType = 0x2B;    // CameraEntityState
constexpr int kFocusCurveSubtype = 2;
constexpr size_t kTargetTypeSlot = 0x190 / 8;

// Field offsets.
constexpr size_t kEventStart = 0x08;          // int, first frame
constexpr size_t kEventLength = 0x0C;         // int, frames
constexpr size_t kEventTrack = 0x28;
constexpr size_t kEventSubtype = 0x38;        // int
constexpr size_t kEventPendingEnd = 0x60;     // bool
constexpr size_t kTrackTarget = 0x28;
constexpr size_t kTrackTimeline = 0x40;
constexpr size_t kTrackEvents = 0x00;
constexpr size_t kTrackEventCount = 0x08;
constexpr size_t kTimelineState = 0x1D8;      // int: 1, 2 playing/paused, 3 stopped
constexpr size_t kTimelineTracks = 0x700;
constexpr size_t kTimelineTrackCount = 0x708;

using InterpolateFn = void (*)(void* event, int pass, float frame);
using StopFn = void (*)(void* timeline);
using CleanupFn = void (*)(void* event);

InterpolateFn g_interpolate;
StopFn g_stop;
CleanupFn g_cleanup;

// The owning timeline if `event` is a camera focus curve, otherwise nullptr.
void* FocusCurveTimeline(void* event) {
    if (!event || VTable(event) != Abs(kCurveVTable)) return nullptr;
    void* track = Field<void*>(event, kEventTrack);
    if (!track) return nullptr;
    void* timeline = Field<void*>(track, kTrackTimeline);
    if (!timeline || VTable(timeline) != Abs(kTimelineVTable)) return nullptr;
    void* target = Field<void*>(track, kTrackTarget);
    if (!target) return nullptr;
    auto targetType = reinterpret_cast<int (*)(void*)>(
        reinterpret_cast<void**>(VTable(target))[kTargetTypeSlot]);
    if (targetType(target) != kCameraTargetType ||
        Field<int>(event, kEventSubtype) != kFocusCurveSubtype) {
        return nullptr;
    }
    return timeline;
}

void Interpolate(void* event, int pass, float frame) {
    if (void* timeline = FocusCurveTimeline(event)) {
        const int start = Field<int>(event, kEventStart);
        const int length = Field<int>(event, kEventLength) > 0 ? Field<int>(event, kEventLength) : 1;
        const bool inside = static_cast<float>(start) <= frame &&
                            frame < static_cast<float>(static_cast<long long>(start) + length);
        const int state = Field<int>(timeline, kTimelineState);
        if (state == 3 && pass == 2) return;  // stopped timeline must not re-apply
        if (pass == 0 && Field<uint8_t>(event, kEventPendingEnd) && inside &&
            (state == 1 || state == 2)) {
            return;  // defer the cleanup while still inside the curve
        }
    }
    // Shot sync: switch curves (lights, focus) to a new shot on the same tick as the scene.
    frame = SyncShotTime(event, frame);
    g_interpolate(event, pass, frame);
}

void Stop(void* timeline) {
    g_stop(timeline);
    if (!timeline || VTable(timeline) != Abs(kTimelineVTable)) return;
    void** tracks = Field<void**>(timeline, kTimelineTracks);
    const size_t trackCount = Field<size_t>(timeline, kTimelineTrackCount);
    for (size_t i = 0; i < trackCount; ++i) {
        void* track = tracks[i];
        if (!track || Field<void*>(track, kTrackTimeline) != timeline) continue;
        void** events = Field<void**>(track, kTrackEvents);
        const size_t eventCount = Field<size_t>(track, kTrackEventCount);
        for (size_t j = 0; j < eventCount; ++j) {
            void* event = events[j];
            if (FocusCurveTimeline(event) == timeline &&
                Field<uint8_t>(event, kEventPendingEnd)) {
                g_cleanup(event);
            }
        }
    }
}

bool Check(uintptr_t offset, const uint8_t* bytes, size_t size, const char* what) {
    if (BytesMatch(offset, bytes, size)) return true;
    Log("A0: unexpected bytes at +0x%llX (%s).", static_cast<unsigned long long>(offset), what);
    return false;
}

uint32_t ImageSize() {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(Abs(0));
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(Abs(dos->e_lfanew));
    return nt->OptionalHeader.SizeOfImage;
}

}  // namespace

bool InstallUncapCinematics() {
    if (ImageSize() != kImageSize) {
        Log("A0: unsupported game build (image size 0x%X, expected 0x%X).", ImageSize(), kImageSize);
        return false;
    }
    // Another uncap plugin turns the `je` into `jmp`; refuse to double-patch.
    const uint8_t jmp[] = {kJmpShort};
    if (BytesMatch(kForcedModeCheck1 + kJumpInCheck, jmp, 1) ||
        BytesMatch(kForcedModeCheck2 + kJumpInCheck, jmp, 1)) {
        Log("A0: cinematics already uncapped by another plugin. Remove "
            "QuantumBreakCinematicUnlock.asi to use this fix.");
        return false;
    }
    const uintptr_t interpolate = Abs(kCurveInterpolate);
    if (!Check(kForcedModeCheck1, kForcedModeCheckBytes, sizeof kForcedModeCheckBytes,
               "forced-mode check 1") ||
        !Check(kForcedModeCheck2, kForcedModeCheckBytes, sizeof kForcedModeCheckBytes,
               "forced-mode check 2") ||
        !Check(kTimelineStop, kTimelineStopBytes, sizeof kTimelineStopBytes, "timeline stop") ||
        !Check(kCurveInterpolate, kCurveInterpolateBytes, sizeof kCurveInterpolateBytes,
               "curve interpolate") ||
        !Check(kCurveCleanup, kCurveCleanupBytes, sizeof kCurveCleanupBytes, "curve cleanup") ||
        !Check(kInterpolateSlot, reinterpret_cast<const uint8_t*>(&interpolate),
               sizeof interpolate, "curve interpolate vtable slot")) {
        return false;
    }

    g_interpolate = reinterpret_cast<InterpolateFn>(interpolate);
    g_cleanup = reinterpret_cast<CleanupFn>(Abs(kCurveCleanup));
    void* stopTarget = reinterpret_cast<void*>(Abs(kTimelineStop));

    // Install in order (cleanup logic before the uncap); undo everything on any failure.
    const uint8_t je[] = {kJe};
    bool slotWritten = false;
    bool check1Written = false;
    if (CreateHook(kTimelineStop, reinterpret_cast<void*>(Stop), reinterpret_cast<void**>(&g_stop),
                   "timeline stop") &&
        MH_EnableHook(stopTarget) == MH_OK &&
        (slotWritten = WritePointer(kInterpolateSlot, reinterpret_cast<void*>(Interpolate))) &&
        (check1Written = WriteCode(kForcedModeCheck1 + kJumpInCheck, jmp, 1)) &&
        WriteCode(kForcedModeCheck2 + kJumpInCheck, jmp, 1)) {
        Log("A0: patched 2 forced-mode checks, curve interpolate slot, timeline stop hook.");
        return true;
    }
    Log("A0: installation failed; undoing.");
    if (check1Written) WriteCode(kForcedModeCheck1 + kJumpInCheck, je, 1);
    if (slotWritten) WritePointer(kInterpolateSlot, reinterpret_cast<void*>(interpolate));
    MH_RemoveHook(stopTarget);  // disables first if enabled; harmless if never created
    return false;
}
