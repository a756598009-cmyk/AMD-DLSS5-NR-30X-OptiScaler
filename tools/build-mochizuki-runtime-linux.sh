#!/usr/bin/env bash
# Build MochizukiNrRuntime.dll alone on Linux with clang-cl and an xwin-splatted MSVC CRT + Windows SDK, for testing
# under Proton. The DLL part of build-mochizuki-runtime.cmd with the same flags; the dlssnr-amd\ shaders are not built
# (an installed copy is reused).
# Needs: clang-cl, lld-link, llvm-lib, llvm-readobj, glslang, Vulkan headers (VK_HEADERS, default /usr/include),
# XWIN (default ~/.local/share/xwin-sdk) and a Windows vulkan-1.dll to make the import library from (VULKAN_DLL, for
# example a Proton prefix's windows/system32/vulkan-1.dll).
set -euo pipefail
cd "$(dirname "$0")/.."

OUT=${1:-exports/mochizuki-runtime-linux}
UP=third_party/mochizuki
OBJ=$OUT/obj
RT=OptiScaler/dlssnr/backend/mochizuki_runtime
VK_HEADERS=${VK_HEADERS:-/usr/include}
VULKAN_DLL=${VULKAN_DLL:?set VULKAN_DLL to a Windows vulkan-1.dll}
XWIN=${XWIN:-$HOME/.local/share/xwin-sdk}
# build-mochizuki-runtime.cmd pins glslang 16.5.0; another version may embed different (still valid) SPIR-V.
GLSLANG=${GLSLANG:-glslang}
[ -d "$XWIN/VC/Tools/MSVC" ] && [ -d "$XWIN/Windows Kits/10/Include" ] ||
  { echo "no MSVC CRT + Windows SDK at $XWIN (xwin splat --output $XWIN), or set XWIN" >&2; exit 1; }
"$GLSLANG" --version 2>/dev/null | grep -q '16\.5\.0' ||
  echo "note: $("$GLSLANG" --version 2>/dev/null | head -1) is not the pinned glslang 16.5.0" >&2
