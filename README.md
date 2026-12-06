# Nora

Nora is a physically based renderer written in C99. It uses Metropolis light transport (Kelemen-style
primary sample space MLT) on top of a unidirectional path tracer with next event estimation, and renders in
either RGB or spectral mode. It has an interactive GUI built on [CUI](https://github.com/yappologistic/CUI),
a node-based shader editor that generates Open Shading Language, its own OSL-subset compiler and VM,
OBJ/MTL, STL, PLY, OFF and glTF/GLB import and export, a scene editor (rasterized Edit mode with gizmos, undo/redo, hot reload),
importance-sampled equirectangular environment maps, JSON scene files (`.nora`), pausable renders with
checkpoints (`.nrck`), and a headless CLI.

| RGB, PSSMLT | Spectral, PSSMLT (dispersive glass) |
|---|---|
| ![Cornell box, RGB](renders/cornell_rgb_mlt.png) | ![Cornell box with a dispersive glass sphere, spectral](renders/cornell_glass_spectral_mlt.png) |

Both images are 512 x 512 with 95 s of MLT on two aarch64 cores (`nora-cli cornell --time 95` and
`nora-cli cornell-glass --mode spectral --time 95`).

![Shader ball scene from OBJ/MTL with the marble.osl shader, spectral MLT](renders/shaderball_osl_spectral.png)

`scenes/shaderball.obj` in spectral mode. It has an image-textured backdrop, a GGX copper cube and a
dispersive glass ball from the MTL file, and `examples/shaders/marble.osl` on the left ball
(`nora-cli scenes/shaderball.obj --mode spectral --fov 22 --shader examples/shaders/marble.osl
--material Ball --time 85`).

| Built-in Cornell box | The same box edited in a `.nora` file |
|---|---|
| ![Cornell box](renders/edited_scene_before.png) | ![Cornell box with moved, rotated and scaled blocks](renders/edited_scene.png) |

[`examples/scenes/cornell_edited.nora`](examples/scenes/cornell_edited.nora) moves the tall block back and
turns it by -35 degrees, and moves, turns and stretches the short block. Both are 512 x 512 with 128
mutations per pixel (`nora-cli examples/scenes/cornell_edited.nora -o renders/edited_scene.png`; the scene
file carries the render settings).

## Features

**Light transport**
- Kelemen et al. 2002 primary sample space MLT (PSSMLT) over a path tracer with NEE and multiple
  importance sampling (power heuristic), with the LuisaRender refinements from
  [docs/MLT-ROADMAP.md](docs/MLT-ROADMAP.md) phase 1.
  - Large steps draw fresh uniform numbers; small steps are Gaussian mutations with effective
    `sigma * sqrt(n_small)` for a coordinate untouched for `n_small` iterations (`--sigma`, default
    0.005 as in LuisaRender). Primary sample vectors are mutated lazily.
  - Bootstrap normalisation `b` from independent paths. Initial chain states are resampled from the bootstrap
    in proportion to their luminance.
  - Many independent chains (64 by default) run on worker threads. Contributions are splatted with the
    Kelemen & Szirmay-Kalos MIS weights, and large/small-step acceptance is reported separately.
- A plain progressive path tracer (`--integrator pt`). It is also the GUI's fast preview while the camera
  moves.
- Bidirectional path tracing (`--integrator bdpt`): camera and light subpaths with all connection
  strategies and balance-heuristic MIS weights from a pdf-ratio walk, including direct light view
  (s=1,t=1) and light-subpath-to-camera splats (t=1) for caustic paths. Environment starts feed the
  s=0/s=1 strategies; mesh-light vs environment selection is power-based. Depth is capped at 16.
- Manifold next event estimation (Hanika et al. 2015) inside PT/MLT: at diffuse vertices, caustic
  connections through chains of up to six smooth specular interfaces (e.g. stacked glass spheres, mirrors) are found by
  Newton-solving the half-vector constraints from the straight seed connection, with a numeric
  transfer Jacobian for MIS against BSDF sampling. Spectral mode uses the hero-wavelength IOR.
- SoA triangle acceleration layout for BVH traversal; wavefront PT (paths batched bounce by bounce: intersect stage, then shade stage).
- Path guiding with an SD-tree (adaptive spatial tree + directional quadtrees, shifted-cosine product distribution).
- Heterogeneous media via delta tracking (`--medium-hetero SCALE`, value-noise density).
- Gradient-domain screened-Poisson reconstruction (`--gradient LAMBDA`).
- Texture MIP chains with trilinear LOD sampling and tangent-space normal maps (`normal_texture`/`normal_strength` in scene files).
- ReSTIR DI (`--restir`, PT): 8 RIS candidates at the first bounce merged with the pixel's
  temporal reservoir and 3 spatial neighbours (radius 16, M capped at 32, geometry term in
  the target), visibility only for the winner; deeper bounces keep plain RIS. Cornell mean
  agrees with PT within ~1%; single-light scenes gain little, many-light scenes are the target.
- Hardening suite: reference-mean regression bounds and parser fuzz-smoke (`hardening` CTest).
- Sobol low-discrepancy sampler (`--sobol`) and variance-guided adaptive sampling (`--adaptive`, PT).
- Many-light tree sampling (Conty & Kulla 2018 style): emitter triangles are clustered in a BVH
  aggregating power, bounds and emission cone; NEE (surface, volume, MNEE, BDPT light start) picks a
  light by cluster importance (power x orientation / distance^2) with exact selection pdfs, so scenes
  with many emitters spend shadow rays on the lights that matter from each shading point.
- Nishita-style analytic sky (`--sky ELEV,AZIM[,TURB]`) and thin-film interference (`film_thickness` nm on conductor/Disney).
- SMS caustic seed sampling (`--sms`, biased, off by default): random specular seed when the MNEE straight seed fails.
- Nested dielectrics (material `priority`, medium stack with relative IOR),
  visibility masks per mesh (camera/shadow/diffuse/specular), texture cache stats.
- Network tile rendering: `--tile-server PORT` worker, `--tile-client H:P`.
- Standard Cryptomatte name hashing; broader LPE grammar (RD/RS/TD/TS events).
- Animation sequences (`--frames START,END`, `%04d` output) with temporal
  accumulation (`--temporal ALPHA`) against flicker.
- Scatter, decals, and proxies (placed mesh imports) for archviz dressing.
- LightMix: per-light-group passes, remix color/intensity after rendering.
- Equiangular volume sampling toward analytic lights (MIS with exponential
  free-flight) and overlapping media (second sphere medium wins).
- Bake camera (`--bake`): lighting baked into UV space.
- Tile rendering (`--tiles NX,NY`, `--tile X,Y,W,H` for distributed workers),
  display filters (`--display-filter vignette|grain|sharpen[:amount]`), `--profile`.
- Instancing API (transform + material override): static Embree builds use
  shared `RTC_GEOMETRY_TYPE_INSTANCE` source geometry; expanded triangles are
  retained for the built-in BVH and as fallback for motion, nested instances,
  or instances whose source/instance geometry was edited after creation.
  Per-vertex deformation motion blur and Catmull-Clark quad subdivision with
  vector displacement are also supported.
- Multi-layer EXR with Cryptomatte channels + manifest (`--aov-exr`), deep
  scanline EXR (`--deep-exr`), and a multi-sample deep EXR writer API via
  optional OpenEXR; LPE passes (`--lpe-pass 'C<RD>L=out.pfm'`); OCIO via the
  OpenColorIO library when available (`--ocio`), with a gamma/matrix subset
  fallback.
- OpenVDB density volumes (`--volume FILE.vdb`, optional `NORA_WITH_OPENVDB`):
  density grid drives delta-tracking heterogeneous media.
- USD import: when built against OpenUSD (`NORA_WITH_USD`, found via
  `find_package(pxr)` or `NORA_USD_INCLUDE_DIRS`/`NORA_USD_LIBRARIES`), stages
  are opened through the USD library, so binary USDC, `.usd`, and composition
  arcs work (Mesh/Sphere/Cube prims, world transforms, normals, UVs,
  preview-surface/display colour). Without OpenUSD, a USDA subset parser
  handles Mesh/Sphere/Cube prims. With OpenUSD imaging available, the HdNora
  Hydra render delegate (`integrations/hydra/`) is built as `libhdNora.so`.
  Alembic `.abc` poly-mesh import is available when built against the Alembic
  library. glTF embedded (bufferView/data-URI) images and
  sparse accessors supported.
- MaterialX import (`--materialx FILE.mtlx`): standard_surface/open_pbr_surface
  mapped to Disney/OpenPBR materials, with base-colour node-graph evaluation
  for constant/image/mix/multiply/add/subtract/invert/clamp/gamma nodes.
- Disney principled material (`disney`): metallic/specular/clearcoat over diffuse + GGX.
- First-hit AOVs (`--aov PREFIX`): albedo, normal, depth, position, uv and Cryptomatte-lite
  hashed object/material ID PFMs plus a `PREFIX-crypto.txt` manifest mapping ID colours to names.
- Light-path passes (`--lpe PREFIX`): direct (depth<=1) and indirect (beauty-direct) PFMs.
- Intel Open Image Denoise (`--oidn`, optional `NORA_WITH_OIDN` when OpenImageDenoise is
  found): OIDN RT filter guided by albedo/normal AOVs, HDR mode (Cornell 128x128 at 4 spp RMSE 0.092 -> 0.086).
- Guided denoiser (`--denoise [STRENGTH]`): edge-avoiding a-trous wavelet filter (Dammertz et al.
  2010) with joint-bilateral weights from the albedo/normal/depth AOVs. Cornell 32x32 at 4 spp:
  RMSE vs 512-spp reference 0.139 -> 0.109. Biased, like all denoisers; meant for low-spp previews.
- Homogeneous participating medium (`--medium SS,SA,G` or scene `medium`): analog free-flight
  sampling, Henyey-Greenstein phase sampling and volume next event estimation with transmittance,
  in PT/MLT. Grey (scalar) coefficients in spectral mode.
- Practical path guiding (`--guiding`, PT only): incident-radiance direction distributions learned
  on a discarded training slice in an SD-tree (adaptive spatial tree, directional quadtrees), then frozen; directions are
  sampled from a guide/BSDF mixture with exact mixture pdfs. Opt-in; on the diffuse Cornell box it
  does not yet beat plain PT at equal time (see roadmap).
- Multiplexed MLT (`--integrator mmlt`, Hachisuka et al. 2014): the BDPT connection strategy is a
  primary-sample coordinate with a short-path prior, so PSSMLT chains explore techniques as well as
  paths; subpaths are generated only as long as the chosen strategy needs.
- Threads: pthreads on POSIX, Win32 threads on Windows, through a small shim (`src/core/nthread.c`).

**Colour**
- RGB mode: linear sRGB throughput.
- Spectral mode: hero wavelength sampling over 360 to 830 nm, with four wavelengths per path (one hero and
  three rotated companions).
  - Reflectances and emission colours are uplifted to spectra with the sigmoid-polynomial model of Jakob and
    Hanika 2019. The coefficient table is fitted at start-up (about 0.2 s) by Nora's own Gauss-Newton
    solver, so no third-party tables are used. Round-trip error is below 1% in the tests.
  - Spectra go through the CIE 1931 2-degree colour matching functions (1 nm table), then XYZ to linear sRGB.
    The white point is normalised so an RGB scene renders alike in both modes.
  - Wavelength-dependent IOR (Cauchy fit from IOR and Abbe number) collapses the path onto the hero
    wavelength, which gives real dispersion.

**Geometry and materials**
- Optional Intel Embree 4 traversal backend (`NORA_WITH_EMBREE`, on when found; `--no-embree`
  or scene `"embree": 0` selects the built-in BVH): one triangle geometry over the live
  triangles, two time steps for motion blur. Verified ray-for-ray against the BVH in tests; Cornell-glass PT 128x128/64spp 5.07s vs 7.42s built-in on the VM.
- Two-level instancing BVH: per-mesh BLAS (binned SAH) under a TLAS over mesh bounds when the
  scene has multiple meshes, flat SAH BVH otherwise. Moller-Trumbore intersection.
- Materials:
  - Lambertian diffuse.
  - Conductor (smooth or rough GGX). Colours use Gulbrandsen's artist-friendly complex Fresnel
    (reflectance and edge tint), uplifted per wavelength in spectral mode.
  - Dielectric (smooth or rough GGX after Walter et al. 2007), with dispersion in spectral mode.
  - Plastic (diffuse under a GGX coat).
  - Random-walk subsurface scattering (`sss_weight`, `sss_radius` mean free path, `sss_color`
    albedo; scene file + Properties panel): the path enters the closed mesh, walks with isotropic
    scattering and per-channel absorption, and exits at another surface point.
  - Emission on any material (one- or two-sided).
  - OpenPBR Surface (`openpbr` material): base colour, metalness, specular IOR/roughness,
    transmission, coat and fuzz sheen mapped onto Nora lobes.
  - Hair (`hair` material + `nora_scene_add_curve`): polyline curves tessellated into 6-sided
    tubes with per-triangle fibre tangents, shaded with a Kajiya-Kay/Marschner-R longitudinal
    Gaussian highlight plus diffuse fibre scattering.
- GGX with visible normal sampling (Heitz 2018).
- Thin lens camera (aperture and focus distance); camera types perspective / ortho /
  spherical 360 / fisheye (`--camera-type`, scene camera `"type"`).
- Loop subdivision + displacement (per-object `subdivision` levels and `displacement` in scene
  files, or `nora_scene_subdivide_mesh`): smooth Loop rules with boundary handling, displaced
  along smooth normals by colour-texture height or a procedural pattern.
- Motion blur (`--shutter F`, per-object `velocity` in scene files): each path samples a shutter
  time, the BVH is built over swept bounds, and triangles are intersected displaced by
  velocity x time (translation motion; shadow rays inherit the path time).
- Output: PNG (stb_image_write from CUI's `third_party`), OpenEXR (uncompressed, 32-bit float) and PFM.
  PNG tone mapping is clamp, Reinhard or ACES, with an exposure control.

**Scenes**
- Built-in Cornell box (`cornell`), and a variant with a dispersive glass sphere (`cornell-glass`).
- 3D interchange by extension: OBJ/MTL, STL (ASCII/binary), PLY (ASCII/binary little/big endian),
  OFF (including normal/UV/colour variants) and glTF/GLB. OBJ uses the vendored
  [schmarta/obj](https://github.com/schmarta/obj) (MIT; see
  [third_party/obj/README.nora.md](third_party/obj/README.nora.md)); MTL maps to Nora materials as
  described in [MTL mapping](#mtl-mapping). PLY/OFF colours, glTF node transforms, PBR
  metallic-roughness materials, emissive factors, external textures/buffers and perspective cameras
  are imported. Export bakes transforms; glTF/GLB also writes materials and the camera. Embedded
  glTF images and sparse accessors are not decoded.
- Every object (OBJ `o`/`g` group, Cornell box part) is an instance with a translation, rotation and scale.
  Rotations are quaternions internally and Euler XYZ degrees in files and in the UI. The BVH is rebuilt over
  the transformed instances before rendering.
- [`.nora` scene files](#scene-format-nora) (JSON): referenced 3D model files, per-object transforms, materials with
  their OSL source or shader graph, the camera and the render settings. Save, load and save again gives the
  same bytes.
- Import any supported model into an open scene as new objects; export the scene in any supported
  format with the transforms baked in.
- Analytic rect/disk/cylinder area lights, light portals guiding environment sampling,
  barn-door + cookie spot filters, shadow linking (light `shadow_group` vs mesh `shadow_group`).
- Analytic lights (scene-file `lights`): point, spot (cone + penumbra) and distant, with an
  angular gobo stripe filter and light linking (`group` on the light, `light_group` on objects).
  Sampled in surface NEE alongside mesh/environment lights.
- Environment light: a constant colour and/or an equirectangular map (HDR, PNG or JPEG) with an intensity
  multiplier and a yaw rotation. The map is importance sampled in next event estimation from a
  luminance x sin(theta) weight map (capped at 1024 x 512, source texels box-averaged into it) with
  marginal/conditional alias tables and the matching directional pdf for MIS, following the spherical
  environment in [LuisaRender](https://github.com/LuisaGroup/LuisaRender); see [docs/LUISA.md](docs/LUISA.md).
  The top row is +Y, the centre column faces +Z and u increases toward +X.

**Workflow**
- Edit mode in the GUI: a deferred software-rasterized solid/material preview (interpolated normals
  and UVs, textures, GGX specular, key-light shadow map, screen-space AO and reflections with
  environment fallback, bloom, ACES tone mapping, temporal antialiasing) / wireframe, click picking,
  move / rotate / scale
  gizmos, numeric transforms, undo / redo, duplicate and delete. The path tracer does not run in this mode.
- Hot reload: the `.nora` file and every model, MTL, glTF buffer/texture, `.osl`, shader graph and environment map file it uses are
  polled every 0.5 s; a change reloads the scene, keeping the selection and the camera.
- Pause and resume renders without losing anything; save and resume [checkpoints](#checkpoint-format-nrck),
  also across processes from the CLI (`--checkpoint`, `--resume`, Ctrl+C safe).

## Building

You need CMake 3.16 or newer and a C99 compiler. CUI is fetched with `FetchContent`, pinned to `v1.4.0`.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

On Linux the GUI needs `libx11-dev` and `libgl1-mesa-dev`. CUI falls back to its software renderer when
OpenGL 3.3 is not available. To build the renderer without X11:

| Option | Default | Meaning |
|---|---|---|
| `NORA_BUILD_GUI` | `ON` | Build the `nora` GUI executable (CUI window layer). `OFF` builds CUI's core only (no X11) |
| `NORA_BUILD_TESTS` | `ON` | Unit tests, CLI smoke tests, headless GUI test |
| `NORA_WITH_OSL` | `OFF` | Also build the C++17 shim for the real OpenShadingLanguage (see below) |
| `NORA_WARNINGS_AS_ERRORS` | `OFF` | `-Werror` / `/WX` |

Targets:
- `nora-cli`: the headless renderer.
- `nora`: the GUI.
- `nora_tests`: unit tests.
- `nora_gui_headless`: drives the GUI through CUI's software renderer and writes a screenshot.

## Command line

```sh
nora-cli examples/scenes/cornell_edited.nora -o edited.png        # a scene file (with its render settings)
nora-cli cornell --spp 4096 --checkpoint run.nrck --checkpoint-interval 300 -o out.exr
nora-cli cornell --resume run.nrck -o out.exr                       # finish an interrupted render
nora-cli cornell --resume run.nrck --spp 8192 -o out.exr            # or raise the target and continue
nora-cli scenes/shaderball.obj --save-scene shaderball.nora --no-render
nora-cli my.nora --export baked.glb --no-render
nora-cli model.ply --camera-pos 0,2,8 --camera-target 0,1,0 --fov 35 -o model.png
nora-cli scene.obj --mode spectral --spp 64 -o out.png
nora-cli cornell --integrator pt --spp 256 -o out.exr -o out.png
nora-cli cornell-glass --mode spectral --time 120 --width 800 --height 800 -o glass.png
nora-cli scenes/shaderball.obj --shader examples/shaders/marble.osl --material Ball -o ball.png
nora-cli cornell --graph examples/graphs/copper.json --material White -o copper.png
nora-cli --graph examples/graphs/noisy_plastic.json --dump-osl
nora-cli scene.obj --env-map sky.hdr --env-intensity 2 --env-rotation 30 -o out.png
```

`--spp` means samples per pixel for the path tracer and mutations per pixel for MLT. Run `nora-cli --help`
for the full list: threads, size, max depth, large step probability, MLT sigma, bootstrap and chain counts, seed,
exposure, tone mapping, camera position/target/up (`--camera-pos`, `--camera-target`, `--camera-up`),
field of view, aperture and focus, a constant environment light (`--env`) or an
importance-sampled environment map (`--env-map`, `--env-intensity`, `--env-rotation`; the map replaces the
constant unless `--env` is also given), and `--real-osl`.

Model files without emitters get a white constant environment light. Unless the file carries a camera (glTF/GLB), the camera frames the scene bounds.

The scene argument is `cornell`, `cornell-glass`, a `.nora` file, or an `.obj`, `.stl`, `.ply`, `.off`, `.gltf` or `.glb` model. A `.nora` file's `render`
block sets the defaults; options on the command line override them.

| Option | Meaning |
|---|---|
| `--checkpoint FILE` | Write a `.nrck` checkpoint when the render ends, when it is interrupted with Ctrl+C (SIGINT; the image is written too and the exit code is 130), and every `--checkpoint-interval` seconds |
| `--checkpoint-interval S` | Seconds between periodic checkpoints (default 0: only at the end and on SIGINT) |
| `--resume FILE` | Continue a checkpoint. Refused when the scene's hash differs from the one saved. Image size, mode, integrator, depth, seed and chain count come from the checkpoint; `--spp` is the new total target (default: the checkpoint's), `--time` limits this run, `--threads` may differ |
| `--save-scene FILE` | Write the scene with the effective render settings as a `.nora` file |
| `--export FILE` | Export by extension (`.obj`, `.stl`, `.ply`, `.off`, `.gltf`, `.glb`) with transforms baked in |
| `--export-obj FILE` | Write OBJ + MTL (next to it) with the object transforms baked in |
| `--no-render` | Stop after `--save-scene` / `--export` |

## GUI

Blender-style viewport: MMB orbit (Shift+MMB pan, Ctrl+MMB zoom-to-cursor),
orbit around selection, smooth view transitions (1 front / 3 right / 7 top,
`.` frame selected, Home frame all), floor grid, Wireframe/Solid/Material
shading modes, adaptive resolution while navigating, and workspace tabs in
the header (switch/add-duplicate layouts, maximize viewport). Layouts panel:
add/update/duplicate/rename/reorder/remove custom layouts; drag panel tabs to
reposition and splitters to resize.

```sh
nora                      # Cornell box with the glass sphere
nora scenes/shaderball.obj
nora examples/scenes/cornell_edited.nora
```

The window has a menu bar (CUI's menu bar component) over a CUI dockspace whose tabs can be re-docked.

| Menu | Items |
|---|---|
| File | Open Scene (`.nora` or a supported model, replaces the scene), Import Object (merges a supported model as new objects), Save Scene, Save Scene As, Export 3D Model (format by extension, transforms baked in), Save Image, Save Checkpoint, Resume from Checkpoint |
| Edit | Undo, Redo, Duplicate, Delete |
| View | Edit mode, Render mode, Wireframe, viewport effects, Move / Rotate / Scale gizmo, panel toggles, named layouts (apply/add/reset), Frame scene |
| Render | Render, Pause, Resume, Stop |

File actions use the native file dialog (CUI). Without one (headless), they use the path fields under
*Files* in Render Settings.

The panels are:
- **Viewport**, with an *Edit / Render* switch above it. It opens in Edit mode: a plain solid editor
  for grabbing, rotating and scaling objects, with no path tracing and no realtime effects until you
  switch to Render mode or toggle effects in the View menu.
  - **Render mode**: the progressive render, drawn as a texture on a CUI canvas. While the camera moves, a
    low-resolution path traced preview runs. Half a second after it stops, Nora switches to progressive MLT
    at full resolution (this can be turned off in Render Settings). A click picks the object under the
    mouse with a ray through the BVH. *Pause* / *Resume* appear next to the switch during a render.
  - **Edit mode**: no path tracing. Nora's own triangle rasterizer with a z-buffer
    ([src/core/raster.c](src/core/raster.c)) draws a deferred solid/material preview (G-buffer with
    interpolated normals and UVs, base-colour textures, GGX specular, a PCF shadow map for the key
    light, half-resolution GTAO-style ambient occlusion, screen-space reflections/refraction with
    environment-probe fallback, bloom, ACES tone mapping and Halton-jitter temporal antialiasing that
    converges while the camera is still; effects are off by default and toggle in the View menu), optionally with
    wireframe, into an
    RGBA image that goes through the same texture path as the render, so it also works with CUI's software
    renderer. It also writes an object ID buffer: a click selects the object under the mouse, a click on
    the background clears the selection. The selected object is tinted and outlined and gets a gizmo:
    - Move (`W`): drag an arrow to move along that world axis.
    - Rotate (`E`): drag a ring to turn around that world axis; the object follows the mouse.
    - Scale (`R`): drag a handle to scale along that axis of the object.
    Each drag is one undo step. Switching to Render (or starting a render) applies the transforms and
    rebuilds the BVH.
  - Camera (both modes): left drag orbits (in Edit mode: starting on empty space or the selected object,
    not on a gizmo handle), Shift+left or middle drag pans, right drag (or Ctrl+left) dollies. `+`/`-` zoom,
    the arrow keys orbit, `F` frames the scene. CUI 1.4 does not pass mouse wheel events to custom
    canvases, so zoom uses drags and keys.
- **Outliner**: objects and materials. Selecting an object selects its material.
- **Camera**: numeric position, target and up vector, vertical FOV (field and slider), aperture radius
  and focus distance, Frame scene and Reset lens. Settings persist in `.nora` files and export to
  glTF/GLB.
- **Layouts**: built-in Default, Modeling, Rendering and Shading layouts plus custom layouts. Drag
  panel tabs and splitters and toggle panels to customize, then **Add layout** to save the current
  arrangement under a name, **Update active** to overwrite a custom layout, or **Remove** to delete it.
  Custom layouts persist in `$XDG_CONFIG_HOME/nora/layouts.txt` (or `~/.config/nora/layouts.txt`;
  `NORA_LAYOUTS_FILE` overrides the path).
- **Properties**: the selected object's location, rotation (degrees, XYZ order) and scale as number fields
  (typing into them within a second is one undo step), Duplicate, Delete and Reset; then the material:
  type, colours, roughness, IOR, Abbe number and emission. Changes restart the preview.
- **Node Editor**: CUI's node editor, holding the shader graph of the selected material.
  - Node types:
    - Inputs: Geometry, Value, RGB.
    - Math, with 12 operations.
    - Mix Color.
    - Textures: Image, Noise (fBm), Checker.
    - Closures: Diffuse BSDF, Microfacet GGX (reflect, refract, or both), Reflection, Refraction, Emission,
      Transparent, Add Shader and Mix Shader.
    - Material Output.
  - Unlinked inputs show a slider or colour picker inside the node.
  - Graphs save and load as JSON. *Compile & assign* generates OSL, compiles it and assigns it to the
    material; the graph is stored with the material in the `.nora` file.
- **OSL Source**: the generated OSL in CUI's code editor. It is live and editable: edits are checked with
  the built-in compiler as you type and can be assigned to the material.
- **Render Settings**:
  - Render, Pause / Resume, Stop, Save image (PNG, EXR or PFM), Save checkpoint, Resume from checkpoint.
  - RGB or spectral mode, MLT or PT.
  - Large step (mutation) probability, mutations or samples per pixel, time limit, threads, depth and
    resolution. Raising the samples of a paused or finished render and pressing Resume continues it.
  - Exposure and tone mapping.
  - *Environment*: load an equirectangular environment map by path, then adjust its intensity and rotation.
  - *Files*: the hot reload switch (on by default) and the paths used without a file dialog.
- **Log**: renderer, compiler, edit and reload messages.

### Hotkeys

| Key | Action |
|---|---|
| `Ctrl+O` | Open Scene |
| `Ctrl+I` | Import Object |
| `Ctrl+S` / `Ctrl+Shift+S` | Save Scene / Save Scene As |
| `Ctrl+Z` | Undo (transforms, imports, duplicates, deletes) |
| `Ctrl+Y` or `Ctrl+Shift+Z` | Redo |
| `Tab` (viewport) | Toggle Edit / Render mode |
| `W` / `E` / `R` (viewport) | Move / Rotate / Scale gizmo |
| `Shift+D` or `Ctrl+D` (viewport) | Duplicate the selected object |
| `Delete` or `X` (viewport) | Delete the selected object |
| `Esc` (viewport) | Clear the selection |
| `F` (viewport) | Frame the scene |
| `+` / `-`, arrow keys (viewport) | Zoom, orbit |
| `F12` | Render |

On macOS, Ctrl is Command.

### Hot reload

With *Hot reload* on, Nora polls the modification time and size of the scene's files about every 500 ms:
the `.nora` file, the model files, MTL libraries, glTF buffers/textures, `.osl` files and shader graph files. When one
changes:
- the `.nora` file itself: the scene is loaded from it again;
- anything else: the current scene (with its unsaved edits) is written to memory as a `.nora` document and
  read back, which re-reads every referenced file; materials of a model whose source changed take the new
  values.

The selected object (by name) and the camera are kept, a line goes to the Log, the undo history is cleared
and the preview restarts (a running final render restarts as a final render). Nora's own saves do not
trigger a reload. If the file cannot be loaded (for example half written) the current scene stays and the
next change is picked up. The detection logic is unit tested with an injected file system (`watch` test).

Material edits in the Properties panel during a PT render are finer-grained: only the conservative screen
rect of the meshes using that material (expanded by 30% + 8 px for indirect/shadow spill) is cleared and
re-rendered at full spp; the rest of the image keeps its accumulated samples. Emissive edits, OSL shader
changes, MLT/BDPT renders and rects covering most of the frame fall back to a full restart, since their
effect is global. Indirect light from the edit outside the rect is not updated until the next full render.

## Open Shading Language

Nora supports OSL in two layers.

### (a) Built-in OSL-subset compiler (`src/osl`, C99, always on)

This is a lexer, a recursive descent parser, a type checker and a code generator for a register bytecode,
plus a VM. Shaders run per shading point on every render thread, each thread with its own VM state, in both
RGB and spectral modes. Closure weights are RGB and are uplifted to spectra at the BSDF.

Supported:

| Area | Coverage |
|---|---|
| Declarations | `surface` (also `shader`) with parameters and defaults; defaults may use globals and earlier parameters; `output` parameters; metadata `[[ ... ]]` is skipped; `#include` lines are ignored |
| Types | `float`, `int`, `color`, `point`, `vector`, `normal`, `string`, `closure color`, `void` (functions) |
| Expressions | arithmetic with float/triple broadcast, `%`, comparisons, `&&` `\|\|` `!` (short circuit), ternary, compound assignment, `++`/`--`, casts, component access `c[i]` (constant or computed), type constructors including `color("hsv", h, s, v)` |
| Statements | blocks with scoping, `if`/`else`, `for`, `while`, `do`/`while`, `break`, `continue`, `return` |
| Functions | user functions (inlined, `output` parameters by reference, recursion is reported) |
| Globals | `P I N Ng dPdu dPdv u v time Ci`, plus `M_PI` and the other math constants |
| Math library | `sin cos tan asin acos atan atan2 sinh cosh tanh sqrt inversesqrt exp exp2 log log2 log10 pow abs fabs floor ceil round trunc sign mod fmod min max clamp mix step smoothstep radians degrees hypot isnan isinf` |
| Geometry library | `dot cross length distance normalize faceforward reflect refract luminance transform` (identity: Nora shades in world space) `backfacing raytype` |
| Noise and textures | `noise snoise cellnoise` and `noise("perlin"/"uperlin"/"cell"/"simplex", p[, t])`, float or colour by context; `texture(file, s, t, ...)` through the host (bilinear, wrapping, `t = 0` at the top) |
| Closures | `diffuse`, `oren_nayar` (as diffuse), `microfacet("ggx", N, alpha, eta, refract)` and the 7-argument anisotropic form (averaged), `reflection(N[, eta])`, `refraction(N, eta)`, `emission()`, `transparent()`; `holdout` and `background` compile to nothing; closures add and scale by colours and floats |
| Diagnostics | `line:col: error: ...` for syntax and type errors; runtime guard against infinite loops |

Not supported: arrays, structs, matrices, `getattribute`, `pnoise` and other noise variants, derivatives
(`Dx`, `Dy`, `area`, `calculatenormal`), message passing, string functions, displacement, volume and light
shaders, and closures other than those listed. `N` is face-forwarded toward the viewer as in OSL's
testrender, so refractive shaders should use `backfacing() ? 1/eta : eta`, as the example shaders do.
`emission()` is treated as radiance equal to its weight.

Example shaders are in [examples/shaders](examples/shaders): `plastic`, `glass`, `checker`, `emissive`,
`marble` (a user function and loops), `brushed_metal` and `textured`. The test suite has about 200 checks
for the compiler and VM (`nora_tests osl`).

### (b) Real OSL through liboslcomp and liboslexec (`-DNORA_WITH_OSL=ON`, optional)

`src/osl/real/osl_real.cpp` is a C++17 shim behind a small C ABI (`osl_real.h`). With OpenShadingLanguage
found by `find_package(OSL CONFIG)`, it:
- compiles source with `OSLCompiler::compile_buffer`,
- loads it with `ShadingSystem::LoadMemoryCompiledShader`,
- builds a shader group and executes it per shading point (a thread-local `ShadingContext`),
- walks the `Ci` closure tree into Nora's closure list.

It registers `diffuse`, `oren_nayar`, `microfacet`, `reflection`, `refraction`, `emission` and
`transparent`. `nora-cli --real-osl` enables it (the GUI and the CLI fall back to the built-in compiler when
a shader fails).

If the flag is on but OSL is not found, the shim compiles as a stub and reports that it is unavailable, so
the flag never breaks a build. The default build never needs C++, LLVM or OSL.

Status: the stub mode is built and tested in CI. The real mode is a best-effort implementation against the
OSL 1.12/1.13 API and has not been compiled yet: OSL is not packaged for the CI runners (Ubuntu 24.04 apt,
Homebrew, conda-forge), and building it with LLVM was out of scope for 0.1.

## Scene format (.nora)

A `.nora` file is UTF-8 JSON. Paths are relative to the `.nora` file (absolute paths also work). Nora
writes it in a fixed layout with floats at 9 significant digits, so save, load and save again gives the
same bytes (unit tested for the Cornell boxes, an OBJ with MTL, textures and OSL files, inline OSL, inline
graphs, imported and transformed objects).

```json
{
  "format": "nora-scene",
  "version": 1,
  "name": "Cornell box (edited)",
  "sources": [
    { "type": "builtin", "name": "cornell" },
    { "type": "obj", "path": "../../scenes/shaderball.obj" }
  ],
  "objects": [
    { "name": "Tall block", "source": 0, "mesh": 6,
      "translation": [0, 0, 40], "rotation": [0, -35, 0], "scale": [1, 1, 1] },
    { "name": "Ball", "source": 1, "mesh": 2,
      "translation": [0, 0, 0], "rotation": [0, 0, 0], "scale": [80, 80, 80] }
  ],
  "materials": [
    { "name": "White", "type": "diffuse",
      "color": [0.725, 0.71, 0.68], "edge_tint": [1, 1, 1], "roughness": 0, "ior": 1.5, "abbe": 0,
      "emission": [0, 0, 0], "emission_strength": 0, "two_sided": false },
    { "name": "Panel", "type": "diffuse", "color": [1, 1, 1], "...": "...",
      "color_texture": "../../scenes/grid.png" },
    { "name": "Ball", "type": "plastic", "...": "...",
      "shader": { "name": "Ball", "osl_file": "../shaders/marble.osl" } }
  ],
  "camera": { "position": [278, 273, -800], "target": [278, 273, 0], "up": [0, 1, 0],
    "fov": 39.3077, "aperture": 0, "focus_distance": 0 },
  "environment": [0, 0, 0],
  "environment_map": { "path": "sky.hdr", "intensity": 1, "rotation": 0 },
  "render": { "width": 512, "height": 512, "mode": "rgb", "integrator": "mlt", "spp": 128,
    "max_depth": 10, "large_step_probability": 0.3, "sigma": 0.005, "bootstrap": 100000, "chains": 64, "seed": 1, "time_limit": 0 }
}
```

| Key | Meaning |
|---|---|
| `sources[]` | Geometry: `{"type": "obj" \| "stl" \| "ply" \| "off" \| "gltf" \| "glb", "path": ...}` or `{"type": "builtin", "name": "cornell" \| "cornell-glass"}`. Each is loaded once |
| `objects[]` | One instance each. `source` indexes `sources`, `mesh` is the object's index in that source (OBJ `o`/`g` groups in file order); if it is out of range the object is looked up by `name`. Several objects may use the same source mesh (duplicates) |
| `translation` | World-space offset |
| `rotation` | Euler angles in degrees, XYZ order: rotate about X, then Y, then Z (fixed axes), R = Rz Ry Rx. Stored as a quaternion internally |
| `scale` | Per-axis scale in the object's own frame |
| | World position = pivot + translation + R (scale * (p - pivot)), where the pivot is the centre of the object's untransformed bounds |
| `materials[]` | Matched to the sources' materials by name; the file wins. `type`: `diffuse`, `conductor`, `dielectric`, `plastic`. Optional `color_texture` |
| `shader` | Optional. One of `osl_file` (an `.osl` file), `osl` (inline source), `graph_file` (a shader graph `.json`) or `graph` (the shader graph JSON inline) |
| `camera` | Pinhole or thin lens; `fov` is vertical, in degrees |
| `environment` | Constant environment radiance, added to the map when both are present |
| `environment_map` | Optional equirectangular map: `path` (relative to the `.nora` file), `intensity` multiplier and `rotation` yaw in degrees around +Y. A plain string path is also accepted when reading |
| `render` | Optional render settings (see `nora-cli --help`) |

Objects deleted in the editor are not written. A source is written once even when it was imported twice.

## Checkpoint format (.nrck)

A checkpoint holds everything a paused PSSMLT or PT render needs to continue as if it had never stopped:
with the same thread count, N mutations, a checkpoint and M more equal N + M mutations in one go up to
float summation order (tested in process and across CLI runs, within 0.1%). It is little-endian binary:

| Field | Type |
|---|---|
| magic `NRCK` | 4 bytes |
| version (2; version 1 checkpoints still load, with the film rescaled into the current splat units and sigma defaulted) | u32 |
| scene hash: FNV-1a 64 over the transformed geometry, normals, UVs, materials, shader sources, textures, camera and environment | u64 |
| width, height, mode, integrator, spp, max depth | 6 x i32 |
| large step probability | f32 |
| bootstrap paths, chain count | 2 x i32 |
| seed; MLT sigma (v2) | u64; f32 |
| normalisation constant `b` | f64 |
| mutations or samples done; PT rows claimed; accepted; proposed; large-step accepted/proposed; small-step accepted/proposed (v2) | 8 x i64 |
| elapsed seconds | f64 |
| channel count (3), then the film: width x height x 3 sums (all threads added) | u32, f32[] |
| PT only: samples per pixel | f32[width x height] |
| chain count n (0 for PT, or before the MLT bootstrap has finished) | i32 |
| per chain: PCG32 state and increment (u64 x 2); iteration and last large step (i64 x 2); large step flag and sample index (i32 x 2); current contribution RGB, its luminance and film position (f32 x 6); mutations done (i64); sample vector length m (i32); m x (value, backup as f32; modified-at, backup as i64) | |
| chains ready flag | i32 |
| end marker `0x454e4421` | u32 |

Resuming refuses a checkpoint whose scene hash differs from the current scene (any moved object, material
or camera change), whose version is unknown, or that is truncated. A checkpoint saved during the MLT
bootstrap resumes by redoing the bootstrap. Pause is separate from Stop: pause keeps the chains, their RNG
and sample state and the film in memory, and Resume continues accumulating; Stop ends the render.

## Shader graph JSON

```json
{
  "format": "nora-shader-graph",
  "version": 1,
  "nodes": [ { "id": 2, "type": "microfacet", "x": 340, "y": 100, "op": 0, "text": "",
               "values": [[1, 1, 1], [0.35, 0, 0], [0, 0, 0], [0, 0, 0]] } ],
  "links": [ { "from": [3, 0], "to": [2, 0] } ]
}
```

`values` holds the unlinked input values in input order, and `op` is the operation index (Math, Microfacet).
A link goes from `[node, output slot]` to `[node, input slot]`.

## MTL mapping

| MTL | Nora |
|---|---|
| `d < 1`, `Tr > 0`, `Tf < 1` or `illum` 4/6/7/9 | dielectric: `Ni` is the IOR, `Tf` the tint, `Pr` the roughness |
| `Pm >= 0.5` or `illum 3` | conductor: `Ks` (else `Kd`) is the reflectance; roughness from `Pr`, else from `Ns` |
| `Ks > 0` with `illum >= 2` | plastic: `Kd` base and a GGX coat (`Ni`, `Ns`/`Pr`) |
| otherwise | diffuse `Kd` |
| `Ke` | emission (two-sided) |
| `map_Kd` | albedo texture (PNG, JPEG, HDR) |
| `nora_type`, `nora_abbe`, `nora_roughness`, `nora_edge r g b`, `nora_shader file.osl` | Nora extensions |

## Tests

`ctest` runs:
- `spectrum`: uplift round trip, CMFs, white normalisation.
- `bsdf`: Fresnel, GGX normalisation, furnace and energy tests, sample/eval consistency.
- `bvh`: against brute force.
- `obj`: quads, negative indices and every index form, MTL mapping.
- `osl`: about 200 checks.
- `graph`: every node type compiles, JSON round trip, cycles.
- `render`:
  - MLT agrees with the path tracer within 8%, and spectral with RGB within 5%.
  - BDPT (RGB and spectral) agrees with PT within 5%, MMLT within 10%, on the diffuse Cornell box.
  - Determinism, the async API, EXR/PFM/PNG writing.
- `env`: environment map radiance, rotation, sampling and pdf (integrates to one over the sphere, samples
  land in the bright texel of a one-texel map); a uniform map renders like the same constant environment
  in PT and MLT.
- `scenefile`: save / load / save gives identical text for the Cornell boxes, an environment map, an OBJ with MTL, a texture and
  OSL files, inline OSL, an inline shader graph, imported and transformed objects; the same scene hash after
  a round trip; error handling; scene dependencies; OBJ/STL/PLY/OFF/glTF/GLB export with baked
  transforms reloads with the same bounds, ASCII variants, glTF external buffers/materials/camera.
- `edit`: transforms, duplicate, delete and their undo / redo; Euler and quaternion round trips.
- `watch`: hot reload detection with an injected file system (polling interval, new mtime, new size,
  deleted and recreated files, each change reported once) and with real files; path helpers.
- `raster`: the Edit mode rasterizer and its ID buffer (picking, hidden objects, near-plane clipping,
  textured material preview shading, environment background, shadow/AO/SSR/bloom/TAA effect checks and
  a viewport frame-time report).
- `checkpoint`: N + checkpoint + M equals N + M (MLT and PT) within 0.1% while an independently seeded
  render differs by more than 1%; pausing repeatedly mid-render; a checkpoint taken mid-render resumes in
  another renderer; a changed scene and garbage files are refused.
- `gui_headless`: builds every panel with CUI's software renderer, previews and renders with MLT, assigns a
  graph shader, saves; then the editing workflow with injected mouse and key events: Edit mode, picking by
  click, gizmo drags (move, rotate, scale), Ctrl+Z / Ctrl+Y, Shift+D, Delete, import and its undo, saving a
  `.nora` file, editing it on disk and hot reloading (and not with hot reload off), opening it, OBJ/GLB
  export, camera settings, and layout add/apply/update/remove with panel toggles,
  pause / resume / checkpoint / resume from checkpoint, and a refused checkpoint of another scene. Writes
  `gui_headless.png` and `gui_headless_edit.png`.
- `cli_checkpoint`: across processes: render, checkpoint, resume in a new process with another thread count,
  compare with a direct render; a checkpoint of another scene is refused; periodic checkpoints; PT.
- `cli_scene_file`: a saved `.nora` renders like the built-in scene, moving an object in the file changes the
  image, OBJ export.
- Six CLI smoke renders, among them an OBJ with an OSL shader, a shader graph and an environment map.

## Roadmap

The phased plan for a high-performance MLT renderer (RGB and spectral) with a realtime solid/material
and progressive rendered viewport, based on LuisaRender's algorithms and the rendering literature, is in
[docs/MLT-ROADMAP.md](docs/MLT-ROADMAP.md); [docs/LUISA.md](docs/LUISA.md) tracks the Luisa algorithm
inventory. Phase 1 (Gaussian MLT mutation, Kelemen MIS splat weights, material viewport) and Phase 2
(realtime viewport depth: shadow map, AO, SSR, bloom, TAA; software frame budget documented in the
roadmap), Phase 3 (BDPT + multiplexed MLT, power-based environment selection) and Phase 4
(manifold caustics via MNEE) Phase 5's path-guiding slice and Phase 6's homogeneous-medium slice are implemented;
the next phases are:
- **Manifold caustics** (MNEE, specular manifold sampling), **path guiding / ReSTIR preview /
  gradient-domain** rendering, and **volumes**.
- Mouse wheel zoom once CUI exposes scroll input to canvases.
- More light types (directional, point/spot). Further Luisa-inspired slices are tracked in
  [docs/LUISA.md](docs/LUISA.md).
- OSL: arrays, matrices, `getattribute`, derivatives.
- Texture filtering (MIP maps), normal maps.
- Selecting several objects at once; parenting.
- Picking against a top-level BVH over instances instead of re-transforming vertices (fine for the scene
  sizes Nora targets today).

## License

Nora is MIT licensed (see [LICENSE](LICENSE)). Third-party parts:
- [CUI](https://github.com/yappologistic/CUI), MIT. It is fetched at configure time; its stb headers
  (public domain or MIT) are used for PNG writing and image loading.
- [obj](https://github.com/schmarta/obj), MIT, Copyright (c) 2024 Lucas Marta. Vendored in
  `third_party/obj`, with changes.
- CIE 1931 2-degree colour matching functions: public CIE standard data.
