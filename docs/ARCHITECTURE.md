# BedrockLOD Architecture

## 1. End-to-End Pipeline

```mermaid
flowchart LR
    LDB["Bedrock LevelDB (Read-Only, Zero LOCK)"] --> CB["ColumnBuilder (64-bit ColumnSpan)"]
    LIVE["Live Chunk/Block Events"] --> CB
    CB --> DB["SQLite WAL + LZ4 (lod_cache/<world>/dim_N.sqlite)"]
    DB --> MESH["Worker Pool Greedy Mesher (12B LodQuad)"]
    MESH --> ARENA["LodGpuArena (64/192 MB + 3f Upload Ring)"]
    ARENA --> SHAD["Tier-1 Texel-Snapped D16 Shadow Map (Amortized)"]
    ARENA --> TER["Reverse-Z Horizon Pass (Color + R32F Linear Depth)"]
    SHAD --> TER
    HMAP["Tier-2 512x512 R16 Heightfield Clipmap"] --> TER
    TER -->|"Co-Loaded Interop"| VPT["VibrantPT FinalPostPass (Post-DLSS-RR)"]
    TER -->|"Standalone VV Mode"| VV["CSLodComposite -> VV CMD[70] deferredHdr"]
```

## 2. Coexistence Modes

1. **Co-Loaded Interop Mode (`VibrantPT.dll` present):**
   - `BedrockLOD.dll` loads second (priority `20` after `VibrantPT.dll` priority `10`).
   - Resolves `VibrantPT_QueryInteropV1(1)` via `GetModuleHandleW(L"VibrantPT.dll")`.
   - Installs **zero** competing D3D12, DXGI, camera, chunk, WndProc, or ImGui hooks.
   - Receives unjittered camera/environment matrices, `detectedNativeRenderDistBlocks`, `vramTier`, chunk/block notifications, and command-list recording callbacks directly from `VibrantPT`.
   - Composites at native output resolution **after DLSS-RR + `CSTranslucent` + `CSGlassComposite`** inside `FinalPostPass` (before bloom, exposure, tonemapping, and DitherTracer post-DLSS stylization) with zero DLSS-RR marbling.
2. **Standalone Mode (`VibrantPT.dll` absent):**
   - Installs `StandaloneD3D12Hook` (targeting Vibrant Visuals `deferredHdr` `R11G11B10_FLOAT` at `CMD[70]`), `WorldHook` (`LevelRendererCamera::$render`, `$preRenderUpdate`, `RenderChunkBuilder::build`, `Dimension::$onBlockChanged`), and `StandaloneOverlay` (`F9` ImGui).

## 3. Data & GPU Structures

- **`ColumnSpan` (`8 bytes`):** `yTopBiased` (10b, `+64`), `spanHeight` (10b), `skyLight4` (4b), `blockLight4` (4b), `flags` (4b: Solid/Water/Foliage/Emissive), `rgb8` (24b), `meta8` (8b).
- **`LodSection` (`64×64` columns):** `DL 0` (`64×64` blocks = `4×4` chunks) through `DL 6` (`4096×4096` blocks) via 2×2 interval-merging downsampling.
- **`LodQuad` (`12 bytes`):** Vertex-pulled in VS via `SV_VertexID / 6` from `StructuredBuffer<LodQuad>` (zero index buffer, zero IA layout).
