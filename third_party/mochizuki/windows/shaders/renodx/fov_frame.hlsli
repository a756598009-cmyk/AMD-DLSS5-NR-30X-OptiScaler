// DLSSNR-AMD addition (NRSpatialCompression): the packed layout's mapping of a point (fov_map.hlsli), included after the
// program's constants (which end in NR_FOV_CONSTANTS).
#ifndef NR_FOV_FRAME_HLSLI
#define NR_FOV_FRAME_HLSLI

// frame pixels -> network pixels
float2 FovToNet(float2 p) {
  return float2(FovToNet1(p.x, FovA.x, FovA.z, FovB.x, FovB.z, FovC.x, FovC.z, FovD.x, FovD.z, FovE.x, FovE.z, FovF.x),
                FovToNet1(p.y, FovA.y, FovA.w, FovB.y, FovB.w, FovC.y, FovC.w, FovD.y, FovD.w, FovE.y, FovE.w, FovF.y));
}

// network pixels -> frame pixels
float2 FovToFrame(float2 u) {
  return float2(FovToFrame1(u.x, FovA.x, FovA.z, FovB.x, FovB.z, FovC.x, FovC.z, FovD.x, FovD.z, FovE.x, FovE.z, FovF.x),
                FovToFrame1(u.y, FovA.y, FovA.w, FovB.y, FovB.w, FovC.y, FovC.w, FovD.y, FovD.w, FovE.y, FovE.w, FovF.y));
}

#endif
