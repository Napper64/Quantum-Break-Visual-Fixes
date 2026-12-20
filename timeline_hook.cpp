// Shared hook on TimelineInstanceState's per-tick update (+0x2DAC80, game thread). Modules
// register observers, called after the game's update with the timeline. Also the timeline name.

#include "MinHook.h"
#include "common.h"

namespace {

constexpr uintptr_t kTimelineUpdate = 0x2DAC80;
constexpr uint8_t kTimelineUpdateBytes[] = {0x48, 0x8B, 0xC4, 0x57, 0x48, 0x81,
                                            0xEC, 0x00, 0x01, 0x00, 0x00};
constexpr int kMaxObservers = 4;

using TimelineUpdateFn = void (*)(void* timeline);
TimelineUpdateFn g_timelineUpdate;
TimelineObserver g_observers[kMaxObservers];
int g_observerCount;
bool g_hooked;

void TimelineUpdate(void* timeline) {
    g_timelineUpdate(timeline);
    if (!timeline) return;
    for (int i = 0; i < g_observerCount; ++i) g_observers[i](timeline);
}

}  // namespace

bool AddTimelineObserver(TimelineObserver observer) {
    if (!g_hooked) {
        if (!BytesMatch(kTimelineUpdate, kTimelineUpdateBytes, sizeof kTimelineUpdateBytes) ||
            !CreateHook(kTimelineUpdate, reinterpret_cast<void*>(TimelineUpdate),
                        reinterpret_cast<void**>(&g_timelineUpdate), "timeline update")) {
            Log("Timeline update: unexpected bytes or hook failed.");
            return false;
        }
        if (MH_EnableHook(reinterpret_cast<void*>(Abs(kTimelineUpdate))) != MH_OK) {
            MH_RemoveHook(reinterpret_cast<void*>(Abs(kTimelineUpdate)));
            Log("Timeline update: hook could not be enabled.");
            return false;
        }
        g_hooked = true;
    }
    if (g_observerCount >= kMaxObservers) return false;
    g_observers[g_observerCount++] = observer;
    return true;
}

void TimelineName(void* timeline, char* out, size_t size) {
    // timeline +0x118 -> resource, +0x178 r::String whose first field points to the characters.
    out[0] = 0;
    void* resource = nullptr;
    const char* chars = nullptr;
    SIZE_T got = 0;
    HANDLE self = GetCurrentProcess();
    if (!ReadProcessMemory(self, static_cast<char*>(timeline) + 0x118, &resource, sizeof resource,
                           &got) ||
        !resource ||
        !ReadProcessMemory(self, static_cast<char*>(resource) + 0x178, &chars, sizeof chars,
                           &got) ||
        !chars) {
        return;
    }
    if (!ReadProcessMemory(self, chars, out, size - 1, &got)) got = 0;
    out[got < size ? got : size - 1] = 0;
    for (size_t i = 0; out[i]; ++i) {
        if (static_cast<unsigned char>(out[i]) < 0x20) {
            out[i] = 0;
            break;
        }
    }
}
