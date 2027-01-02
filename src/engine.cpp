// ClickGuard filter engine.
//
// Runs a WH_MOUSE_LL hook on its own time-critical thread so UI work can never
// delay input (Windows silently drops slow low-level hooks).
//
// Drag-safe algorithm (per button):
//   physical UP    -> swallow it, mark "pending", arm timer for T ms
//   physical DOWN  -> if pending and < T ms since that UP: it's a bounce.
//                     swallow DOWN and forget the pending UP  => the button is
//                     seen as continuously held, so drags keep going.
//   timer expires  -> replay the held UP with SendInput and record lastUp = upTime.
// Alt + Click bypass (for games like Dota 2 that trigger pings on Alt+LMB UP):
//   when Alt is held at button DOWN or UP, releases pass natively with 0 ms delay
//   and zero SendInput, while post-release bounces < T ms are still swallowed.
// Instant algorithm: a DOWN that arrives < T ms after the last UP is swallowed
// together with its matching UP (zero added latency, but a bounce during a
// drag can still drop the item).
#include "engine.h"

#include <climits>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#ifndef LLMHF_LOWER_IL_INJECTED
#define LLMHF_LOWER_IL_INJECTED 0x00000002
#endif

namespace Engine {
namespace {

const ULONG_PTR kTag = 0x474B4C43;  // "CLKG" marks our own injected events
enum { WM_ENGINE_FLUSH = WM_APP + 1, WM_ENGINE_REHOOK };

struct PowerThrottlingState {
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
};
constexpr ULONG kPowerThrottlingVersion = 1;
constexpr ULONG kPowerThrottlingExecSpeed = 0x1;
constexpr ULONG kPowerThrottlingIgnoreTimerRes = 0x4;
constexpr int   kThreadPowerThrottling = 3;

volatile LONG g_enabled = 1, g_threshold = 80, g_buttons = BTN_LEFT, g_dragSafe = 1;
volatile LONG g_blocked = 0;
volatile LONG g_hookSeq = 0;
volatile LONG g_wakePending = 0;

HANDLE g_thread = nullptr;
DWORD  g_threadId = 0;
HHOOK  g_hook = nullptr;
HANDLE g_timer = nullptr;

struct Btn {
    bool      pending = false;        // physical UP held back (drag-safe)
    ULONGLONG upTime = 0;             // GetTickCount64() of held physical UP
    ULONGLONG lastUp = 0;             // GetTickCount64() of last completed physical UP
    bool      haveLastUp = false;
    bool      swallowUp = false;      // eat matching UP of a blocked bounce DOWN
    bool      instantRelease = false; // true when press began with Alt held (or !dragSafe)
};
Btn g_b[3];

const DWORD kUp[3]   = {MOUSEEVENTF_LEFTUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP};
const DWORD kDown[3] = {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN};

void DisableThreadPowerThrottling() {
    typedef BOOL(WINAPI * SetThreadInfoFn)(HANDLE, int, LPVOID, DWORD);
    auto fn = reinterpret_cast<SetThreadInfoFn>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadInformation"));
    if (!fn) return;
    PowerThrottlingState st = {
        kPowerThrottlingVersion,
        kPowerThrottlingExecSpeed | kPowerThrottlingIgnoreTimerRes,
        0
    };
    fn(GetCurrentThread(), kThreadPowerThrottling, &st, sizeof(st));
}

bool IsAltDown() {
    return ((GetAsyncKeyState(VK_MENU) |
             GetAsyncKeyState(VK_LMENU) |
             GetAsyncKeyState(VK_RMENU)) & 0x8000) != 0;
}

void Fill(INPUT& in, DWORD flags) {
    ZeroMemory(&in, sizeof(in));
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = flags;
    in.mi.dwExtraInfo = kTag;
}

void ArmTimer() {
    if (!g_timer) return;
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG thr = (ULONGLONG)g_threshold;
    bool have = false;
    ULONGLONG best = 0;
    for (auto& b : g_b) {
        if (!b.pending) continue;
        const ULONGLONG elapsed = now - b.upTime;
        const ULONGLONG remain = (elapsed >= thr) ? 0 : (thr - elapsed);
        if (!have || remain < best) { best = remain; have = true; }
    }
    if (!have) { CancelWaitableTimer(g_timer); return; }
    LARGE_INTEGER due;
    due.QuadPart = -((LONGLONG)best * 10000LL) - 1;  // relative, 100 ns units
    SetWaitableTimer(g_timer, &due, 0, nullptr, nullptr, FALSE);
}

// Replay held releases whose window has elapsed (or all of them).
void Flush(bool all) {
    INPUT ins[3];
    UINT n = 0;
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG thr = (ULONGLONG)g_threshold;
    for (int i = 0; i < 3; ++i) {
        Btn& b = g_b[i];
        if (!b.pending) continue;
        if (all || (now - b.upTime) >= thr) {
            Fill(ins[n++], kUp[i]);
            b.pending = false;
            b.lastUp = b.upTime;
            b.haveLastUp = true;
        }
    }
    if (n) SendInput(n, ins, sizeof(INPUT));
    ArmTimer();
}

LRESULT CALLBACK HookProc(int code, WPARAM wp, LPARAM lp);

// Never unhook the active hook unless the replacement succeeded.
bool InstallOrReplaceHook() {
    HHOOK nh = SetWindowsHookExW(WH_MOUSE_LL, HookProc, GetModuleHandleW(nullptr), 0);
    if (!nh) return g_hook != nullptr;
    if (g_hook) UnhookWindowsHookEx(g_hook);
    g_hook = nh;
    return true;
}

LRESULT CALLBACK HookProc(int code, WPARAM wp, LPARAM lp) {
    if (code != HC_ACTION) return CallNextHookEx(g_hook, code, wp, lp);
    // Physical mouse heartbeat + zero-overhead fast path for moves (no lp deref).
    g_hookSeq = g_hookSeq + 1;
    if (wp == WM_MOUSEMOVE) return CallNextHookEx(nullptr, code, wp, lp);

    const MSLLHOOKSTRUCT* m = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);

