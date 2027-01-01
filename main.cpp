// nms-dsx-mod - adaptive triggers, haptics, rumble and lightbar for No Man's Sky (GOG)
// through DSX's Mod System.
//
// This file is the proxy for XINPUT9_1_0.dll. NMS.exe imports that DLL and
// loads the copy next to it before System32, so this DLL is loaded at startup.
//
//   1. XInputGetState / XInputSetState are forwarded to the real System32 DLL.
//      The pad state (trigger positions) and the game's rumble are captured.
//   2. The game's own PlayStation HID path is hooked (build 187408, GOG):
//        RVA 0x34689c0  wrapper read of the raw input report  (triggers)
//        RVA 0x3468bf0  wrapper set vibration, bytes 0..255    (rumble)
//      Each hook checks the 5-byte prologue and does nothing on another build.
//   3. DSX packets go to nms-dsx-helper.exe through Local\NmsDsxQueue.
//
// DSX ignores effect packets sent from inside the game process, so the helper
// is a separate process. Use the Xbox (or PS4) profile for No Man's Sky in DSX
// and turn on Settings > Networking > Mod System (or Incoming UDP).
//
// The RVAs come from docs/nms-gog-internals.md.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>

#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <algorithm>
#include <atomic>
#include <vector>

#include "dsx_queue.h"

#ifndef NMSDSX_VERSION
#define NMSDSX_VERSION "0.1.0"
#endif

// ---------------------------------------------------------------- XInput ABI
// Declared here instead of including xinput.h: this DLL exports these two
// functions, and the mingw header can declare them as imports.
typedef struct {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
} XInputGamepad;

typedef struct {
    DWORD dwPacketNumber;
    XInputGamepad Gamepad;
} XInputState;

typedef struct {
    WORD wLeftMotorSpeed;
    WORD wRightMotorSpeed;
} XInputVibration;

typedef DWORD(WINAPI* XInputGetStateFn)(DWORD, XInputState*);
typedef DWORD(WINAPI* XInputSetStateFn)(DWORD, XInputVibration*);

typedef int (*ReadReportFn)(int padId, void* buffer, int length);
typedef int (*SetVibrationFn)(int padId, const uint8_t* levels);

extern "C" void NmsReadReportThunk();
extern "C" void NmsSetVibrationThunk();

