# BedrockLOD C++/HLSL & Cross-Mod Interop Contract

## 1. Automated ABI Enforcement (`tools/check_abi.py`)

Verified automatically in `mod/xmake.lua` before every build:
- **`LodQuad`**: `12 bytes` (`3 × uint32_t`) — `LodTypes.h` ↔ `mod/shaders/lod_common.hlsli` (`word1[14..17]=blockLight4`, `word1[29]=directEmissive`, `word1[30]=coolLight`).
- **`LodFrameCBData`**: `256 bytes` (`16-byte` aligned) — `HorizonRenderer.h` ↔ `LodFrameCB` (`b0`) in `mod/shaders/lod_common.hlsli`.
- **`BedrockLodLiveColV1`**: `16 bytes` pure-C POD (`BedrockLodLiveChunkV1` carries `cols[256]`) — nullable `OnLiveChunkSnapshot` guarded by `structSize`.
- **`BedrockHostApiV1.h`**: Byte-for-byte identical across `BedrockInjector`, `VibrantPT`, and `BedrockLOD`.
- **`BedrockModInteropV1.h`**: Byte-for-byte identical between `VibrantPT/mod/src/interop/BedrockModInteropV1.h` and `BedrockLOD/mod/src/interop/BedrockModInteropV1.h`.

## 2. `BedrockModInteropV1` & `BedrockHostApiV1` ABI

- Deterministic Load Order: **`5 -> 10 -> 20`** (`BedrockInjector.dll -> VibrantPT.dll -> BedrockLOD.dll`).
- Host Exports:
  - `extern "C" __declspec(dllexport) const BedrockHostApiV1* BedrockHost_QueryApiV1(uint32_t requestedAbiVersion)`
  - `extern "C" __declspec(dllexport) const VibrantPtInteropHostV1* VibrantPT_QueryInteropV1(uint32_t requestedAbiVersion)`
- Resource State Contract on `RecordLodPasses` Return:
  - `out->lodColor`: `R11G11B10_FLOAT` (`LowVram4GB`) or `R16G16B16A16_FLOAT` (`Desktop`), linear HDR at `0.37x` VibrantPT interop scale (or configurable standalone exposure), guaranteed in `D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE`.
  - `out->lodLinearDepth`: `R32_FLOAT` linear camera distance in blocks (`0.0f` = no LOD hit), guaranteed in `D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE`.
- Cross-DLL ImGui Safety: `OnDrawImGuiSection(void* userData, const BedrockLodUiApiV1* ui)` emits UI controls through pure-C function pointers backed by `VibrantPT`'s single ImGui DX12 context — zero cross-DLL CRT allocator or `ImGuiContext` sharing.

## 3. Retail Bedrock `1.26.7101.0` (`6B1C57C1_149EE000`) Safety Invariants

- Built with `clang-cl` C++20 (`/MD`, `/EHa`, release `.pdb`s); requires **Microsoft Visual C++ 2015–2022 x64 Redistributable**.
- All memory probes wrapped with `VirtualQuery` (`IsReadableUserMemory`) + SEH (`__try/__except`) with `g_BedrockLodSehProbeDepth` lock-free VEH bypass.
- Zero `db/LOCK` touches in `BedrockLevelDbReader` (strictly `FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE`, epoch-keyed TLS block cache).
- All runtime writes strictly confined to AppContainer-writable `BedrockRuntime\logs\` and `BedrockRuntime\lod_cache\`.
- Module pinning (`GET_MODULE_HANDLE_EX_FLAG_PIN`), immortal heap singletons, and `RtlDllShutdownInProgress` teardown guard for clean Alt+F4 exits.