    // Never touch synthetic input (ours or other tools').
    if (m->flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED))
        return CallNextHookEx(g_hook, code, wp, lp);

    int idx = -1;
    bool down = false;
    switch (wp) {
        case WM_LBUTTONDOWN: idx = 0; down = true; break;
        case WM_LBUTTONUP:   idx = 0; break;
        case WM_RBUTTONDOWN: idx = 1; down = true; break;
        case WM_RBUTTONUP:   idx = 1; break;
        case WM_MBUTTONDOWN: idx = 2; down = true; break;
        case WM_MBUTTONUP:   idx = 2; break;
        default: return CallNextHookEx(g_hook, code, wp, lp);  // wheel...
    }

    if (!g_enabled || !(g_buttons & (1u << idx)))
        return CallNextHookEx(g_hook, code, wp, lp);

    const ULONGLONG thr = (ULONGLONG)g_threshold;
    const ULONGLONG now = GetTickCount64();
    Btn& b = g_b[idx];

    if (down) {
        if (b.pending) {
            b.pending = false;
            b.lastUp = b.upTime;
            b.haveLastUp = true;
            if ((now - b.upTime) < thr) {
                // Bounce during held drag-safe release: drop both UP and DOWN.
                InterlockedIncrement(&g_blocked);
                ArmTimer();
                return 1;
            }
            // Timer was late: flush pending UP(s) before DOWN.
            const bool altNow = IsAltDown();
            INPUT ins[4];
            UINT n = 0;
            Fill(ins[n++], kUp[idx]);
            for (int i = 0; i < 3; ++i) {
                if (i != idx && g_b[i].pending) {
                    Fill(ins[n++], kUp[i]);
                    g_b[i].pending = false;
                    g_b[i].lastUp = g_b[i].upTime;
                    g_b[i].haveLastUp = true;
                }
            }
            b.swallowUp = false;
            b.instantRelease = !g_dragSafe || altNow;
            if (!altNow) {
                Fill(ins[n++], kDown[idx]);
                SendInput(n, ins, sizeof(INPUT));
                ArmTimer();
                return 1;
            }
            SendInput(n, ins, sizeof(INPUT));
            ArmTimer();
            return CallNextHookEx(g_hook, code, wp, lp);
        }

        if (b.haveLastUp && (now - b.lastUp) < thr) {
            // Post-release bounce (Instant mode, Alt+Click, or after Flush).
            b.swallowUp = true;
            InterlockedIncrement(&g_blocked);
            return 1;
        }

        // Preserve cross-button event order if another button still holds a release.
        INPUT ins[3];
        UINT n = 0;
        for (int i = 0; i < 3; ++i) {
            if (i != idx && g_b[i].pending) {
                Fill(ins[n++], kUp[i]);
                g_b[i].pending = false;
                g_b[i].lastUp = g_b[i].upTime;
                g_b[i].haveLastUp = true;
            }
        }
        if (n) {
            SendInput(n, ins, sizeof(INPUT));
            ArmTimer();
        }
        b.swallowUp = false;
        b.instantRelease = !g_dragSafe || IsAltDown();
        return CallNextHookEx(g_hook, code, wp, lp);
    }

