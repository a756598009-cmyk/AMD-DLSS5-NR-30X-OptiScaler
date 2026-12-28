#pragma once

// With the menu open, notices when the cursor moves over the game window but nothing reaches our WndProc, queue or
// raw input hooks: another WndProc keeps the messages although ours is still in the chain (Assetto Corsa with CSP
// 0.3.0). Once that holds for SilenceMs it stays set until the menu closes, so a key press does not flip the
// low-level mouse hook off again. No Windows or OptiScaler dependency, so tests can include it alone.

namespace NativeMouseSilence
{
constexpr unsigned long SilenceMs = 1000;

struct Tracker
{
    unsigned long SinceTick = 0;
    bool Started = false;
    bool Silent = false;
};

// One call per frame. Returns true on the frame it becomes silent.
inline bool Step(Tracker& t, bool menuVisible, bool nativeInput, bool polledMouseInWindow, unsigned long now)
{
    if (!menuVisible)
    {
        t = {};
        return false;
    }

    if (t.Silent)
        return false;

    if (nativeInput)
    {
        t.Started = false;
        return false;
    }

    if (!polledMouseInWindow)
        return false;

    if (!t.Started)
    {
        t.Started = true;
        t.SinceTick = now;
        return false;
    }

    if (now - t.SinceTick < SilenceMs)
        return false;

    t.Silent = true;
    return true;
}

// Whether the menu's low-level mouse hook runs in the game's own process, with the menu open. Our WndProc gone is
// enough; with it still in place, the silence above or a game known to lose its clicks before any message (Assetto
// Corsa) turns it on, and only on the window's thread, whose message loop serves the hook.
inline bool InProcessHookWanted(bool wndProcOurs, bool silent, bool clicksOnlyInHook, bool onWindowThread)
{
    return !wndProcOurs || ((silent || clicksOnlyInHook) && onWindowThread);
}
} // namespace NativeMouseSilence
