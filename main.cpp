// QBFixes.asi - Quantum Break fixes. Framework: logging, .ini switches, waiting for the
// SteamStub-encrypted game code to be decrypted, byte checks, and module installation.

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "MinHook.h"
#include "common.h"

namespace {

constexpr const char* kVersion = "0.5.0";

// Probe for decrypted code: `cmp byte ptr [rcx+0x774], 0` at the first frame-lock check.
// Present whether or not another plugin has patched the jump after it.
constexpr uintptr_t kProbeOffset = 0x2DACB1;
constexpr uint8_t kProbeBytes[] = {0x80, 0xB9, 0x74, 0x07, 0x00, 0x00, 0x00};
constexpr int kWaitSeconds = 120;

struct Module {
    const char* key;    // .ini key under [Fixes]
    const char* title;  // shown in the log
    bool (*install)();
    int defaultOn;      // used when the .ini has no key
};

const Module kModules[] = {
    {"UncapCinematics", "A0 uncap in-engine cinematics", InstallUncapCinematics, 1},
    {"FixShotCuts", "A clean shot cuts in uncapped cinematics", InstallFixShotCuts, 1},
    {"HideCutsceneDistortion", "A no time-stop distortion in listed cutscenes",
     InstallHideCutsceneDistortion, 1},
    {"FixRewindRecording", "B frozen-time rewind recording at any frame rate",
     InstallFixRewindRecording, 1},
    {"SyncBarrelRestore", "B exploded barrels restored after their smoke rewinds",
     InstallSyncBarrelRestore, 1},
    {"CutDiagnostics", "Diagnostics: cutscene frame log", InstallCutDiagnostics, 0},
    {"LightDiagnostics", "Diagnostics: light change log", InstallLightDiagnostics, 0},
};

FILE* g_log;
SRWLOCK g_logLock = SRWLOCK_INIT;
uintptr_t g_base;
char g_iniPath[MAX_PATH];

DWORD WINAPI Worker(LPVOID) {
    Log("QBFixes %s loaded. Exe base 0x%llX.", kVersion, static_cast<unsigned long long>(g_base));

    bool ready = false;
    for (int i = 0; i < kWaitSeconds * 10 && !ready; ++i) {
        ready = BytesMatch(kProbeOffset, kProbeBytes, sizeof kProbeBytes);
        if (!ready) Sleep(100);
    }
    if (!ready) {
        Log("ERROR: game code not found after %d s (different game build, or still encrypted). "
            "Nothing installed.", kWaitSeconds);
        return 0;
    }
    Log("Game code is decrypted.");

    if (MH_Initialize() != MH_OK) {
        Log("ERROR: MinHook initialisation failed. Nothing installed.");
        return 0;
    }
    for (const Module& m : kModules) {
        if (!GetPrivateProfileIntA("Fixes", m.key, m.defaultOn, g_iniPath)) {
            Log("[%s] disabled in QBFixes.ini.", m.title);
            continue;
        }
        Log("[%s] %s.", m.title, m.install() ? "ACTIVE" : "NOT installed (see above)");
    }
    return 0;
}

}  // namespace

void Log(const char* fmt, ...) {
    AcquireSRWLockExclusive(&g_logLock);
    if (g_log) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        fprintf(g_log, "%02u:%02u:%02u.%03u | ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
        va_list ap;
        va_start(ap, fmt);
        vfprintf(g_log, fmt, ap);
        va_end(ap);
        fputc('\n', g_log);
        fflush(g_log);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

uintptr_t Abs(uintptr_t offset) { return g_base + offset; }

bool BytesMatch(uintptr_t offset, const uint8_t* expected, size_t size) {
    uint8_t buf[64];
    SIZE_T got = 0;
    if (size > sizeof buf) return false;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(Abs(offset)), buf, size,
                           &got) ||
        got != size) {
        return false;
    }
    return memcmp(buf, expected, size) == 0;
}

bool WriteCode(uintptr_t offset, const uint8_t* bytes, size_t size) {
    void* at = reinterpret_cast<void*>(Abs(offset));
    DWORD old = 0;
    if (!VirtualProtect(at, size, PAGE_EXECUTE_READWRITE, &old)) {
        Log("ERROR: VirtualProtect failed at +0x%llX (%lu).", static_cast<unsigned long long>(offset),
            GetLastError());
        return false;
    }
    memcpy(at, bytes, size);
    VirtualProtect(at, size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, size);
    return true;
}

bool WritePointer(uintptr_t offset, void* value) {
    void** at = reinterpret_cast<void**>(Abs(offset));
    DWORD old = 0;
    if (!VirtualProtect(at, sizeof(void*), PAGE_READWRITE, &old)) {
        Log("ERROR: VirtualProtect failed at +0x%llX (%lu).", static_cast<unsigned long long>(offset),
            GetLastError());
        return false;
    }
    InterlockedExchangePointer(at, value);
    VirtualProtect(at, sizeof(void*), old, &old);
    return true;
}

bool CreateHook(uintptr_t offset, void* detour, void** original, const char* name) {
    MH_STATUS st = MH_CreateHook(reinterpret_cast<void*>(Abs(offset)), detour, original);
    if (st != MH_OK) {
        Log("ERROR: could not hook %s at +0x%llX (MinHook %d).", name,
            static_cast<unsigned long long>(offset), static_cast<int>(st));
        return false;
    }
    return true;
}

float IniFloat(const char* section, const char* key, float fallback) {
    char buf[64] = {};
    GetPrivateProfileStringA(section, key, "", buf, sizeof buf, g_iniPath);
    char* end = nullptr;
    const float value = strtof(buf, &end);
    return end != buf ? value : fallback;
}

const char* IniPath() { return g_iniPath; }

uint32_t GameImageSize() {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew);
    return nt->OptionalHeader.SizeOfImage;
}

extern "C" BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(self);
        g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        char path[MAX_PATH] = {};
        GetModuleFileNameA(self, path, MAX_PATH);
        char* dot = strrchr(path, '.');
        if (dot) {
            strcpy(dot, ".ini");
            strcpy(g_iniPath, path);
            strcpy(dot, ".log");
        }
        g_log = fopen(path, "w");
        if (HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr)) CloseHandle(t);
    }
    return TRUE;
}
