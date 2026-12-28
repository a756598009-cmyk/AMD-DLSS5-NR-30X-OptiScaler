#include "pch.h"
#include "HwMonitor.h"

#include <Util.h>
#include <misc/SkipSpoof.h>

#include <dxgi1_6.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>

#include <atomic>
#include <chrono>
#include <format>
#include <fstream>
#include <mutex>
#include <thread>

#include "../../third_party/adl/adl_sdk.h"

#pragma comment(lib, "pdh.lib")

// The worker thread and the VRAM and RAM readings follow src/sysmon.cpp of NRLive (GPL-3.0,
// github.com/Caliel666/NRLive); the CPU counters are the ones Task Manager shows. GPU sensors come from ADL in the driver's atiadlxx.dll (headers: AMD display-library,
// MIT): the PMLog sensors Adrenalin's own overlay shows. Nothing here needs a kernel driver or reads another process.

namespace
{
struct Reading
{
    // Below zero: not available
    float gpuLoad = -1, gpuClock = -1, memClock = -1, edge = -1, hotspot = -1, memTemp = -1, watts = -1;
    float fanRpm = -1, fanPercent = -1, vramUsed = -1, vramTotal = -1;
    float cpuLoad = -1, cpuClock = -1;
    float ramUsed = -1, ramTotal = -1, processRam = -1;
    bool gpu = false;
};

std::mutex readingMutex;
Reading reading;
bool running = false;
std::atomic<int64_t> lastAskMs { 0 };

int64_t NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void* __stdcall AdlAlloc(int size) { return malloc(size); }

struct Adl
{
    HMODULE dll = nullptr;
    ADL_CONTEXT_HANDLE context = nullptr;
    int index = -1;
    int (*destroy)(ADL_CONTEXT_HANDLE) = nullptr;
    int (*pmLog)(ADL_CONTEXT_HANDLE, int, ADLPMLogDataOutput*) = nullptr;

    // The ADL adapter on the given PCI bus; the first one with sensors when the bus is unknown.
    bool Open(int bus)
    {
        dll = LoadLibraryExW(L"atiadlxx.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (dll == nullptr)
            return false;

        auto create = (int (*)(ADL_MAIN_MALLOC_CALLBACK, int, ADL_CONTEXT_HANDLE*)) GetProcAddress(
            dll, "ADL2_Main_Control_Create");
        auto count = (int (*)(ADL_CONTEXT_HANDLE, int*)) GetProcAddress(dll, "ADL2_Adapter_NumberOfAdapters_Get");
        auto info = (int (*)(ADL_CONTEXT_HANDLE, LPAdapterInfo, int)) GetProcAddress(dll, "ADL2_Adapter_AdapterInfo_Get");
        destroy = (int (*)(ADL_CONTEXT_HANDLE)) GetProcAddress(dll, "ADL2_Main_Control_Destroy");
        pmLog = (int (*)(ADL_CONTEXT_HANDLE, int, ADLPMLogDataOutput*)) GetProcAddress(dll, "ADL2_New_QueryPMLogData_Get");
        if (!create || !count || !info || !destroy || !pmLog || create(AdlAlloc, 1, &context) != ADL_OK)
            return false;

        int n = 0;
        if (count(context, &n) != ADL_OK || n <= 0)
            return false;

        std::vector<AdapterInfo> adapters(n);
        if (info(context, adapters.data(), n * sizeof(AdapterInfo)) != ADL_OK)
            return false;

        ADLPMLogDataOutput out {};
        for (const auto& a : adapters)
        {
            if (bus >= 0 && a.iBusNumber != bus)
                continue;

            out.size = sizeof(out);
            if (pmLog(context, a.iAdapterIndex, &out) == ADL_OK)
            {
                index = a.iAdapterIndex;
                return true;
            }
        }

        return false;
    }

    void Close()
    {
        if (context && destroy)
            destroy(context);
        if (dll)
            FreeLibrary(dll);
    }

    bool Read(Reading& r)
    {
        ADLPMLogDataOutput out {};
        out.size = sizeof(out);
        if (pmLog(context, index, &out) != ADL_OK)
            return false;

        auto get = [&](int sensor, float& value)
        {
            if (out.sensors[sensor].supported)
                value = (float) out.sensors[sensor].value;
        };

        get(PMLOG_INFO_ACTIVITY_GFX, r.gpuLoad);
        get(PMLOG_CLK_GFXCLK, r.gpuClock);
        get(PMLOG_CLK_MEMCLK, r.memClock);
        get(PMLOG_TEMPERATURE_EDGE, r.edge);
        get(PMLOG_TEMPERATURE_HOTSPOT, r.hotspot);
        get(PMLOG_TEMPERATURE_MEM, r.memTemp);
        get(PMLOG_ASIC_POWER, r.watts);
        get(PMLOG_BOARD_POWER, r.watts); // RX 9000 reports board power only
        get(PMLOG_FAN_RPM, r.fanRpm);
        get(PMLOG_FAN_PERCENTAGE, r.fanPercent);
        r.gpu = true;
        return true;
    }
};

// PCI bus of the adapter, through the same D3DKMT thunk Task Manager uses.
int BusOf(LUID luid)
{
    struct Open { LUID luid; UINT adapter; } open { luid, 0 };
    struct Close { UINT adapter; };
    struct Address { UINT bus, device, function; } address {};
    struct Query { UINT adapter; UINT type; void* data; UINT size; };
    constexpr UINT KMTQAITYPE_ADAPTERADDRESS = 6;

    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (gdi == nullptr)
        return -1;

    auto openFn = (LONG(APIENTRY*)(Open*)) GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid");
    auto closeFn = (LONG(APIENTRY*)(const Close*)) GetProcAddress(gdi, "D3DKMTCloseAdapter");
    auto queryFn = (LONG(APIENTRY*)(const Query*)) GetProcAddress(gdi, "D3DKMTQueryAdapterInfo");
    if (!openFn || !closeFn || !queryFn || openFn(&open) != 0)
        return -1;

    Query query { open.adapter, KMTQAITYPE_ADAPTERADDRESS, &address, sizeof(address) };
    const bool ok = queryFn(&query) == 0;
    Close close { open.adapter };
    closeFn(&close);
    return ok ? (int) address.bus : -1;
}

constexpr double GB = 1024.0 * 1024.0 * 1024.0;

// Under Wine the host's files are on Z: (root), and amdgpu shows the sensors ADL has on Windows as files.
struct HostFiles
{
    std::string card, hwmon; // empty: no AMD card