    // Physical UP.
    if (b.swallowUp) {
        b.swallowUp = false;
        b.lastUp = now;
        b.haveLastUp = true;
        return 1;
    }

    if (!g_dragSafe || b.instantRelease || IsAltDown()) {
        b.instantRelease = false;
        if (b.pending) {
            b.pending = false;
            ArmTimer();
        }
        b.lastUp = now;
        b.haveLastUp = true;
        return CallNextHookEx(g_hook, code, wp, lp);
    }

    // Drag-safe mode: hold release briefly so mid-drag bounces stay pressed.
    if (b.pending) return CallNextHookEx(g_hook, code, wp, lp);
    b.pending = true;
    b.upTime = now;
    ArmTimer();
    return 1;
}

DWORD WINAPI HookThread(LPVOID ready) {
    MSG msg;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);  // create message queue
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    DisableThreadPowerThrottling();

    g_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                     TIMER_ALL_ACCESS);
    if (!g_timer) g_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

    InstallOrReplaceHook();
    SetEvent((HANDLE)ready);

    for (;;) {
        const DWORD waitMs = g_hook ? 30000 : 500;
        DWORD r = MsgWaitForMultipleObjectsEx(1, &g_timer, waitMs, QS_ALLINPUT,
                                              MWMO_INPUTAVAILABLE);
        if (r == WAIT_OBJECT_0) {
            Flush(false);
        } else if (r == WAIT_TIMEOUT) {
            // Keep hook thread pages warm across long idle periods; retry if unhooked.
            volatile bool touch = g_b[0].pending;
            (void)touch;
            if (!g_hook) InstallOrReplaceHook();
        }
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) goto done;
            if (msg.message == WM_ENGINE_FLUSH) {
                Flush(true);
                for (auto& b : g_b) {
                    b.swallowUp = false;
                    b.haveLastUp = false;
                    b.instantRelease = false;
                }
                continue;
            }
            if (msg.message == WM_ENGINE_REHOOK) {
                InstallOrReplaceHook();
                continue;
            }
            DispatchMessageW(&msg);
        }
    }
done:
    Flush(true);  // never leave a button logically stuck down
    if (g_hook) UnhookWindowsHookEx(g_hook);
    g_hook = nullptr;
    if (g_timer) CloseHandle(g_timer);
    g_timer = nullptr;
    return 0;
}

}  // namespace

bool Start() {
    if (g_thread) return true;
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 0, HookThread, ready, 0, &g_threadId);
    if (!g_thread) { CloseHandle(ready); return false; }
    WaitForSingleObject(ready, 3000);
    CloseHandle(ready);
    return g_hook != nullptr;
}

void Stop() {
    if (!g_thread) return;
    PostThreadMessageW(g_threadId, WM_QUIT, 0, 0);
    WaitForSingleObject(g_thread, 3000);
    CloseHandle(g_thread);
    g_thread = nullptr;
    g_threadId = 0;
}

void Apply(const Config& c) {
    int t = c.thresholdMs;
    if (t < 5) t = 5;
    if (t > 1000) t = 1000;
    InterlockedExchange(&g_threshold, t);
    InterlockedExchange(&g_buttons, (LONG)c.buttons);
    InterlockedExchange(&g_dragSafe, c.dragSafe ? 1 : 0);
    InterlockedExchange(&g_enabled, c.enabled ? 1 : 0);
    if (g_thread) PostThreadMessageW(g_threadId, WM_ENGINE_FLUSH, 0, 0);
}

void Rehook() {
    if (g_thread) PostThreadMessageW(g_threadId, WM_ENGINE_REHOOK, 0, 0);
}

void NotifyWake() {
    InterlockedExchange(&g_wakePending, 1);
}

