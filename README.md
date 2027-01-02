# BedrockLOD (`v2.0.0-dev`)

Standalone native C++20 / D3D12 far-horizon LOD terrain mod (`BedrockLOD.dll` + offline CLI `BedrockLOD-Seeder.exe`) for retail **Minecraft Bedrock `1.26.7101.0`** (`6B1C57C1_149EE000`).

- **Runtime Prerequisite:** Windows 10/11 x64 + **VC++ 2015–2022 x64 Redistributable** (`/MD`, `/EHa`), or **Steam Deck / Linux (WineGDK / Proton)** via `version.dll` proxy (`Handheld15W` / `LowVram4GB` <= 96 MB VRAM budget).
- **Ecosystem (`5 -> 10 -> 20`):** `BedrockInjector.dll` (`5`, `BedrockHostApiV1..V3` + `BlockVisualRegistry`) -> `VibrantPT.dll` (`10`, `BedrockModInteropV1.h`) -> `BedrockLOD.dll` (`20`).

## Key Capabilities
- **Read-Only Live-Safe LevelDB Seeder + Live Client RAM Capture:** Reads `CURRENT`/`MANIFEST`/`*.ldb`/`*.log` with full sharing flags (zero `db/LOCK` touches), state-aware block-palette decoding (`SubChunkPrefix 0x2F` layer 0 + layer 1 liquids, `Data3D 0x2B` biomes, `FinalizedState 0x36`), plus live `BedrockLodLiveChunkV1` RAM snapshots (Realms & local edits) persisted to SQLite WAL + LZ4 (`lod_cache/<world_key>/dim_<id>.sqlite`).
- **64-Bit Multi-Layer Spans (`ColumnSpan`) & 12-Byte Vertex-Pulled `LodQuad`s:** Supports Overworld, Nether ceilings/caverns, oceans + seafloors, glowing distant emitters, and floating End islands.
- **Zero-Lag Hardware Native-Chunk Masking:** `CSClearNativeMask` + `CSStampNativeMask` stamp live rendered native chunks directly from `nativeOpaqueDepth` + `nativeTranslucentDepth` on every frame (with only a `±2` chunk near-camera loaded-air guard), preventing unrendered-chunk void moats without stalling on stale RAM-resident chunks.
- **2-Tier Distant Simple Shadows & Shared Sky/Fog Interop:** Amortized texel-snapped `1024²/2048² D16` shadow map + `512² R16` heightfield clipmap; consumes live `skyZenith`/`skyHorizon`/`cloudParams` from `VibrantPT` via `BedrockModInteropV1` for seamless horizon matching.
- **Standalone & Co-Loaded Modes:** Zero competing D3D12/ImGui hooks when co-loaded with `VibrantPT` (both Vibrant Visuals and Simple Mode); activates `StandaloneD3D12Hook` (Vibrant Visuals + Simple/Fancy forward splice + late-injection dummy COM probe for Steam Deck `version.dll`) + `F9` overlay when `VibrantPT` is disabled.

## Build & Offline Seeding
```powershell
# Full suite build + ABI/dumpbin/staging checks
python ..\BedrockInjector\tools\direct_dev.py build all

# Offline world pre-seeding
.\BedrockLOD-Seeder.exe --list
.\BedrockLOD-Seeder.exe "<world-folder>" --out "<BedrockRuntime>\lod_cache"
```

## Documentation
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — Data pipeline, hardware depth masking, and coexistence modes
- [docs/CONTRACT.md](docs/CONTRACT.md) — Verified C++/HLSL ABI (`LodQuad=12B`, `LodFrameCB=352B`) & safety invariants
- [docs/RESOURCE_BUDGET.md](docs/RESOURCE_BUDGET.md) — RTX 3050 4 GB vs Desktop 8–12 GB+ VRAM/CPU/GPU budgets
