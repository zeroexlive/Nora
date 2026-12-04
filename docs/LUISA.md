# Luisa-inspired development

Nora's next development slices are guided by the algorithms implemented in the
[LuisaGroup](https://github.com/LuisaGroup) projects:

- [LuisaCompute](https://github.com/LuisaGroup/LuisaCompute) is a high-performance
  rendering *framework* on stream architectures: an embedded C++ DSL, a unified
  runtime, and CUDA / DirectX / Metal / CPU backends. It is not itself a Monte
  Carlo renderer.
- [LuisaRender](https://github.com/LuisaGroup/LuisaRender) is the Monte Carlo
  renderer built on LuisaCompute, and is where the rendering algorithms live:
  integrators, samplers, surfaces, media, environments, filters and cameras as
  separate plugins over a shared pipeline.

Nora stays a dependency-free C99 CPU renderer. The point of the exercise is to
port the *algorithms*, in Nora's own code and idiom, not to take a dependency on
LuisaCompute or copy LuisaRender code (LuisaCompute is Apache-2.0, LuisaRender is
BSD-3-Clause; Nora is MIT). Each slice must land with tests that check the
estimator, not just that it runs: pdfs integrate to one, sampling distributions
match their pdfs, and new integrators agree with the existing path tracer / MLT
on a shared scene.

## Algorithm inventory

What LuisaRender implements, and where Nora stands:

| Area | LuisaRender | Nora |
|---|---|---|
| Integrators | mega / wavefront path tracing, PSSMLT, photon mapping (`megapm`), gradient path tracing (`gpt`), volumetric path tracing (`mega_volume_path`, `mega_vpt`), direct, normal, AOV | PT with NEE + MIS, PSSMLT with LuisaRender-style Gaussian mutation and Kelemen MIS splat weights. No BDPT/MMLT, photon mapping, GPT, volumes or AOVs yet |
| Samplers | independent, Sobol, padded Sobol, Z-Sobol, PMJ02BN, tile-shared | Independent (PCG32); MLT primary sample space |
| Surfaces | matte, plastic, metal, glass, mirror, Disney, layered, mix, null | Lambert, conductor, dielectric, plastic (diffuse under GGX coat), OSL closures. No Disney/layered |
| Media | homogeneous, vacuum, null; Henyey-Greenstein phase | None |
| Environments | spherical (importance sampled), directional, grouped, combined, null | Constant colour; spherical map, importance sampled (this slice) |
| Lights / light samplers | diffuse area lights, uniform light sampler | Emissive triangles, power-weighted CDF, plus environment |
| Filters | box, triangle, Gaussian, Mitchell, Lanczos-sinc | Box (single-pixel splat) |
| Cameras | pinhole, thin lens, orthographic | Pinhole, thin lens |
| Spectra | sRGB, hero wavelength, RGB-to-spectrum uplift | RGB, hero wavelength spectral with Jakob-Hanika uplift |
| Shapes | mesh, instance, sphere, loop subdivision | Triangles, instances (transformed meshes) |
| Textures | image, checkerboard, constant, scale/multiply/concat/swizzle, bump-to-normal, Nishita sky | Image (bilinear), OSL texture/noise; no MIP filtering or normal maps |

## Slice 1: spherical environment map (done)

LuisaRender's spherical environment resamples the emission texture into a fixed
2048 x 1024 weight map of luminance x sin(theta), builds a marginal (row) alias
table and one conditional (column) alias table per row, and samples directions
from them with directional pdf `p(u,v) / (2 pi^2 sin(theta))` for MIS.

Nora's version (`src/core/scene.c`):

- Equirectangular map (HDR/PNG/JPEG) plus the existing constant environment,
  which are added; an intensity multiplier and a yaw rotation around +Y.
  Top row is +Y, centre column faces +Z, u increases toward +X.
- The weight map is capped at 1024 x 512 (CPU build/sample cost), and source
  texels are box-averaged into it so a small bright sun in a large HDR map is
  not lost by point sampling. Radiance is read from the full-resolution map
  with bilinear filtering, u wrapping and v clamped at the poles.
- The constant environment's luminance is folded into the weights, so one
  distribution and one pdf describe the sum.
- Next event estimation samples the environment from the alias tables; paths
  that reach the environment by BSDF sampling use the same pdf in the power
  heuristic. Sample consumption per vertex is unchanged, so PSSMLT primary
  sample vectors keep their meaning.
- Scene files store `environment_map {path, intensity, rotation}`; the CLI
  takes `--env-map/--env-intensity/--env-rotation`; the GUI Render Settings
  panel loads a map and adjusts intensity/rotation; the map file is a
  hot-reload dependency and part of the scene hash (checkpoint safety).
- Tests (`env` suite): pdf integrates to one over the sphere, samples land in
  the bright texel of a one-texel map with matching pdfs, rotation moves the
  bright texel, and a uniform map renders like the same constant environment
  in both PT and MLT.

Known limits: selection between mesh lights and the environment is still a
fixed probability (0.25 when both exist) rather than power-based, and there is
no directional/grouped environment or Nishita sky yet.

## Candidate next slices

The phased plan that now governs this work (high-performance MLT in RGB and
spectral, realtime solid/material and progressive rendered viewport, paper
references and per-phase gates) is [MLT-ROADMAP.md](MLT-ROADMAP.md). Phase 1
of that plan adopted LuisaRender's PSSMLT Gaussian small-step mutation
(`sigma * sqrt(n_small)`, default sigma 0.005) and Kelemen MIS splat weights,
and upgraded the edit viewport to material preview shading. The remaining
Luisa-inspired slices, in rough order of value for Nora's current shape:

1. **Low-discrepancy sampler for PT** (Sobol / Z-Sobol / PMJ02BN): the preview
   and plain path tracer converge faster at low spp. Needs care with the
   per-row seeding and with dimension count (a path consumes up to ~85
   dimensions), plus checkpoint/scene-file plumbing for the sampler choice.
2. **Homogeneous medium + volumetric path tracing**: distance sampling,
   transmittance on shadow rays, Henyey-Greenstein phase sampling, in both PT
   and PSSMLT. The largest single feature gap against LuisaRender.
3. **Disney / layered surface**: a principled material over the existing lobe
   machinery, with scene-file, GUI and MTL mapping.
4. **Reconstruction filters** (triangle/Gaussian/Mitchell/Lanczos): weighted
   splatting in PT and MLT, with the film normalisation to match.
5. **AOV / normal / direct integrators**: cheap once the film can carry extra
   channels; useful for denoising and debugging.
6. **BDPT, then MMLT over it**: already Nora's stated roadmap item; LuisaRender
   does not ship BDPT, so this one is Nora-led.
7. **Photon mapping / gradient path tracing**: research integrators; only after
   the above, and only with agreement tests against PT/MLT.

Wavefront (stream) scheduling is the one Luisa idea that does not transfer
directly: it exists to feed GPUs, and Nora has no GPU backend. If Nora ever
grows one, LuisaCompute itself, rather than its algorithms, becomes the
reference.