namespace {

bool TokenIntegrityRid(HANDLE tok, DWORD& outRid) {
    BYTE buf[256];
    DWORD sz = 0;
    if (!GetTokenInformation(tok, TokenIntegrityLevel, buf, sizeof(buf), &sz)) return false;
    auto* tml = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf);
    if (!tml->Label.Sid) return false;
    PUCHAR cnt = GetSidSubAuthorityCount(tml->Label.Sid);
    if (!cnt || *cnt == 0) return false;
    PDWORD rid = GetSidSubAuthority(tml->Label.Sid, (DWORD)(*cnt - 1));
    if (!rid) return false;
    outRid = *rid;
    return true;
}

DWORD OurIntegrityRid() {
    static DWORD cached = 0;
    static bool initialized = false;
    if (initialized) return cached;
    initialized = true;
    cached = SECURITY_MANDATORY_MEDIUM_RID;
    HANDLE tok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        DWORD rid = 0;
        if (TokenIntegrityRid(tok, rid)) cached = rid;
        CloseHandle(tok);
    }
    return cached;
}

bool IsHigherIntegrityPid(DWORD pid) {
    if (!pid) return false;
    static DWORD lastPid = 0;
    static bool lastHigher = false;
    if (pid == lastPid) return lastHigher;

    bool higher = false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) {
        higher = (GetLastError() == ERROR_ACCESS_DENIED);
    } else {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(h, TOKEN_QUERY, &tok)) {
            higher = (GetLastError() == ERROR_ACCESS_DENIED);
        } else {
            DWORD rid = 0;
            if (TokenIntegrityRid(tok, rid)) higher = (rid > OurIntegrityRid());
            CloseHandle(tok);
        }
        CloseHandle(h);
    }
    lastPid = pid;
    lastHigher = higher;
    return higher;
}

bool IsUiPiSuppressed(POINT pt) {
    HWND fg = GetForegroundWindow();
    if (fg) {
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        if (IsHigherIntegrityPid(pid)) return true;
    }
    HWND under = WindowFromPoint(pt);
    if (under) {
        DWORD pid = 0;
        GetWindowThreadProcessId(under, &pid);
        if (IsHigherIntegrityPid(pid)) return true;
    }
    return false;
}

}  // namespace

void CheckHealth() {
    if (!g_thread) return;
    static POINT lastPt = {LONG_MIN, LONG_MIN};
    static LONG lastSeq = 0;
    static bool wasInaccessible = false;
    static int missedMoves = 0;
    static ULONGLONG lastRehookMs = 0;

    POINT pt = {};
    if (!GetCursorPos(&pt)) {
        wasInaccessible = true;
        missedMoves = 0;
        return;
    }
    const LONG seq = g_hookSeq;
    const bool moved = (lastPt.x != LONG_MIN && (pt.x != lastPt.x || pt.y != lastPt.y));
    bool needRehook = false;
    ULONGLONG cooldownMs = 3000ULL;

    if (wasInaccessible) {
        wasInaccessible = false;
        missedMoves = 0;
        InterlockedExchange(&g_wakePending, 0);
        needRehook = true;
    } else if (moved) {
        if (seq == lastSeq) {
            if (IsUiPiSuppressed(pt)) {
                missedMoves = 0;
            } else {
                ++missedMoves;
                const bool wake = (InterlockedExchange(&g_wakePending, 0) != 0);
                if (wake) {
                    needRehook = true;
                    cooldownMs = 3000ULL;
                } else if (missedMoves >= 6) {
                    needRehook = true;
                    cooldownMs = 15000ULL;
                }
            }
        } else {
            missedMoves = 0;
            InterlockedExchange(&g_wakePending, 0);
        }
    } else if (seq != lastSeq) {
        missedMoves = 0;
        InterlockedExchange(&g_wakePending, 0);
    }

    lastPt = pt;
    lastSeq = seq;
    if (needRehook) {
        const ULONGLONG now = GetTickCount64();
        if (lastRehookMs == 0 || (now - lastRehookMs) >= cooldownMs) {
            lastRehookMs = now;
            missedMoves = 0;
            Rehook();
        }
    }
}

LONG BlockedCount() { return g_blocked; }
void ResetCount() { InterlockedExchange(&g_blocked, 0); }

}  // namespace Engine
