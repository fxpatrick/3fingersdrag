// ThreeFingerDrag - macOS-style three-finger drag for Windows Precision Touchpads.
//
// How it works:
//  * Registers for raw HID input from Precision Touchpads (Usage Page 0x0D, Usage 0x05)
//    with RIDEV_INPUTSINK, so we receive reports even when in the background.
//  * Parses contacts (tip switch, contact id, X, Y) using the HID parser (hid.dll),
//    supporting both "parallel" and "hybrid" reporting modes.
//  * When exactly three fingers move, it presses the primary button and moves the
//    cursor by the average finger motion. Lifting the fingers releases the button
//    after a short grace period (like macOS), during which you can put three fingers
//    back down to continue the drag.
//
// Cursor speed matches normal one-finger touchpad use: while you move the cursor with
// one finger, the app measures how far Windows moves the cursor (pixels) per millimetre of
// finger travel at each finger speed, building the system's own touchpad speed curve.
// During a drag that learned curve is applied and the cursor is positioned absolutely,
// so the mouse acceleration curve ("Enhance pointer precision") is never applied on top.
// The curve is saved next to the exe and reset when the touchpad sensitivity changes.
//
// Performance: purely event driven (no polling), no heap allocation in the hot path,
// a single thread, tiny working set, and Windows power throttling (EcoQoS) disabled
// so input latency stays low while the app is in the background.

#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#include <windows.h>
#include <shellapi.h>
#include <winternl.h> // NTSTATUS for hidpi.h
#include <hidusage.h>
#include <hidpi.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <stdarg.h>

// ---------------------------------------------------------------------------
// Diagnostic log (tray menu toggle). Zero cost when off.
// ---------------------------------------------------------------------------
static HANDLE g_log = INVALID_HANDLE_VALUE;
static wchar_t g_logPath[MAX_PATH];
static LARGE_INTEGER g_logT0;

static void Log(const char* fmt, ...) {
    if (g_log == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER now, f; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&f);
    char buf[640];
    int n = snprintf(buf, sizeof buf, "%9.1f ", (double)(now.QuadPart - g_logT0.QuadPart) * 1000.0 / f.QuadPart);
    va_list ap; va_start(ap, fmt);
    int m = vsnprintf(buf + n, sizeof buf - n - 2, fmt, ap);
    va_end(ap);
    if (m < 0) m = 0;
    n += m; if (n > (int)sizeof buf - 2) n = sizeof buf - 2;
    buf[n++] = '\r'; buf[n++] = '\n';
    DWORD w; WriteFile(g_log, buf, n, &w, nullptr);
}
#define LOG(...) do { if (g_log != INVALID_HANDLE_VALUE) Log(__VA_ARGS__); } while (0)

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------
struct Settings {
    float speedScale;      // multiplier on top of the learned system touchpad speed
    float startThreshold;  // mm of 3-finger travel before the drag (button down) begins
    UINT  releaseDelayMs;  // grace period after lifting fingers before the button is released
    bool  dropOnTap;       // drag lock: keep holding after lifting; a tap drops the item
    bool  lockTimeout;     // hybrid: in drag lock, also drop after releaseDelayMs with no finger down
    bool  threeFinger;     // gesture: move three fingers to drag
    bool  oneFinger;       // gesture: tap, then touch again and move one finger to drag
};
static Settings g_cfg = { 1.0f, 0.01f, 400, true, true, true, true };
static bool g_enabled = true;
static wchar_t g_iniPath[MAX_PATH];
static wchar_t g_curvePath[MAX_PATH];
static wchar_t g_exePath[MAX_PATH];

static float ReadIniFloat(const wchar_t* key, float def) {
    wchar_t buf[64], defs[64];
    swprintf_s(defs, L"%g", def);
    GetPrivateProfileStringW(L"drag", key, defs, buf, 64, g_iniPath);
    float v = (float)_wtof(buf);
    return v > 0.0f ? v : def;
}

static void LoadSettings() {
    if (GetFileAttributesW(g_iniPath) == INVALID_FILE_ATTRIBUTES) {
        const char* text =
            "; ThreeFingerDrag settings. Use the tray menu > Reload settings after editing.\r\n"
            "[drag]\r\n"
            "; Which gestures start a drag (1 = on, 0 = off). Also in the tray menu.\r\n"
            ";   three_finger_drag = move three fingers.\r\n"
            ";   one_finger_drag   = tap, then touch again at once and move one finger.\r\n"
            ";                       Needs the Windows tap-and-drag option to be off.\r\n"
            "three_finger_drag=1\r\n"
            "one_finger_drag=1\r\n"
            "; Drag speed relative to your normal touchpad cursor speed (Windows touchpad\r\n"
            "; sensitivity). 1.0 = identical, 1.2 = 20% faster, 0.8 = 20% slower.\r\n"
            "speed_scale=1.0\r\n"
            "; Finger travel (mm) with three fingers before the drag starts.\r\n"
            "start_threshold_mm=0.01\r\n"
            "; How a drag ends:\r\n"
            ";   hybrid = tap once to drop at once, OR lift all fingers and wait\r\n"
            ";            release_delay_ms: it drops by itself. Touching again within\r\n"
            ";            that time keeps holding (move with one finger, or three).\r\n"
            ";   tap    = drag lock: the item stays held until you tap once.\r\n"
            ";   lift   = the item drops release_delay_ms after lifting; only three\r\n"
            ";            fingers back in time continue the drag.\r\n"
            "drop_on=hybrid\r\n"
            "; Delay (ms) with no finger on the touchpad before the drop (hybrid, lift).\r\n"
            "release_delay_ms=400\r\n";
        HANDLE f = CreateFileW(g_iniPath, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD w; WriteFile(f, text, (DWORD)strlen(text), &w, nullptr); CloseHandle(f);
        }
    }
    g_cfg.speedScale     = ReadIniFloat(L"speed_scale", 1.0f);
    g_cfg.startThreshold = ReadIniFloat(L"start_threshold_mm", 0.01f);
    g_cfg.releaseDelayMs = (UINT)GetPrivateProfileIntW(L"drag", L"release_delay_ms", 400, g_iniPath);

    wchar_t mode[16];
    GetPrivateProfileStringW(L"drag", L"drop_on", L"", mode, 16, g_iniPath);
    if (!mode[0]) { // older settings file: add the option so it is visible
        WritePrivateProfileStringW(L"drag", L"drop_on", L"hybrid", g_iniPath);
        wcscpy_s(mode, L"hybrid");
    }
    g_cfg.dropOnTap   = _wcsicmp(mode, L"lift") != 0;   // tap and hybrid both use drag lock
    g_cfg.lockTimeout = _wcsicmp(mode, L"hybrid") == 0;
    g_cfg.threeFinger = GetPrivateProfileIntW(L"drag", L"three_finger_drag", 1, g_iniPath) != 0;
    g_cfg.oneFinger   = GetPrivateProfileIntW(L"drag", L"one_finger_drag", 1, g_iniPath) != 0;
}

