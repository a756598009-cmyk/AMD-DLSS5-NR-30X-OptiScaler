// The 64-bit host of the 32-bit bridge on a stage in memory: a game that changes its back buffer's format at the same
// size, and the colours of a half float one. On the software adapter (WARP), on a desktop of its own.
// tools\test-x86-bridge.cmd runs it.
#define wmain HostMain
#include "../tools/dx9-x86/host.cpp"
#undef wmain

int main()
{
    SetThreadDesktop(CreateDesktopW(L"OptiScalerX86HostTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr));
    Host& host = *new Host;
    host.window =
        CreateWindowW(L"STATIC", L"", WS_POPUP | WS_VISIBLE, 0, 0, 320, 200, nullptr, nullptr, nullptr, nullptr);
    const HWND child =
        CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 320, 200, host.window, nullptr, nullptr, nullptr);
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                 D3D11_SDK_VERSION, &host.device, nullptr, &host.context)) ||
        FAILED(host.device.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&host.factory))))
        return 2;
    int failures = 0;
    uint64_t generation = 0;
    const std::pair<DXGI_FORMAT, const char*> formats[] { { DXGI_FORMAT_R8G8B8A8_UNORM, "RGBA8" },
                                                          { DXGI_FORMAT_B8G8R8A8_UNORM, "BGRA8" },
                                                          { DXGI_FORMAT_R10G10B10A2_UNORM, "RGB10A2" },
                                                          { DXGI_FORMAT_R8G8B8A8_UNORM, "RGBA8 again" } };
    for (const auto& [format, name] : formats)
    {
        dx9wire::Build request;
        request.generation = ++generation;
        request.window = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(child));
        request.width = 320;
        request.height = 200;
        request.format = format;
        request.pitch = 320 * 4;
        request.transport = Transport::SharedMemory;
        request.handle = reinterpret_cast<uintptr_t>(
            CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 320 * 200 * 4, nullptr));
        const Result result = host.Build(request);
        DXGI_SWAP_CHAIN_DESC1 desc {};
        if (host.swap)
            host.swap->GetDesc1(&desc);
        const bool ok = result == Result::Ready && desc.Format == format;
        std::printf("%s a %s back buffer: the host's swap chain is format %u\n", ok ? "PASS" : "FAIL", name,
                    unsigned(desc.Format));
        failures += !ok;
    }
    // Half floats in linear light: 0.5, 2 (above SDR white), 0. An SDR picture of them, and the same light on an HDR
    // display.
    dx9wire::Build request = host.build;
    request.generation = ++generation;
    request.format = HalfFormat;
    request.pitch = 320 * TexelBytes(HalfFormat);
    const HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 320 * 200 * 8, nullptr);
    auto texels = static_cast<uint64_t*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0));
    std::fill_n(texels, 320 * 200, 0x3C00'0000'4000'3800ull);
    HANDLE sent = nullptr; // the host closes the handle it is given
    DuplicateHandle(GetCurrentProcess(), section, GetCurrentProcess(), &sent, 0, FALSE, DUPLICATE_SAME_ACCESS);
    request.handle = reinterpret_cast<uintptr_t>(sent);
    uint32_t red = 0, green = 0, blue = 1;
    ComPtr<ID3D11Texture2D> back, copy;
    if (host.Build(request) == Result::Ready && SUCCEEDED(host.swap->GetBuffer(0, IID_PPV_ARGS(&back))) &&
        host.Encode(back.Get()))
    {
        D3D11_TEXTURE2D_DESC desc {};
        back->GetDesc(&desc);
        desc.BindFlags = desc.MiscFlags = 0;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        D3D11_MAPPED_SUBRESOURCE map {};
        host.device->CreateTexture2D(&desc, nullptr, &copy);
        host.context->CopyResource(copy.Get(), back.Get());
        if (SUCCEEDED(host.context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &map)))
        {
            const uint32_t texel = static_cast<uint32_t*>(map.pData)[100 * map.RowPitch / 4 + 160];
            red = texel & 1023;
            green = texel >> 10 & 1023;
            blue = texel >> 20 & 1023;
        }
    }
    const bool half = red >= 751 && red <= 753 && green == 1023 && blue == 0;
    std::printf("%s a half float back buffer of 0.5, 2 and 0: %u, %u and %u of 1023\n", half ? "PASS" : "FAIL", red,
                green, blue);
    request.generation = ++generation;
    request.hdr = 1;
    DuplicateHandle(GetCurrentProcess(), section, GetCurrentProcess(), &sent, 0, FALSE, DUPLICATE_SAME_ACCESS);
    request.handle = reinterpret_cast<uintptr_t>(sent);
    uint64_t light = 0;
    back.Reset();
    copy.Reset();
    if (host.Build(request) == Result::Ready && !host.half && SUCCEEDED(host.swap->GetBuffer(0, IID_PPV_ARGS(&back))))
    {
        host.context->UpdateSubresource(back.Get(), 0, nullptr, host.view, request.pitch, 0);
        D3D11_TEXTURE2D_DESC desc {};
        back->GetDesc(&desc);
        desc.BindFlags = desc.MiscFlags = 0;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        D3D11_MAPPED_SUBRESOURCE map {};
        host.device->CreateTexture2D(&desc, nullptr, &copy);
        host.context->CopyResource(copy.Get(), back.Get());
        if (desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
            SUCCEEDED(host.context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &map)))
            light = static_cast<uint64_t*>(map.pData)[100 * map.RowPitch / 8 + 160];
    }
    const bool hdr = light == 0x3C00'0000'4000'3800ull;
    std::printf("%s the same one on an HDR display: %016llX\n", hdr ? "PASS" : "FAIL", light);
    return failures + !half + !hdr;
}
