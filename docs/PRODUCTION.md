# Nora in Production: Archviz, VFX, Animation, Product Visualization

This guide maps production workflows to Nora features. Nora is CPU-only
today (GPU planned); Embree, OIDN, OpenVDB, and OpenEXR are used
automatically when installed.

## Archviz

- Interiors: path tracing with light portals, many-light tree sampling,
  ReSTIR reuse, and OIDN denoising.
- **LightMix**: render once, then adjust each light group's color and
  intensity in post (`--lightmix prefix`, or `nora_engine_lightmix`).
- Dressing: scatter (vegetation/props), decals, proxies for placed assets,
  instancing with material overrides.
- Cameras: perspective, ortho (elevations), spherical 360 (tours), fisheye.
- Sun/sky, HDRI environment importance sampling, area lights
  (rect/disk/cylinder), barn-door and cookie filters, shadow linking.

## Product visualization

- Studio area lights, LightMix for relighting without re-rendering,
  turntable sequences (`--frames`), bake camera for UV-space lightmaps,
  multi-layer EXR with Cryptomatte for compositing.

## VFX

- Integrators: PT, BDPT, PSSMLT, MMLT, MNEE/SMS caustics, spectral mode.
- Volumes: homogeneous/heterogeneous media, OpenVDB density, equiangular
  sampling toward analytic lights, overlapping media.
- Hair curves + BSDF, random-walk SSS, nested dielectrics, visibility masks.
- Output: multi-layer/deep EXR (including a multi-sample deep writer API),
  Cryptomatte, LPE passes, OCIO via OpenColorIO when available,
  AOVs (albedo/normal/depth/position/UV/IDs).
- USD (USDA), Alembic (when built against Alembic), and MaterialX import;
  glTF with embedded images and sparse accessors.

## Animation

- Sequences: `--frames START,END -o frame_%04d.exr`.
- Temporal accumulation (`--temporal ALPHA`) reduces flicker.
- Motion blur: per-mesh velocity plus per-vertex deformation blur.
- Network tile rendering for farm distribution
  (`--tile-server` / `--tile-client`, see docs/API.md).

## Integration

- Embed via the public C API (`libnora_api`, docs/API.md).
- Drive `nora-cli` from render managers; exit codes are pipeline-friendly.
- Blender add-on in `integrations/blender/`.
- Hydra render delegate (HdNora, `integrations/hydra/`) for Houdini Solaris,
  usdview, and other Hydra hosts, when built against OpenUSD imaging.
- USD stages (USDA/USDC/USD, including composition) import through OpenUSD
  when Nora is built against it; Alembic `.abc` through the Alembic library.
- Any application can connect to a tile server over TCP.

## Known limits (honest list)

- No GPU backend yet.
- USDC/USD composition and the HdNora Hydra delegate require building
  against OpenUSD (imaging for Hydra); without it, USDA subset import is the
  supported USD path. Alembic import requires building against Alembic.
- HdNora translates mesh/camera/material/light prims and renders color/depth
  AOVs; basis curves (hair material), volumes (homogeneous medium), and UsdUVTexture diffuse maps are mapped.
- MaterialX covers standard_surface/open_pbr_surface plus the documented
  base-colour node graph, not the full MaterialX specification.
- OCIO uses OpenColorIO when available and otherwise falls back to a
  gamma/matrix subset; LPE covers RD/RS/TD/TS event classification.
- Static Embree traversal shares instance source geometry. Expanded
  instance triangles are retained for the built-in BVH/shading/editing and
  used by Embree as fallback for motion, nested instances, or edited
  instance relationships.