namespace nms {

// ---------------------------------------------------------------- logging / config
HINSTANCE g_inst = nullptr;
wchar_t g_dir[MAX_PATH] = {};  // .../Binaries/ of the game
FILE* g_log = nullptr;
HMODULE g_realDll = nullptr;
XInputGetStateFn g_realGetState = nullptr;
XInputSetStateFn g_realSetState = nullptr;
bool g_isNms = false;

void logf(const char* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

int ini(const wchar_t* sec, const wchar_t* key, int def) {
    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%lsNMSDualSense.ini", g_dir);
    return (int)GetPrivateProfileIntW(sec, key, def, path);
}

void iniColor(const wchar_t* sec, const wchar_t* key, int (&rgb)[3]) {
    wchar_t path[MAX_PATH], def[32], buf[64];
    swprintf(path, MAX_PATH, L"%lsNMSDualSense.ini", g_dir);
    swprintf(def, 32, L"%d,%d,%d", rgb[0], rgb[1], rgb[2]);
    GetPrivateProfileStringW(sec, key, def, buf, 64, path);
    int r = 0, g = 0, b = 0;
    wchar_t tail[16];
    if (swscanf(buf, L" %d , %d , %d %15ls", &r, &g, &b, tail) == 3) {
        rgb[0] = clampi(r, 0, 255);
        rgb[1] = clampi(g, 0, 255);
        rgb[2] = clampi(b, 0, 255);
    }
}

struct Config {
    int enabled = 1;
    int updateHz = 30;
    int logTelemetry = 0;
    int ownOutput = 1;  // stop the game writing rumble to the pad; DSX owns output
    int padType = 0;    // 0 auto, 1 dualsense, 2 ds4
    int deadzone = 12;
    int lightbar = 1;
    int lightbarBrightness = 100;
    int lightIdle[3] = {0, 40, 120};
    int lightActive[3] = {255, 140, 0};
    int lightFullAt = 200;
    int lightHit[3] = {255, 0, 0};
    int lightHitFrom = 60;
    int lightHitMs = 350;
    int lightPulse = 0;
    int lightPulseMs = 1600;
    int rumble = 1;
    int rumbleMaster = 100;
    int triggers = 1;
};
Config g_cfg;

void loadConfig() {
    Config& c = g_cfg;
    c.enabled = ini(L"General", L"Enabled", c.enabled);
    c.updateHz = clampi(ini(L"General", L"UpdateHz", c.updateHz), 10, 50);
    c.logTelemetry = ini(L"General", L"LogTelemetry", c.logTelemetry);
    c.ownOutput = ini(L"General", L"OwnOutput", c.ownOutput);
    wchar_t type[32] = L"auto";
    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%lsNMSDualSense.ini", g_dir);
    GetPrivateProfileStringW(L"Input", L"PadType", L"auto", type, 32, path);
    if (_wcsicmp(type, L"dualsense") == 0) c.padType = 1;
    else if (_wcsicmp(type, L"ds4") == 0) c.padType = 2;
    else c.padType = 0;
    c.deadzone = clampi(ini(L"Input", L"Deadzone", c.deadzone), 0, 200);
    c.lightbar = ini(L"Lightbar", L"Enabled", c.lightbar);
    c.lightbarBrightness =
        clampi(ini(L"Lightbar", L"Brightness", c.lightbarBrightness), 0, 255);
    iniColor(L"Lightbar", L"IdleColor", c.lightIdle);
    iniColor(L"Lightbar", L"ActiveColor", c.lightActive);
    c.lightFullAt = clampi(ini(L"Lightbar", L"FullAt", c.lightFullAt), 1, 255);
    iniColor(L"Lightbar", L"HitColor", c.lightHit);
    c.lightHitFrom = clampi(ini(L"Lightbar", L"HitFrom", c.lightHitFrom), 0, 255);
    c.lightHitMs = clampi(ini(L"Lightbar", L"HitMs", c.lightHitMs), 0, 3000);
    c.lightPulse = clampi(ini(L"Lightbar", L"Pulse", c.lightPulse), 0, 60);
    c.lightPulseMs = clampi(ini(L"Lightbar", L"PulseMs", c.lightPulseMs), 400, 8000);
    c.rumble = ini(L"Rumble", L"Enabled", c.rumble);
    c.rumbleMaster = clampi(ini(L"Rumble", L"MasterPercent", c.rumbleMaster), 0, 100);
    c.triggers = ini(L"Triggers", L"Enabled", c.triggers);
}

// ---------------------------------------------------------------- shared queue
HANDLE g_mapping = nullptr;
DsxQueue* g_queue = nullptr;
CRITICAL_SECTION g_queueLock;
bool g_queueLockReady = false;

bool openQueue() {
    g_mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                   sizeof(DsxQueue), DSX_QUEUE_NAME);
    if (!g_mapping) return false;
    g_queue = (DsxQueue*)MapViewOfFile(g_mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                       sizeof(DsxQueue));
    if (!g_queue) {
        CloseHandle(g_mapping);
        g_mapping = nullptr;
        return false;
    }
    g_queue->magic = (LONG)DSXQ_MAGIC;
    g_queue->head = 0;
    g_queue->tail = 0;
    g_queue->connected = 0;
    g_queue->haptics = -1;
    g_queue->pid = (LONG)GetCurrentProcessId();
    g_queue->heartbeat = (LONG)GetTickCount();
    InitializeCriticalSection(&g_queueLock);
    g_queueLockReady = true;
    return true;
}

void queueSend(const char* json) {
    if (!g_queue || !g_queueLockReady) return;
    int length = (int)strlen(json);
    if (length <= 0 || length >= DSXQ_ENTRY) return;
    EnterCriticalSection(&g_queueLock);
    g_queue->heartbeat = (LONG)GetTickCount();
    for (int spins = 0;; ++spins) {
        LONG head = g_queue->head;
        if (head - g_queue->tail < DSXQ_SLOTS) {
            memcpy(g_queue->entries[head % DSXQ_SLOTS], json, length + 1);
            g_queue->head = head + 1;
            break;
        }
        if (spins > 200) break;
        Sleep(1);
    }
    LeaveCriticalSection(&g_queueLock);
}

bool ownOutput() {
    return g_cfg.enabled && g_cfg.ownOutput && g_queue && g_queue->connected;
}

// ---------------------------------------------------------------- helper process
wchar_t g_helperPath[MAX_PATH] = {};
bool g_helperStarted = false;

void findHelper() {
    wcscpy(g_helperPath, g_dir);
    wcscat(g_helperPath, L"nms-dsx-helper.exe");
}

// Detached, so the game is not the helper's parent. A helper started inside the
// game's job does not drive DSX.
void startHelper() {
    if (g_helperStarted || !g_helperPath[0]) return;
    if (GetFileAttributesW(g_helperPath) == INVALID_FILE_ATTRIBUTES) {
        logf("helper missing: %ls", g_helperPath);
        return;
    }
    STARTUPINFOW si{};
    PROCESS_INFORMATION pi{};
    si.cb = sizeof(si);
    DWORD flags = CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB;
    if (!CreateProcessW(g_helperPath, nullptr, nullptr, nullptr, FALSE, flags,
                        nullptr, nullptr, &si, &pi)) {
        flags = CREATE_NO_WINDOW;
        if (!CreateProcessW(g_helperPath, nullptr, nullptr, nullptr, FALSE, flags,
                            nullptr, nullptr, &si, &pi)) {
            logf("helper start failed: %lu", GetLastError());
            return;
        }
    }
    logf("helper started, pid %lu", pi.dwProcessId);
    g_helperStarted = true;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

// ---------------------------------------------------------------- captured input
std::atomic<int> g_l2{0};
std::atomic<int> g_r2{0};
std::atomic<int> g_rumbleLeft{0};
std::atomic<int> g_rumbleRight{0};
std::atomic<uint64_t> g_inputTick{0};
std::atomic<int> g_hidPad{-1};
std::atomic<unsigned> g_readCalls{0};
std::atomic<unsigned> g_readFails{0};
std::atomic<unsigned> g_xinputCalls{0};
std::atomic<unsigned> g_rawReports{0};
std::atomic<int> g_xinputL{0};
std::atomic<int> g_xinputR{0};

// ---------------------------------------------------------------- inline hooks
uintptr_t g_moduleBase = 0;
ReadReportFn g_origReadReport = nullptr;
SetVibrationFn g_origSetVibration = nullptr;

bool within2g(const void* a, const void* b) {
    intptr_t diff = (intptr_t)a - (intptr_t)b;
    if (diff < 0) diff = -diff;
    return diff <= 0x7FFF0000LL;
}

void* allocNear(const void* target, size_t size) {
    void* p = VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (p && within2g(p, target)) return p;
    if (p) VirtualFree(p, 0, MEM_RELEASE);

    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t granularity = si.dwAllocationGranularity;
    uintptr_t base = (uintptr_t)target & ~(granularity - 1);
    for (uintptr_t d = granularity; d < 0x70000000ULL; d += granularity) {
        uintptr_t down = base - d;
        if (down > granularity) {
            p = VirtualAlloc((void*)down, size, MEM_COMMIT | MEM_RESERVE,
                             PAGE_EXECUTE_READWRITE);
            if (p) return p;
        }
        p = VirtualAlloc((void*)(base + d), size, MEM_COMMIT | MEM_RESERVE,
                         PAGE_EXECUTE_READWRITE);
        if (p) return p;
    }
    return nullptr;
}

void emitAbsJump(uint8_t* at, const void* to) {
    at[0] = 0x48;
    at[1] = 0xB8;
    uint64_t value = (uint64_t)(uintptr_t)to;
    memcpy(at + 2, &value, 8);
    at[10] = 0xFF;
    at[11] = 0xE0;
}

/* Length of the x86-64 instruction at `p`, or 0 when it is not one of the
 * forms a function prologue uses. Only whole instructions may be copied into
 * the trampoline: a 5-byte split is fine for `mov [rsp+8], rbx` but not for
 * `push rbx; push rbp; push r13; sub rsp, imm32`. */
int modrmLen(const uint8_t* m) {
    uint8_t mod = (uint8_t)(m[0] >> 6), rm = (uint8_t)(m[0] & 7);
    if (mod == 3) return 1;
    int n = 1;
    if (rm == 4) n++;  // SIB
    if (rm == 5 && mod == 0) n += 4;
    else if (mod == 1) n += 1;
    else if (mod == 2) n += 4;
    return n;
}

int instructionLen(const uint8_t* p) {
    int i = 0;
    bool rex = (p[0] & 0xF0) == 0x40;
    if (rex) i = 1;
    uint8_t op = p[i];
    if (op >= 0x50 && op <= 0x5F) return i + 1;
    if (op == 0x90 || op == 0xCC || op == 0xC3) return i + 1;
    if (op >= 0xB8 && op <= 0xBF) return i + 1 + (rex ? 8 : 4);
    if (op == 0xE8 || op == 0xE9) return i + 5;
    if (op == 0xEB) return i + 2;
    if (op == 0x6A) return i + 2;
    if (op == 0x68) return i + 5;
    if (op == 0x81) return i + 1 + modrmLen(p + i + 1) + 4;
    if (op == 0x83) return i + 1 + modrmLen(p + i + 1) + 1;
    if (op == 0x0F) {
        uint8_t op2 = p[i + 1];
        if (op2 == 0x1F || op2 == 0x28 || op2 == 0x29 || op2 == 0x10 || op2 == 0x11)
            return i + 2 + modrmLen(p + i + 2);
        return 0;
    }
    switch (op) {
        case 0x88: case 0x89: case 0x8A: case 0x8B: case 0x8D:
        case 0x01: case 0x03: case 0x29: case 0x2B: case 0x31: case 0x33:
        case 0x39: case 0x3B: case 0x85: case 0xFF: case 0x8F:
            return i + 1 + modrmLen(p + i + 1);
        case 0xC7: return i + 1 + modrmLen(p + i + 1) + 4;
        case 0xC6: return i + 1 + modrmLen(p + i + 1) + 1;
        default: return 0;
    }
}

// Patch the first whole instructions (at least 5 bytes) of the target with a
// rel32 jump to a relay near it. The relay holds an absolute jump to `thunk`,
// so the DLL can load anywhere.
bool installHook(uintptr_t rva, void* thunk, void** original, const char* name) {
    uint8_t* target = (uint8_t*)(g_moduleBase + rva);
    int patch = 0;
    while (patch < 5) {
        int len = instructionLen(target + patch);
        if (len <= 0 || patch + len > 16) {
            logf("hook %s: cannot decode prologue at %02x %02x %02x, skipped", name,
                 target[0], target[1], target[2]);
            return false;
        }
        patch += len;
    }

    uint8_t* trampoline = (uint8_t*)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE,
                                                 PAGE_EXECUTE_READWRITE);
    if (!trampoline) {
        logf("hook %s: no trampoline memory", name);
        return false;
    }
    memcpy(trampoline, target, patch);
    emitAbsJump(trampoline + patch, target + patch);

    uint8_t* relay = (uint8_t*)allocNear(target, 32);
    if (!relay) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        logf("hook %s: no relay memory near the target", name);
        return false;
    }
    emitAbsJump(relay, thunk);

