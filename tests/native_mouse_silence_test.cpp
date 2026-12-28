// When the menu's low-level mouse hook turns on beside a WndProc that is still ours
// (OptiScaler/menu/input/native_mouse_silence.h): only after a second of cursor movement over the window with no
// native input, never in a game whose messages keep arriving, and reset when the menu closes.
//   cl /nologo /std:c++20 /EHsc /W4 tests\native_mouse_silence_test.cpp && native_mouse_silence_test.exe
#include "../OptiScaler/menu/input/native_mouse_silence.h"

#include <cstdio>

static int failures = 0;

static void Expect(bool ok, const char* what)
{
    std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
    failures += !ok;
}

using namespace NativeMouseSilence;

// Frames every 16 ms from `start`; returns the tick of the frame that went silent, or 0.
static unsigned long Run(Tracker& t, unsigned long start, int frames, bool menu, bool native, bool moving)
{
    for (int i = 0; i < frames; ++i)
    {
        const unsigned long now = start + 16ul * i;
        if (Step(t, menu, native, moving, now))
            return now;
    }
    return 0;
}

int main()
{
    {
        Tracker t;
        Expect(Run(t, 5000, 600, true, true, true) == 0, "messages arrive with every move: never silent");
    }
    {
        Tracker t;
        const unsigned long at = Run(t, 5000, 600, true, false, true);
        Expect(at != 0 && at - 5000 >= SilenceMs && at - 5000 < SilenceMs + 32, "no messages while moving: silent after a second");
        Expect(t.Silent, "stays silent");
        Expect(Run(t, 20000, 10, true, true, true) == 0 && t.Silent, "a later key message does not flip it back");
        Run(t, 30000, 1, false, false, false);
        Expect(!t.Silent && !t.Started, "menu closed: reset");
    }
    {
        Tracker t;
        Expect(Run(t, 5000, 600, true, false, false) == 0, "menu open, mouse still: never silent");
    }
    {
        // Moving with no message for most of a second, then one arrives: start over.
        Tracker t;
        Run(t, 5000, 50, true, false, true);
        Step(t, true, true, true, 5800);
        Expect(!Step(t, true, false, true, 5816) && !Step(t, true, false, true, 6100), "a message restarts the count");
        Expect(Step(t, true, false, true, 5816 + SilenceMs), "silent a full second after the restart");
    }
    {
        Tracker t;
        Expect(Run(t, 5000, 600, false, false, true) == 0, "menu closed: never silent");
    }
    {
        // GetTickCount wraps after 49.7 days.
        Tracker t;
        const unsigned long start = 0xFFFFFFFFul - 500;
        Expect(Run(t, start, 600, true, false, true) != 0, "tick wrap");
    }

    // InProcessHookWanted(wndProcOurs, silent, clicksOnlyInHook, onWindowThread)
    Expect(!InProcessHookWanted(true, false, false, true), "our WndProc, messages arrive, other games: no hook");
    Expect(InProcessHookWanted(true, false, true, true), "Assetto: hook while moves still arrive");
    Expect(!InProcessHookWanted(true, false, true, false), "Assetto: never from another thread");
    Expect(InProcessHookWanted(true, true, false, true), "silent: hook");
    Expect(InProcessHookWanted(false, false, false, false), "WndProc lost: hook as before");

    std::printf(failures ? "SOME FAILED\n" : "ALL PASSED\n");
    return failures ? 1 : 0;
}
