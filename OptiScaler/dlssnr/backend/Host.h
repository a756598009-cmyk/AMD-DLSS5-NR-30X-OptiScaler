#pragma once
#include "../amd/AmdPreSr.h"
#include <string>

namespace DlssNr::Backend
{
// Methods AmdBridge already calls on the live Daniel host. New ABI fields for lmxxf
// are not added here; this increment only isolates the call sites.
class Host
{
  public:
    virtual ~Host() = default;
    virtual ID3D12Resource* Record(ID3D12GraphicsCommandList*, const AmdPreSr::Frame&, const AmdPreSr::Settings&) = 0;
    virtual int PendingListIndex(UINT, ID3D12CommandList* const*) const = 0;
    virtual void Submitting(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*) = 0;
    virtual void TraceBoundary(const std::string&) = 0;
    virtual void Submitted(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*) = 0;
    virtual bool Shutdown() = 0;
    // Called from the process-exit hook while the game's other threads still run. A host that cannot tear down
    // safely there overrides this and leaves its resources to the OS.
    virtual void OnProcessExit() { Shutdown(); }
    virtual void InvalidateHistory() = 0;
    virtual std::string Status() const = 0;
    // The first pass's answer of the last Record that asked for it (Settings::firstPass), readable as its result is;
    // null when the runtime gave none.
    virtual ID3D12Resource* FirstPass() const { return nullptr; }
    // The runtime's own status line (network time, build state), or empty when the host has none.
    virtual std::string RuntimeStatus() const { return {}; }
    virtual bool GraphicsRestartNeeded(UINT activePasses) const = 0;
    // [DlssNr] ReserveAtStart: build what a width x height frame of `format` needs before the first one comes. True
    // when it is built or building; false when refused or not offered (the first frame then starts NR as before).
    virtual bool Reserve(UINT width, UINT height, DXGI_FORMAT format) { return false; }
    // Frees the network and its session while no frame is pending; the next Record starts a new one. True when freed.
    virtual bool ReleaseNetwork() { return false; }
};
} // namespace DlssNr::Backend