    static double Number(const std::string& path)
    {
        double value = -1;
        std::ifstream(path) >> value;
        return value;
    }

    // The AMD card with the most memory, as an integrated GPU may come first
    explicit HostFiles(const std::string& root)
    {
        double most = 0;
        for (int i = 0; i < 16; i++)
        {
            const auto device = std::format("{}/sys/class/drm/card{}/device/", root, i);
            std::string vendor;
            std::ifstream(device + "vendor") >> vendor;
            const double vram = vendor == "0x1002" ? Number(device + "mem_info_vram_total") : -1;
            if (vram > most)
                most = vram, card = device;
        }
        for (int i = 0; i < 64 && !card.empty() && hwmon.empty(); i++)
        {
            const auto path = std::format("{}hwmon/hwmon{}/", card, i);
            if (std::ifstream(path + "name").good())
                hwmon = path;
        }
    }

    void Read(Reading& r) const
    {
        if (card.empty())
            return;

        auto get = [](const std::string& path, double unit, float& value)
        {
            if (const double v = Number(path); v >= 0)
                value = (float) (v / unit);
        };

        get(card + "gpu_busy_percent", 1, r.gpuLoad);
        get(card + "mem_info_vram_used", GB, r.vramUsed);
        get(card + "mem_info_vram_total", GB, r.vramTotal);
        if (!hwmon.empty())
        {
            get(hwmon + "freq1_input", 1e6, r.gpuClock);
            get(hwmon + "freq2_input", 1e6, r.memClock);
            get(hwmon + "temp1_input", 1e3, r.edge);
            get(hwmon + "temp2_input", 1e3, r.hotspot);
            get(hwmon + "temp3_input", 1e3, r.memTemp);
            get(hwmon + "power1_input", 1e6, r.watts);
            get(hwmon + "power1_average", 1e6, r.watts);
            get(hwmon + "fan1_input", 1, r.fanRpm);
            get(hwmon + "pwm1", 2.55, r.fanPercent);
        }
        r.gpu = r.gpuLoad >= 0 || r.vramUsed >= 0;
    }
};

// Average clock of the cores, from /proc/cpuinfo
float HostCpuClock(const std::string& root)
{
    std::ifstream file(root + "/proc/cpuinfo");
    double sum = 0;
    int cores = 0;
    for (std::string line; std::getline(file, line);)
    {
        if (line.starts_with("cpu MHz"))
            sum += atof(line.c_str() + line.find(':') + 1), cores++;
    }
    return cores ? (float) (sum / cores) : -1;
}

// Load since the last call, where the PDH counters don't exist (Wine)
float CpuLoad()
{
    static uint64_t lastIdle = 0, lastTotal = 0;
    FILETIME idle {}, kernel {}, user {};
    if (!GetSystemTimes(&idle, &kernel, &user))
        return -1;

    auto ticks = [](const FILETIME& t) { return uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime; };
    const uint64_t nowIdle = ticks(idle), nowTotal = ticks(kernel) + ticks(user); // the kernel time has the idle time
    const uint64_t total = nowTotal - lastTotal, free = nowIdle - lastIdle;
    const bool first = lastTotal == 0;
    lastIdle = nowIdle, lastTotal = nowTotal;
    return first || total == 0 || free > total ? -1 : (float) (100.0 * (total - free) / total);
}

void Run()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"OptiScaler hardware monitor");

