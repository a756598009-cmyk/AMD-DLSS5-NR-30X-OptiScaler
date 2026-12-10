#pragma once
#include "Nvngx_DllProxy.h"

// Runtime-loaded DLSSG provider from custom/<name>/dlssg.
class Nvngx_Custom : public Nvngx_DllProxy
{
    std::string _name;
    int _maxFakeFrames = 1;

  protected:
    void LoadLibraries() override final;

  public:
    explicit Nvngx_Custom(std::string name) : _name(std::move(name)) { LoadLibraries(); }
    int getMaxFakeFramesCount() override { return _maxFakeFrames; }
    FGNvngxReplacement getType() override { return FGNvngxReplacement::CustomProvider; }
};
