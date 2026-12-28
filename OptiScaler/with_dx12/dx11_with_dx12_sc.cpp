#include "pch.h"
#include "dx11_with_dx12_sc.h"

#include <with_dx12/with_dx12.h>
#include <with_dx12/dx11_with_dx12_sync.h>

#include <hooks/FG_Hooks.h>
#include <hooks/DxgiFactory_Hooks.h>
#include <menu/menu_overlay_dx.h>
#include <wrapped/wrapped_factory.h>

#include <hudfix/Hudfix_Dx11.h>
#include <resource_tracking/ResTrack_dx11.h>

#include <Util.h>
#include <Config.h>
#include <dlssnr/amd/PresentExperimental.h>
#include <dlssnr/amd/AmdBridge.h>
#include <dlssnr/backend/Selector.h>
#include <misc/IdentifyGpu.h>

#include <algorithm>
#include <mutex>

#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#pragma intrinsic(_ReturnAddress)

static int scCount = 0;

// Bridge wrappers alive, by the D3D12 swapchain they present to. A game that makes a second swapchain on the same window
// before releasing the first (Watch Dogs) gets FG's swapchain back (FGPreserveSwapChain): both wrappers share it.
static std::mutex liveMutex;
static std::vector<std::pair<void*, IDXGISwapChain4*>> live;