    *original = trampoline;

    DWORD oldProtect = 0;
    if (!VirtualProtect(target, patch, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        logf("hook %s: VirtualProtect failed: %lu", name, GetLastError());
        return false;
    }
    int32_t rel = (int32_t)((intptr_t)relay - (intptr_t)(target + 5));
    target[0] = 0xE9;
    memcpy(target + 1, &rel, 4);
    for (int i = 5; i < patch; ++i) target[i] = 0x90;
    VirtualProtect(target, patch, oldProtect, &oldProtect);
    FlushInstructionCache(GetCurrentProcess(), target, patch);
    logf("hook %s installed at %p (%d bytes)", name, target, patch);
    return true;
}

void onHidReport(int padId, const uint8_t* b, int length) {
    if (length < 9) return;
    int l = -1, r = -1;
    switch (b[0]) {
        case 0x31:  // DualSense, Bluetooth
            l = b[6];
            r = b[7];
            break;
        case 0x11:  // DualShock 4, Bluetooth
            l = b[7];
            r = b[8];
            break;
        case 0x01:  // USB input report for both pads
            if (g_cfg.padType == 2) {
                l = b[7];
                r = b[8];
            } else {
                l = b[5];  // DualSense USB: L2, R2 at 5/6
                r = b[6];
            }
            break;
        default:
            // The wrapper may strip the report id; use the configured pad type.
            if (g_cfg.padType == 1) {
                l = b[4];
                r = b[5];
            } else if (g_cfg.padType == 2) {
                l = b[6];
                r = b[7];
            } else {
                return;
            }
            break;
    }
    if (l < 0 || r < 0) return;
    g_l2.store(l);
    g_r2.store(r);
    g_hidPad.store(padId);
    g_inputTick.store(GetTickCount64());
}

std::atomic<int> g_vibLogs{0};

void onVibration(int left, int right) {
    g_rumbleLeft.store(clampi(left, 0, 255));
    g_rumbleRight.store(clampi(right, 0, 255));
    if (g_cfg.logTelemetry && (left || right) && g_vibLogs.fetch_add(1) < 300)
        logf("vib game asks %d/%d", left, right);
}

/* DSX shows the pad to the game as a DualShock 4 (VID 054C:05C4, USB), and a
 * DS4 has no adaptive triggers: the game never sends trigger bytes, so the
 * hooks above can never see L2/R2. Open that virtual pad ourselves and read
 * the DS4 input report, which always carries both analog triggers. */
std::atomic<int> g_hidPadReads{0};

void parseDs4Report(const uint8_t* b, int n) {
    if (n < 9) return;
    int l = -1, r = -1;
    if (b[0] == 0x01) {  // DS4 / DualSense, USB.
        // The pad DSX exposes is a DualShock 4, but its triggers are not on
        // the DS4 offsets (7/8): L2 arrives in byte 7 and R2 in byte 9, with
        // a flag in byte 6. Measured on the live pad, see README.
        l = b[7];
        r = n > 9 ? b[9] : b[8];
    } else if (b[0] == 0x11) {  // DS4, Bluetooth
        if (n < 11) return;
        l = b[9];
        r = b[10];
    } else {
        return;
    }
    if (l < 0) l = 0;
    if (r < 0) r = 0;
    g_l2.store(l);
    g_r2.store(r);
    g_inputTick.store(GetTickCount64());
    int c = g_hidPadReads.fetch_add(1) + 1;
    if (g_cfg.logTelemetry) {
        // Log every change of the raw bytes around the triggers (rate limited).
        static uint8_t prev[5] = {};
        static int changes = 0;
        if (memcmp(prev, b + 5, 5) != 0 && changes < 400) {
            memcpy(prev, b + 5, 5);
            ++changes;
            logf("hid pad bytes b5=%02x b6=%02x b7=%02x b8=%02x b9=%02x", b[5],
                 b[6], b[7], b[8], b[9]);
        }
        if (c <= 6 || (c % 900) == 0)
            logf("hid pad read %d: id=%02x L=%d R=%d", c, b[0], l, r);
    }
}

HANDLE openSonyPad() {
    static const GUID hidGuid = {0x4d1e55b2,
                                 0xf16f,
                                 0x11cf,
                                 {0x88, 0xcb, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30}};
    HDEVINFO set = SetupDiGetClassDevsW(&hidGuid, nullptr, nullptr,
                                        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    HANDLE found = INVALID_HANDLE_VALUE;
    SP_DEVICE_INTERFACE_DATA iface = {};
    iface.cbSize = sizeof(iface);
    for (DWORD i = 0;
         SetupDiEnumDeviceInterfaces(set, nullptr, &hidGuid, i, &iface); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &need, nullptr);
        if (!need) continue;
        std::vector<uint8_t> buf(need + 16);
        auto* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, need, nullptr, nullptr))
            continue;
        HANDLE h = CreateFileW(detail->DevicePath, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        HIDD_ATTRIBUTES attr = {};
        attr.Size = sizeof(attr);
        if (HidD_GetAttributes(h, &attr) && attr.VendorID == 0x054C &&
            (attr.ProductID == 0x05C4 || attr.ProductID == 0x09CC ||
             attr.ProductID == 0x0CE6 || attr.ProductID == 0x0CE7 ||
             attr.ProductID == 0x0DF2)) {
            logf("hid pad opened %04x:%04x", attr.VendorID, attr.ProductID);
            found = h;
            break;
        }
        CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

DWORD WINAPI hidPadThread(LPVOID) {
    for (;;) {
        HANDLE h = openSonyPad();
        if (h == INVALID_HANDLE_VALUE) {
            Sleep(3000);
            continue;
        }
        HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        uint8_t buf[256];
        for (;;) {
            OVERLAPPED ov = {};
            ov.hEvent = done;
            ResetEvent(done);
            DWORD got = 0;
            if (!ReadFile(h, buf, sizeof(buf), &got, &ov)) {
                if (GetLastError() != ERROR_IO_PENDING) break;
                if (WaitForSingleObject(done, 3000) != WAIT_OBJECT_0) {
                    CancelIo(h);
                    break;
                }
                if (!GetOverlappedResult(h, &ov, &got, FALSE)) break;
            }
            if (got) parseDs4Report(buf, (int)got);
        }
        if (done) CloseHandle(done);
        CloseHandle(h);
        logf("hid pad closed, retrying");
        Sleep(2000);
    }
    return 0;
}

/* RawInput is the path the game really uses for the pad: the HID wrapper's
 * ReadFile fails once DSX hides the physical pad, but Windows still delivers
 * WM_INPUT reports. The hook reads the report bytes and feeds the same
 * parser as the HID path. */
typedef UINT(WINAPI* RawInputDataFn)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
RawInputDataFn g_realRawInputData = nullptr;

void onHidRaw(const uint8_t* b, int size) {
    if (!b || size < 9) return;
    unsigned n = g_rawReports.fetch_add(1) + 1;
    if (g_cfg.logTelemetry && (n <= 4 || (n % 1800) == 0))
        logf("raw hid len=%d bytes=%02x %02x %02x %02x %02x %02x %02x %02x %02x "
             "%02x %02x %02x",
             size, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9],
             b[10], b[11]);
    onHidReport(0, b, size);
}

UINT WINAPI RawInputDataHook(HRAWINPUT input, UINT command, LPVOID data, PUINT size,
                             UINT headerSize) {
    UINT rc = g_realRawInputData ? g_realRawInputData(input, command, data, size, headerSize)
                                 : 0;
    if (command == RID_INPUT && data && rc != (UINT)-1 && size && *size) {
        const RAWINPUT* raw = (const RAWINPUT*)data;
        if (raw->header.dwType == RIM_TYPEHID && raw->data.hid.dwCount > 0) {
            const RAWHID& hid = raw->data.hid;
            DWORD count = hid.dwCount > 8 ? 8 : hid.dwCount;
            for (DWORD i = 0; i < count; ++i)
                onHidRaw(hid.bRawData + (size_t)i * hid.dwSizeHid, (int)hid.dwSizeHid);
        }
    }
    return rc;
}

bool installRawInputHook() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) user32 = LoadLibraryW(L"user32.dll");
    g_realRawInputData = (RawInputDataFn)GetProcAddress(user32, "GetRawInputData");
    if (!g_realRawInputData) {
        logf("raw input: GetRawInputData not found");
        return false;
    }

    HMODULE exe = GetModuleHandleW(nullptr);
    auto* dos = (IMAGE_DOS_HEADER*)exe;
    auto* nt = (IMAGE_NT_HEADERS*)((uint8_t*)exe + dos->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    auto* imp = (IMAGE_IMPORT_DESCRIPTOR*)((uint8_t*)exe + dir.VirtualAddress);

    for (; imp->Name; ++imp) {
        auto* thunk = (IMAGE_THUNK_DATA*)((uint8_t*)exe + imp->FirstThunk);
        for (; thunk->u1.Function; ++thunk) {
            uintptr_t* slot = (uintptr_t*)&thunk->u1.Function;
            if ((void*)*slot != (void*)g_realRawInputData) continue;
            DWORD old = 0;
            if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old)) {
                logf("raw input: VirtualProtect failed: %lu", GetLastError());
                return false;
            }
            *slot = (uintptr_t)&RawInputDataHook;
            VirtualProtect(slot, sizeof(*slot), old, &old);
            FlushInstructionCache(GetCurrentProcess(), slot, sizeof(*slot));
            logf("raw input hook installed (IAT)");
            return true;
        }
    }
    logf("raw input: IAT entry for GetRawInputData not found");
    return false;
}

