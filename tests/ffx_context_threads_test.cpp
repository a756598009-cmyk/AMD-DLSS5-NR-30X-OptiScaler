// The FFX proxy's context map and the driver's shader intrinsics used from two threads, CPU only: fake FFX modules and
// a fake driver factory behind the real FfxApi_Proxy.h and Amdxc64_Hooks.cpp. Linked with OptiScaler's own objects
// (all but Amdxc64_Hooks.obj, which this file includes). Exit code 0 when nothing went wrong.
//   ffx_context_threads_test [map|intrinsics] [seconds]
#include "pch.h"
#include <hooks/Amdxc64_Hooks.cpp>
// FfxApi_Proxy.h's own includes, before the defines below
#include "SysUtils.h"
#include "Util.h"
#include "Config.h"
#include "Logger.h"

#include <proxies/Ntdll_Proxy.h>
#include <proxies/KernelBase_Proxy.h>

#include <inputs/FfxApi_Dx12.h>
#include <inputs/FfxApi_Vk.h>

#include <fsr4/FSR4DriverProviderDx12.h>
#include <fsr4/FSR4DriverProviderVk.h>
#include <fsr4/FSR4Models.h>
#include <fsr4/FSR4Presets.h>
#include <misc/CustomProviders.h>

#include "ffx_api.h"
#include <proxies/FfxModule.h>
#include <detours/detours.h>
#include <ffx_framegeneration.h>
#include <ffx_upscale.h>
#include <fsr-rr/ffx_denoiser.h>

#include <magic_enum.hpp>

// A mess to be able to import both
#define FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_WAITCALLBACK FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_WAITCALLBACK_DX12
#define FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING_DX12

#include <dx12/ffx_api_dx12.h>

#undef FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_WAITCALLBACK
#undef FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING

#define FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_WAITCALLBACK FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_WAITCALLBACK_VK
#define FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING_VK

#include <vk/ffx_api_vk.h>
#include <imgui/ImGuiNotify.hpp>

#undef FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_WAITCALLBACK
#undef FFX_API_CONFIGURE_FG_SWAPCHAIN_KEY_FRAMEPACINGTUNING

// Its modules are private, and OptiScaler's objects have the class too: a name of its own keeps the linker from mixing
#define private public
#define FfxApiProxy FfxApiProxyUnderTest
#include <proxies/FfxApi_Proxy.h>
#undef private

#include <atomic>
#include <cstdio>
#include <future>