    // The adapter games pick by default, past OptiScaler's own vendor and VRAM spoof.
    LUID luid {};
    float vramTotal = -1;
    {
        const auto skip = SkipSpoof::AddEntry(SkipSpoofType::Thread);
        IDXGIFactory6* factory = nullptr;
        IDXGIAdapter1* adapter = nullptr;
        DXGI_ADAPTER_DESC1 desc {};
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                          IID_PPV_ARGS(&adapter))) &&
            SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
        {
            luid = desc.AdapterLuid;
            vramTotal = (float) (desc.DedicatedVideoMemory / GB);
        }
        if (adapter)
            adapter->Release();
        if (factory)
            factory->Release();
        SkipSpoof::RemoveEntry(skip);
    }

    Adl adl;
    // Wine's atiadlxx.dll is a stub for games, without the sensors
    const bool adlOk = vramTotal > 0 && !Util::IsWine() && adl.Open(BusOf(luid));
    const bool wine = Util::IsWine();
    const HostFiles host(wine ? "Z:" : "");
    LOG_INFO("Hardware monitor: GPU sensors {}", adlOk                 ? "from ADL"
                                                 : !host.card.empty() ? "from " + host.card
                                                 : wine ? "not available (no AMD card under Z:/sys/class/drm)"
                                                        : "not available (no AMD driver or ADL)");

    // English names: counter names are translated on non-English Windows.
    PDH_HQUERY pdh = nullptr;
    PDH_HCOUNTER vram = nullptr, cpuUtility = nullptr, cpuPerformance = nullptr, cpuFrequency = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &pdh) == ERROR_SUCCESS)
    {
        PdhAddEnglishCounterW(pdh, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &vram);
        PdhAddEnglishCounterW(pdh, L"\\Processor Information(_Total)\\% Processor Utility", 0, &cpuUtility);
        PdhAddEnglishCounterW(pdh, L"\\Processor Information(_Total)\\% Processor Performance", 0, &cpuPerformance);
        PdhAddEnglishCounterW(pdh, L"\\Processor Information(_Total)\\Processor Frequency", 0, &cpuFrequency);
        PdhCollectQueryData(pdh);
    }

    wchar_t luidTag[64];
    swprintf_s(luidTag, L"luid_0x%08X_0x%08X", (unsigned) luid.HighPart, (unsigned) luid.LowPart);

    std::vector<BYTE> buffer;

    while (NowMs() - lastAskMs < 2000)
    {
        Sleep(500);

        Reading r;
        if (adlOk && adl.Read(r))
            r.vramTotal = vramTotal;
        if (wine)
        {
            host.Read(r);
            r.cpuLoad = CpuLoad();
            r.cpuClock = HostCpuClock("Z:");
        }

        if (!wine && pdh && PdhCollectQueryData(pdh) == ERROR_SUCCESS)
        {
            DWORD size = 0, count = 0;
            if (r.gpu && vram &&
                PdhGetFormattedCounterArrayW(vram, PDH_FMT_DOUBLE, &size, &count, nullptr) == PDH_MORE_DATA)
            {
                buffer.resize(size);
                auto items = (PDH_FMT_COUNTERVALUE_ITEM_W*) buffer.data();
                if (PdhGetFormattedCounterArrayW(vram, PDH_FMT_DOUBLE, &size, &count, items) == ERROR_SUCCESS)
                {
                    double bytes = 0;
                    for (DWORD i = 0; i < count; i++)
                    {
                        if (items[i].szName && wcsstr(items[i].szName, luidTag) &&
                            items[i].FmtValue.CStatus == ERROR_SUCCESS)
                            bytes += items[i].FmtValue.doubleValue;
                    }
                    r.vramUsed = (float) (bytes / GB);
                }
            }

            // Task Manager's "Utilization", which counts the time at a higher clock as more work
            PDH_FMT_COUNTERVALUE utility {};
            if (cpuUtility && PdhGetFormattedCounterValue(cpuUtility, PDH_FMT_DOUBLE, nullptr, &utility) == ERROR_SUCCESS)
                r.cpuLoad = (float) utility.doubleValue;

            // Task Manager's "Speed": the base frequency scaled by the performance counter
            PDH_FMT_COUNTERVALUE performance {}, frequency {};
            if (cpuPerformance && cpuFrequency &&
                PdhGetFormattedCounterValue(cpuPerformance, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, nullptr,
                                            &performance) == ERROR_SUCCESS &&
                PdhGetFormattedCounterValue(cpuFrequency, PDH_FMT_DOUBLE, nullptr, &frequency) == ERROR_SUCCESS)
                r.cpuClock = (float) (performance.doubleValue * frequency.doubleValue / 100.0);
        }

        MEMORYSTATUSEX memory { sizeof(memory) };
        if (GlobalMemoryStatusEx(&memory))
        {
            r.ramTotal = (float) (memory.ullTotalPhys / GB);
            r.ramUsed = (float) ((memory.ullTotalPhys - memory.ullAvailPhys) / GB);
        }

        // Task Manager's "Memory" column is the private working set
        PROCESS_MEMORY_COUNTERS_EX2 process {};
        if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*) &process, sizeof(process)) &&
            process.PrivateWorkingSetSize > 0) // Wine leaves it at zero
            r.processRam = (float) (process.PrivateWorkingSetSize / GB);
        else if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*) &process,
                                      sizeof(PROCESS_MEMORY_COUNTERS)))
            r.processRam = (float) (process.WorkingSetSize / GB);

        std::lock_guard lock(readingMutex);
        reading = r;
    }

    if (pdh)
        PdhCloseQuery(pdh);
    adl.Close();

    std::lock_guard lock(readingMutex);
    reading = {};
    running = false;
}

