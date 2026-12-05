# Nora API Guide

Nora can be used three ways:

1. **Embed it** — link the public C API (`libnora_api`, header
   `include/nora/nora.h`) into your own application.
2. **Drive the CLI** — `nora-cli` renders scenes, sequences, tiles, LightMix
   passes, bakes, and AOVs from scripts and render managers.
3. **Connect over TCP** — a tile server (`--tile-server`) renders tiles for
   remote clients (`--tile-client`), so a farm or another application can
   distribute frames across machines.

The Blender add-on in `integrations/blender/` uses route 2.

---

## 1. Embedding Nora (C API)

### Building

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
# produces build/libnora_api.so (or .dylib / .dll) and build/nora-cli
```

Optional dependencies are detected automatically and reported at runtime:
Embree (traversal), OpenImageDenoise (OIDN), OpenVDB (volumes), OpenEXR
(multi-layer/deep/Cryptomatte EXR). Everything degrades gracefully when a
dependency is absent.

### Hello, Nora

```c
#include "nora/nora.h"
#include <stdio.h>

int main(void) {
    nora_engine *e = nora_engine_create();
    printf("Nora %s (embree=%d, oidn=%d)\n", nora_api_version(),
           nora_api_has_feature("embree"), nora_api_has_feature("oidn"));

    if (nora_engine_load(e, "cornell") != 0) {   /* or scene.nora / model.gltf */
        printf("load failed: %s\n", nora_engine_error(e));
        return 1;
    }
    nora_engine_set_size(e, 1280, 720);
    nora_engine_set_spp(e, 256);
    nora_engine_set_integrator(e, NORA_API_PT);
    nora_engine_set_denoise_oidn(e, 1);

    if (nora_engine_render_to_file(e, "out.exr") != 0) {
        printf("render failed: %s\n", nora_engine_error(e));
        return 1;
    }
    nora_engine_destroy(e);
    return 0;
}
```

Compile with:

```sh
cc -Iinclude hello.c -Lbuild -lnora_api -Wl,-rpath,$PWD/build -o hello
```

A runnable copy is in `examples/api_hello.c`.

### Concepts

- **Engine** (`nora_engine`): one renderer instance holding one scene and
  its render settings. Create as many as you need; each is independent.
  An engine is not thread-safe — use one engine per thread.
- **Scene**: loaded from `.nora` (Nora scene file), `.obj`, `.stl`, `.ply`,
  `.off`, `.gltf`, `.glb`, `.usda`/`.usd`, or the built-ins `cornell` and
  `cornell-glass`. Additional meshes can be imported into the loaded scene.
- **Settings**: size, samples per pixel, threads, integrator
  (`NORA_API_PT`, `NORA_API_MLT`, `NORA_API_BDPT`, `NORA_API_MMLT`), seed,
  spectral mode, OIDN denoising, ReSTIR, motion-blur shutter, camera type
  (0 perspective, 1 ortho, 2 spherical 360, 3 fisheye).
- **Output**: linear HDR float RGB (`width*height*3`), or files in
  PNG / EXR / PFM chosen by extension.

### Function reference

| Function | Purpose |
|---|---|
| `nora_api_version()` | Version string, e.g. `"0.3.0"` |
| `nora_api_has_feature(name)` | 1/0 for `"embree"`, `"oidn"`, `"openvdb"`, `"openexr"` |
| `nora_engine_create/destroy` | Engine lifecycle |
| `nora_engine_error(e)` | Last error message (empty when none) |
| `nora_engine_load(e, path)` | Load scene (formats above) |
| `nora_engine_import_mesh(e, path)` | Add a mesh file to the scene |
| `nora_engine_load_materialx(e, path)` | Apply `.mtlx` materials by name |
| `nora_engine_load_volume(e, path, scale)` | OpenVDB density volume |
| `nora_engine_set_size/spp/threads` | Resolution, samples, parallelism |
| `nora_engine_set_integrator` | PT / MLT / BDPT / MMLT |
| `nora_engine_set_seed` | Deterministic sampling seed |
| `nora_engine_set_spectral` | Spectral transport on/off |
| `nora_engine_set_denoise_oidn` | OIDN denoise after render |
| `nora_engine_set_restir` | ReSTIR direct-light reuse |
| `nora_engine_set_shutter` | Motion blur shutter fraction |
| `nora_engine_set_camera_type` | Perspective/ortho/spherical/fisheye |
| `nora_engine_render(e, rgb)` | Render into your float buffer |
| `nora_engine_render_to_file(e, path)` | Render to PNG/EXR/PFM |
| `nora_engine_bake(e, rgb)` | Bake lighting into UV space |
| `nora_engine_lightmix(e, groups, max, passes)` | Per-light-group passes |

All functions returning `int` return 0 on success (lightmix returns the
pass count) and -1 on failure, with `nora_engine_error` describing why.

### LightMix through the API

```c
int groups[16];
float *passes = malloc(sizeof(float) * 3 * W * H * 17);
int npass = nora_engine_lightmix(e, groups, 16, passes);
/* passes[0] = base (env + emissive); passes[i+1] = group groups[i].
 * Final image = base + sum(weight_i * pass_i), per channel. */
```

### Calling from other languages

The API is plain C, so FFI works everywhere: Python `ctypes`, Rust `bindgen`,
C# P/Invoke, Go `cgo`, Node `koffi`. Example (Python):

```python
import ctypes
nora = ctypes.CDLL("build/libnora_api.so")
nora.nora_engine_create.restype = ctypes.c_void_p
e = nora.nora_engine_create()
nora.nora_engine_load(e, b"cornell")
nora.nora_engine_set_size(e, 512, 512)
nora.nora_engine_render_to_file(e, b"out.png")
nora.nora_engine_destroy(e)
```

---

## 2. CLI integration

`nora-cli scene [options] -o out.exr` — run `nora-cli --help` for the full
list. Highlights for pipelines:

- Sequences: `--frames 1,240 -o frame_%04d.exr --temporal 0.5`
- Tiles: `--tiles 4,4` in-process, `--tile X,Y,W,H` single worker tile
- LightMix: `--lightmix prefix` writes `prefix-base.pfm` + group passes
- Bake: `--bake -o bake.exr`
- AOVs: `--aov prefix`, `--aov-exr file.exr` (multi-layer + Cryptomatte),
  `--deep-exr file.exr`, `--lpe-pass 'C<RD>L=direct.pfm'`
- Denoise: `--oidn`; colour: `--ocio config.ocio`
- Volumes/materials: `--volume fog.vdb --medium ...`, `--materialx look.mtlx`

Exit code is 0 on success, non-zero with a message on stderr otherwise, so
render managers can treat it like any other renderer binary.

## 3. Network tile rendering

```sh
# worker machine (scene must be reachable there):
nora-cli scene.nora --width 1920 --height 1080 --spp 256 --tile-server 9999
# client:
nora-cli scene.nora --width 1920 --height 1080 --tile-client 192.168.1.10:9999 -o out.exr
```

Protocol: client sends one line `x y w h\n`; server replies with
`width*height*3` little-endian float32 linear RGB for the full frame with
only that tile rendered. Any application can speak this protocol directly.

## 4. Blender

See `integrations/blender/README.md`. The add-on registers Nora as a render
engine, exports the scene, and invokes `nora-cli`.

## 5. Production notes

- Nora is CPU-only today (GPU is planned). Embree traversal and OIDN are
  used automatically when present.
- Deterministic for a fixed seed and thread count.
- Linear HDR output; tone mapping is applied only for PNG.
