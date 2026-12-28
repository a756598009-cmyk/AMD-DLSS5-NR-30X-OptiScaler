// DLSSNR-AMD addition (NRSpatialCompression, peripheral compression): the network's grid is the frame packed - a band
// around the centre at the working scale, the periphery compressed toward the frame's edges, each axis on its own
// (nr_renodx.hpp spatial_layout; the mapping of OptiScaler DLSS-NR's SpatialCompression, as wilsjo2_spatial.comp has it).
// Only programs built with NR_FOVEATE include this (here: the constants and the mapping's arithmetic; fov_frame.hlsli,
// included after the program's constants, the mapping of a point); every other build is unchanged.
//
// The layout: six float4 after the program's own constants (NR_FOV_CONSTANTS), per axis a (0 x, 1 y):
//   FovA  band centre x, y (frame pixels); work centre x, y (network pixels)
//   FovB  half span x, y on the negative side; on the positive side (frame pixels)
//   FovC  the band's fraction of the half span, negative x, y; positive x, y
//   FovD  the band and its periphery's fraction of the half span (the work fraction), the same order
//   FovE  the periphery's compression, the same order (the density at the frame's edge is its square)
//   FovF  network pixels per raw work pixel x, y (the working scale); unused, unused
// Coordinates are continuous: pixel edges at integers, centres at + 0.5. Within the band the network's density is FovF
// (the working scale); it falls smoothly to FovF * compression^2 at the frame's edge.
#ifndef NR_FOV_MAP_HLSLI
#define NR_FOV_MAP_HLSLI

#define NR_FOV_CONSTANTS float4 FovA; float4 FovB; float4 FovC; float4 FovD; float4 FovE; float4 FovF;

float FovPackRadius(float r, float c, float w, float k) {
  if (w >= 1.0 || c >= 1.0 || r <= c) return r;
  if (r > 1.0) return w + (r - 1.0) * (k * k);
  const float t = (r - c) / (1.0 - c);
  return c + (w - c) * t / (k + (1.0 - k) * t);
}

float FovUnpackRadius(float r, float c, float w, float k) {
  if (w >= 1.0 || c >= 1.0 || r <= c) return r;
  if (r > w) return 1.0 + (r - w) / (k * k);
  const float y = (r - c) / (w - c);
  const float t = k * y / (1.0 - (1.0 - k) * y);
  return c + (1.0 - c) * t;
}

// frame -> network, one axis
float FovToNet1(float x, float band, float work, float span_neg, float span_pos, float c_neg, float c_pos,
                float w_neg, float w_pos, float k_neg, float k_pos, float scale) {
  const float d = x - band;
  const bool pos = d >= 0.0;
  const float span = pos ? span_pos : span_neg;
  const float r = FovPackRadius(abs(d) / span, pos ? c_pos : c_neg, pos ? w_pos : w_neg, pos ? k_pos : k_neg);
  return work + (pos ? 1.0 : -1.0) * scale * span * r;
}

// network -> frame, one axis
float FovToFrame1(float u, float band, float work, float span_neg, float span_pos, float c_neg, float c_pos,
                  float w_neg, float w_pos, float k_neg, float k_pos, float scale) {
  const float d = u - work;
  const bool pos = d >= 0.0;
  const float span = pos ? span_pos : span_neg;
  const float r = FovUnpackRadius(abs(d) / (scale * span), pos ? c_pos : c_neg, pos ? w_pos : w_neg,
                                  pos ? k_pos : k_neg);
  return band + (pos ? 1.0 : -1.0) * span * r;
}

#endif
