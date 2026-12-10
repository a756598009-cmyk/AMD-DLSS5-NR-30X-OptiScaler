#pragma once
// ffx_blob_decompress.h (FidelityFX SDK 2.4 Vulkan backend) inflates blobs that start with its compression magic. The
// Optical Flow SPIR-V of gen_ffx_opticalflow.ps1 -Spirv is never compressed, so miniz itself is left out.
typedef unsigned char mz_uint8;
typedef unsigned long mz_ulong;
#define MZ_OK 0
inline int mz_uncompress(unsigned char*, mz_ulong*, const unsigned char*, mz_ulong) { return -3; }