namespace
{
// A DX12 flip swapchain takes no sRGB format. The swapchain was created with the UNORM twin (DxgiFactory_Hooks), and a
// resize that passes the game's sRGB format again (Unity does) fails with E_INVALIDARG and leaves the old size.
DXGI_FORMAT FlipFormat(DXGI_FORMAT format)
{
    if (format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    return format;
}

template <typename T> void SafeRelease(T*& value)
{
    if (value != nullptr)
    {
        value->Release();
        value = nullptr;
    }
}

void SafeCloseHandle(HANDLE& value)
{
    if (value != nullptr)
    {
        CloseHandle(value);
        value = nullptr;
    }
}

bool WaitForQueueIdle(ID3D12CommandQueue* queue, ID3D12Fence* fence, HANDLE fenceEvent, UINT64& fenceValue)
{
    if (queue == nullptr || fence == nullptr || fenceEvent == nullptr)
        return true;

    const UINT64 waitValue = ++fenceValue;
    auto result = queue->Signal(fence, waitValue);
    if (FAILED(result))
    {
        LOG_ERROR("FG/present queue idle Signal failed: {:X}", (UINT) result);
        return false;
    }

    if (fence->GetCompletedValue() >= waitValue)
        return true;

    result = fence->SetEventOnCompletion(waitValue, fenceEvent);
    if (FAILED(result))
    {
        LOG_ERROR("FG/present queue idle SetEventOnCompletion failed. fence {}, completed {}, result {:X}", waitValue,
                  fence->GetCompletedValue(), (UINT) result);
        return false;
    }

    const auto waitResult = WaitForSingleObject(fenceEvent, 5000);
    if (waitResult != WAIT_OBJECT_0)
    {
        LOG_ERROR("FG/present queue idle wait failed. fence {}, completed {}, waitResult {:X}", waitValue,
                  fence->GetCompletedValue(), waitResult);
        return false;
    }

    return true;
}

void TransitionResource(ID3D12GraphicsCommandList* commandList, ID3D12Resource* resource,
                        D3D12_RESOURCE_STATES beforeState, D3D12_RESOURCE_STATES afterState)
{
    if (commandList == nullptr || resource == nullptr || beforeState == afterState)
        return;

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = beforeState;
    barrier.Transition.StateAfter = afterState;

    commandList->ResourceBarrier(1, &barrier);
}

UINT ResolveBufferCount(IDXGISwapChain* swapchain, IDXGISwapChain1* swapchain1)
{
    DXGI_SWAP_CHAIN_DESC desc = {};
    if (swapchain != nullptr && SUCCEEDED(swapchain->GetDesc(&desc)) && desc.BufferCount > 0)
        return desc.BufferCount;

    DXGI_SWAP_CHAIN_DESC1 desc1 = {};
    if (swapchain1 != nullptr && SUCCEEDED(swapchain1->GetDesc1(&desc1)) && desc1.BufferCount > 0)
        return desc1.BufferCount;

    return 2;
}

DXGI_FORMAT ResolveBufferFormat(IDXGISwapChain* swapchain, IDXGISwapChain1* swapchain1)
{
    DXGI_SWAP_CHAIN_DESC desc = {};
    if (swapchain != nullptr && SUCCEEDED(swapchain->GetDesc(&desc)) && desc.BufferDesc.Format != DXGI_FORMAT_UNKNOWN)
        return desc.BufferDesc.Format;

    DXGI_SWAP_CHAIN_DESC1 desc1 = {};
    if (swapchain1 != nullptr && SUCCEEDED(swapchain1->GetDesc1(&desc1)))
        return desc1.Format;

    return DXGI_FORMAT_UNKNOWN;
}

// XeFG's present thread holds the back buffer it is still presenting, and the XeFG resize hook drops every reference
// above one: the resize waits until XeFG lets go.
void WaitForFgBackBuffers(IDXGISwapChain* swapchain)
{
    // FSR FG's swapchain faults on GetBuffer past its buffer count instead of failing
    DXGI_SWAP_CHAIN_DESC desc {};
    const UINT count = SUCCEEDED(swapchain->GetDesc(&desc)) && desc.BufferCount != 0 ? std::min(desc.BufferCount, 8u) : 8;
    for (int attempt = 0; attempt < 250; ++attempt)
    {
        bool busy = false;
        for (UINT i = 0; i < count && !busy; ++i)
        {
            ID3D12Resource* buffer = nullptr;
            if (FAILED(swapchain->GetBuffer(i, IID_PPV_ARGS(&buffer))))
                break;
            busy = buffer->Release() > 1;
        }
        if (!busy)
        {
            LOG_DEBUG("XeFG released its back buffers after about {} ms", attempt * 2);
            return;
        }
        Sleep(2);
    }
    LOG_WARN("XeFG still holds a back buffer after 500 ms");
}

// FG swapchain is flip model, game's resize params can be for blt model
bool PrepareFGResize(IDXGISwapChain* fgSwapChain, UINT& bufferCount, DXGI_FORMAT& format, UINT& flags)
{
    if (format != DXGI_FORMAT_UNKNOWN && !DxgiFactoryHooks::PrepareDx12FlipFormat(format))
        return false;

    // 0 keeps the current count
    if (bufferCount == 1)
        bufferCount = 2;

    flags &= ~DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE;

    // ALLOW_TEARING can't change on resize
    DXGI_SWAP_CHAIN_DESC desc {};
    if (fgSwapChain != nullptr && SUCCEEDED(fgSwapChain->GetDesc(&desc)))
        flags = (flags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) | (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);

    return true;
}

// Game's flags are for its swapchain, DXGI rejects ALLOW_TEARING on a swapchain without the flag, in fullscreen or
// with a sync interval
UINT ValidPresentFlags(IDXGISwapChain* swapchain, UINT syncInterval, UINT flags)
{
    if ((flags & DXGI_PRESENT_ALLOW_TEARING) == 0)
        return flags;

    DXGI_SWAP_CHAIN_DESC desc {};
    if (syncInterval != 0 || swapchain == nullptr || FAILED(swapchain->GetDesc(&desc)) ||
        (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) == 0 || !desc.Windowed)
    {
        flags &= ~DXGI_PRESENT_ALLOW_TEARING;
    }

    return flags;
}

bool IsSame(IDXGISwapChain* swapchain, UINT bufferCount, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
{
    if (swapchain == nullptr)
        return false;

    DXGI_SWAP_CHAIN_DESC desc {};
    if (FAILED(swapchain->GetDesc(&desc)))
        return false;

    const UINT resolvedBufferCount = bufferCount != 0 ? bufferCount : desc.BufferCount;
    const UINT resolvedWidth = width != 0 ? width : desc.BufferDesc.Width;
    const UINT resolvedHeight = height != 0 ? height : desc.BufferDesc.Height;
    const DXGI_FORMAT resolvedFormat = format != DXGI_FORMAT_UNKNOWN ? format : desc.BufferDesc.Format;

    return resolvedBufferCount == desc.BufferCount && resolvedWidth == desc.BufferDesc.Width &&
           resolvedHeight == desc.BufferDesc.Height && resolvedFormat == desc.BufferDesc.Format && flags == desc.Flags;
}
} // namespace

Dx11wDx12SC::Dx11wDx12SC(IDXGISwapChain* real, IDXGISwapChain4* fgSC, ID3D11Device* pDevice, HWND hWnd, UINT flags)
    : _real(real), _fgSwapChain(fgSC), _dx11Device(pDevice), _handle(hWnd), _refcount(1)
{
    _id = ++scCount;
    _lastFlags = flags;

    if (_real != nullptr)
    {
        _real->AddRef();
        _real->QueryInterface(IID_PPV_ARGS(&_real1));
        _real->QueryInterface(IID_PPV_ARGS(&_real2));
        _real->QueryInterface(IID_PPV_ARGS(&_real3));
        _real->QueryInterface(IID_PPV_ARGS(&_real4));
    }

    if (_fgSwapChain != nullptr)
        _fgSwapChain->AddRef();

    if (_dx11Device != nullptr)
    {
        _dx11Device->AddRef();
        auto device5Result = _dx11Device->QueryInterface(IID_PPV_ARGS(&_dx11Device5));
        if (FAILED(device5Result))
            LOG_WARN("ID3D11Device5 unavailable: {:X}", (UINT) device5Result);

        _dx11Device->GetImmediateContext(&_dx11Context);
        if (_dx11Context != nullptr)
        {
            auto context4Result = _dx11Context->QueryInterface(IID_PPV_ARGS(&_dx11Context4));
            if (FAILED(context4Result))
                LOG_WARN("ID3D11DeviceContext4 unavailable: {:X}", (UINT) context4Result);
        }
    }

    if (_dx11Device != nullptr && State::Instance().activeFgInput == FGInput::Upscaler &&
        !Config::Instance()->FGDisableHUDFix.value_or_default())
    {
        ResTrack_Dx11::HookDevice(_dx11Device);
    }

    if (WithDx12::PrepareD3D12ForD3D11(_dx11Device, D3D_FEATURE_LEVEL_11_0))
    {
        _dx12Device = WithDx12::GetD3D12Device();
        _dx12CommandQueue = WithDx12::GetD3D12CommandQueue();
    }
    else
    {
        LOG_ERROR("failed to resolve D3D12 device/queue");
    }

    State::Instance().swapchainInteropApi = SwapchainInteropApi::Dx11wDx12;
    if (Config::Instance()->DlssNrPresent.value_or_default())
        State::Instance().swapchainApi = API::DX11;

    // The DX12 swapchain presenting under this one isn't the current swapchain, its present doesn't set the api
    State::Instance().swapchainApi = DX12;

    _RefreshCachedSwapchainDesc();

    {
        std::lock_guard lock(liveMutex);
        live.emplace_back(this, _fgSwapChain);
    }

    LOG_INFO("Dx11wDx12SC {} created, real: {:X}, fg: {:X}, dx11: {:X}, dx12: {:X}, queue: {:X}", _id, (UINT64) _real,
             (UINT64) _fgSwapChain, (UINT64) _dx11Device, (UINT64) _dx12Device, (UINT64) _dx12CommandQueue);
}

Dx11wDx12SC::~Dx11wDx12SC()
{
    if (!_keepMenu)
        MenuOverlayDx::CleanupRenderTarget(true, _handle);
    _ReleaseInteropObjects();

    SafeRelease(_real4);
    SafeRelease(_real3);
    SafeRelease(_real2);
    SafeRelease(_real1);
    SafeRelease(_fgSwapChain);
    SafeRelease(_real);
    SafeRelease(_dx11Context4);
    SafeRelease(_dx11Context);
    SafeRelease(_dx11Device5);
    SafeRelease(_dx11Device);
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::QueryInterface(REFIID riid, void** ppvObject)
{
    LOG_TRACE("Caller: {}", Util::WhoIsTheCaller(_ReturnAddress()));

    if (ppvObject == nullptr)
        return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) ||
        riid == __uuidof(IDXGISwapChain))
    {
        AddRef();
        *ppvObject = static_cast<IDXGISwapChain*>(this);
        return S_OK;
    }

    if (riid == __uuidof(IDXGISwapChain1))
    {
        if (_real1 == nullptr)
            return E_NOINTERFACE;

        AddRef();
        *ppvObject = static_cast<IDXGISwapChain1*>(this);
        return S_OK;
    }

    if (riid == __uuidof(IDXGISwapChain2))
    {
        if (_real2 == nullptr)
            return E_NOINTERFACE;

        AddRef();
        *ppvObject = static_cast<IDXGISwapChain2*>(this);
        return S_OK;
    }

    if (riid == __uuidof(IDXGISwapChain3))
    {
        if (_real3 == nullptr)
            return E_NOINTERFACE;

        AddRef();
        *ppvObject = static_cast<IDXGISwapChain3*>(this);
        return S_OK;
    }

    if (riid == __uuidof(IDXGISwapChain4))
    {
        if (_real4 == nullptr && _fgSwapChain == nullptr)
            return E_NOINTERFACE;

        AddRef();
        *ppvObject = static_cast<IDXGISwapChain4*>(this);
        return S_OK;
    }

    if (riid == __uuidof(Dx11wDx12SC))
    {
        AddRef();
        *ppvObject = this;
        return S_OK;
    }

    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE Dx11wDx12SC::AddRef()
{
    auto count = InterlockedIncrement(&_refcount);
    LOG_TRACE("Count: {}, caller: {}", count, Util::WhoIsTheCaller(_ReturnAddress()));
    return count;
}

ULONG STDMETHODCALLTYPE Dx11wDx12SC::Release()
{
    ULONG ret = InterlockedDecrement(&_refcount);

    LOG_TRACE("Count: {}, caller: {}", ret, Util::WhoIsTheCaller(_ReturnAddress()));

    if (ret == 0)
    {
        bool shared = false;
        {
            std::lock_guard lock(liveMutex);
            std::erase_if(live, [this](const auto& w) { return w.first == this; });
            shared = std::any_of(live.begin(), live.end(), [this](const auto& w) { return w.second == _fgSwapChain; });
        }

        // Another wrapper still presents to this D3D12 swapchain: FG, the menu and NR stay with it. Releasing FG's
        // swapchain here destroyed the FFX swapchain under the newer wrapper: no more generated frames, and the D3D12
        // device was removed (DXGI_ERROR_ACCESS_DENIED) once the menu drew.
        if (shared)
        {
            LOG_INFO("Dx11wDx12SC {} released; its D3D12 swapchain stays with the newer one", _id);
            if (State::Instance().currentSwapchain == this)
                State::Instance().currentSwapchain = nullptr;
            if (State::Instance().currentWrappedSwapchain == this)
                State::Instance().currentWrappedSwapchain = nullptr;
            if (State::Instance().currentRealSwapchain == _real)
                State::Instance().currentRealSwapchain = nullptr;
            _keepMenu = true;
            delete this;
            return ret;
        }

        if (State::Instance().currentSwapchain == this)
            State::Instance().currentSwapchain = nullptr;

        if (State::Instance().currentWrappedSwapchain == this)
            State::Instance().currentWrappedSwapchain = nullptr;

        if (State::Instance().currentRealSwapchain == _real)
            State::Instance().currentRealSwapchain = nullptr;

        FGHooks::ClearDx12InteropPresentSC(_fgSwapChain);

        if (State::Instance().currentFGSwapchain == _fgSwapChain)
            State::Instance().currentFGSwapchain = nullptr;

        if (State::Instance().currentD3D11Device == _dx11Device)
            State::Instance().currentD3D11Device = nullptr;

        // Same order as ResizeBuffers with final-image NR: the menu stays off and NR's motion and depth live until
        // XeFG's swapchain is gone. The bridge also stays the interop route until then, so a frame XeFG presents
        // while it releases its swapchain is not taken for a game frame and given NR on XeFG's own queue.
        const bool finalImage = AmdPresentExperimental::IsTarget();
        if (!finalImage)
            State::Instance().swapchainInteropApi = SwapchainInteropApi::None;
        const auto guides = finalImage ? AmdPresentExperimental::LastGuides() : AmdPresentExperimental::Guides {};
        if (finalImage)
        {
            MenuOverlayDx::HoldForResize(true);
            MenuOverlayDx::CleanupRenderTarget(false, _handle);
        }

        // XeFG destroys its swapchain context only when no reference to its swapchain is left
        // (XEFG_SWAPCHAIN_RESULT_ERROR_POINTER_STILL_IN_USE otherwise), so the copies into its backbuffers
        // finish and our reference goes before the FG releases its swapchain context
        _WaitForCopyQueueIdle();
        SafeRelease(_fgSwapChain);

        auto fg = State::Instance().currentFG;
        if (fg != nullptr && fg->Mutex.getOwner() != 1 && fg->SwapchainContext() != nullptr)
        {
            fg->Deactivate();
            fg->ReleaseSwapchain(_handle);
        }
        if (finalImage)
            State::Instance().swapchainInteropApi = SwapchainInteropApi::None;

        ResTrack_Dx11::OnDeviceReleased(_dx11Device);

        ResTrack_Dx11::OnDeviceReleased(_dx11Device);

        delete this;

        if (finalImage)
            MenuOverlayDx::HoldForResize(false);
    }

    return ret;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetPrivateData(REFGUID Name, UINT DataSize, const void* pData)
{
    return _real != nullptr ? _real->SetPrivateData(Name, DataSize, pData) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown)
{
    return _real != nullptr ? _real->SetPrivateDataInterface(Name, pUnknown) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData)
{
    return _real != nullptr ? _real->GetPrivateData(Name, pDataSize, pData) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetParent(REFIID riid, void** ppParent)
{
    if (_real == nullptr)
        return DXGI_ERROR_DEVICE_REMOVED;

    auto result = _real->GetParent(riid, ppParent);

    if (result == S_OK && Config::Instance()->DxgiFactoryWrapping.value_or_default())
        WrappedIDXGIFactory7::WrapParent(riid, ppParent, _ReturnAddress());

    return result;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetDevice(REFIID riid, void** ppDevice)
{
    return _real != nullptr ? _real->GetDevice(riid, ppDevice) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::Present(UINT SyncInterval, UINT Flags)
{
    if (_real == nullptr || _fgSwapChain == nullptr)
        return DXGI_ERROR_DEVICE_REMOVED;

    if (_fg == nullptr)
        _fg = State::Instance().currentFG;

    // Occlusion test belongs to the game window's swapchain, the real one is on a hidden window
    if ((Flags & DXGI_PRESENT_TEST) != 0)
        return _fgSwapChain->Present(SyncInterval, ValidPresentFlags(_fgSwapChain, SyncInterval, Flags));

    if (_fgColorSpaceDirty && _gameColorSpace.has_value())
    {
        _fgColorSpaceDirty = false;

        auto csResult = _fgSwapChain->SetColorSpace1(_gameColorSpace.value());
        LOG_DEBUG("Re-applied {} to FG swapchain: {:X}", (UINT) _gameColorSpace.value(), (UINT) csResult);
    }

    // The FG library's swapchain isn't the current one, game's frames are counted here
    if (State::Instance().currentSwapchain == this)
        State::Instance().frameCount++;

    const bool dx11HudfixPresent = Config::Instance()->FGHUDFix.value_or_default() &&
                                   State::Instance().activeFgInput == FGInput::Upscaler &&
                                   State::Instance().swapchainInteropApi == SwapchainInteropApi::Dx11wDx12;
    if (dx11HudfixPresent)
    {
        ResTrack_Dx11::ClearPossibleHudless();
        Hudfix_Dx11::PresentStart();
    }

    if (State::Instance().activeFgInput == FGInput::Upscaler && State::Instance().currentSwapchain == this)
        Hudfix_Dx11::PublishGameHudless(Dx11WithDx12::GetD3D11DeviceContext());

    // The device is fine when the interop copy fails, keep presenting the FG swapchain
    bool frameCopied = _InitInteropObjects();
    UINT dx11Index = 0;

    if (frameCopied)
    {
        dx11Index = _GetDx11BackBufferIndexForPresent();

        frameCopied = _RequestSharedBackBuffer(dx11Index) && _WaitForCopyAllocator(_currentFakeIndex) &&
                      _CopyDx11BackBufferToShared(dx11Index) && _WaitDx11ThenDx12() &&
                      _CopyDx11SharedToDx12FGBackBuffer(dx11Index) && _WaitForInteropCopyOnPresentQueue();
    }

    if (!frameCopied)
    {
        // The D3D12 swapchain left at another size than the game's is resized again every tenth frame
        if (++_presentFallbacks == 1 || _presentFallbacks % 120 == 0)
            LOG_ERROR("Interop copy failed, presenting without the new frame ({} in a row)", _presentFallbacks);
        if (_fgSizeDiffers && _presentFallbacks % 10 == 1 && _ResizeFgToReal())
            LOG_INFO("Dx11wDx12SC: the D3D12 swapchain has the game's size again");
    }
    else
    {
        _presentFallbacks = 0;
    }

    const bool fgHookedPresenter =
        State::Instance().currentFGSwapchain == _fgSwapChain && !FGHooks::IsDx12InteropPresentSC(_fgSwapChain);

    // With NR off the optical flow still runs while XeFG is on: it is XeFG's only motion.
    const bool neural = Config::Instance()->DlssNrEnabled.value_or_default();
    // Entered with NR and frame generation both off as well: EvaluateState below is what turns XeFG off (as on D3D12),
    // and skipping it left XeFG generating, and the pacing hooks on, after Active was unticked.
    // The DLSSG output (OptiScaler's own Streamline; NeuralHub's DLSS-FG on AMD) takes the same guides as XeFG.
    const bool dlssg = State::Instance().activeFgOutput == FGOutput::DLSSG;
    // OpenFG on FSR FG's swapchain with [FrameGen] OpenFGFinalImage: its own switch, FFX and OpenFG pace it
    const bool openFg = State::Instance().activeFgOutput == FGOutput::FSRFG && State::Instance().openFgActive &&
                        Config::Instance()->OpenFGFinalImage.value_or_default();
    const bool fgOn = openFg ? Config::Instance()->OpenFGEnabled.value_or_default()
                             : Config::Instance()->FGEnabled.value_or_default();
    // Not on a frame the copy missed: the FG back buffer still holds the last frame, NR already ran on it
    if (frameCopied && fgHookedPresenter && (State::Instance().activeFgOutput == FGOutput::XeFG || dlssg || openFg) &&
        !State::Instance().currentFeature &&
        AmdPresentExperimental::IsTarget() && DlssNr::Backend::PresentRuntimeSupported())
    {
        bool ready = false;
        AmdPresentExperimental::Guides guides;
        if (neural || (fgOn && State::Instance().activeFgInput == FGInput::Upscaler))
        {
            auto settings = DlssNr::AmdBridge::SettingsFromConfig(*Config::Instance(),
                                                                  Config::Instance()->AmdNrScale.value_or_default());
            settings.spinDraw = 0;
            // NR runs on the queue the frame generation swapchain was made with, after its wait for the copy above:
            // XeFG takes the frame and the guides in that queue's order, so the frames it generates carry NR. The
            // copy queue is not ordered with XeFG's work.
            ready = AmdPresentExperimental::Render(_fgSwapChain, _fg->GetCommandQueue(), Util::DllPath().parent_path(),
                                                   settings, &guides, neural, true);
            static unsigned unavailableFrames = 0;
            if (ready)
                unavailableFrames = 0;
            else if (++unavailableFrames == 1 || unavailableFrames % 120 == 0)
                LOG_WARN("XeFG final-image guides unavailable: {}", AmdPresentExperimental::Status());
        }
        if (_fg && State::Instance().activeFgInput == FGInput::Upscaler)
        {
            if (fgOn)
            {
                _fg->StartNewFrame();
                // XeFG paces with this, as on the D3D9 route. The time between Presents holds XeFG's own wait and
                // grows without end (Cities: Skylines held at 23 fps from 79).
                if (_presentReturnedMs > 0)
                    _fg->SetFrameTimeDelta(std::clamp(Util::MillisecondsNow() - _presentReturnedMs, 1.0, 100.0));
            }
            if (!ready && _fg->IsActive())
                _fg->Deactivate();
            FG_Constants constants {};
            constants.flags |= FG_Flags::DisplayResolutionMVs;
            DXGI_SWAP_CHAIN_DESC desc {};
            _fgSwapChain->GetDesc(&desc);
            constants.displayWidth = ready ? guides.width : desc.BufferDesc.Width;
            constants.displayHeight = ready ? guides.height : desc.BufferDesc.Height;
            if (ready || !_fg->FrameGenerationContext() || !fgOn)
                _fg->EvaluateState(_dx12Device, constants);
            if (ready && _fg->IsActive() && !_fg->IsPaused())
            {
                // As on D3D12: OptiScaler spaces XeFG's presents and the pacing hooks only forward. Their period, fed
                // back as XeFG's frame time, held the game at it above 2X (Cities: Skylines, 68 fps to 18). Streamline
                // paces DLSSG's presents itself.
                if (!dlssg && !openFg)
                    MenuOverlayDx::SpaceFrameGeneration();
                _fg->SetCameraValues(0.1f, 1000.0f, 1.5707963f, float(guides.width) / float(guides.height));
                _fg->SetMVScale(1.0f, 1.0f);
                _fg->SetJitter(0.0f, 0.0f);
                // OpenFG keeps its history over the optical flow's scene cuts, as on D3D12
                _fg->SetReset(guides.reset && !openFg);
                _fg->SetInterpolationRect(guides.width, guides.height);
                Dx12Resource resource {};
                resource.width = guides.width;
                resource.height = guides.height;
                resource.state = D3D12_RESOURCE_STATE_COMMON;
                resource.validity = FG_ResourceValidity::UntilPresent;
                resource.type = FG_ResourceType::Velocity;
                resource.resource = guides.motion.Get();
                const bool motionTagged = _fg->SetResource(&resource);
                resource.type = FG_ResourceType::Depth;
                resource.resource = guides.depth.Get();
                const bool depthTagged = _fg->SetResource(&resource);
                static bool reported = false;
                if (!motionTagged || !depthTagged)
                {
                    LOG_WARN("Final-image NR: XeFG rejected motion or depth guides");
                    _fg->Deactivate();
                }
                else if (!reported)
                {
                    reported = true;
                    LOG_INFO("Final-image NR: frame generation takes optical-flow motion and depth at {}x{} (D3D11 bridge)",
                             guides.width, guides.height);
                }
            }
        }
    }

    // The game-facing DX11 swapchain is never presented in this wrapper.
    // For a plain external DX12 presenter, draw Opti's overlay here.
    // For a real FG swapchain, FGHooks::FGPresent/LocalPresent owns overlay/present-side work;
    // drawing it here would double-enter the overlay path before the FG present hook.
    if (!fgHookedPresenter)
        MenuOverlayDx::Present(_fgSwapChain, SyncInterval, Flags, nullptr, _dx12CommandQueue, _handle, false);
    else
        LOG_TRACE("real FG presenter detected; skipping wrapper overlay path");

    LOG_DEBUG("frame {}, dx11Index {}, real3Index {}, fakeIndex {}, bufferCount {}", State::Instance().frameCount,
              dx11Index, _real3 != nullptr ? _real3->GetCurrentBackBufferIndex() : 0xFFFFFFFF, _currentFakeIndex,
              _bufferCount);

    // Some memes with Vk swapchains on Lunyx and overlays
    if (_real != nullptr && !State::Instance().isRunningOnLinux)
    {
        UINT realFlags = Flags;

        // Do not wait for it
        auto realPresentResult = _real->Present(0, realFlags);

        if (FAILED(realPresentResult))
            LOG_WARN("hidden real DX11 Present failed: {:X}", (UINT) realPresentResult);
    }

    auto result = _fgSwapChain->Present(SyncInterval, ValidPresentFlags(_fgSwapChain, SyncInterval, Flags));
    _presentReturnedMs = Util::MillisecondsNow();

    if (dx11HudfixPresent)
        Hudfix_Dx11::PresentEnd();

    if (FAILED(result))
        LOG_ERROR("fg Present failed: {:X}", (UINT) result);
    else if (frameCopied)
        _AdvanceFakeBackBufferIndex();

    return result;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetBuffer(UINT Buffer, REFIID riid, void** ppSurface)
{
    return _real != nullptr ? _real->GetBuffer(Buffer, riid, ppSurface) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget)
{
    LOG_DEBUG("Dx11wDx12SC SetFullscreenState: {}, target: {:X}, caller: {}", Fullscreen, (size_t) pTarget,
              Util::WhoIsTheCaller(_ReturnAddress()));

    State::Instance().realExclusiveFullscreen = Fullscreen;

    if (_fgSwapChain != nullptr)
        return _fgSwapChain->SetFullscreenState(Fullscreen, pTarget);

    return _real != nullptr ? _real->SetFullscreenState(Fullscreen, pTarget) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget)
{
    if (_fgSwapChain != nullptr)
        return _fgSwapChain->GetFullscreenState(pFullscreen, ppTarget);

    return _real != nullptr ? _real->GetFullscreenState(pFullscreen, ppTarget) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc)
{
    if (_real == nullptr)
        return DXGI_ERROR_DEVICE_REMOVED;

    auto result = _real->GetDesc(pDesc);
    if (SUCCEEDED(result) && pDesc != nullptr)
    {
        pDesc->OutputWindow = _handle;

        // Real one is always windowed on its hidden window
        BOOL fullscreen = FALSE;
        if (_fgSwapChain != nullptr && SUCCEEDED(_fgSwapChain->GetFullscreenState(&fullscreen, nullptr)))
            pDesc->Windowed = !fullscreen;
    }

    return result;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat,
                                                     UINT SwapChainFlags)
{
    LOG_DEBUG("Dx11wDx12SC ResizeBuffers: count {}, size {}x{}, format {}, flags {:X}", BufferCount, Width, Height,
              (UINT) NewFormat, SwapChainFlags);
    NewFormat = FlipFormat(NewFormat);

    DxgiFactoryHooks::ResolveInteropSize(_handle, Width, Height);

    UINT fgBufferCount = BufferCount;
    DXGI_FORMAT fgFormat = NewFormat;
    UINT fgFlags = SwapChainFlags;

    if (!PrepareFGResize(_fgSwapChain, fgBufferCount, fgFormat, fgFlags))
        return DXGI_ERROR_INVALID_CALL;

    // Flip model presents fail after a fullscreen change until the buffers are resized, DXGI can change it on its own
    BOOL fgFullscreen = FALSE;
    if (_fgSwapChain != nullptr)
        _fgSwapChain->GetFullscreenState(&fgFullscreen, nullptr);

    const bool skipFgResize =
        fgFullscreen == _fgResizedFullscreen && IsSame(_fgSwapChain, fgBufferCount, Width, Height, fgFormat, fgFlags);
    const bool synchronizeXeFGPresent = skipFgResize && State::Instance().activeFgOutput == FGOutput::XeFG &&
                                        State::Instance().swapchainInteropApi == SwapchainInteropApi::Dx11wDx12;

    std::unique_lock<std::shared_mutex> presentResizeLock(Dx11wDx12Sync::PresentResizeMutex(), std::defer_lock);
    if (synchronizeXeFGPresent)
    {
        auto fg = State::Instance().currentFG;
        if (fg != nullptr && fg->FrameGenerationContext() != nullptr && fg->IsActive())
        {
            State::Instance().fgChanged = true;
            fg->UpdateTarget();
            fg->Deactivate();
        }

        LOG_DEBUG("Waiting for XeFG native presents before equivalent ResizeBuffers");
        presentResizeLock.lock();
        LOG_DEBUG("XeFG native present barrier acquired");
    }

    if (!_WaitForCopyQueueIdle())
        LOG_WARN("continuing ResizeBuffers after copy fence wait failure");

    if (synchronizeXeFGPresent && !WaitForQueueIdle(_dx12CommandQueue, _copyFence, _copyFenceEvent, _copyFenceValue))
    {
        LOG_WARN("continuing ResizeBuffers after FG/present queue wait failure");
    }

    // With final-image NR, XeFG draws the menu from its own thread and reads NR's motion and depth until its resize
    // has drained it: only the back buffers are released first, and the menu stays off until both swapchains are
    // resized.
    const bool finalImage = AmdPresentExperimental::IsTarget();
    const auto guides = finalImage ? AmdPresentExperimental::LastGuides() : AmdPresentExperimental::Guides {};
    if (finalImage)
        MenuOverlayDx::HoldForResize(true);
    MenuOverlayDx::CleanupRenderTarget(!finalImage, _handle);
    _ReleaseInteropBackBuffers();
    if (finalImage && _fgSwapChain != nullptr)
        WaitForFgBackBuffers(_fgSwapChain);

    HRESULT realResult = _real != nullptr ? _real->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags)
                                          : DXGI_ERROR_DEVICE_REMOVED;

    HRESULT fgResult = DXGI_ERROR_DEVICE_REMOVED;
    if (SUCCEEDED(realResult) && _fgSwapChain != nullptr)
    {
        if (skipFgResize)
        {
            LOG_DEBUG("Skipping FG ResizeBuffers");
            fgResult = S_OK;
        }
        else
        {
            fgResult = _fgSwapChain->ResizeBuffers(fgBufferCount, Width, Height, fgFormat, fgFlags);
        }
    }

    LOG_DEBUG("Dx11wDx12SC ResizeBuffers results: real {:X}, fg {:X}", (UINT) realResult, (UINT) fgResult);
    if (finalImage)
    {
        MenuOverlayDx::CleanupRenderTarget(true, _handle);
        MenuOverlayDx::HoldForResize(false);
    }

    // The game's buffers have their new count whether the D3D12 swapchain followed or not. A D3D12 resize that failed
    // is tried once more with that swapchain's own flags and format; if that fails too the game gets the error.
    if (SUCCEEDED(realResult))
        _RefreshCachedSwapchainDesc();
    if (SUCCEEDED(realResult) && FAILED(fgResult) && _fgSwapChain != nullptr)
    {
        LOG_WARN("Dx11wDx12SC: the D3D12 swapchain's ResizeBuffers failed: {:X}; trying once more", (UINT) fgResult);
        if (_ResizeFgToReal())
            fgResult = S_OK;
    }

    if (SUCCEEDED(realResult) && SUCCEEDED(fgResult))
    {
        _fgResizedFullscreen = fgFullscreen;
        _fgColorSpaceDirty = true;
        _RefreshGlobalSwapchainDesc();

        if (Config::Instance()->IsFGEnabled())
        {
            State::Instance().fgResetCapturedResources = true;
            State::Instance().fgOnlyUseCapturedResources = false;
            State::Instance().fgChanged = true;
        }

        State::Instance().scChanged = true;
        State::Instance().SCAllowTearing = (SwapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;

        if (State::Instance().currentFeature == nullptr)
        {
            State::Instance().screenWidth = static_cast<float>(Width);
            State::Instance().screenHeight = static_cast<float>(Height);
            State::Instance().lastMipBias = 100.0f;
            State::Instance().lastMipBiasMax = -100.0f;
        }
    }

    return FAILED(realResult) ? realResult : fgResult;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters)
{
    return _fgSwapChain != nullptr
               ? _fgSwapChain->ResizeTarget(pNewTargetParameters)
               : (_real != nullptr ? _real->ResizeTarget(pNewTargetParameters) : DXGI_ERROR_DEVICE_REMOVED);
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetContainingOutput(IDXGIOutput** ppOutput)
{
    return _fgSwapChain != nullptr
               ? _fgSwapChain->GetContainingOutput(ppOutput)
               : (_real != nullptr ? _real->GetContainingOutput(ppOutput) : DXGI_ERROR_DEVICE_REMOVED);
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats)
{
    return _fgSwapChain != nullptr ? _fgSwapChain->GetFrameStatistics(pStats)
                                   : (_real != nullptr ? _real->GetFrameStatistics(pStats) : DXGI_ERROR_DEVICE_REMOVED);
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetLastPresentCount(UINT* pLastPresentCount)
{
    return _fgSwapChain != nullptr
               ? _fgSwapChain->GetLastPresentCount(pLastPresentCount)
               : (_real != nullptr ? _real->GetLastPresentCount(pLastPresentCount) : DXGI_ERROR_DEVICE_REMOVED);
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc)
{
    return _real1 != nullptr ? _real1->GetDesc1(pDesc) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc)
{
    if (_fgSwapChain != nullptr)
        return _fgSwapChain->GetFullscreenDesc(pDesc);

    return _real1 != nullptr ? _real1->GetFullscreenDesc(pDesc) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetHwnd(HWND* pHwnd)
{
    if (pHwnd == nullptr)
        return DXGI_ERROR_INVALID_CALL;

    *pHwnd = _handle;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetCoreWindow(REFIID refiid, void** ppUnk)
{
    return _real1 != nullptr ? _real1->GetCoreWindow(refiid, ppUnk) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::Present1(UINT SyncInterval, UINT Flags,
                                                const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
    UNREFERENCED_PARAMETER(pPresentParameters);
    return Present(SyncInterval, Flags);
}

BOOL STDMETHODCALLTYPE Dx11wDx12SC::IsTemporaryMonoSupported(void)
{
    return _real1 != nullptr ? _real1->IsTemporaryMonoSupported() : FALSE;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput)
{
    return _real1 != nullptr ? _real1->GetRestrictToOutput(ppRestrictToOutput) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetBackgroundColor(const DXGI_RGBA* pColor)
{
    return _real1 != nullptr ? _real1->SetBackgroundColor(pColor) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetBackgroundColor(DXGI_RGBA* pColor)
{
    return _real1 != nullptr ? _real1->GetBackgroundColor(pColor) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetRotation(DXGI_MODE_ROTATION Rotation)
{
    return _real1 != nullptr ? _real1->SetRotation(Rotation) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetRotation(DXGI_MODE_ROTATION* pRotation)
{
    return _real1 != nullptr ? _real1->GetRotation(pRotation) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetSourceSize(UINT Width, UINT Height)
{
    return _real2 != nullptr ? _real2->SetSourceSize(Width, Height) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetSourceSize(UINT* pWidth, UINT* pHeight)
{
    return _real2 != nullptr ? _real2->GetSourceSize(pWidth, pHeight) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetMaximumFrameLatency(UINT MaxLatency)
{
    if (_fgSwapChain != nullptr)
        return _fgSwapChain->SetMaximumFrameLatency(MaxLatency);

    return _real2 != nullptr ? _real2->SetMaximumFrameLatency(MaxLatency) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetMaximumFrameLatency(UINT* pMaxLatency)
{
    if (_fgSwapChain != nullptr)
        return _fgSwapChain->GetMaximumFrameLatency(pMaxLatency);

    return _real2 != nullptr ? _real2->GetMaximumFrameLatency(pMaxLatency) : DXGI_ERROR_DEVICE_REMOVED;
}

HANDLE STDMETHODCALLTYPE Dx11wDx12SC::GetFrameLatencyWaitableObject(void)
{
    if (_fgSwapChain != nullptr)
        return _fgSwapChain->GetFrameLatencyWaitableObject();

    return _real2 != nullptr ? _real2->GetFrameLatencyWaitableObject() : nullptr;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix)
{
    return _real2 != nullptr ? _real2->SetMatrixTransform(pMatrix) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix)
{
    return _real2 != nullptr ? _real2->GetMatrixTransform(pMatrix) : DXGI_ERROR_DEVICE_REMOVED;
}

UINT STDMETHODCALLTYPE Dx11wDx12SC::GetCurrentBackBufferIndex(void)
{
    if (_real3 != nullptr)
        return _real3->GetCurrentBackBufferIndex();

    return _currentFakeIndex;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace,
                                                              UINT* pColorSpaceSupport)
{
    if (_fgSwapChain != nullptr)
        return _fgSwapChain->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport);

    return _real3 != nullptr ? _real3->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport)
                             : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace)
{
    LOG_DEBUG("Dx11wDx12SC SetColorSpace1: {}", (UINT) ColorSpace);

    if (_fgSwapChain != nullptr)
    {
        auto result = _fgSwapChain->SetColorSpace1(ColorSpace);

        if (SUCCEEDED(result))
        {
            _gameColorSpace = ColorSpace;
            _fgColorSpaceDirty = true;
        }

        return result;
    }

    return _real3 != nullptr ? _real3->SetColorSpace1(ColorSpace) : DXGI_ERROR_DEVICE_REMOVED;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
                                                      UINT SwapChainFlags, const UINT* pCreationNodeMask,
                                                      IUnknown* const* ppPresentQueue)
{
    LOG_DEBUG("Dx11wDx12SC ResizeBuffers1: count {}, size {}x{}, format {}, flags {:X}", BufferCount, Width, Height,
              (UINT) Format, SwapChainFlags);
    Format = FlipFormat(Format);

    if (_real3 == nullptr)
        return ResizeBuffers(BufferCount, Width, Height, Format, SwapChainFlags);

    DxgiFactoryHooks::ResolveInteropSize(_handle, Width, Height);

    UINT fgBufferCount = BufferCount;
    DXGI_FORMAT fgFormat = Format;
    UINT fgFlags = SwapChainFlags;

    if (!PrepareFGResize(_fgSwapChain, fgBufferCount, fgFormat, fgFlags))
        return DXGI_ERROR_INVALID_CALL;

    // Flip model presents fail after a fullscreen change until the buffers are resized, DXGI can change it on its own
    BOOL fgFullscreen = FALSE;
    if (_fgSwapChain != nullptr)
        _fgSwapChain->GetFullscreenState(&fgFullscreen, nullptr);

    const bool skipFgResize =
        fgFullscreen == _fgResizedFullscreen && IsSame(_fgSwapChain, fgBufferCount, Width, Height, fgFormat, fgFlags);
    const bool synchronizeXeFGPresent = skipFgResize && State::Instance().activeFgOutput == FGOutput::XeFG &&
                                        State::Instance().swapchainInteropApi == SwapchainInteropApi::Dx11wDx12;

    std::unique_lock<std::shared_mutex> presentResizeLock(Dx11wDx12Sync::PresentResizeMutex(), std::defer_lock);
    if (synchronizeXeFGPresent)
    {
        auto fg = State::Instance().currentFG;
        if (fg != nullptr && fg->FrameGenerationContext() != nullptr && fg->IsActive())
        {
            State::Instance().fgChanged = true;
            fg->UpdateTarget();
            fg->Deactivate();
        }

        LOG_DEBUG("Waiting for XeFG native presents before equivalent ResizeBuffers1");
        presentResizeLock.lock();
        LOG_DEBUG("XeFG native present barrier acquired");
    }

    if (!_WaitForCopyQueueIdle())
        LOG_WARN("continuing ResizeBuffers1 after copy fence wait failure");

    if (synchronizeXeFGPresent && !WaitForQueueIdle(_dx12CommandQueue, _copyFence, _copyFenceEvent, _copyFenceValue))
    {
        LOG_WARN("continuing ResizeBuffers1 after FG/present queue wait failure");
    }

    // With final-image NR, XeFG draws the menu from its own thread and reads NR's motion and depth until its resize
    // has drained it: only the back buffers are released first, and the menu stays off until both swapchains are
    // resized.
    const bool finalImage = AmdPresentExperimental::IsTarget();
    const auto guides = finalImage ? AmdPresentExperimental::LastGuides() : AmdPresentExperimental::Guides {};
    if (finalImage)
        MenuOverlayDx::HoldForResize(true);
    MenuOverlayDx::CleanupRenderTarget(!finalImage, _handle);
    _ReleaseInteropBackBuffers();
    if (finalImage && _fgSwapChain != nullptr)
        WaitForFgBackBuffers(_fgSwapChain);

    HRESULT realResult = DXGI_ERROR_DEVICE_REMOVED;
    if (_real3 != nullptr)
        realResult = _real3->ResizeBuffers1(BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask,
                                            ppPresentQueue);
    else if (!finalImage)
        realResult = ResizeBuffers(BufferCount, Width, Height, Format, SwapChainFlags);
    else if (_real != nullptr)
        realResult = _real->ResizeBuffers(BufferCount, Width, Height, Format, SwapChainFlags);

    HRESULT fgResult = DXGI_ERROR_DEVICE_REMOVED;
    if (SUCCEEDED(realResult) && _fgSwapChain != nullptr)
    {
        // The game's ppPresentQueue is not valid for the DX12 FG swapchain. Use ResizeBuffers for phase 1.
        if (skipFgResize)
        {
            LOG_DEBUG("Skipping FG ResizeBuffers1");
            fgResult = S_OK;
        }
        else
        {
            fgResult = _fgSwapChain->ResizeBuffers(fgBufferCount, Width, Height, fgFormat, fgFlags);
        }
    }

    LOG_DEBUG("Dx11wDx12SC ResizeBuffers1 results: real {:X}, fg {:X}", (UINT) realResult, (UINT) fgResult);
    if (finalImage)
    {
        MenuOverlayDx::CleanupRenderTarget(true, _handle);
        MenuOverlayDx::HoldForResize(false);
    }

    // The game's buffers have their new count whether the D3D12 swapchain followed or not. A D3D12 resize that failed
    // is tried once more with that swapchain's own flags and format; if that fails too the game gets the error.
    if (SUCCEEDED(realResult))
        _RefreshCachedSwapchainDesc();
    if (SUCCEEDED(realResult) && FAILED(fgResult) && _fgSwapChain != nullptr)
    {
        LOG_WARN("Dx11wDx12SC: the D3D12 swapchain's ResizeBuffers failed: {:X}; trying once more", (UINT) fgResult);
        if (_ResizeFgToReal())
            fgResult = S_OK;
    }

    if (SUCCEEDED(realResult) && SUCCEEDED(fgResult))
    {
        _fgResizedFullscreen = fgFullscreen;
        _fgColorSpaceDirty = true;
        _RefreshGlobalSwapchainDesc();

        if (Config::Instance()->IsFGEnabled())
        {
            State::Instance().fgResetCapturedResources = true;
            State::Instance().fgOnlyUseCapturedResources = false;
            State::Instance().fgChanged = true;
        }

        State::Instance().scChanged = true;
        State::Instance().SCAllowTearing = (SwapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;

        if (State::Instance().currentFeature == nullptr)
        {
            State::Instance().screenWidth = static_cast<float>(Width);
            State::Instance().screenHeight = static_cast<float>(Height);
            State::Instance().lastMipBias = 100.0f;
            State::Instance().lastMipBiasMax = -100.0f;
        }
    }

    return FAILED(realResult) ? realResult : fgResult;
}

HRESULT STDMETHODCALLTYPE Dx11wDx12SC::SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData)
{
    if (_fgSwapChain != nullptr)
        return _fgSwapChain->SetHDRMetaData(Type, Size, pMetaData);

    return _real4 != nullptr ? _real4->SetHDRMetaData(Type, Size, pMetaData) : DXGI_ERROR_DEVICE_REMOVED;
}

bool Dx11wDx12SC::_InitInteropObjects()
{
    if (_interopInitialized)
    {
        _RefreshCachedSwapchainDesc();

        if (_bufferCount == 0)
        {
            LOG_ERROR("InitInteropObjects resolved zero backbuffers");
            return false;
        }

        if (_sharedDx11BackBufferCopies.size() != _bufferCount)
            _sharedDx11BackBufferCopies.resize(_bufferCount, nullptr);

        if (_openedDx11BackBuffers.size() != _bufferCount)
            _openedDx11BackBuffers.resize(_bufferCount, nullptr);

        if (_sharedBackBufferHandles.size() != _bufferCount)
            _sharedBackBufferHandles.resize(_bufferCount, nullptr);

        if (_openedDx11BackBufferStates.size() != _bufferCount)
            _openedDx11BackBufferStates.resize(_bufferCount, D3D12_RESOURCE_STATE_COMMON);

        return true;
    }

    if (_dx11Device == nullptr || _dx11Device5 == nullptr || _dx11Context4 == nullptr || _dx12Device == nullptr ||
        _dx12CommandQueue == nullptr)
    {
        LOG_ERROR("interop objects missing: dx11 {}, dx11-5 {}, ctx4 {}, dx12 {}, queue {}", (UINT64) _dx11Device,
                  (UINT64) _dx11Device5, (UINT64) _dx11Context4, (UINT64) _dx12Device, (UINT64) _dx12CommandQueue);
        return false;
    }

    HRESULT result = S_OK;

    // A failed FG resize skips the refresh, the cached count can be stale
    _RefreshCachedSwapchainDesc();

    const UINT copyAllocatorCount = std::max<UINT>(_bufferCount != 0 ? _bufferCount : 3, 3);

    if (_copyAllocators.size() != copyAllocatorCount)
    {
        for (auto& allocator : _copyAllocators)
            SafeRelease(allocator);

        _copyAllocators.assign(copyAllocatorCount, nullptr);
    }

    if (_copyAllocatorFenceValues.size() != copyAllocatorCount)
        _copyAllocatorFenceValues.assign(copyAllocatorCount, 0);

    if (_copyCommandLists.size() != copyAllocatorCount)
    {
        for (auto& commandList : _copyCommandLists)
            SafeRelease(commandList);

        _copyCommandLists.assign(copyAllocatorCount, nullptr);
    }

    for (UINT i = 0; i < copyAllocatorCount; ++i)
    {
        if (_copyAllocators[i] != nullptr)
            continue;

        result = _dx12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_copyAllocators[i]));
        if (FAILED(result))
        {
            LOG_ERROR("CreateCommandAllocator[{}] failed: {:X}", i, (UINT) result);
            return false;
        }
    }

    for (UINT i = 0; i < copyAllocatorCount; ++i)
    {
        if (_copyCommandLists[i] != nullptr)
            continue;

        result = _dx12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _copyAllocators[i], nullptr,
                                                IID_PPV_ARGS(&_copyCommandLists[i]));
        if (FAILED(result))
        {
            LOG_ERROR("CreateCommandList failed: {:X}", (UINT) result);
            return false;
        }

        _copyCommandLists[i]->Close();
    }

    if (_copyFence == nullptr)
    {
        result = _dx12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_copyFence));
        if (FAILED(result))
        {
            LOG_ERROR("Create copy fence failed: {:X}", (UINT) result);
            return false;
        }
    }

    if (_copyFenceEvent == nullptr)
    {
        _copyFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        if (_copyFenceEvent == nullptr)
        {
            LOG_ERROR("CreateEvent for copy fence failed");
            return false;
        }
    }

    if (_dx11Fence == nullptr)
    {
        result = _dx11Device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&_dx11Fence));
        if (FAILED(result))
        {
            LOG_ERROR("D3D11 CreateFence failed: {:X}", (UINT) result);
            return false;
        }
    }

    if (_sharedFenceHandle == nullptr)
    {
        result = _dx11Fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &_sharedFenceHandle);
        if (FAILED(result))
        {
            LOG_ERROR("CreateSharedHandle for D3D11 fence failed: {:X}", (UINT) result);
            return false;
        }
    }

    if (_dx12SharedFence == nullptr)
    {
        result = _dx12Device->OpenSharedHandle(_sharedFenceHandle, IID_PPV_ARGS(&_dx12SharedFence));
        if (FAILED(result))
        {
            LOG_ERROR("OpenSharedHandle for D3D12 fence failed: {:X}", (UINT) result);
            return false;
        }
    }

    _RefreshCachedSwapchainDesc();

    if (_bufferCount == 0)
    {
        LOG_ERROR("InitInteropObjects resolved zero backbuffers");
        return false;
    }

    _sharedDx11BackBufferCopies.assign(_bufferCount, nullptr);
    _openedDx11BackBuffers.assign(_bufferCount, nullptr);
    _sharedBackBufferHandles.assign(_bufferCount, nullptr);
    _openedDx11BackBufferStates.assign(_bufferCount, D3D12_RESOURCE_STATE_COMMON);

    _interopInitialized = true;
    return true;
}

bool Dx11wDx12SC::_RequestSharedBackBuffer(UINT index)
{
    if (_real == nullptr || _dx11Device == nullptr || _dx12Device == nullptr)
        return false;

    if (_bufferCount == 0)
        _RefreshCachedSwapchainDesc();

    if (index >= _bufferCount)
    {
        LOG_ERROR("backbuffer index {} out of range {}", index, _bufferCount);
        return false;
    }

    if (_sharedDx11BackBufferCopies.size() <= index)
        _sharedDx11BackBufferCopies.resize(_bufferCount, nullptr);

    if (_openedDx11BackBuffers.size() <= index)
        _openedDx11BackBuffers.resize(_bufferCount, nullptr);

    if (_sharedBackBufferHandles.size() <= index)
        _sharedBackBufferHandles.resize(_bufferCount, nullptr);

    if (_openedDx11BackBufferStates.size() <= index)
        _openedDx11BackBufferStates.resize(_bufferCount, D3D12_RESOURCE_STATE_COMMON);

    if (_openedDx11BackBuffers[_currentFakeIndex] != nullptr)
        return true;

    // Read Dx11 sc backbuffer
    ID3D11Texture2D* sourceTexture = nullptr;
    auto result = _real->GetBuffer(index, IID_PPV_ARGS(&sourceTexture));
    if (FAILED(result) || sourceTexture == nullptr)
    {
        LOG_ERROR("GetBuffer({}) failed: {:X}", index, (UINT) result);
        return false;
    }

    // Create shared copy
    IDXGIResource1* dxgiResource = nullptr;
    if (_sharedBackBufferHandles[_currentFakeIndex] == nullptr)
    {
        D3D11_TEXTURE2D_DESC desc = {};
        sourceTexture->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        result = _dx11Device->CreateTexture2D(&desc, nullptr, &_sharedDx11BackBufferCopies[_currentFakeIndex]);
        if (FAILED(result) || _sharedDx11BackBufferCopies[_currentFakeIndex] == nullptr)
        {
            LOG_ERROR("CreateTexture2D shadow buffer {} failed: {:X}", _currentFakeIndex, (UINT) result);
            sourceTexture->Release();
            return false;
        }

        result = _sharedDx11BackBufferCopies[_currentFakeIndex]->QueryInterface(IID_PPV_ARGS(&dxgiResource));
        if (FAILED(result) || dxgiResource == nullptr)
        {
            LOG_ERROR("shadow IDXGIResource1 query {} failed: {:X}", _currentFakeIndex, (UINT) result);
            SafeRelease(_sharedDx11BackBufferCopies[_currentFakeIndex]);
            sourceTexture->Release();
            return false;
        }

        result = dxgiResource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr,
                                                  &_sharedBackBufferHandles[_currentFakeIndex]);
        dxgiResource->Release();

        if (FAILED(result) || _sharedBackBufferHandles[_currentFakeIndex] == nullptr)
        {
            LOG_ERROR("shadow CreateSharedHandle {} failed: {:X}", _currentFakeIndex, (UINT) result);
            SafeRelease(_sharedDx11BackBufferCopies[_currentFakeIndex]);
            _sharedBackBufferHandles[_currentFakeIndex] = nullptr;
            sourceTexture->Release();
            return false;
        }
    }

    // Dx12 handle to Dx11 shared texture
    result = _dx12Device->OpenSharedHandle(_sharedBackBufferHandles[_currentFakeIndex],
                                           IID_PPV_ARGS(&_openedDx11BackBuffers[_currentFakeIndex]));
    sourceTexture->Release();

    if (FAILED(result) || _openedDx11BackBuffers[_currentFakeIndex] == nullptr)
    {
        LOG_ERROR("OpenSharedHandle for backbuffer {} failed: {:X}", _currentFakeIndex, (UINT) result);
        return false;
    }

    _openedDx11BackBufferStates[_currentFakeIndex] = D3D12_RESOURCE_STATE_COMMON;
    return true;
}

bool Dx11wDx12SC::_CopyDx11BackBufferToShared(UINT index)
{
    if (_currentFakeIndex >= _sharedDx11BackBufferCopies.size() ||
        _sharedDx11BackBufferCopies[_currentFakeIndex] == nullptr)
    {
        return false;
    }

    if (_dx11Context == nullptr || _real == nullptr)
        return false;

    ID3D11Texture2D* sourceTexture = nullptr;
    auto result = _real->GetBuffer(index, IID_PPV_ARGS(&sourceTexture));
    if (FAILED(result) || sourceTexture == nullptr)
    {
        LOG_ERROR("GetBuffer for shadow copy {} failed: {:X}", index, (UINT) result);
        return false;
    }

    LOG_DEBUG("Copying DX11 backbuffer {} sourceTexture: {:X} to shadow copy {:X}", index, (size_t) sourceTexture,
              (size_t) _sharedDx11BackBufferCopies[_currentFakeIndex]);

    _dx11Context->CopyResource(_sharedDx11BackBufferCopies[_currentFakeIndex], sourceTexture);
    sourceTexture->Release();
    return true;
}

bool Dx11wDx12SC::_WaitDx11ThenDx12()
{
    if (_dx11Context4 == nullptr || _dx11Fence == nullptr || _dx12CommandQueue == nullptr ||
        _dx12SharedFence == nullptr)
        return false;

    const auto waitValue = _sharedFenceValue++;

    auto result = _dx11Context4->Signal(_dx11Fence, waitValue);
    if (FAILED(result))
    {
        LOG_ERROR("DX11 Signal failed: {:X}", (UINT) result);
        return false;
    }

    _dx11Context4->Flush();

    // Important:
    // Do not block the FG/present queue on the D3D11 shared fence.
    // Isolate the cross-API wait on the interop copy queue.
    result = _dx12CommandQueue->Wait(_dx12SharedFence, waitValue);
    if (FAILED(result))
    {
        LOG_ERROR("interop copy queue Wait on D3D11 fence failed: {:X}", (UINT) result);
        return false;
    }

    return true;
}

bool Dx11wDx12SC::_WaitForCopyAllocator(UINT slot)
{
    if (_copyFence == nullptr || _copyFenceEvent == nullptr)
        return true;

    if (slot >= _copyAllocatorFenceValues.size())
    {
        LOG_ERROR("copy allocator slot {} out of range {}", slot, _copyAllocatorFenceValues.size());
        return false;
    }

    const auto fenceValue = _copyAllocatorFenceValues[slot];

    if (fenceValue == 0)
        return true;

    const auto completedValue = _copyFence->GetCompletedValue();
    if (completedValue >= fenceValue)
        return true;

    auto result = _copyFence->SetEventOnCompletion(fenceValue, _copyFenceEvent);
    if (FAILED(result))
    {
        LOG_ERROR("copy allocator fence SetEventOnCompletion failed. slot {}, fence {}, completed {}, result {:X}",
                  slot, fenceValue, completedValue, (UINT) result);
        return false;
    }

    const auto waitResult = WaitForSingleObject(_copyFenceEvent, 5000);
    if (waitResult != WAIT_OBJECT_0)
    {
        LOG_ERROR("copy allocator fence wait failed. slot {}, fence {}, completed {}, waitResult {:X}", slot,
                  fenceValue, _copyFence->GetCompletedValue(), waitResult);
        return false;
    }

    return true;
}

bool Dx11wDx12SC::_CopyDx11SharedToDx12FGBackBuffer(UINT dx11Index)
{
    if (_copyAllocators.empty() || _copyCommandLists.empty() || _dx12CommandQueue == nullptr || _copyFence == nullptr ||
        _fgSwapChain == nullptr || _currentFakeIndex >= _openedDx11BackBuffers.size() ||
        _openedDx11BackBuffers[_currentFakeIndex] == nullptr)
    {
        return false;
    }

    const UINT copySlot = _currentFakeIndex;

    if (copySlot >= _copyAllocators.size() || copySlot >= _copyCommandLists.size())
    {
        LOG_ERROR("copy slot {} out of range {}", copySlot, _copyAllocators.size());
        return false;
    }

    auto allocator = _copyAllocators[copySlot];

    if (allocator == nullptr)
        return false;

    if (!_WaitForCopyAllocator(copySlot))
        return false;

    auto result = allocator->Reset();
    if (FAILED(result))
    {
        LOG_ERROR("copy allocator[{}] reset failed: {:X}", copySlot, (UINT) result);
        return false;
    }

    result = _copyCommandLists[copySlot]->Reset(allocator, nullptr);
    if (FAILED(result))
    {
        LOG_ERROR("copy command list reset failed: {:X}", (UINT) result);
        return false;
    }

    UINT fgIndex = _fgSwapChain->GetCurrentBackBufferIndex();
    LOG_DEBUG("dx11Index {}, fgIndex {}", dx11Index, fgIndex);

    ID3D12Resource* fgBackBuffer = nullptr;
    result = _fgSwapChain->GetBuffer(fgIndex, IID_PPV_ARGS(&fgBackBuffer));
    if (FAILED(result) || fgBackBuffer == nullptr)
    {
        LOG_ERROR("FG GetBuffer({}) failed: {:X}", fgIndex, (UINT) result);
        _copyCommandLists[copySlot]->Close();
        return false;
    }

    // After a D3D12 resize that failed the two swapchains differ, and CopyResource between them is invalid: in size,
    // or in format when the game's resize changed it (HDR on) and the D3D12 one did not follow.
    const auto fgDesc = fgBackBuffer->GetDesc();
    const auto sharedDesc = _openedDx11BackBuffers[copySlot]->GetDesc();
    _fgSizeDiffers = fgDesc.Width != sharedDesc.Width || fgDesc.Height != sharedDesc.Height ||
                     fgDesc.Format != FlipFormat(sharedDesc.Format);
    if (_fgSizeDiffers)
    {
        fgBackBuffer->Release();
        _copyCommandLists[copySlot]->Close();
        return false;
    }

    auto sourceBefore = _openedDx11BackBufferStates[copySlot];

    TransitionResource(_copyCommandLists[copySlot], _openedDx11BackBuffers[copySlot], sourceBefore,
                       D3D12_RESOURCE_STATE_COPY_SOURCE);
    TransitionResource(_copyCommandLists[copySlot], fgBackBuffer, D3D12_RESOURCE_STATE_PRESENT,
                       D3D12_RESOURCE_STATE_COPY_DEST);

    _copyCommandLists[copySlot]->CopyResource(fgBackBuffer, _openedDx11BackBuffers[copySlot]);

    TransitionResource(_copyCommandLists[copySlot], fgBackBuffer, D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_STATE_PRESENT);
    TransitionResource(_copyCommandLists[copySlot], _openedDx11BackBuffers[copySlot], D3D12_RESOURCE_STATE_COPY_SOURCE,
                       sourceBefore);

    _openedDx11BackBufferStates[copySlot] = D3D12_RESOURCE_STATE_COMMON;

    fgBackBuffer->Release();

    result = _copyCommandLists[copySlot]->Close();
    if (FAILED(result))
    {
        LOG_ERROR("copy command list close failed: {:X}", (UINT) result);
        return false;
    }

    ID3D12CommandList* lists[] = { _copyCommandLists[copySlot] };
    _dx12CommandQueue->ExecuteCommandLists(1, lists);

    const auto signalValue = ++_copyFenceValue;

    result = _dx12CommandQueue->Signal(_copyFence, signalValue);
    if (FAILED(result))
    {
        LOG_ERROR("interop copy fence signal failed: {:X}", (UINT) result);
        return false;
    }

    _copyAllocatorFenceValues[copySlot] = signalValue;
    _lastInteropCopyFenceValue = signalValue;

    return true;
}

bool Dx11wDx12SC::_WaitForInteropCopyOnPresentQueue()
{
    if (_copyFence == nullptr)
        return false;

    if (_lastInteropCopyFenceValue == 0)
        return true;

    auto presentQueue = _fg != nullptr ? _fg->GetCommandQueue() : nullptr;

    if (presentQueue == nullptr || presentQueue == _dx12CommandQueue)
        return true;

    auto result = presentQueue->Wait(_copyFence, _lastInteropCopyFenceValue);
    if (FAILED(result))
    {
        LOG_ERROR("present queue Wait on interop copy fence failed: {:X}", (UINT) result);
        return false;
    }

    return true;
}

bool Dx11wDx12SC::_WaitForCopyQueueIdle()
{
    if (_copyFence == nullptr || _copyFenceEvent == nullptr)
        return true;

    UINT64 waitValue = _lastInteropCopyFenceValue;

    for (const auto fenceValue : _copyAllocatorFenceValues)
        waitValue = std::max(waitValue, fenceValue);

    if (waitValue == 0)
        return true;

    const auto completedValue = _copyFence->GetCompletedValue();
    if (completedValue >= waitValue)
        return true;

    auto result = _copyFence->SetEventOnCompletion(waitValue, _copyFenceEvent);
    if (FAILED(result))
    {
        LOG_ERROR("copy queue idle SetEventOnCompletion failed. fence {}, completed {}, result {:X}", waitValue,
                  completedValue, (UINT) result);
        return false;
    }

    const auto waitResult = WaitForSingleObject(_copyFenceEvent, 5000);
    if (waitResult != WAIT_OBJECT_0)
    {
        LOG_ERROR("copy queue idle wait failed. fence {}, completed {}, waitResult {:X}", waitValue,
                  _copyFence->GetCompletedValue(), waitResult);
        return false;
    }

    for (auto& fenceValue : _copyAllocatorFenceValues)
        fenceValue = 0;

    _lastInteropCopyFenceValue = 0;

    return true;
}

void Dx11wDx12SC::_ReleaseInteropBackBuffers()
{
    _interopInitialized = false;

    for (auto& resource : _openedDx11BackBuffers)
        SafeRelease(resource);

    for (auto& texture : _sharedDx11BackBufferCopies)
        SafeRelease(texture);

    for (auto& handle : _sharedBackBufferHandles)
        SafeCloseHandle(handle);

    _openedDx11BackBufferStates.clear();
    _openedDx11BackBuffers.clear();
    _sharedDx11BackBufferCopies.clear();
    _sharedBackBufferHandles.clear();
}

void Dx11wDx12SC::_ReleaseInteropObjects()
{
    _WaitForCopyQueueIdle();
    _ReleaseInteropBackBuffers();

    _lastInteropCopyFenceValue = 0;

    SafeRelease(_dx12SharedFence);
    SafeRelease(_dx11Fence);
    SafeCloseHandle(_dx11FenceEvent);
    SafeCloseHandle(_sharedFenceHandle);

    for (auto& cmdList : _copyCommandLists)
        SafeRelease(cmdList);

    _copyCommandLists.clear();

    for (auto& allocator : _copyAllocators)
        SafeRelease(allocator);

    _copyAllocators.clear();
    _copyAllocatorFenceValues.clear();

    SafeRelease(_copyFence);
    SafeCloseHandle(_copyFenceEvent);
    _copyFenceValue = 1;

    _interopInitialized = false;
}

// The D3D12 swapchain to the game's buffer size, keeping its own count, format and flags, with what ResizeBuffers
// releases first. After a resize of it that failed, or a Present that found it at another size.
bool Dx11wDx12SC::_ResizeFgToReal()
{
    DXGI_SWAP_CHAIN_DESC real {}, fg {};
    if (_real == nullptr || _fgSwapChain == nullptr || FAILED(_real->GetDesc(&real)) ||
        FAILED(_fgSwapChain->GetDesc(&fg)))
        return false;
    if (!_WaitForCopyQueueIdle())
        return false;
    const bool finalImage = AmdPresentExperimental::IsTarget();
    const auto guides = finalImage ? AmdPresentExperimental::LastGuides() : AmdPresentExperimental::Guides {};
    if (finalImage)
        MenuOverlayDx::HoldForResize(true);
    MenuOverlayDx::CleanupRenderTarget(!finalImage, _handle);
    _ReleaseInteropBackBuffers();
    WaitForFgBackBuffers(_fgSwapChain);
    const HRESULT result = _fgSwapChain->ResizeBuffers(0, real.BufferDesc.Width, real.BufferDesc.Height,
                                                       FlipFormat(real.BufferDesc.Format), fg.Flags);
    if (finalImage)
    {
        MenuOverlayDx::CleanupRenderTarget(true, _handle);
        MenuOverlayDx::HoldForResize(false);
    }
    if (FAILED(result))
    {
        LOG_WARN("Dx11wDx12SC: the D3D12 swapchain's resize to {}x{} failed: {:X}", real.BufferDesc.Width,
                 real.BufferDesc.Height, (UINT) result);
        return false;
    }
    _fgSizeDiffers = false;
    State::Instance().scChanged = true;
    return true;
}

void Dx11wDx12SC::_RefreshCachedSwapchainDesc()
{
    _bufferCount = ResolveBufferCount(_real, _real1);
    _bufferFormat = ResolveBufferFormat(_real, _real1);
    // A resize to fewer buffers must not leave the index past the last one.
    _currentFakeIndex = _bufferCount > 0 ? _currentFakeIndex % _bufferCount : 0;
}

// Game recreates its views before the next present, resource tracking and hudfix filter them by swapchain size.
// Factory seeds the global desc from the FG swapchain, keep doing that so format/count/flags stay FG side.
void Dx11wDx12SC::_RefreshGlobalSwapchainDesc()
{
    auto& state = State::Instance();
    if (state.currentSwapchain != this || _fgSwapChain == nullptr)
        return;

    DXGI_SWAP_CHAIN_DESC desc {};
    if (_fgSwapChain->GetDesc(&desc) != S_OK)
    {
        LOG_WARN("Can't get FG swapchain desc!");
        return;
    }

    desc.OutputWindow = state.currentSwapchainDesc.OutputWindow;
    state.currentSwapchainDesc = desc;
}

// D3D11 always renders to buffer 0, the runtime rotates the buffers
UINT Dx11wDx12SC::_GetDx11BackBufferIndexForPresent() const { return 0; }

void Dx11wDx12SC::_AdvanceFakeBackBufferIndex() { _currentFakeIndex = (_currentFakeIndex + 1) % _bufferCount; }
