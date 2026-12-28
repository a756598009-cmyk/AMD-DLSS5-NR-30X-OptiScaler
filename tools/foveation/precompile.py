# precompile.py [--check]: the HLSL string of Foveation.h and OpenNrRrOutputNr.h through Microsoft's D3DCompile into the
# DXBC headers beside them (Wine's compiler gets these shaders wrong or refuses them, by Proton version). Run it after
# any change to the HLSL; --check only compares. Windows.
import ctypes as c, os, re, sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "OptiScaler")
JOBS = (("dlssnr/amd/Foveation.h", "dlssnr/amd/FoveationShaders.h", "AmdPreSr::Foveation",
         ("WarpColour", "WarpGuides", "UnwarpResult")),
        ("upscalers/opennr_rr/OpenNrRrOutputNr.h", "upscalers/opennr_rr/OpenNrRrOutputNrShaders.h", "OpenNrRrOutputNr",
         ("Reduce", "Delta", "History", "Compose")))
fx = c.WinDLL("d3dcompiler_47")
fx.D3DCompile.argtypes = [c.c_char_p, c.c_size_t, c.c_char_p, c.c_void_p, c.c_void_p, c.c_char_p, c.c_char_p, c.c_uint,
                          c.c_uint, c.c_void_p, c.c_void_p]


def blob(p):
    vt = c.cast(c.cast(p, c.POINTER(c.c_void_p))[0], c.POINTER(c.c_void_p))
    data = c.WINFUNCTYPE(c.c_void_p, c.c_void_p)(vt[3])(p)
    return c.string_at(data, c.WINFUNCTYPE(c.c_size_t, c.c_void_p)(vt[4])(p))


def compile_(src, entry):
    code, err = c.c_void_p(), c.c_void_p()
    # D3DCOMPILE_OPTIMIZATION_LEVEL3
    if fx.D3DCompile(src, len(src), b"nr", None, None, entry.encode(), b"cs_5_0", 1 << 15, 0, c.byref(code), c.byref(err)):
        sys.exit(f"{entry}: {blob(err).decode() if err else 'failed'}")
    return blob(code)


stale = 0
for src, out, ns, entries in JOBS:
    hlsl = re.search(r'Shader\[\] = R"\((.*?)\)"', open(os.path.join(ROOT, src), encoding="utf-8").read(), re.S)[1].encode()
    text = f"#pragma once\n// tools/foveation/precompile.py from {os.path.basename(src)}; not edited by hand.\nnamespace {ns}\n{{\n"
    for e in entries:
        code = compile_(hlsl, e)
        rows = [", ".join(f"0x{b:02x}" for b in code[i:i + 19]) for i in range(0, len(code), 19)]
        text += f"inline constexpr unsigned char {e}_cso[] = {{\n    " + ",\n    ".join(rows) + "\n};\n"
    text += f"}} // namespace {ns}\n"
    path = os.path.join(ROOT, out)
    same = os.path.exists(path) and open(path, encoding="utf-8").read() == text
    print(out, "up to date" if same else "differs" if "--check" in sys.argv else "written")
    if not same:
        stale = 1
        if "--check" not in sys.argv:
            open(path, "w", encoding="utf-8").write(text)
sys.exit(stale if "--check" in sys.argv else 0)