int ReadReportC(int pad, void* buffer, int length) {
    int rc = g_origReadReport ? g_origReadReport(pad, buffer, length) : -1;
    ++g_readCalls;
    if (!buffer || length < 9) return rc;
    const uint8_t* b = (const uint8_t*)buffer;
    bool looksLikeReport = b[0] == 0x01 || b[0] == 0x31 || b[0] == 0x11;
    if (looksLikeReport) {
        static int loggedCodes[8] = {0};
        if (g_cfg.logTelemetry) {
            bool seen = false;
            for (int i = 0; i < 8; ++i) {
                if (loggedCodes[i] == rc + 1) { seen = true; break; }
                if (!loggedCodes[i]) {
                    loggedCodes[i] = rc + 1;
                    seen = false;
                    break;
                }
            }
            if (!seen)
                logf("hid read pad=%d rc=%d len=%d bytes=%02x %02x %02x %02x %02x "
                     "%02x %02x %02x %02x %02x %02x %02x",
                     pad, rc, length, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                     b[8], b[9], b[10], b[11]);
        }
        onHidReport(pad, b, length);
    } else if (rc != 0) {
        unsigned f = ++g_readFails;
        if (g_cfg.logTelemetry && f <= 3)
            logf("hid read pad=%d rc=%d len=%d first=%02x", pad, rc, length, b[0]);
    }
    return rc;
}