static void SaveSwitch(const wchar_t* key, bool on) {
    WritePrivateProfileStringW(L"drag", key, on ? L"1" : L"0", g_iniPath);
}

// ---------------------------------------------------------------------------
// Touchpad device description (cached per raw input device handle)
// ---------------------------------------------------------------------------
enum { MAX_CONTACTS = 16, MAX_DEVICES = 8 };

struct Contact { ULONG id; float x, y; bool tip; };

struct Device {
    HANDLE handle;
    PHIDP_PREPARSED_DATA pp;
    bool valid;
    USHORT links[MAX_CONTACTS]; // link collections that hold a finger
    int nLinks;
    USHORT countLink;
    bool hasCount;
    float mmPerUnitX, mmPerUnitY;
    // frame assembly (hybrid mode can split one frame across several reports)
    int expected, received;
    ULONG scan;      // device scan time of the frame being assembled (100 us units)
    bool hasScan;
    Contact frame[MAX_CONTACTS];
};
static Device g_devices[MAX_DEVICES];
static int g_numDevices = 0;

static float PhysicalMm(const HIDP_VALUE_CAPS& c, bool& ok) {
    ok = false;
    LONG logRange = c.LogicalMax - c.LogicalMin;
    LONG phyRange = c.PhysicalMax - c.PhysicalMin;
    if (logRange <= 0 || phyRange <= 0) return 0;
    int e = (int)(c.UnitsExp & 0xF); if (e > 7) e -= 16;
    double unitMm;
    switch (c.Units & 0xFFFF) {
        case 0x11: unitMm = 10.0;  break; // SI linear: centimetre
        case 0x13: unitMm = 25.4;  break; // English linear: inch
        default: return 0;
    }
    double mm = phyRange * pow(10.0, e) * unitMm;
    if (mm < 10.0 || mm > 1000.0) return 0; // implausible, fall back
    ok = true;
    return (float)(mm / logRange);
}

static Device* GetDevice(HANDLE h) {
    for (int i = 0; i < g_numDevices; ++i)
        if (g_devices[i].handle == h) return &g_devices[i];
    if (g_numDevices == MAX_DEVICES) return nullptr;

    Device* d = &g_devices[g_numDevices++];
    ZeroMemory(d, sizeof *d);
    d->handle = h;

    UINT size = 0;
    if (GetRawInputDeviceInfoW(h, RIDI_PREPARSEDDATA, nullptr, &size) != 0 || size == 0) return d;
    d->pp = (PHIDP_PREPARSED_DATA)HeapAlloc(GetProcessHeap(), 0, size);
    if (!d->pp || GetRawInputDeviceInfoW(h, RIDI_PREPARSEDDATA, d->pp, &size) == (UINT)-1) return d;

    HIDP_CAPS caps;
    if (HidP_GetCaps(d->pp, &caps) != HIDP_STATUS_SUCCESS) return d;
    USHORT nv = caps.NumberInputValueCaps;
    if (nv == 0) return d;
    HIDP_VALUE_CAPS* vc = (HIDP_VALUE_CAPS*)HeapAlloc(GetProcessHeap(), 0, sizeof(HIDP_VALUE_CAPS) * nv);
    if (!vc) return d;
    if (HidP_GetValueCaps(HidP_Input, vc, &nv, d->pp) != HIDP_STATUS_SUCCESS) { HeapFree(GetProcessHeap(), 0, vc); return d; }

    float mmX = 0, mmY = 0; bool okX = false, okY = false;
    LONG logX = 0, logY = 0;
    for (USHORT i = 0; i < nv; ++i) {
        const HIDP_VALUE_CAPS& c = vc[i];
        USAGE u = c.IsRange ? c.Range.UsageMin : c.NotRange.Usage;
        if (c.UsagePage == HID_USAGE_PAGE_DIGITIZER && u == 0x54 /*Contact Count*/) {
            d->hasCount = true; d->countLink = c.LinkCollection;
        } else if (c.UsagePage == HID_USAGE_PAGE_GENERIC && u == HID_USAGE_GENERIC_X) {
            if (d->nLinks < MAX_CONTACTS) d->links[d->nLinks++] = c.LinkCollection;
            if (!okX) { mmX = PhysicalMm(c, okX); logX = c.LogicalMax - c.LogicalMin; }
        } else if (c.UsagePage == HID_USAGE_PAGE_GENERIC && u == HID_USAGE_GENERIC_Y) {
            if (!okY) { mmY = PhysicalMm(c, okY); logY = c.LogicalMax - c.LogicalMin; }
        }
    }
    HeapFree(GetProcessHeap(), 0, vc);

    // Fallback when the device does not report physical size: assume ~105 mm wide pad.
    if (!okX) mmX = logX > 0 ? 105.0f / logX : 0.01f;
    if (!okY) mmY = okX ? mmX : (logY > 0 ? 70.0f / logY : 0.01f);
    d->mmPerUnitX = mmX;
    d->mmPerUnitY = mmY;
    d->valid = d->hasCount && d->nLinks > 0;
    LOG("device %p: valid=%d fingerSlots=%d hasCount=%d countLink=%u mm/unit=%.4f,%.4f physical=%d,%d",
        h, d->valid, d->nLinks, d->hasCount, d->countLink, mmX, mmY, okX, okY);
    return d;
}

// ---------------------------------------------------------------------------
// Learned system touchpad speed curve: pixels per mm as a function of finger speed
// ---------------------------------------------------------------------------
enum { NBINS = 12 };
static const float BIN_EDGES[NBINS - 1] = { 4, 8, 15, 25, 40, 60, 90, 130, 180, 250, 350 }; // mm/s
struct Bin { float mm, px, vmm; }; // finger mm, cursor px, sum(velocity * mm)
struct Curve { DWORD magic, version, cursorSpeed; Bin bins[NBINS]; };
static const DWORD CURVE_MAGIC = 0x56524354; // "TCRV"
static const float MIN_BIN_MM = 4.0f;        // evidence needed before a bin is trusted
static Curve g_curve;
static bool  g_curveDirty = false;

static DWORD ReadTouchpadSensitivity() {
    DWORD v = 10, sz = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\PrecisionTouchPad",
                 L"CursorSpeed", RRF_RT_REG_DWORD, nullptr, &v, &sz);
    return v;
}

static void ResetCurve(DWORD sens) {
    ZeroMemory(&g_curve, sizeof g_curve);
    g_curve.magic = CURVE_MAGIC; g_curve.version = 1; g_curve.cursorSpeed = sens;
    g_curveDirty = true;
}

