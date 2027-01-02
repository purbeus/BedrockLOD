# BedrockLOD C++/HLSL & Cross-Mod Interop Contract (`v2.0.0-dev`)

## 1. Automated ABI Enforcement (`tools/check_abi.py`)
Verified automatically before every build (`[BedrockLOD ABI OK]`):
- **`LodQuad`:** `12 bytes` (`3 × uint32_t`) — `LodTypes.h` ↔ `mod/shaders/lod_common.hlsli` (`word1[14..17]=blockLight4`, `word1[29]=directEmissive`, `word1[30]=coolLight`).
- **`LodFrameCBData`:** `352 bytes` (`16-byte` aligned) — `HorizonRenderer.h` ↔ `LodFrameCB` (`b0`) in `mod/shaders/lod_common.hlsli` (includes shared `skyZenith`, `skyHorizon`, `cloudParams`, fog, and atmosphere vectors).
- **`BedrockLodLiveColV1`:** `16 bytes` POD (`BedrockLodLiveChunkV1` carries `cols[256]`).
- **`BedrockHostApiV1.h`:** Byte-identical across `BedrockInjector`, `VibrantPT`, and `BedrockLOD`.
- **`BedrockModInteropV1.h`:** Byte-identical between `VibrantPT` and `BedrockLOD`.

## 2. `BedrockModInteropV1` & `BedrockHostApiV1` Contract
- **Deterministic Load Order:** `5 -> 10 -> 20` (`BedrockInjector.dll -> VibrantPT.dll -> BedrockLOD.dll`).
- **Host Exports:**
  - `BedrockHost_QueryApiV1(uint32_t requestedAbiVersion)` & `BedrockInjector_QueryHostApiV3(uint32_t)` (`BedrockInjector.dll`)
  - `VibrantPT_QueryInteropV1(uint32_t requestedAbiVersion)` (`VibrantPT.dll`)
- **Standalone & WineGDK / Handheld15W Support:** `StandaloneD3D12Hook` supports both Vibrant Visuals and Simple/Fancy forward compositing, late-injection COM vtable probing for Steam Deck `version.dll` proxy loading, and `LowVram4GB` / `Handheld15W` VRAM capping (`<= 96 MB`).
- **`RecordLodPasses` Output Resource States:**
  - `out->lodColor`: `R11G11B10_FLOAT` (`LowVram4GB`) or `R16G16B16A16_FLOAT` (`Desktop`), guaranteed in `D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE`.
  - `out->lodLinearDepth`: `R32_FLOAT` linear camera distance in blocks (`0.0f` = no hit), guaranteed in `D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE`.
- **Cross-DLL UI Safety:** `OnDrawImGuiSection(void*, const BedrockLodUiApiV1*)` uses pure-C callbacks backed by `VibrantPT`'s single ImGui context (zero cross-DLL CRT or `ImGuiContext` sharing).

## 3. Retail Bedrock `1.26.7101.0` (`6B1C57C1_149EE000`) Safety Invariants
- Built with `clang-cl` C++20 (`/MD`, `/EHa`, release `.pdb`), **4** HLSL compute/graphics shaders (`mod/shaders/*.hlsl`) + `lod_common.hlsli`.
- `BedrockOffsets.cpp` parses `"structs"` reliably from `offsets.json`; all memory probes guarded by `VirtualQuery` + SEH (`g_BedrockLodSehProbeDepth`).
- `BedrockLevelDbReader` opens files strictly read-only with `FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE` (zero `db/LOCK` touches) and parses runtime block states & palettes.
- `LodGpuArena` tracks per-allocation GPU fence retirement before freeing/reusing quad spans; `alphaTag` uses `uint64_t` (immune to 4 GB wraparound).
- All runtime writes confined to AppContainer-writable `BedrockRuntime\logs\` and `BedrockRuntime\lod_cache\`.
