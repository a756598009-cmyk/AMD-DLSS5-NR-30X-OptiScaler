// The adapter list a game gets through OptiScaler's EnumAdapters / EnumAdapters1 hooks: every adapter once
// (a GPU listed twice crashed Mass Effect LE), and the same set the system lists. Run it in a folder with the built
// OptiScaler.dll as dxgi.dll, then in one without: both print the list, exit 1 on a repeated LUID.
//   cl /nologo /std:c++20 /EHsc /W4 tests\dxgi_adapter_list_smoke.cpp /link dxgi.lib
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdio>
#include <vector>

using Microsoft::WRL::ComPtr;

static int Check(const char* how, std::vector<DXGI_ADAPTER_DESC1>& list)
{
    int repeated = 0;

    for (size_t i = 0; i < list.size(); ++i)
    {
        bool again = false;

        for (size_t j = 0; j < i; ++j)
            again |= list[j].AdapterLuid.LowPart == list[i].AdapterLuid.LowPart &&
                     list[j].AdapterLuid.HighPart == list[i].AdapterLuid.HighPart;

        std::printf("%s %zu: %08lX:%08lX %ls%s\n", how, i, (unsigned long) list[i].AdapterLuid.HighPart,
                    (unsigned long) list[i].AdapterLuid.LowPart, list[i].Description, again ? "  REPEATED" : "");
        repeated += again;
    }

    return repeated;
}

int main()
{
    ComPtr<IDXGIFactory6> factory;

    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
    {
        std::printf("FAIL: no factory\n");
        return 2;
    }

    std::vector<DXGI_ADAPTER_DESC1> one, plain, preference;
    ComPtr<IDXGIAdapter1> a1;
    ComPtr<IDXGIAdapter> a;

    for (UINT i = 0; factory->EnumAdapters1(i, &a1) == S_OK; ++i)
        a1->GetDesc1(&one.emplace_back());

    for (UINT i = 0; factory->EnumAdapters(i, &a) == S_OK; ++i)
    {
        DXGI_ADAPTER_DESC d {};
        a->GetDesc(&d);
        auto& e = plain.emplace_back();
        memcpy(e.Description, d.Description, sizeof(d.Description));
        e.AdapterLuid = d.AdapterLuid;
    }

    for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_UNSPECIFIED, IID_PPV_ARGS(&a1)) == S_OK;
         ++i)
        a1->GetDesc1(&preference.emplace_back());

    const int repeated = Check("EnumAdapters1", one) + Check("EnumAdapters", plain);
    Check("EnumAdapterByGpuPreference", preference); // the system's list, repeats included

    std::printf(repeated ? "FAIL: repeated adapter\n" : "PASS: %zu adapters, none repeated\n", one.size());
    return repeated ? 1 : 0;
}