static void LoadCurve() {
    DWORD sens = ReadTouchpadSensitivity();
    HANDLE f = CreateFileW(g_curvePath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD r = 0; Curve c;
        BOOL ok = ReadFile(f, &c, sizeof c, &r, nullptr);
        CloseHandle(f);
        if (ok && r == sizeof c && c.magic == CURVE_MAGIC && c.version == 1 && c.cursorSpeed == sens) {
            g_curve = c; g_curveDirty = false; return;
        }
    }
    ResetCurve(sens);
}

static void SaveCurve() {
    if (!g_curveDirty) return;
    HANDLE f = CreateFileW(g_curvePath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w; WriteFile(f, &g_curve, sizeof g_curve, &w, nullptr); CloseHandle(f);
    g_curveDirty = false;
}

static void CheckSensitivityChanged() {
    DWORD s = ReadTouchpadSensitivity();
    if (s != g_curve.cursorSpeed) ResetCurve(s);
}

static int BinFor(float v) {
    int i = 0;
    while (i < NBINS - 1 && v >= BIN_EDGES[i]) ++i;
    return i;
}

// Fallback before anything is learned: a typical Windows touchpad curve (medium sensitivity),
// scaled by the sensitivity slider (0..20, default 10).
static float FallbackGain(float v) {
    float g = 3.0f + v * 0.05f;
    if (g > 18.0f) g = 18.0f;
    float s = (float)g_curve.cursorSpeed; if (s < 1) s = 1;
    return g * (0.3f + 0.07f * s);
}

// px per mm at finger speed v (mm/s): interpolate between trusted bins by their mean speed.
static float GainAt(float v) {
    float lv = -1, lg = 0, hv = -1, hg = 0;
    for (int i = 0; i < NBINS; ++i) {
        const Bin& b = g_curve.bins[i];
        if (b.mm < MIN_BIN_MM) continue;
        float bv = b.vmm / b.mm, bg = b.px / b.mm;
        if (bv <= v) { lv = bv; lg = bg; }          // highest trusted bin at or below v
        else if (hv < 0) { hv = bv; hg = bg; }      // lowest trusted bin above v
    }
    if (lv < 0 && hv < 0) return FallbackGain(v);
    if (lv < 0) return hg;
    if (hv < 0) return lg;
    return lg + (hg - lg) * (v - lv) / (hv - lv);
}

// Learning segment state (one-finger cursor movement driven by Windows itself)
static bool  g_learnActive = false;
static POINT g_learnPt;
static float g_learnDx, g_learnDy, g_learnPath;
static LONGLONG g_learnT0;
static LARGE_INTEGER g_qpf;

static void LearnFrame(bool eligible, float dx, float dy, LONGLONG now) {
    if (!eligible) { g_learnActive = false; return; }
    if (!g_learnActive) {
        GetCursorPos(&g_learnPt);
        g_learnDx = g_learnDy = g_learnPath = 0;
        g_learnT0 = now; g_learnActive = true;
        return;
    }
    g_learnDx += dx; g_learnDy += dy; g_learnPath += sqrtf(dx * dx + dy * dy);
    float dur  = (float)(now - g_learnT0) / (float)g_qpf.QuadPart;
    float disp = sqrtf(g_learnDx * g_learnDx + g_learnDy * g_learnDy);
    if (dur < 0.05f || (disp < 1.5f && dur < 0.3f)) return; // keep accumulating

    POINT p; GetCursorPos(&p);
    float cx = (float)(p.x - g_learnPt.x), cy = (float)(p.y - g_learnPt.y);
    float fdx = g_learnDx, fdy = g_learnDy, path = g_learnPath;
    g_learnPt = p; g_learnDx = g_learnDy = g_learnPath = 0; g_learnT0 = now; // next segment

    // Only use clean samples: fairly straight finger path, cursor moved the same direction
    // (rejects screen-edge clipping, simultaneous mouse use, jitter).
    if (disp < 0.3f || disp < 0.9f * path) return;
    float cd = sqrtf(cx * cx + cy * cy);
    if (cd < 1.0f) return;
    if ((cx * fdx + cy * fdy) / (cd * disp) < 0.92f) return;
    float gain = cd / disp;
    if (gain < 0.2f || gain > 200.0f) return;

    float v = path / dur;
    Bin& b = g_curve.bins[BinFor(v)];
    const float decay = 0.985f; // old evidence fades so the curve tracks changes
    b.mm  = b.mm  * decay + disp;
    b.px  = b.px  * decay + cd;
    b.vmm = b.vmm * decay + v * disp;
    g_curveDirty = true;
}

// ---------------------------------------------------------------------------
// Mouse injection
// ---------------------------------------------------------------------------
static const ULONG_PTR INJECT_TAG = 0x3F1D7A6Bu;

static void SendButton(bool down) {
    bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0; // keep "primary" button semantics
    INPUT in = {};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = swapped ? (down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP)
                            : (down ? MOUSEEVENTF_LEFTDOWN  : MOUSEEVENTF_LEFTUP);
    in.mi.dwExtraInfo = INJECT_TAG;
    UINT sent = SendInput(1, &in, sizeof in);
    LOG("button %s sent=%u err=%lu fg=%p", down ? "DOWN" : "UP", sent, sent ? 0 : GetLastError(), GetForegroundWindow());
}

// Cursor position we drive during a drag (physical pixels, with sub-pixel precision).
static float g_posX, g_posY;
static LONG  g_sentX, g_sentY;
static float g_speedEma = 0;

static void SyncCursor() {
    POINT p; GetCursorPos(&p);
    g_posX = (float)p.x + 0.5f; g_posY = (float)p.y + 0.5f;
    g_sentX = p.x; g_sentY = p.y;
    g_speedEma = 0;
}

// Absolute move over the virtual desktop. ceil() guarantees Windows maps back to pt exactly.
static void MoveCursorTo(POINT pt) {
    LONG vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    LONG vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    INPUT in = {};
    in.type = INPUT_MOUSE;
    in.mi.dx = (LONG)(((LONGLONG)(pt.x - vx) * 65536 + vw - 1) / vw);
    in.mi.dy = (LONG)(((LONGLONG)(pt.y - vy) * 65536 + vh - 1) / vh);
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    in.mi.dwExtraInfo = INJECT_TAG;
    if (!SendInput(1, &in, sizeof in)) LOG("move FAILED err=%lu (blocked, e.g. admin window)", GetLastError());
}

static void SendMove(float dxMm, float dyMm, float dt) {
    // dt comes from the touchpad's own scan timestamps, so the instantaneous speed is
    // accurate and needs no smoothing (smoothing would make the cursor trail when speeding up).
    if (dt > 0.0f) g_speedEma = sqrtf(dxMm * dxMm + dyMm * dyMm) / dt;
    float gain = GainAt(g_speedEma) * g_cfg.speedScale;
    g_posX += dxMm * gain;
    g_posY += dyMm * gain;

    // Keep the point on a monitor, like the real cursor (handles gaps between screens).
    POINT pt = { (LONG)floorf(g_posX), (LONG)floorf(g_posY) };
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONULL);
    if (!mon) {
        MONITORINFO mi = { sizeof mi };
        GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi);
        RECT& r = mi.rcMonitor;
        if (g_posX < r.left) g_posX = (float)r.left;
        if (g_posX >= r.right) g_posX = (float)r.right - 0.01f;
        if (g_posY < r.top) g_posY = (float)r.top;
        if (g_posY >= r.bottom) g_posY = (float)r.bottom - 0.01f;
        pt.x = (LONG)floorf(g_posX); pt.y = (LONG)floorf(g_posY);
    }
    if (pt.x == g_sentX && pt.y == g_sentY) return;
    g_sentX = pt.x; g_sentY = pt.y;
    MoveCursorTo(pt);
}