namespace
{
std::atomic<uint64_t> wrong = 0, calls = 0, nextContext = 0x1000;
std::atomic<bool> stop = false;
enum Which { Upscaling, Fg, Main };

// Contexts are even for upscaling, odd for frame generation: a module given another's context is a wrong route
template <Which W> ffxReturnCode_t Create(ffxContext* context, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*)
{
    *context = (ffxContext) (nextContext.fetch_add(2) + (W == Fg ? 1 : 0));
    return FFX_API_RETURN_OK;
}

template <Which W> ffxReturnCode_t Seen(ffxContext* context)
{
    ++calls;
    if (W == Main || (((size_t) *context & 1) != 0) != (W == Fg))
        ++wrong;
    return FFX_API_RETURN_OK;
}

template <Which W, class P = FfxApiProxy> ffxReturnCode_t Destroy(ffxContext* context, const ffxAllocationCallbacks*)
{
    // the proxy must not hold its lock here: another thread asks it about a context meanwhile
    if constexpr (requires { P::contextToTypeMutex; })
        if (static std::atomic<int> n = 0; n++ % 512 == 0)
            if (auto other = std::async(std::launch::async,
                                        []
                                        {
                                            for (int i = 0; i < 1000; ++i, Sleep(1))
                                                if (P::contextToTypeMutex.try_lock())
                                                    return P::contextToTypeMutex.unlock(), true;
                                            return false;
                                        });
                !other.get())
                printf("FAIL the map stays locked during DestroyContext\n"), ++wrong;
    return Seen<W>(context);
}

template <Which W> FfxModule Module()
{
    FfxModule m;
    m.dll = (HMODULE) 1;
    m.CreateContext = Create<W>;
    m.DestroyContext = Destroy<W>;
    m.Configure = [](ffxContext* c, const ffxConfigureDescHeader*) { return Seen<W>(c); };
    m.Query = [](ffxContext* c, ffxQueryDescHeader*) { return Seen<W>(c); };
    return m;
}

void Map(int seconds)
{
    FfxApiProxy::upscaling_dx12 = Module<Upscaling>();
    FfxApiProxy::fg_dx12 = Module<Fg>();
    FfxApiProxy::main_dx12 = Module<Main>();

    ffxCreateContextDescHeader fgDesc { FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION };
    ffxContext fg = nullptr;
    FfxApiProxy::D3D12_CreateContext(&fg, &fgDesc, nullptr);

    std::thread destroyer(
        []
        {
            ffxCreateContextDescHeader desc { FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE };
            while (!stop)
            {
                ffxContext made[40];
                for (auto& c : made)
                    FfxApiProxy::D3D12_CreateContext(&c, &desc, nullptr);
                for (auto& c : made)
                    FfxApiProxy::D3D12_DestroyContext(&c, nullptr);
            }
        });

    const auto end = GetTickCount64() + seconds * 1000ull;
    while (GetTickCount64() < end)
    {
        ffxConfigureDescHeader configure { FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1 };
        ffxQueryDescHeader query { FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION };
        FfxApiProxy::D3D12_Configure(&fg, &configure);
        FfxApiProxy::D3D12_QuerySdk(&fg, &query);
    }

    stop = true;
    destroyer.join();
}

// Stays allocated after its last Release, so a call into a released one is counted instead of crashing
struct FakeIntrinsics : IAmdExtD3DShaderIntrinsics
{
    std::atomic<ULONG> refs = 0;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOTIMPL; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs; }
    HRESULT GetInfo(void*) override { return S_OK; }
    HRESULT Enable() override { return S_OK; }
    HRESULT CheckSupport(AmdExtD3DShaderIntrinsicsSupport) override
    {
        ++calls;
        for (int i = 0; i < 50; ++i)
            if (refs == 0)
                return ++wrong, E_FAIL;
        return S_OK;
    }
};

FakeIntrinsics objects[64];

struct FakeFactory : IAmdExtD3DFactory
{
    size_t made = 0;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOTIMPL; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT CreateInterface(IUnknown*, REFIID, void** out) override
    {
        auto& o = objects[made++ % std::size(objects)];
        while (o.refs != 0)
            YieldProcessor();
        o.refs = 1;
        *out = static_cast<IAmdExtD3DShaderIntrinsics*>(&o);
        return S_OK;
    }
};

void Intrinsics(int seconds)
{
    static FakeFactory driver;
    static AmdExtD3DFactory factory;
    factory.real = &driver;
    IAmdExtD3DShaderIntrinsics* ours = nullptr;
    factory.CreateInterface(nullptr, __uuidof(IAmdExtD3DShaderIntrinsics), (void**) &ours);

    std::thread asker(
        []
        {
            void* again = nullptr;
            while (!stop)
                factory.CreateInterface(nullptr, __uuidof(IAmdExtD3DShaderIntrinsics), &again);
        });

    const auto end = GetTickCount64() + seconds * 1000ull;
    while (GetTickCount64() < end)
        ours->CheckSupport(AmdExtD3DShaderIntrinsicsSupport_Readlane);

    stop = true;
    asker.join();

    // one reference left, ours: the others were given back
    ULONG alive = 0;
    for (auto& o : objects)
        alive += o.refs;
    if (alive != 1)
        printf("FAIL %lu references left\n", alive), ++wrong;
}
} // namespace

int main(int argc, char** argv)
{
    SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
    setvbuf(stdout, nullptr, _IONBF, 0);
    spdlog::set_level(spdlog::level::off);
    const std::string what = argc > 1 ? argv[1] : "map";
    what == "map" ? Map(argc > 2 ? atoi(argv[2]) : 5) : Intrinsics(argc > 2 ? atoi(argv[2]) : 5);
    printf("%s %s: %llu calls, %llu wrong\n", wrong ? "FAIL" : "PASS", what.c_str(), calls.load(), wrong.load());
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), wrong ? 1 : 0);
}