int SetVibrationC(int pad, const uint8_t* levels) {
    if (levels) {
        onVibration(levels[0], levels[1]);
        if (ownOutput()) return 0;  // DSX sends the effects; stop the HID write
    }
    return g_origSetVibration ? g_origSetVibration(pad, levels) : 0;
}

int scalePercent(int value, int percent) { return clampi(value * percent / 100, 0, 255); }

// ---------------------------------------------------------------- game effects
// The game builds the controller effect state in the same structure on both
// builds. On GOG only the vibration part is sent to the pad: 0x2ca6d20 applies
// it and calls the wrapper (0x3468bf0). The trigger part was only compiled
// into the Steam build. This hook reads the GOG state and translates it with
// the same rules as Steam's converter 0x2cb3750, then sends it to DSX with its
// native trigger modes (21 feedback, 22 weapon, 23 vibration, 24 slope
// feedback, 25 multiple position feedback, 26 multiple position vibration).
typedef int (*ApplyEffectsFn)(void*, void*, void*, void*);
extern "C" void NmsApplyEffectsThunk();
ApplyEffectsFn g_origApply = nullptr;

struct TrigOut {
    int mode[2];  // 20 = off
    int n[2];
    int v[2][11];
};
TrigOut g_trig = {};
CRITICAL_SECTION g_trigLock;
bool g_trigLockReady = false;
std::atomic<unsigned> g_effectLogs{0};

