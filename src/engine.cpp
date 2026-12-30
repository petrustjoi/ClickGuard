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
//   timer expires  -> replay the held UP with SendInput.
// Instant algorithm: a DOWN that arrives < T ms after the last UP is swallowed
// together with its matching UP (zero added latency, but a bounce during a
// drag can still drop the item).
#include "engine.h"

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

volatile LONG g_enabled = 1, g_threshold = 80, g_buttons = BTN_LEFT, g_dragSafe = 1;
volatile LONG g_blocked = 0;

HANDLE g_thread = nullptr;
DWORD  g_threadId = 0;
HHOOK  g_hook = nullptr;
HANDLE g_timer = nullptr;

struct Btn {
    bool  pending = false;   // a physical UP is being held back
    DWORD upTime = 0;        // timestamp of the held UP
    DWORD lastUp = 0;        // instant mode: last physical UP
    bool  haveLastUp = false;
    bool  swallowUp = false; // instant mode: eat the UP of a blocked bounce
};
Btn g_b[3];

const DWORD kUp[3]   = {MOUSEEVENTF_LEFTUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP};
const DWORD kDown[3] = {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN};

void Fill(INPUT& in, DWORD flags) {
    ZeroMemory(&in, sizeof(in));
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = flags;
    in.mi.dwExtraInfo = kTag;
}

void ArmTimer() {
    if (!g_timer) return;
    const DWORD now = GetTickCount();
    const LONG thr = g_threshold;
    LONG best = -1;
    for (auto& b : g_b) {
        if (!b.pending) continue;
        LONG remain = (LONG)(b.upTime + (DWORD)thr - now);
        if (remain < 0) remain = 0;
        if (best < 0 || remain < best) best = remain;
    }
    if (best < 0) { CancelWaitableTimer(g_timer); return; }
    LARGE_INTEGER due;
    due.QuadPart = -((LONGLONG)best * 10000LL) - 1;  // relative, 100 ns units
    SetWaitableTimer(g_timer, &due, 0, nullptr, nullptr, FALSE);
}

// Replay held releases whose window has elapsed (or all of them).
void Flush(bool all) {
    INPUT ins[3];
    UINT n = 0;
    const DWORD now = GetTickCount();
    const LONG thr = g_threshold;
    for (int i = 0; i < 3; ++i) {
        Btn& b = g_b[i];
        if (!b.pending) continue;
        if (all || (LONG)(now - b.upTime) >= thr) {
            Fill(ins[n++], kUp[i]);
            b.pending = false;
        }
    }
    if (n) SendInput(n, ins, sizeof(INPUT));
    ArmTimer();
}

LRESULT CALLBACK HookProc(int code, WPARAM wp, LPARAM lp) {
    if (code != HC_ACTION) return CallNextHookEx(g_hook, code, wp, lp);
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
        default: return CallNextHookEx(g_hook, code, wp, lp);  // moves, wheel...
    }

    if (!g_enabled || !(g_buttons & (1u << idx)))
        return CallNextHookEx(g_hook, code, wp, lp);

    const DWORD thr = (DWORD)g_threshold;
    const DWORD t = m->time;
    Btn& b = g_b[idx];

    if (g_dragSafe) {
        if (down) {
            if (b.pending) {
                b.pending = false;
                if ((DWORD)(t - b.upTime) < thr) {
                    // Bounce: drop both the held release and this press.
                    InterlockedIncrement(&g_blocked);
                    ArmTimer();
                    return 1;
                }
                // Timer was late: deliver release then press, in order.
                INPUT in[2];
                Fill(in[0], kUp[idx]);
                Fill(in[1], kDown[idx]);
                SendInput(2, in, sizeof(INPUT));
                ArmTimer();
                return 1;
            }
            // Keep event order if another button still has a held release.
            INPUT ins[4];
            UINT n = 0;
            for (int i = 0; i < 3; ++i)
                if (g_b[i].pending) { Fill(ins[n++], kUp[i]); g_b[i].pending = false; }
            if (n) {
                Fill(ins[n++], kDown[idx]);
                SendInput(n, ins, sizeof(INPUT));
                ArmTimer();
                return 1;
            }
            return CallNextHookEx(g_hook, code, wp, lp);
        }
        // UP: hold it back.
        if (b.pending) return CallNextHookEx(g_hook, code, wp, lp);
        b.pending = true;
        b.upTime = t;
        ArmTimer();
        return 1;
    }

    // Instant mode.
    if (down) {
        if (b.haveLastUp && (DWORD)(t - b.lastUp) < thr) {
            b.swallowUp = true;
            InterlockedIncrement(&g_blocked);
            return 1;
        }
        return CallNextHookEx(g_hook, code, wp, lp);
    }
    b.lastUp = t;
    b.haveLastUp = true;
    if (b.swallowUp) { b.swallowUp = false; return 1; }
    return CallNextHookEx(g_hook, code, wp, lp);
}

DWORD WINAPI HookThread(LPVOID ready) {
    MSG msg;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);  // create message queue
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    g_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                     TIMER_ALL_ACCESS);
    if (!g_timer) g_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

    g_hook = SetWindowsHookExW(WH_MOUSE_LL, HookProc, GetModuleHandleW(nullptr), 0);
    SetEvent((HANDLE)ready);

    for (;;) {
        DWORD r = MsgWaitForMultipleObjectsEx(1, &g_timer, INFINITE, QS_ALLINPUT,
                                              MWMO_INPUTAVAILABLE);
        if (r == WAIT_OBJECT_0) Flush(false);
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) goto done;
            if (msg.message == WM_ENGINE_FLUSH) {
                Flush(true);
                for (auto& b : g_b) { b.swallowUp = false; b.haveLastUp = false; }
                continue;
            }
            if (msg.message == WM_ENGINE_REHOOK) {
                if (g_hook) UnhookWindowsHookEx(g_hook);
                g_hook = SetWindowsHookExW(WH_MOUSE_LL, HookProc, GetModuleHandleW(nullptr), 0);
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

LONG BlockedCount() { return g_blocked; }
void ResetCount() { InterlockedExchange(&g_blocked, 0); }

}  // namespace Engine
