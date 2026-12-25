#!/usr/bin/env python3
"""
BedrockLOD Automated C++/HLSL ABI Guard (tools/check_abi.py)
Verifies LodQuad (12 B), LodFrameCB (256 B), and BedrockModInteropV1.h byte-parity with VibrantPT.
"""

import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
HLSL_COMMON = REPO_ROOT / "mod" / "shaders" / "lod_common.hlsli"
CPP_LOD_TYPES = REPO_ROOT / "mod" / "src" / "lod" / "LodTypes.h"
CPP_HORIZON = REPO_ROOT / "mod" / "src" / "render" / "HorizonRenderer.h"
INTEROP_LOD = REPO_ROOT / "mod" / "src" / "interop" / "BedrockModInteropV1.h"
INTEROP_VPT = REPO_ROOT.parent / "VibrantPT" / "mod" / "src" / "interop" / "BedrockModInteropV1.h"
HOST_API_LOD = REPO_ROOT / "mod" / "src" / "interop" / "BedrockHostApiV1.h"
HOST_API_VPT = REPO_ROOT.parent / "VibrantPT" / "mod" / "src" / "interop" / "BedrockHostApiV1.h"
HOST_API_INJ = REPO_ROOT.parent / "BedrockInjector" / "src" / "host" / "BedrockHostApiV1.h"

HLSL_SIZES = {
    "uint": 4, "int": 4, "float": 4,
    "uint2": 8, "int2": 8, "float2": 8,
    "uint3": 12, "int3": 12, "float3": 12,
    "uint4": 16, "int4": 16, "float4": 16,
    "float4x4": 64,
}


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def hlsl_block_bytes(text: str, kind: str, name: str) -> int:
    m = re.search(rf"{kind}\s+{re.escape(name)}\s*(?::\s*register\([^)]*\))?\s*\{{(.*?)\}};", text, flags=re.S)
    if not m:
        raise RuntimeError(f"Missing HLSL {kind} {name}")
    off = 0
    for stmt in m.group(1).split(";"):
        s = re.sub(r"\b(?:row_major|column_major)\s+", "", stmt.strip())
        if not s:
            continue
        fm = re.match(r"(\w+)\s+\w+$", s)
        if not fm:
            raise RuntimeError(f"Unparsed HLSL field in {name}: {s!r}")
        sz = HLSL_SIZES[fm.group(1)]
        if kind == "cbuffer":
            if sz >= 16:
                off = (off + 15) & ~15
            elif (off % 16) + sz > 16:
                off = (off + 15) & ~15
        off += sz
    if kind == "cbuffer":
        off = (off + 15) & ~15
    return off


def main() -> int:
    errors = []
    hlsl_txt = strip_comments(HLSL_COMMON.read_text(encoding="utf-8"))
    quad_sz = hlsl_block_bytes(hlsl_txt, "struct", "LodQuad")
    cb_sz = hlsl_block_bytes(hlsl_txt, "cbuffer", "LodFrameCB")

    if quad_sz != 12:
        errors.append(f"HLSL LodQuad size {quad_sz} != 12")
    if cb_sz != 304:
        errors.append(f"HLSL LodFrameCB size {cb_sz} != 304")

    if CPP_LOD_TYPES.is_file():
        t = CPP_LOD_TYPES.read_text(encoding="utf-8")
        if "static_assert(sizeof(LodQuad) == 12u" not in t:
            errors.append("C++ LodQuad static_assert(12u) missing")

    if CPP_HORIZON.is_file():
        t = CPP_HORIZON.read_text(encoding="utf-8")
        if "static_assert(sizeof(LodFrameCBData) == 304u" not in t:
            errors.append("C++ LodFrameCBData static_assert(304u) missing")

    if INTEROP_LOD.is_file() and INTEROP_VPT.is_file():
        b_interop = INTEROP_LOD.read_bytes()
        if b_interop != INTEROP_VPT.read_bytes():
            errors.append("BedrockModInteropV1.h diverged between BedrockLOD and VibrantPT!")
        interop_txt = b_interop.decode("utf-8", errors="replace")
        if ("struct BedrockLodLiveSpanV1" not in interop_txt or
            "BEDROCK_LOD_LIVE_MAX_SPANS" not in interop_txt or
            "subchunkMask" not in interop_txt or
            "OnLiveChunkSnapshot" not in interop_txt):
            errors.append("BedrockModInteropV1.h missing multi-span BedrockLodLiveSpanV1 / BedrockLodLiveChunkV1!")
    else:
        errors.append("Missing BedrockModInteropV1.h in BedrockLOD or VibrantPT!")

    if HOST_API_LOD.is_file() and HOST_API_VPT.is_file() and HOST_API_INJ.is_file():
        b_lod = HOST_API_LOD.read_bytes()
        if b_lod != HOST_API_VPT.read_bytes() or b_lod != HOST_API_INJ.read_bytes():
            errors.append("BedrockHostApiV1.h diverged across BedrockInjector / VibrantPT / BedrockLOD!")
    else:
        errors.append("Missing BedrockHostApiV1.h in one or more repos!")

    if errors:
        for e in errors:
            print(f"[ABI ERROR] {e}", file=sys.stderr)
        return 1

    print(f"[BedrockLOD ABI OK] LodQuad={quad_sz}B, LodFrameCB={cb_sz}B, BedrockModInteropV1+BedrockHostApiV1 parity=OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
