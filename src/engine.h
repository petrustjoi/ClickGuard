#pragma once
#include <windows.h>

// Low-level mouse filter that removes switch "chatter" (unwanted double clicks)
// while keeping drag & drop intact.
namespace Engine {

enum : DWORD { BTN_LEFT = 1, BTN_RIGHT = 2, BTN_MIDDLE = 4 };

struct Config {
    bool  enabled    = true;
    int   thresholdMs = 80;
    DWORD buttons    = BTN_LEFT;
    // Drag-safe: physical releases are held for `thresholdMs`. If the switch
    // bounces (press arrives inside the window) both the release and the bounce
    // are swallowed, so a drag in progress never drops. Otherwise the release
    // is replayed. When off, only the bounce press (+ its release) is blocked.
    bool  dragSafe   = true;
};

bool Start();                 // install hook on a dedicated high-priority thread
void Stop();                  // flush pending releases and unhook
void Apply(const Config& c);  // thread-safe, takes effect immediately
void Rehook();                // re-register hook (after resume / periodically)
void NotifyWake();            // flag recent wake/unlock so next move checks hook immediately
void CheckHealth();           // detect silent unhooking / desktop return and self-heal
LONG BlockedCount();
void ResetCount();

}  // namespace Engine