bool readableMem(const void* p, size_t n) {
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(p, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return (uintptr_t)p + n <= (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
}

int rnd(float v) { return (int)(v + 0.5f); }

void decodeTrigger(int i, const uint8_t* st, TrigOut& out) {
    out.mode[i] = 20;
    out.n[i] = 0;
    const void* obj = *(const void* const*)(st + 0x18 + i * 8);
    if (!readableMem(obj, 16)) return;
    const uint8_t* o = (const uint8_t*)obj;
    uint32_t hash = *(const uint32_t*)(o + 8);
    const float* f = *(const float* const*)o;
    if (!hash || !readableMem(f, 0x30)) return;
    float sA = *(const float*)(st + 0x28 + i * 4);
    float sB = *(const float*)(st + 0x30 + i * 4);
    switch (hash) {
        case 0xcd623ce3:  // feedback
            out.mode[i] = 21;
            out.n[i] = 2;
            out.v[i][0] = clampi(rnd(f[0] * 9.f), 0, 9);
            out.v[i][1] = clampi(rnd(sA * f[1] * 8.f), 0, 8);
            break;
        case 0xa75f7182: {  // weapon
            out.mode[i] = 22;
            out.n[i] = 3;
            int t = clampi(rnd(f[1] * 5.f), 0, 5);
            int start = t + 2;
            int gap = 7 - start;
            out.v[i][0] = start;
            out.v[i][1] = start + 1 + clampi(rnd((float)gap * f[0]), 0, gap);
            out.v[i][2] = clampi(rnd(sA * f[2] * 8.f), 0, 8);
            break;
        }
        case 0x02442aec:  // vibration
            out.mode[i] = 23;
            out.n[i] = 3;
            out.v[i][0] = clampi(rnd(f[1] * 9.f), 0, 9);
            out.v[i][1] = clampi(rnd(sA * f[2] * 8.f), 0, 8);
            out.v[i][2] = clampi(rnd(sB * f[0] * 254.f) + 1, 1, 255);
            break;
        case 0xc1f4375c:  // multiple position feedback
            out.mode[i] = 25;
            out.n[i] = 10;
            for (int d = 0; d < 10; ++d)
                out.v[i][d] = clampi(rnd(sA * f[d] * 8.f), 0, 8);
            break;
        case 0x3b743b8b: {  // slope feedback
            out.mode[i] = 24;
            out.n[i] = 4;
            int sp = clampi(rnd(f[2] * 9.f), 0, 8);
            out.v[i][0] = sp;
            out.v[i][1] = clampi(std::max(sp + 1, rnd(f[0] * 9.f)), 0, 9);
            out.v[i][2] = clampi(rnd(sA * f[3] * 7.f), 0, 7) + 1;
            out.v[i][3] = clampi(rnd(sA * f[1] * 7.f), 0, 7) + 1;
            break;
        }
        case 0x3e6c66e1:  // multiple position vibration
            out.mode[i] = 26;
            out.n[i] = 11;
            for (int d = 0; d < 10; ++d)
                out.v[i][d] = clampi(rnd(sA * f[d] * 8.f), 0, 8);
            out.v[i][10] = clampi(rnd(sB * f[10] * 254.f) + 1, 1, 255);
            break;
        default:
            break;
    }
}

int ApplyEffectsC(void* a, void* b, void* c, void* state) {
    if (g_cfg.triggers && g_trigLockReady && readableMem(state, 0x38)) {
        TrigOut t;
        decodeTrigger(0, (const uint8_t*)state, t);
        decodeTrigger(1, (const uint8_t*)state, t);
        EnterCriticalSection(&g_trigLock);
        bool changed = memcmp(&t, &g_trig, sizeof(t)) != 0;
        g_trig = t;
        LeaveCriticalSection(&g_trigLock);
        if (changed && g_effectLogs.fetch_add(1) < 80)
            logf("effects L mode=%d n=%d (%d %d %d) R mode=%d n=%d (%d %d %d)",
                 t.mode[0], t.n[0], t.v[0][0], t.v[0][1], t.v[0][2], t.mode[1], t.n[1],
                 t.v[1][0], t.v[1][1], t.v[1][2]);
    }
    return g_origApply ? g_origApply(a, b, c, state) : 0;
}

void effectLoop() {
    char lastTrigPacket[DSXQ_ENTRY] = {};
    uint64_t lastPacket = 0;
    uint64_t lastHaptic = 0;
    int prevRumble = 0;
    uint64_t hitUntil = 0;
    int lastHapticIntensity = -1;
    char lastLightPacket[256] = {};
    DWORD period = (DWORD)(1000 / clampi(g_cfg.updateHz, 10, 50));
    int tick = 0;

    while (true) {
        Sleep(period);
        if (!g_cfg.enabled || !g_queue) continue;
        uint64_t now = GetTickCount64();
        bool fresh = (now - g_inputTick.load()) < 300;
        int l = fresh ? g_l2.load() : 0;
        int r = fresh ? g_r2.load() : 0;
        // DSX may expose the pad as an Xbox pad: read it directly, the game
        // does not have to call XInputGetState.
        if (g_realGetState) {
            XInputState st = {};
            if (g_realGetState(0, &st) == 0) {
                g_xinputCalls.fetch_add(1);
                g_xinputL.store(st.Gamepad.bLeftTrigger);
                g_xinputR.store(st.Gamepad.bRightTrigger);
                if (st.Gamepad.bLeftTrigger > l) l = st.Gamepad.bLeftTrigger;
                if (st.Gamepad.bRightTrigger > r) r = st.Gamepad.bRightTrigger;
                if (l > g_cfg.deadzone || r > g_cfg.deadzone) fresh = true;
            }
        }
        int rumbleL = g_rumbleLeft.load();
        int rumbleR = g_rumbleRight.load();

        int activity = std::max(std::max(l, r), std::max(rumbleL, rumbleR));

        // Impact flash: the game asked for a strong rumble (damage, hit, crash).
        int rumblePeak = std::max(rumbleL, rumbleR);
        if (g_cfg.lightHitMs > 0 && rumblePeak >= g_cfg.lightHitFrom &&
            prevRumble < g_cfg.lightHitFrom)
            hitUntil = now + (uint64_t)g_cfg.lightHitMs;
        prevRumble = rumblePeak;

        int lightR = 0, lightG = 0, lightB = 0, lightBr = 0;
        bool lightOn = g_cfg.lightbar != 0;
        if (lightOn) {
            float t = clampf((float)activity / (float)g_cfg.lightFullAt, 0.f, 1.f);
            auto mixTo = [](int* rgb, const int* target, float w) {
                w = clampf(w, 0.f, 1.f);
                for (int i = 0; i < 3; ++i)
                    rgb[i] = (int)std::lround(rgb[i] + (target[i] - rgb[i]) * w);
            };
            int rgb[3];
            for (int i = 0; i < 3; ++i)
                rgb[i] = (int)std::lround(
                    g_cfg.lightIdle[i] + (g_cfg.lightActive[i] - g_cfg.lightIdle[i]) * t);

            if (now < hitUntil) {
                float w = (float)(hitUntil - now) / (float)g_cfg.lightHitMs;
                mixTo(rgb, g_cfg.lightHit, w);
            }

            auto quant = [](int v) {
                int n = clampi(v, 0, 255);
                return clampi(((n + 2) / 4) * 4, 0, 255);
            };
            lightR = quant(rgb[0]);
            lightG = quant(rgb[1]);
            lightB = quant(rgb[2]);
            lightBr = g_cfg.lightbarBrightness;
            // Slow breathing while idle so the pad is alive but dim.
            if (g_cfg.lightPulse > 0 && t < 0.2f && now >= hitUntil) {
                double phase = (double)(now % (uint64_t)g_cfg.lightPulseMs) /
                               (double)g_cfg.lightPulseMs;
                double wave = 0.5 + 0.5 * sin(phase * 6.283185307179586);
                lightBr = (int)std::lround(lightBr *
                                           (1.0 - (g_cfg.lightPulse / 100.0) * wave));
            }
        }

        char packet[256];
        int used = 0;
        if (lightOn)
            used = snprintf(packet, sizeof(packet),
                            "{\"ModId\":\"nms-dsx\",\"Instructions\":[{\"Type\":2,"
                            "\"Parameters\":[0,%d,%d,%d,%d]}]}",
                            lightR, lightG, lightB, lightBr);

        if (used > 0 && used < (int)sizeof(packet) &&
            (strcmp(packet, lastLightPacket) != 0 || now - lastPacket > 250)) {
            strcpy(lastLightPacket, packet);
            queueSend(packet);
            lastPacket = now;
            if (g_cfg.logTelemetry)
                logf("light %d,%d,%d activity %d", lightR, lightG, lightB, activity);
        }

        if (g_cfg.triggers && g_trigLockReady) {
            TrigOut t;
            EnterCriticalSection(&g_trigLock);
            t = g_trig;
            LeaveCriticalSection(&g_trigLock);
            char tp[DSXQ_ENTRY];
            int used2 = snprintf(tp, sizeof(tp),
                                 "{\"ModId\":\"nms-dsx\",\"Instructions\":[");
            for (int s = 0; s < 2 && used2 > 0 && used2 < (int)sizeof(tp); ++s) {
                used2 += snprintf(tp + used2, sizeof(tp) - used2,
                                  "%s{\"Type\":1,\"Parameters\":[0,%d,%d", s ? "," : "",
                                  s + 1, t.mode[s]);
                for (int k = 0; k < t.n[s] && used2 < (int)sizeof(tp); ++k)
                    used2 += snprintf(tp + used2, sizeof(tp) - used2, ",%d", t.v[s][k]);
                used2 += snprintf(tp + used2, sizeof(tp) - used2, "]}");
            }
            if (used2 > 0 && used2 < (int)sizeof(tp))
                snprintf(tp + used2, sizeof(tp) - used2, "]}");
            else
                tp[0] = 0;
            if (tp[0] && strcmp(tp, lastTrigPacket) != 0) {
                strcpy(lastTrigPacket, tp);
                queueSend(tp);
            }
        }

        if (g_cfg.rumble && g_cfg.rumbleMaster > 0) {
            int intensity = scalePercent(std::max(rumbleL, rumbleR), g_cfg.rumbleMaster);
            bool due = (intensity != lastHapticIntensity) ||
                       (intensity > 0 && now - lastHaptic > 1000);
            if (due) {
                char hp[256];
                if (g_queue->haptics == 0) {
                    snprintf(hp, sizeof(hp),
                             "{\"ModId\":\"nms-dsx\",\"Instructions\":[{\"Type\":9,"
                             "\"Parameters\":[0,%d,%d,1500]}]}",
                             scalePercent(rumbleL, g_cfg.rumbleMaster),
                             scalePercent(rumbleR, g_cfg.rumbleMaster));
                } else {
                    snprintf(hp, sizeof(hp),
                             "{\"ModId\":\"nms-dsx\",\"Instructions\":[{\"Type\":10,"
                             "\"Parameters\":[0,1,0,80,%d,1500]}]}",
                             intensity);
                }
                queueSend(hp);
                lastHaptic = now;
                lastHapticIntensity = intensity;
            }
        }

        if (g_cfg.logTelemetry && (++tick % 30) == 0)
            logf("input L=%d R=%d rumble=%d/%d haptics=%ld reads=%u fails=%u "
                 "xinput=%u (%d/%d) raw=%u",
                 l, r, rumbleL, rumbleR, (long)g_queue->haptics, g_readCalls.load(),
                 g_readFails.load(), g_xinputCalls.load(), g_xinputL.load(),
                 g_xinputR.load(), g_rawReports.load());
    }
}

// ---------------------------------------------------------------- init
std::atomic<int> g_initState{0};

void loadRealXInput() {
    wchar_t path[MAX_PATH] = {};
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 16) return;
    wcscat(path, L"\\XINPUT9_1_0.dll");
    g_realDll = LoadLibraryW(path);
    if (!g_realDll) {
        logf("real XINPUT9_1_0.dll load failed: %lu", GetLastError());
        return;
    }
    g_realGetState = (XInputGetStateFn)GetProcAddress(g_realDll, "XInputGetState");
    g_realSetState = (XInputSetStateFn)GetProcAddress(g_realDll, "XInputSetState");
    if (!g_realGetState || !g_realSetState)
        logf("real XInput exports not found");
}

void initNow() {
    wchar_t self[MAX_PATH] = {};
    if (!GetModuleFileNameW(g_inst, self, MAX_PATH)) return;
    wchar_t* slash = wcsrchr(self, L'\\');
    if (slash) {
        size_t len = (size_t)(slash - self) + 1;
        if (len < MAX_PATH) {
            wmemcpy(g_dir, self, len);
            g_dir[len] = 0;
        }
    }

    wchar_t mainPath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, mainPath, MAX_PATH);
    const wchar_t* mainName = wcsrchr(mainPath, L'\\');
    mainName = mainName ? mainName + 1 : mainPath;
    g_isNms = _wcsicmp(mainName, L"NMS.exe") == 0;

    loadRealXInput();

    if (!g_isNms) {
        g_initState.store(2);
        return;
    }

    wchar_t logPath[MAX_PATH];
    swprintf(logPath, MAX_PATH, L"%lsnms-dsx.log", g_dir);
    g_log = _wfopen(logPath, L"w");
    logf("nms-dsx %s, module base %p", NMSDSX_VERSION,
         (void*)GetModuleHandleW(nullptr));

    loadConfig();
    logf("config: enabled=%d ownOutput=%d padType=%d updateHz=%d", g_cfg.enabled,
         g_cfg.ownOutput, g_cfg.padType, g_cfg.updateHz);

    if (!openQueue()) logf("queue create failed: %lu", GetLastError());
    else logf("queue ready: %s", DSX_QUEUE_NAME);

    findHelper();
    startHelper();

    g_moduleBase = (uintptr_t)GetModuleHandleW(nullptr);
    installHook(0x34689c0, (void*)&NmsReadReportThunk, (void**)&g_origReadReport,
                "read report");
    installHook(0x3468bf0, (void*)&NmsSetVibrationThunk, (void**)&g_origSetVibration,
                "set vibration");
    InitializeCriticalSection(&g_trigLock);
    g_trigLockReady = true;
    installHook(0x2ca6d20, (void*)&NmsApplyEffectsThunk, (void**)&g_origApply,
                "apply effects");
    installRawInputHook();
    CreateThread(nullptr, 0, hidPadThread, nullptr, 0, nullptr);

    CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        effectLoop();
        return 0;
    }, nullptr, 0, nullptr);

    g_initState.store(2);
}