// ---------------------------------------------------------------------------
// Gesture state machine
// ---------------------------------------------------------------------------
enum State { IDLE, ARMED, DRAGGING, RELEASING, LOCKED,
             TAPDRAG }; // one-finger drag: we hold the button, Windows moves the cursor
static State g_state = IDLE;
static HWND  g_hwnd;
static const UINT_PTR RELEASE_TIMER = 1, SAVE_TIMER = 2;

// ---- Drag lock: the item stays held after lifting; a tap or click drops it -------------
// While a drag is held, a low-level mouse hook (installed only for the duration of the
// drag, so it costs nothing otherwise) swallows the first button-down that is not ours
// (touchpad tap or physical click) and lets its button-up through: that up releases the
// held button, so the item is dropped exactly once with no extra click.
// The hook runs on its own dedicated thread that does nothing else, so mouse events never
// wait behind touchpad processing on the main thread. It is installed only while an item is
// held in drag lock (LOCKED), never during the three-finger movement itself.
static const UINT WM_HOOK_INSTALL = WM_APP + 10, WM_HOOK_REMOVE = WM_APP + 11;
static const UINT WM_HOOK_DROPPED = WM_APP + 3;  // hook -> main: a tap/click dropped the item
static DWORD g_hookThreadId = 0;
static volatile LONG g_hookArmed = 0;    // main -> hook: 0 off, or one of the modes below
enum { HOOK_DROP_ON_UP = 1,              // item held: a click's button-up drops it
       HOOK_SWALLOW_CLICK = 2 };         // item already dropped on tap: eat Windows' late tap click
static const UINT_PTR SWALLOW_TIMER = 3;
static bool  g_winTaps = true;          // Windows "tap to click" on? If off, we detect taps ourselves
static bool  g_lockSawZero = false;     // all fingers lifted since entering LOCKED
static LONGLONG g_tapT0 = 0;
static float g_tapMove = 0;
static int   g_tapMaxFingers = 0;

static bool IsPrimaryDown(WPARAM wp, bool swapped) { return wp == (swapped ? WM_RBUTTONDOWN : WM_LBUTTONDOWN); }
static bool IsPrimaryUp(WPARAM wp, bool swapped)   { return wp == (swapped ? WM_RBUTTONUP   : WM_LBUTTONUP); }

static LRESULT CALLBACK LowLevelMouse(int code, WPARAM wp, LPARAM lp) {
    static bool swallowedDown = false;   // only touched on the hook thread
    if (code == HC_ACTION && g_hookArmed && wp != WM_MOUSEMOVE) {
        const MSLLHOOKSTRUCT* m = (const MSLLHOOKSTRUCT*)lp;
        if (m->dwExtraInfo != INJECT_TAG) {
            bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;
            if (IsPrimaryDown(wp, swapped)) { swallowedDown = true; return 1; } // button is already held
            if (IsPrimaryUp(wp, swapped) && swallowedDown) {
                swallowedDown = false;
                if (InterlockedExchange(&g_hookArmed, 0) == HOOK_SWALLOW_CLICK) {
                    // We already dropped the item on the tap itself; this is Windows' late
                    // tap click arriving afterwards. Eat it so it doesn't click again.
                    PostThreadMessageW(GetCurrentThreadId(), WM_HOOK_REMOVE, 0, 0);
                    return 1;
                }
                PostMessageW(g_hwnd, WM_HOOK_DROPPED, 0, 0); // this up releases our held button
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

static DWORD WINAPI HookThread(LPVOID ready) {
    MSG msg;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE); // create the message queue
    SetEvent((HANDLE)ready);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    HHOOK hook = nullptr;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_HOOK_INSTALL && !hook)
            hook = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouse, GetModuleHandleW(nullptr), 0);
        else if (msg.message == WM_HOOK_REMOVE && hook && !g_hookArmed) {
            UnhookWindowsHookEx(hook); hook = nullptr;
        }
    }
    if (hook) UnhookWindowsHookEx(hook);
    return 0;
}

static void StartHookThread() {
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE t = CreateThread(nullptr, 64 * 1024, HookThread, ready, STACK_SIZE_PARAM_IS_A_RESERVATION, &g_hookThreadId);
    if (t) { WaitForSingleObject(ready, 2000); CloseHandle(t); }
    CloseHandle(ready);
}

static void InstallHook() {
    KillTimer(g_hwnd, SWALLOW_TIMER);
    InterlockedExchange(&g_hookArmed, HOOK_DROP_ON_UP);
    PostThreadMessageW(g_hookThreadId, WM_HOOK_INSTALL, 0, 0);
}

static void RemoveHook() {
    InterlockedExchange(&g_hookArmed, 0);
    PostThreadMessageW(g_hookThreadId, WM_HOOK_REMOVE, 0, 0);
}

static bool ReadTouchpadSwitch(const wchar_t* name) { // Windows touchpad option, on by default
    DWORD v = 1, sz = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\PrecisionTouchPad",
                 name, RRF_RT_REG_DWORD, nullptr, &v, &sz);
    return v != 0;
}
static bool ReadWindowsTapsEnabled() { return ReadTouchpadSwitch(L"TapsEnabled"); }
static bool ReadWindowsTapAndDrag()  { return ReadTouchpadSwitch(L"TapAndDrag"); }

static Contact g_prev[MAX_CONTACTS];
static int     g_prevN = 0;
static float   g_armDx = 0, g_armDy = 0;
static int     g_armGlitch = 0;
static LONGLONG g_armT0 = 0;
static LONGLONG g_dragT0 = 0;          // when the current drag started
static float    g_dragTravel = 0;      // mm moved with three fingers in this drag
static ULONG    g_prevScan = 0;
static bool     g_prevScanValid = false;
static const int ARM_GLITCH_FRAMES = 8; // ~60 ms at typical touchpad report rates
static LARGE_INTEGER g_lastT;