VC=$(ls -d "$XWIN"/VC/Tools/MSVC/* | sort -V | tail -1)
SDKV=$(ls "$XWIN/Windows Kits/10/Include" | sort -V | tail -1)
SDKI="$XWIN/Windows Kits/10/Include/$SDKV"
SDKL="$XWIN/Windows Kits/10/Lib/$SDKV"
mkdir -p "$OBJ/rdna3_probe" "$OBJ/vk"

# Only the Vulkan headers, never the rest of the Linux include tree.
ln -sfn "$VK_HEADERS/vulkan" "$OBJ/vk/vulkan"
[ -d "$VK_HEADERS/vk_video" ] && ln -sfn "$VK_HEADERS/vk_video" "$OBJ/vk/vk_video"

# vulkan-1.lib from the DLL's exports (the Vulkan SDK's import library is Windows-only).
{
  echo "LIBRARY vulkan-1.dll"
  echo "EXPORTS"
  llvm-readobj --coff-exports "$VULKAN_DLL" | sed -n 's/^ *Name: \(vk[A-Za-z0-9_]*\)$/  \1/p'
} >"$OBJ/vulkan-1.def"
llvm-lib /nologo /machine:x64 /def:"$OBJ/vulkan-1.def" /out:"$OBJ/vulkan-1.lib"

SYS=(--target=x86_64-pc-windows-msvc -fuse-ld=lld /imsvc "$VC/include" /imsvc "$SDKI/ucrt" /imsvc "$SDKI/um"
     /imsvc "$SDKI/shared" /imsvc "$SDKI/winrt")
# As build-mochizuki-runtime.cmd sets them.
NR_DEFINES=(/DNR_GEMM_WIDE_MT=64 /DNR_GEMM_WIDE_NT=256 /DNR_GEMM_PROJ_MT=32 /DNR_GEMM_PROJ_NT=128
  /DNR_PROJW_MIN_TOKENS=768 /DNR_GEMM_REMAP_HOST=1 /DNR_FFWD_WGW=4 /DNR_FFWD_GMAJOR=1 /DNR_UPSVIEW_VEC=1
  /DNR_REPACK_VEC=1 /DNR_WIDE_UPS_MASK=7 /DNR_PERSIST_DF=1 /DNR_DS_FUSE=15 /DNR_DECUPS_VEC=16 /DNR_DECQ_SMALL=1
  /DNR_PERSIST_DS_MASK=7 /DNR_PERSIST_UPS_MASK=7 /DNR_REPACK_FOLD=1 /DNR_STRAG_PCT=25 /DNR_PERSIST_ONE_MASK=6
  /DNR_NOISE_FIELD=1 /DNR_FFWD_FM2_MIN_TOKENS=2560 /DNR_POST_ALPHA=1 /DNR_TCHAIN_TILES=1)
CFLAGS=(/nologo /std:c++20 /O2 /EHsc /MT /utf-8 /bigobj /W3 /wd4244 /wd4267 /wd4305 /wd4018 /DNOMINMAX
  /D_CRT_SECURE_NO_WARNINGS /DNDEBUG /DNR_INT4=1 -Wno-everything)
INCLUDES=(/I "$OBJ/vk" /I "$UP/windows/src/core" /I "$RT/compat" /I OptiScaler/dlssnr/backend/lmxxf_runtime)
MZI=(/DvkCreateComputePipelines=mzi_vkCreateComputePipelines /DvkCreateShaderModule=mzi_vkCreateShaderModule
  /DvkCreateDescriptorSetLayout=mzi_vkCreateDescriptorSetLayout /DvkCreatePipelineLayout=mzi_vkCreatePipelineLayout
  /DvkCreatePipelineCache=mzi_vkCreatePipelineCache /DvkDestroyPipelineCache=mzi_vkDestroyPipelineCache)

# The SPIR-V arrays nr_runtime.cpp and mz_rdna3.cpp embed.
for s in acc32 acc16 fraga fragb halves kswap; do
  "$GLSLANG" --target-env vulkan1.3 --vn "mzr3_probe_$s" -o "$OBJ/rdna3_probe/$s.h" "$RT/rdna3_probe/$s.comp" >/dev/null
done
"$GLSLANG" --target-env vulkan1.3 --vn mz_stage_stats -o "$OBJ/stage_stats.h" "$UP/windows/src/core/stage_stats.comp" >/dev/null
"$GLSLANG" --target-env vulkan1.3 --vn mz_seq_scrub -o "$OBJ/seq_scrub.h" "$UP/windows/src/core/seq_scrub.comp" >/dev/null

cc() { local src=$1; shift; echo "  CC  $src"; clang-cl "${SYS[@]}" "${CFLAGS[@]}" "$@" /c "$src" /Fo"$OBJ/$(basename "${src%.cpp}").obj"; }
cc "$UP/windows/src/core/nr_runtime.cpp" "${NR_DEFINES[@]}" "${MZI[@]}" "${INCLUDES[@]}" /I "$OBJ" &
cc "$UP/windows/src/core/nr_native_plan.cpp" "${INCLUDES[@]}" &
cc "$UP/windows/src/core/nr_renodx.cpp" "${INCLUDES[@]}" &
cc "$RT/mz_interpose.cpp" "${INCLUDES[@]}" &
cc "$RT/MochizukiNrRuntime.cpp" "${INCLUDES[@]}" /DLMXXF_NR_RUNTIME_EXPORTS &
cc "$RT/mz_rdna3.cpp" "${INCLUDES[@]}" /I "$OBJ/rdna3_probe" &
fail=0; for j in $(jobs -p); do wait "$j" || fail=1; done
[ $fail = 0 ] || { echo "FAIL: compile"; exit 1; }

echo "  LD  $OUT/MochizukiNrRuntime.dll"
lld-link /nologo /DLL /OUT:"$OUT/MochizukiNrRuntime.dll" \
  "$OBJ"/{MochizukiNrRuntime,mz_interpose,mz_rdna3,nr_runtime,nr_native_plan,nr_renodx}.obj \
  "$OBJ/vulkan-1.lib" d3d12.lib shell32.lib bcrypt.lib \
  /libpath:"$VC/lib/x64" /libpath:"$SDKL/um/x64" /libpath:"$SDKL/ucrt/x64"
echo "BUILD_OK $OUT/MochizukiNrRuntime.dll"
