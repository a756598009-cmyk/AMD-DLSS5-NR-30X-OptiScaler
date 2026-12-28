// The 32-bit proxies' own logic with fake devices (no GPU, no host): the game's D3DPRESENT_PARAMETERS after a create or
// a reset, its window back from borderless, and a joystick read while the menu is open. Built for x86 with the D3D9
// proxy inside. The windows are on a desktop of their own, so nothing shows. tools\test-x86-bridge.cmd runs it.
#include "../tools/dx9-x86/proxy.cpp"

namespace
{
int failures = 0;
void Expect(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}
void Pump()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        DispatchMessageW(&msg);
}
struct FakeCom
{
    void** table;
};

void* resetTable[134] {};
FakeCom fakeDevice { resetTable };
D3DPRESENT_PARAMETERS seen {};
HRESULT STDMETHODCALLTYPE FakeReset(IDirect3DDevice9*, D3DPRESENT_PARAMETERS* params)
{
    seen = *params;
    params->BackBufferCount = 1;
    return D3D_OK;
}
HRESULT STDMETHODCALLTYPE FakeCreate(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS* params,
                                     IDirect3DDevice9**)
{
    seen = *params;
    return D3DERR_INVALIDCALL;
}
HWND Window(DWORD style, int width, int height)
{
    return CreateWindowW(L"STATIC", L"", style, 40, 40, width, height, nullptr, nullptr, nullptr, nullptr);
}
D3DPRESENT_PARAMETERS Fullscreen(HWND window)
{
    D3DPRESENT_PARAMETERS params {};
    params.BackBufferWidth = 1280;
    params.BackBufferHeight = 720;
    params.hDeviceWindow = window;
    params.FullScreen_RefreshRateInHz = 60;
    params.PresentationInterval = D3DPRESENT_INTERVAL_TWO;
    return params;
}
bool Kept(const D3DPRESENT_PARAMETERS& params)
{
    return !params.Windowed && params.FullScreen_RefreshRateInHz == 60 &&
           params.PresentationInterval == D3DPRESENT_INTERVAL_TWO;
}

void Parameters()
{
    create9 = FakeCreate;
    reset9 = FakeReset;
    const auto device = reinterpret_cast<IDirect3DDevice9*>(&fakeDevice);
    const HWND window = Window(WS_OVERLAPPEDWINDOW | WS_VISIBLE, 800, 600);
    auto params = Fullscreen(window);
    HookCreate(nullptr, 0, D3DDEVTYPE_HAL, window, 0, &params, nullptr);
    Expect(seen.Windowed && Kept(params), "create: made windowed, the game's struct is as it asked");
    HookReset(device, &params);
    Expect(seen.Windowed && Kept(params) && params.BackBufferCount == 1,
           "reset: made windowed, the game's struct is as it asked, with what D3D9 wrote");
    HookReset(device, &params);
    Pump();
    RECT rect {}, whole {};
    GetWindowRect(window, &rect);
    GetWindowRect(GetDesktopWindow(), &whole);
    Expect(EqualRect(&rect, &whole) && bridge.Interval(device) == 2,
           "a second reset with the same struct is still fullscreen, at the same interval");
    params.Windowed = TRUE;
    params.FullScreen_RefreshRateInHz = 0;
    HookReset(device, &params);
    Pump();
    DestroyWindow(window);
}

// What RestyleNow leaves when the game changed its window between the call and the message.
void WindowBack()
{
    const auto device = reinterpret_cast<IDirect3DDevice9*>(&fakeDevice);
    RECT rect {};
    const auto is = [&](HWND window, int width, int height)
    {
        GetWindowRect(window, &rect);
        return rect.right - rect.left == width && rect.bottom - rect.top == height;
    };
    const auto reset = [&](HWND window, bool windowed)
    {
        auto params = Fullscreen(window);
        params.Windowed = windowed;
        if (windowed)
            params.FullScreen_RefreshRateInHz = 0;
        HookReset(device, &params);
    };
    HWND window = Window(WS_OVERLAPPEDWINDOW | WS_VISIBLE, 800, 600);
    reset(window, false);
    Pump();
    reset(window, true);
    Pump();
    Expect(is(window, 800, 600) && (GetWindowLongW(window, GWL_STYLE) & WS_CAPTION) == WS_CAPTION,
           "windowed again: the style and size it had");
    reset(window, false);
    Pump();
    reset(window, true);
    SetWindowLongW(window, GWL_STYLE, WS_OVERLAPPED | WS_CAPTION | WS_VISIBLE);
    SetWindowPos(window, nullptr, 60, 60, 1000, 700, SWP_NOZORDER | SWP_FRAMECHANGED);
    Pump();
    Expect(is(window, 1000, 700) && !(GetWindowLongW(window, GWL_STYLE) & WS_THICKFRAME),
           "windowed again: the style and size the game gave it since stay");
    DestroyWindow(window);
    window = Window(WS_OVERLAPPEDWINDOW, 800, 600);
    reset(window, false);
    Pump();
    reset(window, true);
    Pump();
    Expect(IsWindowVisible(window) != FALSE, "windowed again: a window made hidden stays shown");
    DestroyWindow(window);
}

