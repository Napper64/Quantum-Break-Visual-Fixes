// Shared helpers for QBFixes.asi modules.
#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>

// Writes one line to QBFixes.log (printf-style).
void Log(const char* fmt, ...);

// Absolute address of an offset (RVA) in QuantumBreak.exe.
uintptr_t Abs(uintptr_t offset);

// True if `size` bytes at exe offset `offset` equal `expected` (safe on unreadable memory).
bool BytesMatch(uintptr_t offset, const uint8_t* expected, size_t size);

// Overwrites code bytes at exe offset `offset` and flushes the instruction cache.
bool WriteCode(uintptr_t offset, const uint8_t* bytes, size_t size);

// Atomically replaces an 8-byte pointer at exe offset `offset` (e.g. a vtable slot).
bool WritePointer(uintptr_t offset, void* value);

// Creates a MinHook hook on the exe function at `offset` (enable with MH_EnableHook).
bool CreateHook(uintptr_t offset, void* detour, void** original, const char* name);

// Reads a number from QBFixes.ini, or `fallback` if the key is missing.
float IniFloat(const char* section, const char* key, float fallback);

// Full path of QBFixes.ini (for reading strings with GetPrivateProfileStringA).
const char* IniPath();

// SizeOfImage of the running QuantumBreak.exe (identifies the supported build).
uint32_t GameImageSize();

// The supported Steam build's SizeOfImage.
constexpr uint32_t kSupportedImageSize = 0x1316000;

// Reads a field at a byte offset of an engine object.
template <class T>
T Field(const void* object, size_t offset) {
    return *reinterpret_cast<const T*>(static_cast<const char*>(object) + offset);
}

// The vtable pointer of a C++ object.
inline uintptr_t VTable(const void* object) { return Field<uintptr_t>(object, 0); }

// Module entry points (one per fix). Each verifies its bytes, installs, and logs the outcome.
bool InstallUncapCinematics();  // A0: uncap in-engine cinematics
bool InstallFixShotCuts();      // A: clean shot changes in uncapped cinematics
bool InstallHideCutsceneDistortion();  // no world-object distortion in listed cutscenes
bool InstallFixRewindRecording();  // B: smoke/fire rewinds last as long as at 30 FPS
bool InstallSyncBarrelRestore();   // B: exploded barrels come back after their smoke rewinds
bool InstallCutDiagnostics();   // diagnostics: per-frame camera/timeline log
bool InstallLightDiagnostics();  // diagnostics: light changes (intensity, added/removed)

// Shared hook on the timeline's per-tick update (timeline_hook.cpp, game thread): observers
// run after the game's update. Up to 4 observers.
using TimelineObserver = void (*)(void* timeline);
bool AddTimelineObserver(TimelineObserver observer);

// A timeline's resource name (a GUID string such as "c7003691-..."), or "" if unreadable.
void TimelineName(void* timeline, char* out, size_t size);

// Shot sync (FixShotCuts): raises a camera/curve event's sampled time to a shot boundary the
// timeline's tick frame has already reached. A0's curve wrapper calls it too. Returns `time`
// unchanged when FixShotCuts is not installed.
float SyncShotTime(void* event, float time);

// The camera event evaluate hook (owned by FixShotCuts); diagnostics observes it.
using CameraEventObserver = void (*)(void* event, int phase, float time);
extern CameraEventObserver g_cameraEventObserver;
bool EnsureCameraEventHook();
