// Lists the adapters as a game does that looks at the pointer only, past the end too (DXGI leaves null there).
#include <windows.h>
#include <dxgi1_6.h>
#include <cstdio>
template <class A, class F> static int walk(const char* name, F&& at) {
    A* a = nullptr; UINT i = 0; HRESULT hr = S_OK;
    for (; i < 32; ++i) {
        hr = at(i, &a);
        if (!a) break;
        if (hr != S_OK) { printf("%s %u: hr %08lx, the last adapter's pointer is still there\n", name, i, (unsigned long) hr); return 1; }
        DXGI_ADAPTER_DESC d{}; a->GetDesc(&d);
        printf("%s %u: %ls\n", name, i, d.Description); a->Release();
    }
    printf("%s: %u adapters, end hr %08lx, null\n", name, i, (unsigned long) hr);
    return hr != DXGI_ERROR_NOT_FOUND;
}
int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    auto create = (HRESULT(WINAPI*)(REFIID, void**)) GetProcAddress(LoadLibraryW(L"dxgi.dll"), "CreateDXGIFactory1");
    IDXGIFactory1* f = nullptr; if (!create || FAILED(create(IID_PPV_ARGS(&f)))) return 2;
    wchar_t p[MAX_PATH]; GetModuleFileNameW(GetModuleHandleW(L"dxgi.dll"), p, MAX_PATH); printf("%ls\n", p);
    int bad = walk<IDXGIAdapter>("EnumAdapters", [&](UINT i, IDXGIAdapter** a) { return f->EnumAdapters(i, a); });
    bad += walk<IDXGIAdapter1>("EnumAdapters1", [&](UINT i, IDXGIAdapter1** a) { return f->EnumAdapters1(i, a); });
    puts(bad ? "FAIL" : "PASS"); fflush(stdout);
    ExitProcess(bad);
}
