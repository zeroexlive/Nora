"""Nora render engine for Blender.

Install: Edit > Preferences > Add-ons > Install, pick this file, enable
"Render: Nora". Set the nora-cli path in Render Properties > Nora.
Rendering exports the scene as glTF, runs nora-cli, and loads the result.
"""
import bpy
import os
import subprocess
import tempfile

bl_info = {
    "name": "Nora Renderer",
    "author": "Lucas (zeroexlive)",
    "version": (0, 3, 0),
    "blender": (3, 0, 0),
    "location": "Render Properties",
    "description": "Physically based CPU renderer (PT/MLT/BDPT, OIDN, LightMix)",
    "category": "Render",
}


class NoraProperties(bpy.types.PropertyGroup):
    executable: bpy.props.StringProperty(
        name="nora-cli", subtype="FILE_PATH", default="nora-cli")
    spp: bpy.props.IntProperty(name="Samples", default=256, min=1, max=100000)
    integrator: bpy.props.EnumProperty(
        name="Integrator",
        items=[("pt", "Path Tracing", ""), ("mlt", "PSSMLT", ""),
               ("bdpt", "Bidirectional PT", ""), ("mmlt", "Multiplexed MLT", "")],
        default="pt")
    spectral: bpy.props.BoolProperty(name="Spectral", default=False)
    oidn: bpy.props.BoolProperty(name="OIDN Denoise", default=True)
    restir: bpy.props.BoolProperty(name="ReSTIR", default=False)


class NoraRenderEngine(bpy.types.RenderEngine):
    bl_idname = "NORA"
    bl_label = "Nora"
    bl_use_preview = False

    def render(self, depsgraph):
        scene = depsgraph.scene
        props = scene.nora
        scale = scene.render.resolution_percentage / 100.0
        width = int(scene.render.resolution_x * scale)
        height = int(scene.render.resolution_y * scale)
        with tempfile.TemporaryDirectory() as tmp:
            gltf = os.path.join(tmp, "scene.glb")
            out = os.path.join(tmp, "out.exr")
            bpy.ops.export_scene.gltf(filepath=gltf, export_format="GLB",
                                      use_selection=False)
            cmd = [bpy.path.abspath(props.executable), gltf,
                   "--integrator", props.integrator,
                   "--width", str(width), "--height", str(height),
                   "--spp", str(props.spp), "-o", out]
            if props.spectral:
                cmd += ["--mode", "spectral"]
            if props.oidn:
                cmd += ["--oidn"]
            if props.restir:
                cmd += ["--restir"]
            self.report({"INFO"}, "Nora: " + " ".join(cmd))
            proc = subprocess.run(cmd, capture_output=True, text=True)
            if proc.returncode != 0 or not os.path.exists(out):
                self.report({"ERROR"}, "Nora failed: " + (proc.stderr or proc.stdout))
                return
            result = self.begin_result(0, 0, width, height)
            layer = result.layers[0].passes["Combined"]
            img = bpy.data.images.load(out)
            layer.rect = [tuple(img.pixels[i:i + 4])
                          for i in range(0, len(img.pixels), 4)]
            bpy.data.images.remove(img)
            self.end_result(result)


class NoraPanel(bpy.types.Panel):
    bl_label = "Nora"
    bl_idname = "RENDER_PT_nora"
    bl_space_type = "PROPERTIES"
    bl_region_type = "WINDOW"
    bl_context = "render"
    COMPAT_ENGINES = {"NORA"}

    @classmethod
    def poll(cls, context):
        return context.engine in cls.COMPAT_ENGINES

    def draw(self, context):
        layout = self.layout
        props = context.scene.nora
        layout.prop(props, "executable")
        layout.prop(props, "spp")
        layout.prop(props, "integrator")
        layout.prop(props, "spectral")
        layout.prop(props, "oidn")
        layout.prop(props, "restir")


classes = (NoraProperties, NoraRenderEngine, NoraPanel)


def register():
    for cls in classes:
        bpy.utils.register_class(cls)
    bpy.types.Scene.nora = bpy.props.PointerProperty(type=NoraProperties)


def unregister():
    del bpy.types.Scene.nora
    for cls in reversed(classes):
        bpy.utils.unregister_class(cls)


if __name__ == "__main__":
    register()
