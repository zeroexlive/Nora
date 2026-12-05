# HdNora Hydra delegate

HdNora is Nora's Hydra render delegate. It registers with Hydra as the
renderer plugin `HdNoraRendererPlugin` (display name **Nora**), so Houdini
Solaris, usdview, and other Hydra hosts can select Nora as the renderer.

## Build

Build Nora against an OpenUSD install that includes imaging (`hd`):

```sh
cmake -S . -B build -DCMAKE_PREFIX_PATH=/path/to/openusd-install
cmake --build build
```

This produces `build/hydra/libhdNora.so` plus `build/hydra/plugInfo.json`.
Point the host at that directory:

```sh
export PXR_PLUGINPATH_NAME=/path/to/nora/build/hydra
```

`cmake --install build` installs both files under
`<prefix>/lib/usd/hdNora/`; use that directory for `PXR_PLUGINPATH_NAME`.

## What it translates

- Mesh prims (topology, points, normals, `st` UVs, display colour, world
  transforms, instance transforms, visibility)
- Camera prims (transform, focal length, apertures)
- Materials: UsdPreviewSurface / standard_surface diffuse colour, emissive,
  roughness, metallic, IOR, opacity
- Lights: dome (environment), distant, sphere, rect, disk, cylinder
- Render settings: `nora:spp` (samples per pixel, default 64) and
  `nora:envIntensity`; Hydra's `convergedSamplesPerPixel` is also honoured
- AOVs: `color` (float/half/unorm8 RGBA) and `depth` (float)

Rendering is Nora's CPU path tracer; each Hydra render pass renders the
full frame at the configured spp and marks the buffers converged.
