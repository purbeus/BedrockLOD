# Resource Budget & Minimum-Spec Contract (RTX 3050 Laptop 4 GB)

This document defines the hard VRAM, RAM, CPU, GPU, and Disk budgets enforced across **`VibrantPT`** and **`BedrockLOD`** on retail Minecraft Bedrock `1.26.7101.0` (`6B1C57C1_149EE000`).

---

## 1. Target Minimum Hardware Profile

- **GPU:** NVIDIA GeForce RTX 3050 Laptop GPU **4 GB GDDR6** (Ampere GA107, 16 SMs / 16 Gen-2 RT Cores, 192 GB/s, 40–60 W TGP).
- **Safe DXGI Local VRAM Ceiling:** **`3,500 MB`** (leaves ~596 MB for Windows 11 DWM & driver paging headroom).
- **Auto-Activation Trigger:** Automatically activates `LowVram4GB` tier whenever DXGI reports `DedicatedVideoMemory <= 5120 MB` (or `DXGI_QUERY_VIDEO_MEMORY_INFO::Budget <= 5120 MB`).
- **Desktop Validation Toggle:** **`4 GB Laptop Simulation Mode`** in both `VibrantPT` (`F8` -> Performance) and `BedrockLOD` (`F9` / `F8 -> BedrockLOD` tab) forces the exact `LowVram4GB` pool sizes, `1024²` shadow map, `64 MB` quad arena, and `R11G11B10_FLOAT` LOD color target on desktop hardware for direct budget testing.

---

## 2. Exact VRAM Allocation Table

| Subsystem / Allocation | 4 GB Laptop Tier (`1080p` DLSS-RR Perf `960×540`, `R_native=10ch`, `R_lod=96–128ch`) | 8–12 GB+ Desktop Tier (`4K` DLSS-RR Perf `1920×1080`, `R_native=26ch`, `R_lod=256–512ch`) |
| :--- | :--- | :--- |
| **Bedrock Base + VV G-Buffers + DWM** | `~1,550 MB` (`10ch` native) | `~2,400–3,000 MB` (`26ch` native) |
| **NVIDIA Streamline DLSS-RR** | `~250 MB` (`960×540 -> 1080p`) | `~550 MB` (`1920×1080 -> 4K`) |
| **`VibrantPT` Core (Chunk Pool + TLAS + SHaRC + LightTree + Aux)** | **`<= 340 MB`** (`64/32/8/2 MB` pool @ `<= 12ch`, `4,096` TLAS cap, `16 MB` BLAS free pool, `32 MB` SHaRC, `33 MB` LightTree/Top4, `16 MB` BlockID, `~80 MB` aux/post) | `~550–650 MB` (`160/80/16/2 MB` pool, `8,192` TLAS cap, `48 MB` BLAS free pool, 4K aux/post) |
| **`BedrockLOD` Quad Arena (`12 B/quad`)** | **`64.0 MB`** (~5.59M greedy quads) | `192.0 MB` (~16.7M greedy quads) |
| **`BedrockLOD` Staging Upload Ring (3f)** | **`12.0 MB`** (`4 MB/frame` cap) | `24.0 MB` (`8 MB/frame` cap) |
| **`BedrockLOD` Color + Reverse-Z + Linear Depth** | **`15.8 MB`** (`R11G11B10_FLOAT` 7.9 MB + `D32_FLOAT` 7.9 MB @ 1080p; + R32F depth) | `63.3 MB` (`R16G16B16A16_FLOAT` + `D32_FLOAT` + `R32_FLOAT` @ 4K) |
| **`BedrockLOD` Distant Shadow + Heightfield Clipmap** | **`2.5 MB`** (`1024² D16` 2.0 MB + `512² R16` 0.5 MB) | `8.5 MB` (`2048² D16` 8.0 MB + `512² R16` 0.5 MB) |
| **`BedrockLOD` Metadata / CBs / Indirect** | **`<= 1.5 MB`** | `<= 3.0 MB` |
| **`BedrockLOD` Subtotal VRAM** | **`<= 96 MB` (Hard Cap: `128 MB`)** | **`~290 MB` (Hard Cap: `384 MB`)** |
| **Combined Total VRAM (All Active)** | **`~2,240 MB / 3,500 MB`** (**> 1.2 GB safety margin**) | `~3,800–4,500 MB` |

---

## 3. Frame-Time, CPU, RAM & Disk Budgets

| Metric | 4 GB Laptop Tier | Desktop 8–12 GB+ Tier | Enforcement Mechanism |
| :--- | :--- | :--- | :--- |
| **`BedrockLOD` GPU Frame Time** | **`<= 1.0 ms` @ 1080p** (`0.35 ms` raster + `0.25 ms` comp + `0.00–0.25 ms` amortized shadow) | **`<= 0.7 ms` @ 4K** | Vertex-pulled 12 B quads, Reverse-Z early-Z, amortized shadow map (`>32m` / `>0.35°` trigger) |
| **`BedrockLOD` CPU Render-Thread** | **`<= 0.25 ms/frame`** | **`<= 0.25 ms/frame`** | Worker pool `min(4, cores/2)` @ `BELOW_NORMAL`; bounded per-frame GPU upload (`<= 6` sections on 4GB) |
| **`BedrockLOD` System RAM / SQLite** | **`<= 384 MB` RAM** | **`<= 1,024 MB` RAM** | `PRAGMA cache_size=-16000` (~16 MB), max 512 desired sections + LRU GPU/CPU eviction |
| **Disk Footprint (`lod_cache/`)** | ~10–15 MB per 1,000 chunks (`DL 0..6` LZ4) | ~10–15 MB per 1,000 chunks (`DL 0..6` LZ4) | SQLite WAL (`PRAGMA journal_mode=WAL`) inside AppContainer-writable `BedrockRuntime\lod_cache\` |

---

## 4. Live Telemetry Verification

In-game (`F9` or `F8 -> BedrockLOD` tab), `BedrockLOD` displays live:
- `BedrockLOD VRAM: <used> / <tier cap> MB` and `DXGI Local: <used> / <budget> MB`
- `Quads`, `Rendered / Cached Sections`, `Detected R_native -> Target R_lod`
- `CPU submit ms`, `Seeder queue depth`, and `Seeded chunks total`
