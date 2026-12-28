// Dynamic resolution for the NGX smokes: frames before <from> render at the small size (the one the feature is made
// with), then the size goes up and down between it and the kit's, the first step already past the small one.
#pragma once
#include <chrono>
#include <cstdint>
#include <cstdio>

// The longest call that records a frame, from the first step up on: the hitch when the feature is made again.
struct Longest
{
    double ms = 0;
    int frame = 0;

    template <class F> auto time(int f, bool counts, F&& call)
    {
        const auto t = std::chrono::steady_clock::now();
        const auto r = call();
        const double d = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
        if (counts && d > ms)
            ms = d, frame = f;
        return r;
    }
    void print() const { printf("longest evaluate %.1f ms, frame %d\n", ms, frame); }
};

struct DrsSizes
{
    uint32_t w = 0, h = 0;
    int from = 0;

    bool starts(int f) const { return w && f == from; }
    void at(int f, uint32_t fullW, uint32_t fullH, uint32_t& rw, uint32_t& rh) const
    {
        static const int steps[] = { 1, 3, 2, 4, 0, 4, 1, 4 };
        const int s = !w ? 4 : f < from ? 0 : steps[(f - from) % 8];
        const uint32_t sw = w ? w : fullW, sh = w ? h : fullH;
        rw = sw + (fullW - sw) * s / 4;
        rh = sh + (fullH - sh) * s / 4;
    }
};