static void EndDrag() {
    if (g_state != IDLE) LOG("end drag (from state %d)", (int)g_state);
    KillTimer(g_hwnd, RELEASE_TIMER);
    if (g_state == DRAGGING || g_state == RELEASING || g_state == LOCKED || g_state == TAPDRAG) SendButton(false);
    g_state = IDLE;
    RemoveHook();
}

// Hybrid mode: start (or restart) the auto-drop countdown for a held item.
static void StartLockTimeout() {
    if (g_cfg.lockTimeout)
        SetTimer(g_hwnd, RELEASE_TIMER, g_cfg.releaseDelayMs ? g_cfg.releaseDelayMs : 1, nullptr);
}

// The fingers that moved the item were lifted: hold it, count down, or drop it.
static void FingersLifted(int fingers) {
    if (g_cfg.dropOnTap) {
        // Drag lock: keep holding. Tap/click drops; one finger moves the held item
        // precisely (Windows moves the cursor); three fingers continue the drag.
        g_state = LOCKED;
        g_lockSawZero = fingers == 0;
        g_tapT0 = 0;
        InstallHook();
        if (fingers == 0) StartLockTimeout();
    } else if (g_cfg.releaseDelayMs == 0) {
        EndDrag();
    } else {
        g_state = RELEASING;
        SetTimer(g_hwnd, RELEASE_TIMER, g_cfg.releaseDelayMs, nullptr);
    }
}

// ---- One-finger tap-and-drag: tap, touch again at once, move ---------------------------
// Windows moves the cursor for the one finger; we only press and hold the button. Windows has
// already sent the tap as a click, so a second press on the same spot would be a double-click
// (which opens files and maximizes windows). We therefore wait until the cursor has left the
// double-click area and press just outside it, a few pixels from where you tapped.
static const float TAP_MAX_SEC = 0.3f, TAP_MAX_MM = 1.0f; // what counts as the first tap
static const float TAP_GAP_SEC = 0.25f;                   // max time between the tap and the next touch
static bool     g_touching = false;    // a touch is in progress (tracked while IDLE)
static bool     g_afterTap = false;    // this touch came right after a tap: it may become a drag
static LONGLONG g_touchT0 = 0, g_lastTapT = 0;
static float    g_touchMove = 0;
static int      g_touchMaxFingers = 0;
static POINT    g_touchPt, g_lastTapPt;

static void ResetTapTracking() { g_touching = g_afterTap = false; g_lastTapT = 0; }

// Called for every frame while IDLE. Returns true when a one-finger drag has started.
static bool TrackTapDrag(int fingers, float dx, float dy, LONGLONG now) {
    const float qpf = (float)g_qpf.QuadPart;
    if (fingers == 0) {
        if (!g_touching) return false;
        g_touching = g_afterTap = false;
        g_lastTapT = 0;
        POINT p; GetCursorPos(&p);
        // The cursor must not have moved: a short nudge of the cursor is not a tap.
        if (g_touchMaxFingers == 1 && (float)(now - g_touchT0) / qpf < TAP_MAX_SEC && g_touchMove < TAP_MAX_MM &&
            labs(p.x - g_touchPt.x) <= 2 && labs(p.y - g_touchPt.y) <= 2) {
            g_lastTapT = now; g_lastTapPt = p;
        }
        return false;
    }
    if (!g_touching) {
        g_touching = true;
        g_afterTap = g_lastTapT && (float)(now - g_lastTapT) / qpf < TAP_GAP_SEC;
        g_touchT0 = now; g_touchMove = 0; g_touchMaxFingers = 0;
        GetCursorPos(&g_touchPt);
    }
    g_touchMove += sqrtf(dx * dx + dy * dy);
    if (fingers > g_touchMaxFingers) g_touchMaxFingers = fingers;
    if (!g_afterTap) return false;
    if (fingers != 1) { g_afterTap = false; return false; }

    POINT p; GetCursorPos(&p);
    float cx = (float)(p.x - g_lastTapPt.x), cy = (float)(p.y - g_lastTapPt.y);
    float dist = sqrtf(cx * cx + cy * cy);
    int bw = GetSystemMetrics(SM_CXDOUBLECLK), bh = GetSystemMetrics(SM_CYDOUBLECLK);
    int half = (bw > bh ? bw : bh) / 2;
    float r = half * 1.5f + 2.0f;      // outside the double-click area in every direction
    if (dist < r) return false;

    g_afterTap = false;
    bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;
    if (GetAsyncKeyState(swapped ? VK_RBUTTON : VK_LBUTTON) & 0x8000) return false; // physical click-drag
    if (ReadWindowsTapAndDrag()) {     // Windows does this gesture itself: do not fight it
        LOG("one-finger drag skipped: Windows tap-and-drag is on");
        return false;
    }
    POINT press = { g_lastTapPt.x + lroundf(cx * r / dist), g_lastTapPt.y + lroundf(cy * r / dist) };
    LOG("one-finger drag: press at %ld,%ld (tap was at %ld,%ld)", press.x, press.y, g_lastTapPt.x, g_lastTapPt.y);
    g_winTaps = ReadWindowsTapsEnabled();
    MoveCursorTo(press);
    SendButton(true);
    MoveCursorTo(p);
    return true;
}