void ensureInit() {
    int expected = 0;
    if (!g_initState.compare_exchange_strong(expected, 1)) {
        while (g_initState.load() == 1) Sleep(1);
        return;
    }
    initNow();
    if (g_initState.load() != 2) g_initState.store(2);
}

}  // namespace nms

// Thunks: entered with the game's arguments and return address. They call the
// C handlers, which call the original code through the trampolines.
// Windows x64: reserve 0x28 (shadow space + alignment) before calling C.
extern "C" __attribute__((naked)) void NmsReadReportThunk() {
    __asm__("sub $0x28, %rsp\ncall NmsReadReportC\nadd $0x28, %rsp\nret");
}
extern "C" __attribute__((naked)) void NmsSetVibrationThunk() {
    __asm__("sub $0x28, %rsp\ncall NmsSetVibrationC\nadd $0x28, %rsp\nret");
}
extern "C" __attribute__((naked)) void NmsApplyEffectsThunk() {
    __asm__("sub $0x28, %rsp\ncall NmsApplyEffectsC\nadd $0x28, %rsp\nret");
}

extern "C" int NmsReadReportC(int pad, void* buffer, int length) {
    return nms::ReadReportC(pad, buffer, length);
}
extern "C" int NmsSetVibrationC(int pad, const uint8_t* levels) {
    return nms::SetVibrationC(pad, levels);
}
extern "C" int NmsApplyEffectsC(void* a, void* b, void* c, void* state) {
    return nms::ApplyEffectsC(a, b, c, state);
}

