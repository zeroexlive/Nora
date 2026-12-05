# Nora for Blender

1. Build Nora (`cmake -S . -B build && cmake --build build`) so `nora-cli`
   exists, or download a release build.
2. In Blender: Edit > Preferences > Add-ons > Install, choose
   `nora_blender.py`, enable **Render: Nora**.
3. Render Properties > Render Engine: **Nora**. Set the `nora-cli` path,
   samples, integrator, spectral/OIDN/ReSTIR toggles.
4. Render (F12). The add-on exports the scene as GLB, runs `nora-cli`, and
   loads the EXR result into the render result.

Notes: scene export goes through glTF, so Blender-specific shader nodes are
approximated by the glTF PBR material. For full Nora materials, author a
`.nora` scene or use MaterialX (`--materialx`) via the CLI/API.