static void ProcessFrame(const Device* d, const Contact* c, int n) {
    // Collect fingers that are touching.
    Contact cur[MAX_CONTACTS]; int fingers = 0;
    for (int i = 0; i < n; ++i) if (c[i].tip) cur[fingers++] = c[i];

    // Average motion of fingers present in both frames (matched by contact id).
    float dx = 0, dy = 0; int matched = 0;
    for (int i = 0; i < fingers; ++i)
        for (int j = 0; j < g_prevN; ++j)
            if (g_prev[j].id == cur[i].id) { dx += cur[i].x - g_prev[j].x; dy += cur[i].y - g_prev[j].y; ++matched; break; }
    // Only matched fingers count, so adding/lifting a finger never makes the cursor jump.
    if (matched) { dx = dx / matched * d->mmPerUnitX; dy = dy / matched * d->mmPerUnitY; }

    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    float dt = (float)(now.QuadPart - g_lastT.QuadPart) / (float)g_qpf.QuadPart;
    g_lastT = now;
    // Prefer the device scan time (100 us units, 16-bit wrapping): exact sample spacing,
    // unaffected by when Windows delivered the message to us.
    if (d->hasScan && g_prevScanValid) {
        ULONG ds = (d->scan - g_prevScan) & 0xFFFF;
        if (ds > 0 && ds < 1000) dt = ds * 1e-4f;
    }
    g_prevScan = d->scan; g_prevScanValid = d->hasScan;
    if (dt > 0.1f) dt = 0.1f;

    memcpy(g_prev, cur, sizeof(Contact) * fingers);
    g_prevN = fingers;

    // Learn the system's one-finger cursor speed whenever Windows is moving the cursor.
    LearnFrame(g_state == IDLE && fingers == 1 && matched == 1, dx, dy, now.QuadPart);

    if (!g_enabled) { if (g_state != IDLE) EndDrag(); return; }

    static const char* const kState[] = { "IDLE", "ARMED", "DRAG", "RELEASING", "LOCKED", "TAPDRAG" };
    State before = g_state;
    if (g_log != INVALID_HANDLE_VALUE) {
        char ids[160]; int p = 0;
        for (int i = 0; i < n && p < 140; ++i)
            p += snprintf(ids + p, sizeof ids - p, " %lu%s", c[i].id, c[i].tip ? "" : "(up)");
        ids[p] = 0;
        LOG("frame %s contacts=%d fingers=%d matched=%d d=%.2f,%.2fmm dt=%.1fms ids:%s",
            kState[g_state], n, fingers, matched, dx, dy, dt * 1000.0f, ids);
    }
    struct OnExit { State& s; State b; ~OnExit() { if (s != b) LOG("state %s -> %s", kState[b], kState[s]); } } onExit{ g_state, before };

    switch (g_state) {
    case IDLE:
        if (fingers == 3 && g_cfg.threeFinger) {
            g_state = ARMED; g_armDx = g_armDy = 0; g_armGlitch = 0; g_armT0 = now.QuadPart;
            ResetTapTracking();
        } else if (g_cfg.oneFinger && TrackTapDrag(fingers, dx, dy, now.QuadPart)) {
            g_state = TAPDRAG;
            ResetTapTracking();
        }
        break;

    case TAPDRAG:
        if (fingers == 0) {
            FingersLifted(0);
        } else if (fingers == 3 && g_cfg.threeFinger) { // three fingers take over the same drag
            SyncCursor();
            g_dragTravel = 1.0f;         // a real drag already: never treat it as a stray tap
            g_state = DRAGGING;
        }
        break;

    case ARMED:
        // Tolerate brief finger-count glitches (a finger flickering off, a palm edge
        // appearing for a frame) instead of silently cancelling the gesture.
        if (fingers != 3) {
            if (fingers == 0 || ++g_armGlitch > ARM_GLITCH_FRAMES) g_state = IDLE;
            break;
        }
        g_armGlitch = 0;
        if (matched >= 2) {
            g_armDx += dx; g_armDy += dy;
            if (sqrtf(g_armDx * g_armDx + g_armDy * g_armDy) >= g_cfg.startThreshold) {
                CheckSensitivityChanged();
                g_winTaps = ReadWindowsTapsEnabled();
                SyncCursor();
                SendButton(true);
                g_state = DRAGGING;
                // Don't lose the motion used to start the drag; its speed is over the whole arming time.
                float armDur = (float)(now.QuadPart - g_armT0) / (float)g_qpf.QuadPart;
                SendMove(g_armDx, g_armDy, armDur > dt ? armDur : dt);
                g_dragT0 = now.QuadPart; g_dragTravel = sqrtf(g_armDx * g_armDx + g_armDy * g_armDy);
            }
        }
        break;

    case DRAGGING:
        if (fingers == 3) {
            if (matched >= 2) { SendMove(dx, dy, dt); g_dragTravel += sqrtf(dx * dx + dy * dy); }
        } else if (g_dragTravel < 1.0f) {
            // Barely moved at all (a three-finger tap or rest, which the tiny start threshold
            // turns into a press): release right away instead of locking an item in drag lock.
            LOG("tiny accidental drag (%.2f mm): releasing", g_dragTravel);
            EndDrag();
        } else {
            FingersLifted(fingers);
        }
        break;

    case RELEASING:
        if (fingers == 3 && g_cfg.threeFinger) { // three fingers back in time: continue the same drag
            KillTimer(g_hwnd, RELEASE_TIMER);
            SyncCursor();                // cursor may have been moved meanwhile
            g_dragTravel = 1.0f;         // a real drag already (it may have started with one finger)
            g_state = DRAGGING;
        }
        break;

    case LOCKED:
        // Hybrid: the auto-drop countdown runs only while no finger touches the pad.
        if (fingers > 0) KillTimer(g_hwnd, RELEASE_TIMER);
        if (fingers == 3 && g_cfg.threeFinger) { // three fingers again: we move the held item
            RemoveHook();                // keep the movement path hook-free
            SyncCursor();
            g_dragTravel = 1.0f;         // a real drag already (it may have started with one finger)
            g_state = DRAGGING;
            break;
        }
        if (fingers == 0) {
            // Detect the tap ourselves and drop the instant the finger lifts. Windows' own
            // tap click comes a few hundred ms later (it waits to see if it's a tap-and-drag),
            // so waiting for it would make the drop feel slow.
            if (g_tapT0) {
                float dur = (float)(now.QuadPart - g_tapT0) / (float)g_qpf.QuadPart;
                if (g_tapMaxFingers == 1 && dur < 0.3f && g_tapMove < 1.5f) {
                    LOG("tap detected: dropping now (%.0f ms touch)", dur * 1000.0f);
                    SendButton(false);
                    g_state = IDLE;
                    if (g_winTaps) {
                        // Keep the hook a little longer to eat Windows' late tap click.
                        InterlockedExchange(&g_hookArmed, HOOK_SWALLOW_CLICK);
                        SetTimer(g_hwnd, SWALLOW_TIMER, GetDoubleClickTime() + 300, nullptr);
                    } else {
                        RemoveHook();
                    }
                    break;
                }
            }
            g_lockSawZero = true;
            g_tapT0 = 0;
            StartLockTimeout();          // hybrid: drop by itself if nothing touches again
        } else if (g_lockSawZero) {      // ignore fingers still lingering from the drag itself
            if (!g_tapT0) { g_tapT0 = now.QuadPart; g_tapMove = 0; g_tapMaxFingers = 0; }
            g_tapMove += sqrtf(dx * dx + dy * dy);
            if (fingers > g_tapMaxFingers) g_tapMaxFingers = fingers;
        }
        break;
    }
}

