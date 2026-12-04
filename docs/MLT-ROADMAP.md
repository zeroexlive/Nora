# High-performance MLT and realtime viewport roadmap

Nora's target is a high-performance Metropolis light transport renderer that is
equally correct in RGB and spectral mode, with a 3D viewport that has both a
solid/material realtime preview (in the spirit of Blender Eevee's rasterized
PBR viewport) and a progressive ray-traced preview (in the spirit of KeyShot's
product-visualization workflow), converging to the same unbiased MLT result.

The algorithm reference is [LuisaRender](https://github.com/LuisaGroup/LuisaRender)
on [LuisaCompute](https://github.com/LuisaGroup/LuisaCompute) (see
[LUISA.md](LUISA.md)): LuisaCompute is the stream-architecture framework,
LuisaRender is where the Monte Carlo algorithms live. Nora ports algorithms in
its own dependency-free C99 code; it does not copy Luisa code or take a Luisa
dependency. Scientific papers are the other reference, and each phase below
names the ones it is based on.

## Principles

- **Correctness before speed.** Every estimator change must agree with the
  existing path tracer / MLT on a shared scene, in both RGB and spectral mode,
  before any performance claim. Pdfs integrate to one; sampling distributions
  match their pdfs.
- **Equal time, not equal samples.** Phases are judged by RMSE against a
  converged reference at equal wall-clock time, plus mutations/s and acceptance
  statistics. A faster mutation that explores worse is not a win.
- **RGB / spectral parity.** A feature is not done until it works in both
  modes. Spectral mode is hero-wavelength (Wilkie et al. 2014) with
  Jakob-Hanika uplift; wavelength is a primary-sample dimension in MLT, and
  dispersive interfaces collapse the path onto the hero wavelength.
- **Two viewport tiers, one scene.** Solid/material preview is rasterized and
  approximate; rendered preview is progressive path tracing / MLT and exact.
  They share materials, environment and camera, so what you preview is what
  converges.
- **No silent bias.** Biased realtime techniques (temporal reuse, denoising,
  screen-space effects) live in the preview tier and are labelled as such; the
  final MLT render stays unbiased.

## Where Nora stands

- Integrator: Kelemen-style primary sample space MLT (PSSMLT) over a
  unidirectional path tracer with next event estimation and MIS; plain PT as
  preview/fallback. No BDPT, manifold, guiding, volumes or AOVs yet.
- Colour: RGB and hero-wavelength spectral, including dispersion.
- Environment: constant colour plus importance-sampled equirectangular map
  (LuisaRender-style alias tables, slice 1 in [LUISA.md](LUISA.md)).
- Viewport: software rasterizer with flat per-triangle shading, z-buffer,
  wireframe, selection highlight and ID picking; progressive PT/MLT render
  mode. No interpolated normals/UVs, textures, shadows or screen-space
  effects in solid mode yet.
- Baseline measured 2026-12-04 on this VM (2 threads, Cornell glass,
  128x128, 32 mutations/pixel, 20k bootstrap): RGB 1.98 s at 65.6%
  acceptance, spectral 2.47 s at 64.2% acceptance. These numbers are for
  relative comparison on the same machine, not absolute claims.

## Phases

### Phase 0 - Measurement and correctness harness

Benchmark scenes that isolate each transport difficulty (diffuse Cornell,
glass/caustics, glossy interreflection, environment-lit, dispersive prism,
many lights, textured/normal-mapped), converged references from high-sample
PT, and reporting of equal-time RMSE, mutations/s, large/small-step
acceptance, and viewport frame time. Deterministic seeds; smoke versions in
CI. Nothing else in this roadmap can be judged without this.

Gate: every later phase reports before/after on the same scenes and machine.

### Phase 1 - MLT core efficiency and material viewport (started)

LuisaRender's PSSMLT differs from Nora's original Kelemen sampler in two ways
that transfer directly to CPU:

- **Gaussian small-step mutation**: one normal sample per coordinate with
  effective sigma `sigma * sqrt(n_small)` for a coordinate untouched for
  `n_small` iterations (LuisaRender default `sigma = 0.005`), instead of
  replaying up to 32 exponential perturbations. Cheaper per mutation and
  stale coordinates relax toward uniform instead of staying concentrated.
- **Kelemen MIS splat weights** (Kelemen & Szirmay-Kalos 2001, as used by
  LuisaRender): proposed/current contributions are weighted by
  `(a + large) / (I/b + p_large)` and `(1 - a) / (I_old/b + p_large)`
  instead of `a/I` and `(1-a)/I_old`, which reduces the variance large steps
  inject into dark pixels.

Plus the plumbing to tune it: `sigma` in settings, scene files, CLI
(`--sigma`), GUI and checkpoints (checkpoint v2; v1 checkpoints still load,
with their film rescaled into the new splat units), and large/small-step
acceptance statistics in the CLI and stats API.

Viewport, first step toward an Eevee-style material preview: per-pixel
interpolated normals and UVs (perspective-correct), base-colour textures,
GGX specular with Schlick Fresnel from a key light, environment ambient and
reflection from the constant colour / environment map, and the environment
as the viewport background. Picking, depth, wireframe and selection behaviour
are unchanged.

Gate: PT/MLT agreement in RGB and spectral, checkpoint resume exactness,
raster picking/depth tests, equal-time comparison on the Phase 0 scenes.

### Phase 2 - Realtime viewport depth

Shadow maps for the key light and emissive-area approximations, GTAO-style
ambient occlusion, screen-space reflections/refraction with environment
fallback, temporal antialiasing, bloom and tone mapping shared with the
render output, and light probes for indirect diffuse. In parallel, decide
the GPU path: CUI already presents through OpenGL where available, so a
raster PBR backend can sit behind the same viewport API with the software
rasterizer as fallback. Target: 60 fps solid/material preview at 1080p on a
discrete GPU; the software path keeps a documented frame budget instead of
pretending to be realtime at any scene size.

Gate: viewport frame-time report on the benchmark scenes; material preview
matches final-render colours for diffuse/conductor/dielectric test spheres
within a stated tolerance.

Status: implemented on the software rasterizer. Deferred G-buffer, 512x512
key-light shadow map with 3x3 PCF and normal-offset bias, half-resolution
horizon-based (GTAO-style) AO, screen-space reflections plus a refraction
offset for dielectrics with environment-probe fallback (the environment
radiance in the normal/mirror direction is the probe; local probe grids are
deferred to the GPU backend), bloom, ACES tone mapping, and Halton-jitter
TAA accumulating up to 16 frames while the camera is still (any camera,
scene or option change resets it). Each effect toggles in the View menu.
GPU decision: CUI presents through OpenGL but exposes no raster pipeline,
so the software rasterizer stays behind the viewport API for now; a GPU
backend slots in behind the same API when CUI exposes one. Software frame
budget, measured on the VM (Cornell glass, 640x480, all effects):
about 110-160 ms/frame single-threaded under VM load, reported by the raster test. That is
an editing preview, not 60 fps; the material-colour match gate against
final renders is not yet measured.

### Phase 3 - BDPT and multiplexed MLT

The largest algorithmic step. Bidirectional path tracing with light subpaths
and all connection strategies, then multiplexed MLT over it (Hachisuka,
Kaplanyan & Dachsbacher 2014): the connection strategy becomes part of the
Markov chain state, chains run at fixed path depth, and MIS weights guide
which technique each chain explores. This is what makes glossy/caustic
transport converge where PSSMLT over unidirectional PT stalls. Spectral mode
needs wavelength-aware pdfs for every strategy, including the environment
and emissive-triangle selection probabilities (which also become power-based
here, replacing the fixed 0.25 environment probability).

Gate: equal-time RMSE vs Phase 1 PSSMLT on glossy and caustic scenes, RGB and
spectral; BDPT alone agrees with PT on diffuse scenes.

Status: implemented. BDPT with all (s,t) connection strategies, balance
-heuristic MIS weights from a pdf-ratio walk over the full path, direct
light view (s=1,t=1) and t=1 camera splats; delta vertices stop the walk
and cannot be connection endpoints. Environment starts feed s=0/s=1 only;
mesh-light vs environment selection is power-based (clamped 0.05..0.95).
MMLT makes the strategy a primary-sample coordinate with a short-path
prior (probability proportional to 0.55^(s+t)) and generates subpaths only
as long as the strategy needs. Depth capped at 16 for BDPT/MMLT.
Agreement on the diffuse Cornell box (mean luminance): PT 0.1358, BDPT
0.1360, BDPT spectral 0.1351, MMLT 0.1396 at test settings. Equal-time
(5 s, Cornell glass 64x64, RMSE vs a 2048-spp PT reference, VM): PT 0.048,
BDPT 0.075, PSSMLT 0.082, MMLT 0.091. So BDPT beats PSSMLT at equal time
on the glass scene but PT still wins there, and MMLT does not yet beat
PSSMLT; its per-mutation cost and technique prior are the obvious next
optimisations. The gate is therefore only partly met.

### Phase 4 - Manifold caustics and dispersion

Manifold next event estimation (Hanika, Droske & Fascione 2015) for caustics
through one specular interface, then specular manifold sampling (Zeltner,
Georgiev & Jakob 2020) for unbiased high-frequency caustics and glints,
including SDS paths. Manifold exploration mutations (Jakob & Marschner 2012)
as an MLT proposal. Spectral mode is where this pays off most: the manifold
constraint is wavelength-dependent through the IOR, so dispersive caustics
need the hero-wavelength treatment carried through the Newton solve.

Gate: caustic/prism reference scenes; SMS biased variant labelled and off by
default in final renders.

Status: MNEE implemented in PT/MLT for chains of up to six smooth specular
interfaces (dielectric transmission/reflection, conductor reflection),
seeded by the straight connection, Newton half-vector solve in tangent
coordinates, numeric transfer Jacobian |d(omega_0)/d(light point)| for the
MIS pdf against BSDF sampling, hero-wavelength IOR in spectral mode.
Equal-time Cornell glass (5 s, 64x64, RMSE vs 2048-spp PT reference):
PT 0.048 -> 0.033 with MNEE, PSSMLT 0.082 -> 0.071; PT+MNEE mean channel
value 0.129 vs reference 0.128. SMS seed sampling implemented as a
biased variant, off by default (`--sms`): when the straight MNEE seed
fails, a random specular seed point starts the Newton chain; Cornell
glass mean agrees with MNEE within 0.1% at ~4x cost. Longer chains
(up to six interfaces) implemented: a stacked-glass-spheres test crosses
four interfaces (stats report the longest successful chain) and PT+MNEE
mean agrees with BDPT within ~6% at 64 spp. Not yet: rough specular,
MNEE inside BDPT/MMLT, manifold
exploration MLT mutations, and a dedicated prism/dispersion reference
scene. BSDF-sampled caustic paths are not MIS-weighted against MNEE
(rare-event double count, small bias).

### Phase 5 - Guiding, resampling and gradient domain

Practical path guiding (Muller, Gross & Novak 2017, SD-tree) to learn
incident-radiance distributions for PT and for MLT bootstrap proposals.
ReSTIR PT / GRIS (Lin et al. 2022) for the realtime rendered preview tier
only, where temporal reuse bias is acceptable and labelled. Gradient-domain
rendering (Lehtinen et al. 2013; Manzi et al. 2014; Kettunen et al. 2015)
with screened Poisson reconstruction as an optional final-render mode.

Gate: each technique must beat its Phase 3/4 baseline at equal time on the
scenes it claims to help, and not regress the others beyond noise.

Status: path-guiding slice implemented (opt-in `--guiding`, PT only):
8^3 spatial grid, 16x8 directional bins, training on a discarded first
slice (20% of time / 25% of samples), guide frozen for the rendered
estimator, 50/50 guide/BSDF mixture with exact mixture pdfs including
NEE MIS. Mean agrees with PT/reference within noise (0.121 vs 0.121 on
diffuse Cornell), but equal-time RMSE does not beat PT there (0.019-0.026
vs 0.012 at 5 s, 64x64): NEE already handles direct light and the coarse
guide plus training overhead costs more than it saves on this scene.
Gate not met. Guiding upgraded to 32x16 directional bins with cosine
product distribution (guide x BSDF-lobe proxy, exact product pdfs):
Cornell 64 spp RMSE guiding 0.050 -> 0.045, Sobol+guiding 0.027; still
does not beat Sobol alone (0.025) on diffuse Cornell. Sobol sampler (`--sobol`, digital-shift scrambled) and
variance-guided adaptive sampling (`--adaptive`, weight-corrected
reallocation after a uniform quarter budget) implemented for PT: Cornell
64 spp RMSE vs 2048-spp reference uniform 0.031, Sobol 0.025-0.027,
adaptive 0.038, Sobol+adaptive 0.033 at equal spp (adaptive variance
estimate at 16 spp is too noisy on this scene; Sobol alone wins here).
ReSTIR/RIS direct-light resampling preview implemented (`--restir`:
8 candidates per NEE, reservoir selection by target luminance, visibility
only for the winner; no spatial/temporal reuse yet). Cornell 64 spp RMSE
Sobol+ReSTIR 0.028 vs Sobol 0.025 - single-light scene gains nothing;
benefit is expected with many lights. Gradient-domain screened-Poisson
reconstruction implemented (`--gradient LAMBDA`, CG solver, gradients from
a bilateral-smoothed image; offset-path gradient estimation not yet):
Cornell 64 spp Sobol RMSE 0.0251 -> 0.0241 at lambda 2. SD-tree guiding
implemented (binary spatial tree split by flux, per-leaf directional
quadtree, shifted-cosine product weights with O(depth) hierarchical
sampling; stats report spatial leaf count): Cornell 64x64 64 spp vs
2048-spp reference, guiding RMSE 0.058 -> 0.048 and render time
12.4 s -> 1.5 s on the VM (the old grid guide spent its time in
512-bin pdf loops); Sobol+guiding 0.0147 -> 0.0118 vs Sobol alone
0.0113 at 0.75 s. Gate still not met on diffuse Cornell (NEE already
handles direct light there); guiding remains opt-in.

### Phase 6 - Volumes, materials and spectral completeness

Homogeneous then heterogeneous participating media with Henyey-Greenstein
phase sampling and spectral tracking (Kutz et al. 2017), following
LuisaRender's volumetric path tracers. Disney/layered surface, thin-film
interference, measured spectral data import, directional/grouped
environments and a Nishita sky, texture MIP/anisotropic filtering and normal
maps, and AOVs (albedo/normal/depth/direct) to feed an optional denoiser.

Gate: volume reference scenes in RGB and spectral; material furnace tests.

Status: homogeneous medium slice implemented in PT/MLT: analog free-flight
sampling, Henyey-Greenstein phase sampling, volume NEE with transmittance
and MIS against phase sampling, surface NEE attenuated by medium
transmittance. Scene `medium {sigma_s, sigma_a, g}` and CLI
`--medium SS,SA,G`. Cornell fog (sigma_s 0.002, sigma_a 0.0005, g 0.3)
mean channel value PT 0.0220 vs MLT 0.0210; pure absorption matches
Beer-Lambert scaling. Grey scalar coefficients in spectral mode.
Heterogeneous density (value-noise fbm, delta tracking, ratio-style
transmittance; `--medium-hetero`) implemented: mean agrees with
homogeneous half-sigma (0.0224 vs 0.0212). Not yet: spectral tracking,
medium in BDPT/MMLT,
measured spectral data, anisotropic filtering. AOVs (first-hit albedo/normal/depth, `--aov
PREFIX`) and furnace tests (diffuse 0.999, conductor 0.980 in a unit
environment) implemented. Disney principled material implemented
(metallic/specular/clearcoat; furnace dielectric 1.004, metallic 0.956).
Nishita-style sky (single-scattering Rayleigh+Mie baked to an env map,
`--sky`) and thin-film interference (`film_thickness`) implemented.
Texture MIP chains (trilinear LOD from dpdu footprint) and tangent-space
normal maps implemented.

### Phase 7 - Performance architecture

CPU wavefront batching with structure-of-arrays path state (the CPU analogue
of LuisaRender's stream scheduling), BVH improvements (two-level instancing,
better SAH, packet traversal), cache-friendly film splatting, and thread
scaling measurements. Then the GPU decision from Phase 2 revisited for the
integrator: a LuisaCompute-style stream backend, Vulkan compute, or staying
CPU-only with the numbers to justify it. The KeyShot-style rendered preview
(progressive MLT/PT, adaptive resolution, denoised while interacting, exact
when still) is finished here on top of whichever backend wins.

Gate: mutations/s and equal-time RMSE reported per backend; no backend ships
with different estimator semantics from the CPU reference.

Status: profiling slice. gprof on Cornell glass PT (128x128, 32 spp,
1 thread): BVH traverse 55%, spectral uplift table fitting 15% (one-time
start-up), MNEE solve/constraint ~7%, isect fill/BSDF eval/sample ~11%.
Optimisations landed: spectral table fitting parallelised over CPU cores
(start-up wall time for a 64x64 PT render 1.21 s -> 1.00 s on the VM),
ray-box/triangle tests inlined into traversal. Throughput on the VM
(2 threads, Cornell glass 128x128): PT 64 spp 5.10 s -> 4.66 s, MLT
186k -> 200k mutations/s, BDPT Cornell 64x64 64 spp 4.48 s -> 4.27 s.
Thread scaling PT glass 128x128 64 spp: 1 thread 6.47 s, 2 threads
4.66 s, 4 threads 4.90 s (VM is capped near 1.5 cores, so this measures
the cap more than the renderer). GPU decision: stay CPU-only for now;
CUI exposes no compute/raster pipeline, and estimator semantics must not
diverge. Triangle acceleration data converted to SoA component arrays
(Cornell glass PT 128x128 64spp 5.70 s -> 5.53 s on the VM, within
run-to-run noise). Wavefront PT implemented: trace_path split into
init/one-bounce-step/finish over an explicit path state (own sampler
and wavelength per path, estimator semantics unchanged), and the PT
worker advances batches of 256 paths bounce by bounce (intersect
stage with prefetch, then shade stage, active-list compaction).
Cornell glass PT 128x128 64 spp 4.97/5.18 s -> 4.93/5.20 s on the VM:
neutral within noise on this small scene (BVH fits in cache); the
structure is what a future packet/GPU backend needs. Not yet:
two-level instancing BVH,
packet traversal, cache-friendly splatting, KeyShot preview completion.

### Phase 8 - Hardening and release

Reference-image regression suite, fuzzing of scene/shader parsers, sanitizer
CI, example scenes for each phase's feature, and documentation of every
biased preview option. Versioned scene/checkpoint format changes with
migration, as in Phase 1.

Implemented slice: `hardening` test suite with fixed-seed Cornell PT+Sobol
reference-mean regression bounds (+-10% around 0.1373) and deterministic
parser fuzz-smoke (2000 mutated scene files, 500 mutated OBJs, clean errors
only); CLI smoke tests for Sobol/adaptive and sky examples. Remaining:
coverage-guided fuzzing, sanitizer CI job (workflow file cannot be pushed
through the current GitHub integration), per-feature example scene files.

## References

- Veach & Guibas, *Metropolis Light Transport*, SIGGRAPH 1997.
- Kelemen & Szirmay-Kalos, PSSMLT MIS splat weights, 2001 (as cited by
  LuisaRender); Kelemen et al., *A Simple and Robust Mutation Strategy for
  the Metropolis Light Transport Algorithm*, 2002.
- Jakob & Marschner, *Manifold Exploration*, SIGGRAPH 2012.
- Lehtinen et al., *Gradient-Domain Metropolis Light Transport*, SIGGRAPH
  2013; Manzi et al., *Improved Sampling for Gradient-Domain Metropolis Light
  Transport*, SIGGRAPH 2014; Kettunen et al., *Gradient-Domain Path Tracing*,
  SIGGRAPH 2015.
- Hachisuka, Kaplanyan & Dachsbacher, *Multiplexed Metropolis Light
  Transport*, SIGGRAPH 2014.
- Wilkie et al., *Hero Wavelength Spectral Sampling*, EGSR 2014.
- Hanika, Droske & Fascione, *Manifold Next Event Estimation*, EGSR 2015.
- Muller, Gross & Novak, *Practical Path Guiding for Efficient
  Light-Transport Simulation*, EGSR 2017.
- Kutz et al., *Spectral and Decomposition Tracking for Rendering
  Heterogeneous Volumes*, SIGGRAPH 2017.
- Jakob & Hanika, *A Low-Dimensional Function Space for Efficient Spectral
  Upsampling*, 2019.
- Zeltner, Georgiev & Jakob, *Specular Manifold Sampling for Rendering
  High-Frequency Caustics and Glints*, SIGGRAPH 2020.
- Lin et al., *Generalized Resampled Importance Sampling: Foundations of
  ReSTIR*, SIGGRAPH 2022.
- Zheng et al., *LuisaRender: A High-Performance Rendering Framework with
  Layered and Unified Interfaces on Stream Architectures*, SIGGRAPH Asia
  2022.
