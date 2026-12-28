ANR (Apex Neural Rendering) frame generation provider

Place the ANR provider DLL here:
  custom\ANR\dlssg\nvngx_dlssg.dll

OptiScaler 1.0.0 already discovers custom DLSSG providers dynamically.
After the DLL is present, select Frame Generation output = DLSSG / FlipMeter,
then choose “ANR 帧生成” in the replacement/provider list.

The game must have its own frame generation path enabled where the game/provider
requires it. This folder contains no ANR binary; obtain that DLL from the
project's official distribution and keep its accompanying license.