// Parse one HID input report; may complete a frame.
static void ProcessReport(Device* d, PCHAR report, ULONG len) {
    ULONG count = 0;
    if (HidP_GetUsageValue(HidP_Input, HID_USAGE_PAGE_DIGITIZER, d->countLink, 0x54, &count, d->pp, report, len) != HIDP_STATUS_SUCCESS)
        return;
    if (g_log != INVALID_HANDLE_VALUE) {
        ULONG scan = 0; // device timestamp, 100 us units
        HidP_GetUsageValue(HidP_Input, HID_USAGE_PAGE_DIGITIZER, d->countLink, 0x56 /*Scan Time*/, &scan, d->pp, report, len);
        LOG("  report len=%lu count=%lu scan=%lu", len, count, scan);
    }
    if (count > 0) { // first report of a new frame
        if (d->received < d->expected) LOG("incomplete frame dropped: got %d of %d contacts", d->received, d->expected);
        d->expected = (int)(count > MAX_CONTACTS ? MAX_CONTACTS : count);
        d->received = 0;
        ULONG scan = 0;
        d->hasScan = HidP_GetUsageValue(HidP_Input, HID_USAGE_PAGE_DIGITIZER, d->countLink, 0x56 /*Scan Time*/,
                                        &scan, d->pp, report, len) == HIDP_STATUS_SUCCESS;
        d->scan = scan;
    } else if (d->received >= d->expected) {
        LOG("stray report with contact count 0");
        return; // stray continuation without a frame in progress
    }

    for (int i = 0; i < d->nLinks && d->received < d->expected; ++i) {
        USHORT link = d->links[i];
        ULONG x, y, id = 0;
        if (HidP_GetUsageValue(HidP_Input, HID_USAGE_PAGE_GENERIC, link, HID_USAGE_GENERIC_X, &x, d->pp, report, len) != HIDP_STATUS_SUCCESS) continue;
        if (HidP_GetUsageValue(HidP_Input, HID_USAGE_PAGE_GENERIC, link, HID_USAGE_GENERIC_Y, &y, d->pp, report, len) != HIDP_STATUS_SUCCESS) continue;
        HidP_GetUsageValue(HidP_Input, HID_USAGE_PAGE_DIGITIZER, link, 0x51 /*Contact ID*/, &id, d->pp, report, len);

        USAGE usages[16]; ULONG nu = 16; bool tip = false;
        if (HidP_GetUsages(HidP_Input, HID_USAGE_PAGE_DIGITIZER, link, usages, &nu, d->pp, report, len) == HIDP_STATUS_SUCCESS)
            for (ULONG k = 0; k < nu; ++k) if (usages[k] == 0x42 /*Tip Switch*/) { tip = true; break; }

        Contact& c = d->frame[d->received++];
        c.id = id; c.x = (float)x; c.y = (float)y; c.tip = tip;
    }

    if (d->received >= d->expected)
        ProcessFrame(d, d->frame, d->received);
}

static BYTE* g_riBuf = nullptr;
static UINT  g_riCap = 0;

static void OnRawInput(HRAWINPUT hri) {
    LARGE_INTEGER t0;
    if (g_log != INVALID_HANDLE_VALUE) {
        QueryPerformanceCounter(&t0);
        LOG("WM_INPUT queued %ld ms ago", (LONG)(GetTickCount() - (DWORD)GetMessageTime()));
    }
    struct Timer { LARGE_INTEGER t0; ~Timer() {
        if (g_log == INVALID_HANDLE_VALUE) return;
        LARGE_INTEGER t1; QueryPerformanceCounter(&t1);
        LOG("  handled in %.3f ms", (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / g_qpf.QuadPart);
    } } timer{ t0 };
    UINT size = 0;
    GetRawInputData(hri, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER));
    if (size > g_riCap) {
        if (g_riBuf) HeapFree(GetProcessHeap(), 0, g_riBuf);
        g_riCap = size < 1024 ? 1024 : size * 2;
        g_riBuf = (BYTE*)HeapAlloc(GetProcessHeap(), 0, g_riCap);
        if (!g_riBuf) { g_riCap = 0; return; }
    }
    if (GetRawInputData(hri, RID_INPUT, g_riBuf, &size, sizeof(RAWINPUTHEADER)) == (UINT)-1) return;
    RAWINPUT* ri = (RAWINPUT*)g_riBuf;
    if (ri->header.dwType != RIM_TYPEHID) return;

    Device* d = GetDevice(ri->header.hDevice);
    if (!d || !d->valid) return;

    DWORD sz = ri->data.hid.dwSizeHid;
    BYTE* p = ri->data.hid.bRawData;
    for (DWORD i = 0; i < ri->data.hid.dwCount; ++i, p += sz)
        ProcessReport(d, (PCHAR)p, sz);
}

// ---------------------------------------------------------------------------
// Tray icon / autostart
// ---------------------------------------------------------------------------
enum { WM_TRAY = WM_APP + 1, ID_ENABLE = 100, ID_AUTOSTART, ID_SETTINGS, ID_RELOAD, ID_RELEARN, ID_LOG, ID_EXIT,
       ID_THREE, ID_ONE };

static void ToggleLog() {
    if (g_log != INVALID_HANDLE_VALUE) {
        LOG("log stopped");
        CloseHandle(g_log); g_log = INVALID_HANDLE_VALUE;
        ShellExecuteW(nullptr, L"open", L"notepad.exe", g_logPath, nullptr, SW_SHOWNORMAL);
        return;
    }
    g_log = CreateFileW(g_logPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_log == INVALID_HANDLE_VALUE) return;
    QueryPerformanceCounter(&g_logT0);
    LOG("log started. settings: speed_scale=%.2f start_threshold_mm=%.2f release_delay_ms=%u",
        g_cfg.speedScale, g_cfg.startThreshold, g_cfg.releaseDelayMs);
    for (int i = 0; i < g_numDevices; ++i)
        LOG("known device %p: valid=%d fingerSlots=%d mm/unit=%.4f,%.4f", g_devices[i].handle,
            g_devices[i].valid, g_devices[i].nLinks, g_devices[i].mmPerUnitX, g_devices[i].mmPerUnitY);
}
static NOTIFYICONDATAW g_nid;
static UINT g_wmTaskbarCreated;
static const wchar_t* RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* APP_NAME = L"ThreeFingerDrag";

static bool IsAutostart() {
    HKEY k; bool on = false;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        on = RegQueryValueExW(k, APP_NAME, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
        RegCloseKey(k);
    }
    return on;
}

static void SetAutostart(bool on) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    if (on) {
        wchar_t cmd[MAX_PATH + 2];
        swprintf_s(cmd, L"\"%s\"", g_exePath);
        RegSetValueExW(k, APP_NAME, 0, REG_SZ, (BYTE*)cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, APP_NAME);
    }
    RegCloseKey(k);
}

