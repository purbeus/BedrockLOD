# BedrockLOD

Standalone native C++20 / D3D12 far-horizon LOD terrain mod (`BedrockLOD.dll` + offline CLI `BedrockLOD-Seeder.exe`) for **retail Minecraft Bedrock `1.26.7101.0`** (PE key `6B1C57C1_149EE000`).

**Runtime Prerequisite:** Windows 10/11 x64 + **Microsoft Visual C++ 2015–2022 x64 Redistributable** (built with `/MD` and `/EHa`).

## Ecosystem Links

- **[BedrockInjector](../BedrockInjector)** — Shared Host API runtime (`BedrockInjector.dll`, priority `5`), multi-mod CLI injector (`BedrockInjector.exe`), & Win32 GUI launcher (`BedrockLauncher.exe`).
- **[VibrantPT](../VibrantPT)** — Standalone DXR 1.1 path-tracing engine (`VibrantPT.dll`, priority `10`), co-loaded seamlessly via `BedrockModInteropV1`.
- **[BedrockLOD](../BedrockLOD)** — This repository (`BedrockLOD.dll`, priority `20` + `BedrockLOD-Seeder.exe`).

## Key Features

- **Priority Live-Safe Read-Only LevelDB Seeder + Live Client RAM Capture:** Reads `CURRENT`, `MANIFEST-*`, `.ldb` SSTables, and `.log` WALs using `FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE` (zero `db/LOCK` touches), supporting raw (`0x00`), Zlib (`0x02`), and raw Deflate (`0x04`) blocks, v8/v9 `SubChunkPrefix` (`0x2F`) layer 0 + layer 1 waterlogged liquids, `Data3D` (`0x2B`) 3D paletted biomes, and `FinalizedState` (`0x36`). Also ingests live `BedrockLodLiveChunkV1` RAM snapshots (Realms + local builds/torches) directly into `DL0` and cascades `DL1..DL4` into persistent `lod_cache/<world_key>/dim_<id>.sqlite` (with `remote_<sanitizedLevelName>` Realm caching).
- **Multi-Layer 64-bit Vertical Spans (`ColumnSpan`, 8 B/span):** Overworld, Nether ceilings/caverns, oceans + seafloors, overhangs, glowing distant emitters/torches, and floating End islands stored in crash-safe per-world per-dimension SQLite WAL + LZ4 databases (`lod_cache/<world_key>/dim_<id>.sqlite` and `dim_<id>_gen.sqlite`).
- **2-Tier Distant Simple Shadows (ON by Default):**
  - **Tier 1:** Texel-snapped amortized orthographic sun shadow map (`1024×1024 D16` on 4 GB tier, `2048×2048 D16` on Desktop) with 4-tap rotated PCF (`0.00 ms` steady-state!).
  - **Tier 2:** Camera-centered `512×512 R16_UNORM` (`0.5 MB`) horizon-wide heightfield raymarch + column skylight & macro-AO.
- **Zero-Breakage `VibrantPT` Coexistence (`BedrockModInteropV1`) & `BedrockHostApiV1`:** Deterministic injection priority **`5 -> 10 -> 20`** (`BedrockInjector.dll -> VibrantPT.dll -> BedrockLOD.dll`). Automatically detects `VibrantPT.dll` (`VibrantPT_QueryInteropV1`) and composites after DLSS-RR inside `FinalPostPass` (zero competing D3D12/ImGui hooks, zero DLSS-RR marbling!). Runs standalone on Vibrant Visuals `CMD[70]` when `VibrantPT` is disabled.
- **Variable Render Distance & RTX 3050 4 GB Tier:** Automatically tracks live native render distance (`6..64+` chunks), exposes `32..512` chunk LOD distance, and enforces the `LowVram4GB` (`<= 96 MB` subtotal / `128 MB` hard cap) budget automatically or via `4 GB Laptop Simulation Mode`.

## Resource Budget Summary (RTX 3050 Laptop 4 GB vs Desktop 8–12 GB+)

See [docs/RESOURCE_BUDGET.md](docs/RESOURCE_BUDGET.md) for full subsystem breakdowns.

| Allocation | LowVram4GB Tier (`1080p`, `R_native=10ch`, `R_lod=96–128ch`) | Desktop 8–12 GB+ Tier (`4K`, `R_native=26ch`, `R_lod=256–512ch`) |
| :--- | :--- | :--- |
| Quad Arena (`12 B/quad`) | `64.0 MB` (~5.59M quads) | `192.0 MB` (~16.7M quads) |
| Staging Upload Ring (4f) | `16.0 MB` (`4 MB/frame`) | `32.0 MB` (`8 MB/frame`) |
| Color + Reverse-Z Depth + Linear Depth | `15.8 MB` (`R11G11B10F` + `D32F` + `R32F` @ 1080p) | `63.3 MB` (`RGBA16F` + `D32F` + `R32F` @ 4K) |
| Distant Shadow + Heightfield Clipmap | `4.0 MB` (`1024² D16` + `512² R16` + 4f ring) | `10.0 MB` (`2048² D16` + `512² R16` + 4f ring) |
| **BedrockLOD Subtotal VRAM** | **`<= 96 MB` (Cap: `128 MB`)** | **`~300 MB` (Cap: `384 MB`)** |
| **Combined Total VRAM (Bedrock + VV + DLSS-RR + VibrantPT + BedrockLOD)** | **`~2,240 MB / 3,500 MB`** | **`~3,800–4,500 MB`** |

## Building & Offline Seeding

```powershell
# Build BedrockLOD.dll and BedrockLOD-Seeder.exe
xmake f -P mod -p windows -a x64 -m release -y
xmake build -P mod

# List local Bedrock saves and pre-seed a world offline
.\BedrockLOD-Seeder.exe --list
.\BedrockLOD-Seeder.exe "<path-to-world-folder>" --out "<path-to-BedrockRuntime>\lod_cache"
```