std::string Degrees(float c) { return std::format("{:.0f} \xC2\xB0" "C", c); }
} // namespace

std::vector<std::string> HwMonitor::Lines(bool gpu, bool cpu, bool ram)
{
    std::vector<std::string> lines;
    if (!gpu && !cpu && !ram)
        return lines;

    lastAskMs = NowMs();
    Reading r;
    {
        std::lock_guard lock(readingMutex);
        if (!running)
        {
            running = true;
            std::thread(Run).detach();
        }
        r = reading;
    }

    // Parts a sensor doesn't report are left out
    auto add = [](std::string& line, float value, std::string text)
    {
        if (value < 0)
            return;
        if (!line.empty() && !line.ends_with(": "))
            line += ", ";
        line += text;
    };

    auto push = [&](std::string& line)
    {
        if (!line.ends_with(": "))
            lines.push_back(std::move(line));
    };

    if (gpu && r.gpu)
    {
        std::string line = "GPU: ";
        add(line, r.gpuLoad, std::format("{:3.0f}%", r.gpuLoad));
        add(line, r.gpuClock, std::format("{:4.0f} MHz", r.gpuClock));
        add(line, r.edge, Degrees(r.edge));
        add(line, r.hotspot, "Hotspot " + Degrees(r.hotspot));
        add(line, r.watts, std::format("{:3.0f} W", r.watts));
        add(line, r.fanRpm, std::format("Fan {:.0f} RPM", r.fanRpm));
        add(line, r.fanPercent, std::format("{:.0f}%", r.fanPercent));
        push(line);

        line = "VRAM: ";
        add(line, r.vramUsed, std::format("{:.1f} / {:.1f} GB", r.vramUsed, r.vramTotal));
        add(line, r.memClock, std::format("{:4.0f} MHz", r.memClock));
        add(line, r.memTemp, Degrees(r.memTemp));
        push(line);
    }

    if (cpu && r.cpuLoad >= 0)
    {
        std::string line = "CPU: ";
        add(line, r.cpuLoad, std::format("{:3.0f}%", r.cpuLoad));
        add(line, r.cpuClock, std::format("{:4.0f} MHz", r.cpuClock));
        push(line);
    }

    if (ram && r.ramUsed >= 0)
    {
        std::string line = "RAM: ";
        add(line, r.ramUsed, std::format("{:.1f} / {:.1f} GB", r.ramUsed, r.ramTotal));
        add(line, r.processRam, std::format("Game {:.2f} GB", r.processRam));
        push(line);
    }

    return lines;
}
