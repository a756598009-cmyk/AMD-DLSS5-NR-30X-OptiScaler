// A second sl.interposer.dll loaded beside the first (a mod's, another Streamline plugin): OptiScaler moves its hooks
// to the new one, and every export of both has to reach its own body. OptiScaler is dxgi.dll beside the test. Built with
// FIXTURE it is the stand-in interposer (its version comes from the .rc), whose exports only note who was called.
//   sl_interposer_swap_smoke.exe <first interposer> <second interposer> [dlssg]
// dlssg: FGInput=dlssg in OptiScaler.ini, which hooks the feature exports too. No device is made.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

#ifdef FIXTURE
static const char* s_called = "";
#define EXPORT(name) \
    extern "C" __declspec(dllexport) int name(void*, void*, void*, void*) { s_called = #name; return 0; }
EXPORT(slInit)
EXPORT(slSetTag)
EXPORT(slSetTagForFrame)
EXPORT(slSetConstants)
EXPORT(slEvaluateFeature)
EXPORT(slIsFeatureSupported)
EXPORT(slIsFeatureLoaded)
EXPORT(slSetFeatureLoaded)
EXPORT(slFreeResources)
extern "C" __declspec(dllexport) const char* Called()
{
    const char* called = s_called;
    s_called = "nothing";
    return called;
}
#else
#include <dxgi1_6.h>
#include <sl.h>

#pragma comment(lib, "dxgi.lib")

struct Token : sl::FrameToken
{
    operator uint32_t() const override { return 1; }
};

static int failed = 0;

static void Check(HMODULE module, const char* which, bool v1, bool dlssg)
{
    auto called = (const char* (*) ()) GetProcAddress(module, "Called");
    auto get = [&](const char* name) { return (void*) GetProcAddress(module, name); };
    auto result = [&](const char* name)
    {
        const char* got = called();
        const bool ok = !strcmp(got, name);
        failed += !ok;
        printf("%s %s -> %s%s\n", which, name, got, ok ? "" : "  FAIL");
    };

    called();
    if (v1)
    {
        // Streamline 1's preferences are smaller than this and copied whole
        static uint64_t prefs[64] {};
        ((bool (*)(const void*, int)) get("slInit"))(prefs, 0);
        result("slInit");
        return;
    }

    Token token;
    sl::ViewportHandle viewport(0);
    static sl::Preferences prefs;
    static sl::Constants constants;

    ((decltype(&slInit)) get("slInit"))(prefs, sl::kSDKVersion);
    result("slInit");
    ((decltype(&slSetTag)) get("slSetTag"))(viewport, nullptr, 0, nullptr);
    result("slSetTag");
    ((decltype(&slSetTagForFrame)) get("slSetTagForFrame"))(token, viewport, nullptr, 0, nullptr);
    result("slSetTagForFrame");
    if (!dlssg)
    {
        ((decltype(&slSetConstants)) get("slSetConstants"))(constants, token, viewport);
        result("slSetConstants");
    }
    ((decltype(&slEvaluateFeature)) get("slEvaluateFeature"))(sl::kFeatureDLSS, token, nullptr, 0, nullptr);
    result("slEvaluateFeature");
    bool loaded = false;
    sl::AdapterInfo adapter;
    ((decltype(&slIsFeatureSupported)) get("slIsFeatureSupported"))(sl::kFeatureDLSS, adapter);
    result("slIsFeatureSupported");
    ((decltype(&slIsFeatureLoaded)) get("slIsFeatureLoaded"))(sl::kFeatureDLSS, loaded);
    result("slIsFeatureLoaded");
}

static LONG WINAPI Where(EXCEPTION_POINTERS* e)
{
    if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION)
    {
        printf("FAIL access violation at %p\n", e->ExceptionRecord->ExceptionAddress);
        fflush(stdout);
        TerminateProcess(GetCurrentProcess(), 3);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

int main(int argc, char** argv)
{
    if (argc < 3)
        return 2;
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool dlssg = argc > 3;

    IDXGIFactory1* factory = nullptr;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    AddVectoredExceptionHandler(1, Where);

    HMODULE modules[2] {};
    bool v1[2] {};
    const char* names[2] { "first", "second" };
    for (int i = 0; i < 2; i++)
    {
        v1[i] = strstr(argv[1 + i], "v1") != nullptr;
        modules[i] = LoadLibraryA(argv[1 + i]);
        if (!modules[i])
            return 2;
        Check(modules[i], names[i], v1[i], dlssg);
    }
    printf("after the second one was loaded\n");
    Check(modules[0], names[0], v1[0], dlssg);

    printf("%s\n", failed ? "FAILED" : "PASSED");
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), failed ? 1 : 0);
}
#endif