BYTE type = DI8DEVTYPE_JOYSTICK;
DIJOYSTATE pad {};
DIDEVICEOBJECTDATA queued[4] {};
HRESULT STDMETHODCALLTYPE Capabilities(void*, LPDIDEVCAPS caps)
{
    caps->dwDevType = type;
    return DI_OK;
}
HRESULT STDMETHODCALLTYPE Property(void*, REFGUID, LPDIPROPHEADER header)
{
    // As a wheel: an x axis of 0 to 65535, nothing else.
    if (header->dwObj != DIJOFS_X)
        return DIERR_OBJECTNOTFOUND;
    auto range = reinterpret_cast<DIPROPRANGE*>(header);
    range->lMin = 0;
    range->lMax = 65535;
    return DI_OK;
}
HRESULT STDMETHODCALLTYPE State(IDirectInputDevice8W*, DWORD size, LPVOID data)
{
    std::memcpy(data, &pad, size);
    return DI_OK;
}
HRESULT STDMETHODCALLTYPE Data(IDirectInputDevice8W*, DWORD, LPDIDEVICEOBJECTDATA items, LPDWORD count, DWORD)
{
    std::copy(std::begin(queued), std::end(queued), items);
    *count = 4;
    return DI_OK;
}
void Joystick()
{
    void* table[32] {};
    table[3] = reinterpret_cast<void*>(Capabilities);
    table[5] = reinterpret_cast<void*>(Property);
    FakeCom wheel { table }, other { table }, mouse { table };
    const auto device = [](FakeCom& fake) { return reinterpret_cast<IDirectInputDevice8W*>(&fake); };
    realDeviceState[1] = State;
    realDeviceData[1] = Data;
    pad.lX = 32000;
    pad.rgdwPOV[0] = DWORD(-1);
    DIJOYSTATE read {};
    HeldDeviceState<1>(device(wheel), sizeof(read), &read);
    pad.lX = 100;
    pad.rgbButtons[2] = 0x80;
    menuOpen = true;
    HeldDeviceState<1>(device(wheel), sizeof(read), &read);
    Expect(read.lX == 32000 && read.rgdwPOV[0] == DWORD(-1) && !read.rgbButtons[2],
           "menu open: a joystick reads as the game last saw it");
    HeldDeviceState<1>(device(other), sizeof(read), &read);
    Expect(read.lX == 32767 && read.rgdwPOV[0] == DWORD(-1) && !read.rgbButtons[2],
           "menu open: a joystick never read before is centred, its hat too");
    queued[0].dwOfs = DIJOFS_X;
    queued[0].dwData = 0x7F00;
    queued[1].dwOfs = DIJOFS_BUTTON(3);
    queued[1].dwData = 0x80;
    queued[2].dwOfs = DIJOFS_BUTTON(3);
    queued[3].dwOfs = DIJOFS_POV(0);
    DIDEVICEOBJECTDATA items[4] {};
    DWORD count = 4;
    HeldDeviceData<1>(device(wheel), sizeof(items[0]), items, &count, 0);
    Expect(count == 1 && items[0].dwOfs == DWORD(DIJOFS_BUTTON(3)) && !items[0].dwData,
           "menu open: of a joystick's events only a button's release passes");
    type = DI8DEVTYPE_MOUSE;
    HeldDeviceState<1>(device(mouse), sizeof(DIMOUSESTATE), &read);
    Expect(!read.lX, "menu open: a mouse reads as still");
    menuOpen = false;
}
} // namespace

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetThreadDesktop(CreateDesktopW(L"OptiScalerX86BridgeTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr));
    for (void*& slot : resetTable)
        slot = reinterpret_cast<void*>(FakeReset);
    Parameters();
    WindowBack();
    Joystick();
    return failures;
}