// ---------------------------------------------------------------- exports
extern "C" __declspec(dllexport) DWORD WINAPI XInputGetState(DWORD index,
                                                             XInputState* state) {
    nms::ensureInit();
    if (!nms::g_realGetState) return ERROR_DEVICE_NOT_CONNECTED;
    DWORD rc = nms::g_realGetState(index, state);
    if (rc == ERROR_SUCCESS && state) {
        nms::g_l2.store(state->Gamepad.bLeftTrigger);
        nms::g_r2.store(state->Gamepad.bRightTrigger);
        nms::g_inputTick.store(GetTickCount64());
        nms::g_xinputL.store(state->Gamepad.bLeftTrigger);
        nms::g_xinputR.store(state->Gamepad.bRightTrigger);
        nms::g_xinputCalls.fetch_add(1);
    }
    return rc;
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputSetState(DWORD index,
                                                             XInputVibration* vibration) {
    nms::ensureInit();
    if (vibration) {
        nms::onVibration(vibration->wLeftMotorSpeed >> 8,
                         vibration->wRightMotorSpeed >> 8);
        if (nms::ownOutput()) return ERROR_SUCCESS;
    }
    if (!nms::g_realSetState) return ERROR_DEVICE_NOT_CONNECTED;
    return nms::g_realSetState(index, vibration);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        nms::g_inst = instance;
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}
