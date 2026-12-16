# XXMI DLL

**XXMI DLL** is a fork of [3Dmigoto](https://github.com/bo3b/3Dmigoto/), a Direct3D 11 modding tool, developed as part of the **XXMI Project** by the [AGMG Community](https://discord.gg/agmg).

It provides rendering hooks, extensive graphics pipeline state tracking and an extended INI scripting environment. These capabilities make it a core component of the [XXMI Launcher](https://github.com/SpectrumQT/XXMI-Launcher/), enabling modding of XXMI-supported games and other compatible Direct3D 11 applications.

The project builds upon the original 3Dmigoto codebase with extensive architectural changes, performance optimizations, compatibility improvements and new functionality.

## Extended INI Language

XXMI DLL significantly extends the original 3DMigoto INI scripting system with new language constructs, runtime functionality and GPU resource manipulation capabilities.

- **Expressions:** Extended operators, HLSL-style mathematical and procedural functions, binary and enumeration literals.
- **Variables & Command Lists:** Expression-based initialization, locked variables, proxy references, chaining and callbacks.
- **Runtime Parameters:** Frame, draw call, dispatch, timing and FPS information.
- **Commands:** GPU resource readback (`store`), texture snapshots and restoration.
- **Resources:** Resource metadata, hashing, buffer regions, dynamic slot indexing, slot ranges and Stream Output.
- **Pools:** Indexed resource and variable storage with Ring, Static, FIFO and Spatial indexing strategies.
- **Filters:** Content-based texture identification and replacement using dHash, configurable confidence and format restrictions.
- **Input Layouts:** Vertex element format and offset overrides.

**Documentation:** [Expressions](docs/ini-language-extensions/expressions/README.md) · [Variables](docs/ini-language-extensions/variables/README.md) · [Commands](docs/ini-language-extensions/commands/README.md) · [Command Lists](docs/ini-language-extensions/command-lists/README.md) · [Runtime Parameters](docs/ini-language-extensions/parameters/README.md) · [Resources](docs/ini-language-extensions/resources/README.md) · [Input Layouts](docs/ini-language-extensions/input-layouts/README.md) · [Filters](docs/ini-language-extensions/filters/README.md) · [Pools](docs/ini-language-extensions/pools/README.md) · [Examples](docs/ini-language-extensions/examples/README.md)

## Runtime and Compatibility

- Optimized rendering pipeline and resource management.
- Reduced CPU overhead and improved texture override performance.
- Improved compatibility with third-party overlays.
- NVIDIA Smooth Motion support.
- Modernized hooking infrastructure and C++20 support.

## Other Features

* Periodic auto-saving of persistent variables to `d3dx_user.ini` (every minute by default).
* UTF-8 support for file paths and namespaces.

## DirectStorage Texture Loader

This fork integrates Microsoft DirectStorage (`dstorage.dll` / `dstoragecore.dll`) for asynchronous NVMe texture streaming and GDeflate decompression:

- **Async & Multi-Mip Pipelining + UMA CPU-Direct Mode:** Streams single-mip and multi-mip 2D `.dds` / `.gdds` textures. On discrete GPUs (or when `cpu_direct_upload = 0`), uses D3D12 DirectStorage (`kMaxInFlightBatches = 3` ring, reusable events, staging-budget pacing, and hybrid shared-handle/staged uploads). On UMA iGPUs (`cpu_direct_upload = -1` when `gpu_decompression <= 0`), uses a multi-threaded CPU-Direct GDeflate + native `ID3D11Device::CreateTexture2D` pool so multi-core CPUs handle parallel I/O, decompression, and tiling with zero D3D12/staging overhead. On single-threaded D3D11 devices (such as Genshin Impact with `D3D11_CREATE_DEVICE_SINGLETHREADED`), worker threads still perform parallel I/O + GDeflate decoding and safely finalize `CreateTexture2D` on the render thread.
- **Zero-INI Shadow `.gdds` & `gdds_only` Mode:** When `prefer_shadow_gdds = true` (default), requesting `texture.dds` resolves to a sibling `texture.gdds` at INI parse time (as well as load time), so `.dds` files in `Mods/` can be safely deleted after packing without modifying mod `.ini` files. Setting `gdds_only = true` restricts DirectStorage strictly to `.gdds` assets (raw `.dds` falls back directly to DirectXTK).
- **Mip-Skipping (`max_texture_size`) & Hardware Auto-Profiling:** Optionally caps max uploaded mip dimension (e.g. `max_texture_size = 2048`) by skipping top mip levels on mipmapped textures to save UMA/VRAM bandwidth, alongside automatic UMA/dGPU detection and LRU idle eviction.

### Optional `[DirectStorage]` `d3dx.ini` Settings

```ini
[DirectStorage]
enabled = true
async_loading = true
prefer_shadow_gdds = true
gdds_only = false
; 0 = full resolution; e.g. 2048 skips top mip(s) > 2048 on mipmapped textures
max_texture_size = 0
; 0 = auto (32 MB UMA / <=8 GB VRAM, 64 MB dGPU >8 GB)
staging_buffer_mb = 0
; -1 = auto (GPU on dGPU, CPU on UMA iGPU), 0 = CPU only, 1 = force GPU decompression
gpu_decompression = -1
; -1 = auto (ON on UMA when gpu_decompression <= 0), 0 = D3D12 DirectStorage, 1 = force CPU-Direct native D3D11
cpu_direct_upload = -1
; 0 = auto
cpu_decompression_threads = 0
submit_threads = 0
vram_soft_cap_mb = 0
eviction_vram_pct = 78
critical_vram_pct = 88
scene_idle_seconds = 120
priority_idle_seconds = 600
```

### Packing & Mipmapping Mods with `dds2gdds`

Place `dstorage.dll` and `dstoragecore.dll` next to `dds2gdds.exe` (or in `PATH`), then pack `.dds` textures into sibling `.gdds` files (add `--mipmaps` to generate full mipmaps for single-mip textures) or upgrade existing 1-mip `.gdds` files in-place with lossless Mip 0:

```powershell
dds2gdds.exe "C:\Path\To\Mods" --mipmaps --threads 8
dds2gdds.exe "C:\Path\To\Mods" --upgrade-gdds --compression default --threads 12
```

## Building from Source

See [Building XXMI DLL](docs/BUILDING.md) for prerequisites and build instructions.

## Special Thanks

- Chiri, [Bo3b](https://github.com/bo3b), [DarkStarSword](https://github.com/DarkStarSword) — for the monumental work behind the original 3dmigoto.
- [SilentNightSound](https://github.com/SilentNightSound) — for pioneering AGMG D3D modding and introducing foundational GIMI DLL features.
- [SinsOfSeven](https://github.com/SinsOfSeven) — for input on architecture decisions and original source analysis.
- [Satan1c](https://github.com/Satan1c) — for a lot of DLL feature and optimization additions.
- [Nurarihyon](https://github.com/NurarihyonMaou), [Scyll](https://gamebanana.com/members/2644630) — for contributions and optimization insights.
- [Leotorrez](https://github.com/leotorrez) & [Gustav0](https://github.com/Seris0/Gustav0) — for extensive testing and tireless listening to community feedback.
