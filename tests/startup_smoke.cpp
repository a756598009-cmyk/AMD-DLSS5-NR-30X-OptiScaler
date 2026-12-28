// The first seconds of a game with OptiScaler, three ways that used to crash. See tools\test-startup.cmd.
//   race   : the first DXGI factories and library loads on several threads at once (heap corruption, 0xC0000374, or a hang)
//   packed : an exe whose Agility exports are only filled after its entry point (crash in d3d12.dll)
//   copies : OptiScaler twice in the folder, as dxgi.dll and version.dll (call through a null pointer)
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

extern "C"
{
    __declspec(dllexport) UINT D3D12SDKVersion = 0;
    __declspec(dllexport) const char* D3D12SDKPath = nullptr;
}

static LONG CALLBACK OnException(EXCEPTION_POINTERS* e)
{
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;

    HMODULE module = nullptr;
    char name[MAX_PATH] = "no module";
    GetModuleHandleExA(6, (LPCSTR) e->ExceptionRecord->ExceptionAddress, &module);
    if (module != nullptr)
        GetModuleFileNameA(module, name, MAX_PATH);
    printf("CRASH in %s+%llx\n", name,
           (unsigned long long) ((char*) e->ExceptionRecord->ExceptionAddress - (char*) module));
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_CONTINUE_SEARCH;
}

static int Done(bool ok, const char* text)
{
    printf("%s %s\n", ok ? "OK" : "FAILED", text);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), ok ? 0 : 2);
    return 0;
}

static bool Factory(bool second)
{
    IDXGIFactory6* factory = nullptr;
    auto hr = second ? CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)) : CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr))
        return false;

    IDXGIAdapter1* adapter = nullptr;
    IDXGIAdapter1* same = nullptr;
    DXGI_ADAPTER_DESC1 desc {};
    bool ok = SUCCEEDED(factory->EnumAdapters1(0, &adapter)) && SUCCEEDED(adapter->GetDesc1(&desc)) &&
              SUCCEEDED(factory->EnumAdapterByLuid(desc.AdapterLuid, IID_PPV_ARGS(&same)));
    if (same != nullptr)
        same->Release();
    if (adapter != nullptr)
        adapter->Release();
    factory->Release();
    return ok;
}

static bool Device(HMODULE d3d12, wchar_t (&core)[MAX_PATH])
{
    auto create = (PFN_D3D12_CREATE_DEVICE) GetProcAddress(d3d12, "D3D12CreateDevice");
    ID3D12Device* device = nullptr;
    if (create == nullptr || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
        return false;
    GetModuleFileNameW(GetModuleHandleW(L"D3D12Core.dll"), core, MAX_PATH);
    device->Release();
    return true;
}

int main(int argc, char** argv)
{
    AddVectoredExceptionHandler(1, OnException);
    std::thread(
        []
        {
            Sleep(20000);
            Done(false, "hung");
        })
        .detach();
    const char* mode = argc > 1 ? argv[1] : "";

    if (strcmp(mode, "packed") == 0)
    {
        Sleep(2000); // the unpacker
        D3D12SDKPath = ".\\D3D12\\";
        wchar_t core[MAX_PATH] {};
        if (!Device(LoadLibraryW(L"d3d12.dll"), core))
            return Done(false, "no device");
        printf("%ls\n", core);
        return Done(wcsstr(core, L"D3D12_OptiScaler") != nullptr, "device on OptiScaler's Agility SDK");
    }

    D3D12SDKPath = ".\\D3D12\\";

    if (strcmp(mode, "copies") == 0)
    {
        DWORD handle = 0;
        bool ok = GetFileVersionInfoSizeW(L"kernel32.dll", &handle) != 0 && Factory(false) && Factory(true);
        Sleep(2000);
        return Done(ok, "both copies forward");
    }

    std::atomic<bool> go = false, ok = true;
    std::vector<std::thread> threads;
    for (int i = 0; i < 12; i++)
        threads.emplace_back(
            [&, i]
            {
                while (!go)
                    YieldProcessor();
                for (int k = 0; k < 4; k++)
                {
                    if (i % 3 == 2)
                        LoadLibraryW(k & 1 ? L"version.dll" : L"winmm.dll");
                    else if (!Factory(i & 1))
                        ok = false;
                }
            });
    go = true;
    for (auto& t : threads)
        t.join();
    return Done(ok, "factories on 12 threads");
}
