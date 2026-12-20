// FixRewindRecording (B): frozen-time rewinds of smoke and fire take as long as at 30 FPS.
//
// The game's rewind recorder (manager at exe+0xF54B10) records each rewind group while time
// runs: its update (0x2EADC0) adds the world delta (Time+0x30, one 30 Hz world tick) to the
// group's recorded length and saves a snapshot. Above 30 FPS that update runs once per rendered
// frame, so the recorded length grows FPS/30 times too fast (11.4 s instead of 3.0 s at about
// 115 FPS). Playback then steps through that length in world ticks, so smoke and fire rewind
// several times slower than the exploded barrel, which is restored on its own timer.
//
// This runs the recorder update only when the world time (Time+0x20, as Time::getWorldTime)
// has changed since its last run, i.e. once per world tick as at 30 FPS. If the world time
// hasn't changed for kMaxSkips calls in a row it runs anyway, so recording can't stall.

#include "MinHook.h"
#include "common.h"

namespace {

constexpr uintptr_t kRecorderUpdate = 0x2EADC0;
const uint8_t kRecorderUpdateBytes[] = {0x40, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0xC7,
                                        0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF};
constexpr const char* kTimeInstance = "?sm_pInstance@Time@r@@0PEAV12@EA";
constexpr size_t kWorldTime = 0x20;  // double, read by Time::getWorldTime
constexpr unsigned kMaxSkips = 8;

using RecorderUpdateFn = void (*)(void* manager);
RecorderUpdateFn g_recorderUpdate;
void** g_time;  // &Time::sm_pInstance

double g_lastWorldTime = -1.0;
unsigned g_skipsInRow;

void RecorderUpdate(void* manager) {
    const void* time = *g_time;
    const double worldTime = time ? Field<double>(time, kWorldTime) : -1.0;
    if (time && worldTime == g_lastWorldTime && g_skipsInRow < kMaxSkips) {
        ++g_skipsInRow;
        return;
    }
    g_lastWorldTime = worldTime;
    g_skipsInRow = 0;
    g_recorderUpdate(manager);
}

}  // namespace

bool InstallFixRewindRecording() {
    HMODULE rl = GetModuleHandleW(L"rl_x64_f.dll");
    g_time = rl ? reinterpret_cast<void**>(GetProcAddress(rl, kTimeInstance)) : nullptr;
    if (!g_time) {
        Log("Rewind recording: %s not found.", kTimeInstance);
        return false;
    }
    if (!BytesMatch(kRecorderUpdate, kRecorderUpdateBytes, sizeof kRecorderUpdateBytes)) {
        Log("Rewind recording: recorder update at +0x%llX doesn't match.",
            static_cast<unsigned long long>(kRecorderUpdate));
        return false;
    }
    if (!CreateHook(kRecorderUpdate, reinterpret_cast<void*>(RecorderUpdate),
                    reinterpret_cast<void**>(&g_recorderUpdate), "rewind recorder update")) {
        return false;
    }
    if (MH_EnableHook(reinterpret_cast<void*>(Abs(kRecorderUpdate))) != MH_OK) {
        Log("Rewind recording: could not enable the hook.");
        return false;
    }
    Log("Rewind recording: recorder runs once per world time step.");
    return true;
}
