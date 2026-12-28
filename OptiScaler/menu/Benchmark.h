#pragma once

#include <algorithm>
#include <cstdint>
#include <format>
#include <functional>
#include <numeric>
#include <string>
#include <vector>

// One run of the menu's benchmark: the frame intervals and the modules' GPU times it collected, its numbers and its
// text for Discord. It measures nothing itself, the menu hands it the readings it has anyway.
namespace Benchmark
{
constexpr double SettleMs = 3000.0; // the menu closes and its cost leaves the readings
constexpr double RunMs = 10000.0;
constexpr double StalledMs = 3000.0; // a longer frame than this is a loading screen, not play
constexpr double ShownMs = 20000.0;  // how long the result stays on the screen with the menu closed

struct Frames
{
    std::vector<float> ms;

    void Add(double v)
    {
        if (v > 0.0)
            ms.push_back(static_cast<float>(v));
    }

    double Mean() const { return ms.empty() ? 0.0 : std::accumulate(ms.begin(), ms.end(), 0.0) / ms.size(); }
    double Fps() const { return ms.empty() ? 0.0 : 1000.0 / Mean(); }

    // Average frame rate of the slowest 1% of the frames
    double Low1() const
    {
        if (ms.empty())
            return 0.0;

        auto sorted = ms;
        const size_t n = (sorted.size() + 99) / 100;
        std::partial_sort(sorted.begin(), sorted.begin() + n, sorted.end(), std::greater<>());
        return 1000.0 * n / std::accumulate(sorted.begin(), sorted.begin() + n, 0.0);
    }
};

struct GpuTime
{
    double sum = 0.0;
    uint32_t count = 0;
    float first = 0.0f;
    bool moves = false;

    void Add(float ms)
    {
        if (ms <= 0.0f)
            return;

        if (count++ == 0)
            first = ms;

        moves |= ms != first;
        sum += ms;
    }

    // The last reading of a module nobody times any more stays where it was, a live one never repeats for a whole run
    bool Measured() const { return moves; }
    double Mean() const { return count ? sum / count : 0.0; }
};

struct Module
{
    const char* label = ""; // also a key of the menu's translations
    std::string name;       // runtime, preset, network, passes
    GpuTime time;
    bool on = false;
};

enum class Phase
{
    Idle,
    Running,
    Done,
    Stalled, // the game stopped presenting, nothing to show
};

struct Run
{
    Phase phase = Phase::Idle;
    double start = 0.0, last = 0.0, nextSlow = 0.0;

    std::string version, game, api, gpu, driver;
    std::vector<std::string> sensors;
    uint32_t renderMin[2] {}, renderMax[2] {}, output[2] {};

    Frames shown, real;     // real: the game's own, with frame generation
    float childFps = 0.0f;  // frames shown per second when another window shows them, 0 otherwise
    uint32_t frames = 0, generatingFrames = 0;
    Module upscaler, neural, frameGen;
    GpuTime fgPerGenerated; // OpenFG's; frameGen.time is its part of each real frame
    uint32_t fgGenerated = 0;
    bool changed = false; // a setting, the resolution or the menu, in the middle of the run

    bool Settling(double now) const { return now - start < SettleMs; }
    double SecondsLeft(double now) const { return std::max(0.0, (start + SettleMs + RunMs - now) / 1000.0); }
    double ShownFps() const { return childFps > 0.0f ? childFps : shown.Fps(); }
    // "1024x576 - 1280x720 -> 2560x1440", with dynamic resolution
    std::string Resolution() const
    {
        std::string out;
        if (renderMin[0] != renderMax[0])
            out = std::format("{}x{} - ", renderMin[0], renderMin[1]);
        if (renderMax[0] != 0)
            out += std::format("{}x{} -> ", renderMax[0], renderMax[1]);
        return out + std::format("{}x{}", output[0], output[1]);
    }
    // Empty when frame generation runs and nobody tells its frames from the game's
    const Frames& Real() const { return frameGen.on ? real : shown; }
};

// What the modules cost a real frame
inline double ModuleMs(const Run& run, const Module& module)
{
    return module.time.Mean() + (&module == &run.frameGen ? run.fgPerGenerated.Mean() * run.fgGenerated : 0.0);
}

// In English and without a path or a name of the player's, as a Discord code block
inline std::string Text(const Run& run)
{
    std::string out = "```\n";
    auto line = [&](const std::string& text) { out += text + "\n"; };

    line(std::format("OpenNR {} benchmark", run.version));
    line(std::format("{} ({})", run.game, run.api));
    line(run.driver.empty() ? run.gpu : std::format("{}, driver {}", run.gpu, run.driver));
    line(run.Resolution());
    line("");

    const auto& real = run.Real();
    if (run.frameGen.on && real.ms.empty())
    {
        line(std::format("{:<12}{:>9}{:>9}", "", "shown", "real"));
        line(std::format("{:<12}{:>9.1f}{:>9}", "FPS", run.ShownFps(), "?"));
        line(std::format("{:<12}{:>9.1f}{:>9}", "1% low", run.shown.Low1(), "?"));
        line(std::format("{:<12}{:>9.2f}{:>9}", "Frame ms", 1000.0 / run.ShownFps(), "?"));
        line("Real frames not measured");
    }
    else if (run.frameGen.on)
    {
        line(std::format("{:<12}{:>9}{:>9}", "", "shown", "real"));
        line(std::format("{:<12}{:>9.1f}{:>9.1f}", "FPS", run.ShownFps(), real.Fps()));
        line(run.childFps > 0.0f ? std::format("{:<12}{:>9}{:>9.1f}", "1% low", "-", real.Low1())
                                 : std::format("{:<12}{:>9.1f}{:>9.1f}", "1% low", run.shown.Low1(), real.Low1()));
        line(std::format("{:<12}{:>9.2f}{:>9.2f}", "Frame ms", 1000.0 / run.ShownFps(), real.Mean()));
    }
    else
    {
        line(std::format("{:<12}{:>9.1f}", "FPS", real.Fps()));
        line(std::format("{:<12}{:>9.1f}", "1% low", real.Low1()));
        line(std::format("{:<12}{:>9.2f}", "Frame ms", real.Mean()));
    }

    line("");
    line("GPU ms per real frame");
    for (const Module* module : { &run.upscaler, &run.neural, &run.frameGen })
    {
        if (!module->on)
            line(std::format("{:<12}{:>9}", module->label, "off"));
        else if (!module->time.Measured())
            line(std::format("{:<12}{:>9}  {}", module->label, "?", module->name + " (not measured)"));
        else
            line(std::format("{:<12}{:>9.2f}  {}", module->label, ModuleMs(run, *module), module->name));
    }

    if (!run.sensors.empty())
        line("");
    for (const auto& sensor : run.sensors)
        line(sensor);

    if (run.changed)
        line("\nSomething changed during the run (settings, resolution or menu)");

    return out + "```\n";
}
} // namespace Benchmark