static void UpdateTrayTip() {
    swprintf_s(g_nid.szTip, L"Three-finger drag: %s", g_enabled ? L"on" : L"off");
    g_nid.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void AddTray() {
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    UpdateTrayTip();
}

static void ShowMenu(HWND hwnd) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | (g_enabled ? MF_CHECKED : 0), ID_ENABLE, L"Enabled");
    AppendMenuW(m, MF_STRING | (IsAutostart() ? MF_CHECKED : 0), ID_AUTOSTART, L"Start with Windows");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g_cfg.threeFinger ? MF_CHECKED : 0), ID_THREE, L"Drag with 3 fingers");
    AppendMenuW(m, MF_STRING | (g_cfg.oneFinger ? MF_CHECKED : 0), ID_ONE,
                ReadWindowsTapAndDrag() ? L"Drag with 1 finger (first turn off tap-and-drag in Windows)"
                                        : L"Drag with 1 finger (tap, then touch and move)");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_SETTINGS, L"Edit settings...");
    AppendMenuW(m, MF_STRING, ID_RELOAD, L"Reload settings");
    AppendMenuW(m, MF_STRING, ID_RELEARN, L"Re-learn touchpad speed");
    AppendMenuW(m, MF_STRING | (g_log != INVALID_HANDLE_VALUE ? MF_CHECKED : 0), ID_LOG, L"Diagnostic log");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Exit");
    POINT pt; GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INPUT:
        OnRawInput((HRAWINPUT)lp);
        return DefWindowProcW(hwnd, msg, wp, lp); // required for RIM_INPUT cleanup
    case WM_TIMER:
        if (wp == RELEASE_TIMER) {
            KillTimer(hwnd, RELEASE_TIMER);
            if (g_state == RELEASING || g_state == LOCKED) { LOG("no touch for %u ms: dropping", g_cfg.releaseDelayMs); EndDrag(); }
        }
        else if (wp == SAVE_TIMER) SaveCurve();
        else if (wp == SWALLOW_TIMER) {  // Windows' tap click never came (or was eaten): stop hooking
            KillTimer(hwnd, SWALLOW_TIMER);
            if (g_hookArmed == HOOK_SWALLOW_CLICK) RemoveHook();
        }
        return 0;
    case WM_HOOK_DROPPED:
        // A tap/click's button-up already released the held button: just finish, no extra up.
        if (g_state == LOCKED || g_state == DRAGGING || g_state == RELEASING) {
            LOG("tap/click dropped the item");
            KillTimer(hwnd, RELEASE_TIMER);
            g_state = IDLE;
        }
        RemoveHook();
        return 0;
    case WM_TRAY:
        if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU) ShowMenu(hwnd);
        else if (LOWORD(lp) == WM_LBUTTONDBLCLK) { g_enabled = !g_enabled; if (!g_enabled) EndDrag(); UpdateTrayTip(); }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_ENABLE:    g_enabled = !g_enabled; if (!g_enabled) EndDrag(); UpdateTrayTip(); break;
        case ID_AUTOSTART: SetAutostart(!IsAutostart()); break;
        case ID_SETTINGS:  LoadSettings(); ShellExecuteW(nullptr, L"open", L"notepad.exe", g_iniPath, nullptr, SW_SHOWNORMAL); break;
        case ID_RELOAD:    LoadSettings(); break;
        case ID_RELEARN:   ResetCurve(ReadTouchpadSensitivity()); SaveCurve(); break;
        case ID_THREE:     EndDrag(); SaveSwitch(L"three_finger_drag", g_cfg.threeFinger = !g_cfg.threeFinger); break;
        case ID_ONE:       EndDrag(); ResetTapTracking(); SaveSwitch(L"one_finger_drag", g_cfg.oneFinger = !g_cfg.oneFinger); break;
        case ID_LOG:       ToggleLog(); break;
        case ID_EXIT:      DestroyWindow(hwnd); break;
        }
        return 0;
    case WM_SETTINGCHANGE:
        CheckSensitivityChanged();
        break;
    case WM_ENDSESSION:
        if (wp) { EndDrag(); SaveCurve(); }
        return 0;
    case WM_DESTROY:
        EndDrag();
        SaveCurve();
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    default:
        if (msg == g_wmTaskbarCreated) { AddTray(); return 0; } // explorer restarted
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void DisablePowerThrottling() {
    // Keep Windows 11 from putting us into EcoQoS / timer coalescing in the background.
    typedef BOOL (WINAPI *SetProcInfo_t)(HANDLE, PROCESS_INFORMATION_CLASS, LPVOID, DWORD);
    SetProcInfo_t fn = (SetProcInfo_t)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation");
    if (!fn) return;
    PROCESS_POWER_THROTTLING_STATE s = {};
    s.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    s.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | 0x4 /*IGNORE_TIMER_RESOLUTION*/;
    s.StateMask = 0; // 0 = never throttle
    fn(GetCurrentProcess(), ProcessPowerThrottling, &s, sizeof s);
}

static void MakeDpiAware() {
    // Physical pixel coordinates everywhere, so cursor maths is exact on scaled displays.
    typedef BOOL (WINAPI *SetCtx_t)(HANDLE);
    SetCtx_t fn = (SetCtx_t)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext");
    if (fn) fn((HANDLE)-4 /*DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2*/);
    else SetProcessDPIAware();
}

static void PathWithExt(wchar_t* out, const wchar_t* ext) {
    wcscpy_s(out, MAX_PATH, g_exePath);
    wchar_t* dot = wcsrchr(out, L'.');
    if (dot) wcscpy_s(dot, MAX_PATH - (dot - out), ext);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR cmdLine, int) {
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\ThreeFingerDrag.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;

    MakeDpiAware();
    GetModuleFileNameW(nullptr, g_exePath, MAX_PATH);
    PathWithExt(g_iniPath, L".ini");
    PathWithExt(g_curvePath, L".curve");
    PathWithExt(g_logPath, L".log");
    LoadSettings();
    QueryPerformanceFrequency(&g_qpf);
    QueryPerformanceCounter(&g_lastT);
    LoadCurve();

    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    DisablePowerThrottling();

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"ThreeFingerDragWnd";
    RegisterClassW(&wc);
    // A real (hidden) top-level window: needed to receive TaskbarCreated broadcasts.
    g_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, APP_NAME, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);
    if (!g_hwnd) return 1;

    RAWINPUTDEVICE rid = {};
    rid.usUsagePage = HID_USAGE_PAGE_DIGITIZER;
    rid.usUsage = 0x05; // Touch Pad
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = g_hwnd;
    StartHookThread();
    if (cmdLine && wcsstr(cmdLine, L"--log")) ToggleLog(); // start with the diagnostic log on
    if (!RegisterRawInputDevices(&rid, 1, sizeof rid)) {
        MessageBoxW(nullptr, L"Could not register for touchpad input.", APP_NAME, MB_ICONERROR);
        return 1;
    }

    g_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(1));
    if (!g_nid.hIcon) g_nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    AddTray();

    SetTimer(g_hwnd, SAVE_TIMER, 120000, nullptr); // persist the learned curve every 2 min if changed

    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1); // trim startup pages

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);

    if (mutex) CloseHandle(mutex);
    return 0;
}
