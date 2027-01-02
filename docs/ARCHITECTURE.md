# BedrockLOD Architecture (`v2.0.0-dev`)

## 1. End-to-End Pipeline

```mermaid
flowchart LR
    LDB["Bedrock LevelDB (Read-Only, Zero LOCK)"] --> CB["ColumnBuilder (64-bit ColumnSpan)"]
    LIVE["Live Client RAM Snapshots (BedrockLodLiveChunkV1)"] --> DB
    HOST["BedrockInjector.dll HostWorldGen + BlockVisualRegistry"] --> GENDB["SQLite WAL + LZ4 (dim_N_gen.sqlite)"]
    CB --> DB["SQLite WAL + LZ4 (lod_cache/<world>/dim_N.sqlite)"]
    DB --> MESH["4-Tier Priority Greedy Mesher (12B LodQuad)"]
    GENDB --> MESH
    MESH --> ARENA["LodGpuArena (Fence-Safe 64/192 MB + 4f Upload Ring)"]
    ARENA --> SHAD["Tier-1 Texel-Snapped D16 Shadow Map (Amortized)"]
    MASK["CSClearNativeMask + CSStampNativeMask (Live Hardware Depth)"] --> TER
    ARENA --> TER["Reverse-Z Horizon Pass (Color + R32F Linear Depth)"]
    SHAD --> TER
    HMAP["Tier-2 512x512 R16 Heightfield Clipmap (4f Ring)"] --> TER
    TER -->|"Co-Loaded Interop (VV & Simple)"| VPT["VibrantPT FinalPostPass (Post-DLSS-RR / FSR / XeSS)"]
    TER -->|"Standalone VV / Simple-Fancy Mode"| VV["CSLodComposite -> deferredHdr / SimpleColor"]
```

## 2. Native-Chunk Visibility Masking (Zero Void Moats)
- `Dimension::mChunkSource` retains chunks in RAM for 3–5 chunks beyond RenderDragon's actual rendered radius and `RenderChunkBuilder::build` has no unrender callback.
- Therefore `LodManager::BuildNativeChunkMask` emits ONLY the `0x80000000u` near-camera (`±2` chunks) loaded-air guard bit; `CSClearNativeMask` seeds subchunk bits strictly within `dCam <= 2`, and `CSStampNativeMask` stamps actual rendered native chunks every frame directly from `nativeOpaqueDepth` + `nativeTranslucentDepth`.
- Result: zero unrendered-chunk void moats when chunks unload, and zero near-camera underground LOD bleed.

## 3. Coexistence Modes
1. **Co-Loaded Interop (`VibrantPT.dll` present, priority `5 -> 10 -> 20`):**
   - Resolves `BedrockHost_QueryApiV1(1)` and `VibrantPT_QueryInteropV1(1)` via `GetModuleHandleW`; installs **zero** competing D3D12, DXGI, camera, chunk, WndProc, or ImGui hooks.
   - Receives unjittered matrices, live `skyZenith`/`skyHorizon`/`cloudParams`, `detectedNativeRenderDistBlocks`, `vramTier`, and `BedrockLodLiveChunkV1` RAM snapshots from `VibrantPT`.
   - Composites at native resolution after DLSS-RR + `CSTranslucent` + `CSGlassComposite` inside `FinalPostPass`.
2. **Standalone Mode (`VibrantPT.dll` absent):**
   - Activates `StandaloneD3D12Hook` (handles `ResizeBuffers` + `ResizeBuffers1`, Vibrant Visuals + Simple/Fancy forward splice, late-injection dummy COM vtable probing for Steam Deck `version.dll`, explicit depth-role tracking, and per-frame fence retirement), `WorldHook`, and `StandaloneOverlay` (`F9`).
   - Automatically detects `LowVram4GB` / `Handheld15W` (Steam Deck / WineGDK) and enforces `<= 96 MB` VRAM cap.

## 4. Core GPU Data Structures
- **`ColumnSpan` (`8 B`):** `yTopBiased` (10b, `+64`), `spanHeight` (10b), `skyLight4` (4b), `blockLight4` (4b), `flags` (4b), `rgb8` (24b), `meta8` (8b).
- **`LodSection` (`64×64` columns):** `DL 0` (`4×4` chunks) through `DL 5` (`128×128` chunks) via interval-merging 2×2 downsampling.
- **`LodQuad` (`12 B`):** Vertex-pulled via `SV_VertexID / 6` from `StructuredBuffer<LodQuad>` (zero index buffer / IA layout), fence-safe retired in `LodGpuArena` using 64-bit fence values.
