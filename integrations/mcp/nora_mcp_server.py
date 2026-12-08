#!/usr/bin/env python3
"""Nora MCP server (v1) — AI control for the Nora physically based renderer.

Thin control layer over the already-built ``nora-cli`` binary: this server
contains no rendering code of its own. It validates tool arguments, builds a
``nora-cli`` command line, runs it as a subprocess (no shell), and reports
the output file back to the MCP client.

Transport: stdio (MCP JSON-RPC), via the official ``mcp`` Python SDK
(FastMCP). Run from anywhere; the repo root is found relative to this file
(``integrations/mcp/`` -> repo root), or from ``NORA_REPO_ROOT``.

Environment:
  NORA_REPO_ROOT  repo root (default: parent of integrations/mcp/)
  NORA_CLI        path to nora-cli (default: <build>/nora-cli, else PATH)
  NORA_OUTPUT_DIR output directory (default: integrations/mcp/outputs)

Safety:
  * Scene paths must be a built-in (``cornell`` / ``cornell-glass``), a file
    inside the repo, or an explicit absolute path that exists.
  * Output files always land in NORA_OUTPUT_DIR unless the caller passes an
    explicit absolute output path.
  * Render size / spp / time are capped (see MAX_* below).
  * No shell, no arbitrary commands, no file deletion. ``create_scene_variant``
    only ever writes a *copy* — bundled scenes are never modified in place.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import time
from pathlib import Path

# ---------------------------------------------------------------- constants

MAX_WIDTH = 2048
MAX_HEIGHT = 2048
MAX_SPP = 16384
MAX_TIME_SECONDS = 1800.0
MAX_THREADS = 64
RENDER_TIMEOUT_SLACK = 180.0  # seconds beyond the requested render time

BUILTIN_SCENES = ("cornell", "cornell-glass")
INTEGRATORS = ("mlt", "pt", "bdpt", "mmlt")
MODES = ("rgb", "spectral")
OUTPUT_EXTS = (".png", ".exr", ".pfm")
SCENE_EXTS = (".nora", ".obj", ".stl", ".ply", ".off", ".gltf", ".glb",
              ".usda", ".usd", ".usdc")
MATERIAL_TYPES = ("diffuse", "conductor", "dielectric", "plastic",
                  "disney", "hair", "openpbr")
LIGHT_TYPES = ("point", "spot", "distant", "rect", "disk", "cylinder")
CAMERA_TYPES = ("perspective", "ortho", "spherical", "fisheye")

REPO_ROOT = Path(os.environ.get("NORA_REPO_ROOT", "") or
                 Path(__file__).resolve().parents[2])
OUTPUT_DIR = Path(os.environ.get("NORA_OUTPUT_DIR", "") or
                  REPO_ROOT / "integrations" / "mcp" / "outputs")
VARIANT_DIR = REPO_ROOT / "integrations" / "mcp" / "variants"


def _find_cli() -> str:
    env = os.environ.get("NORA_CLI")
    if env:
        return env
    for cand in (REPO_ROOT / "build" / "nora-cli",
                 Path(__file__).resolve().parents[3] / "build" / "nora-cli"):
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    return "nora-cli"  # fall back to PATH


NORA_CLI = _find_cli()


# ---------------------------------------------------------------- helpers

def _is_within(path: Path, root: Path) -> bool:
    try:
        path.resolve().relative_to(root.resolve())
        return True
    except (ValueError, OSError):
        return False


def resolve_scene(scene: str) -> str:
    """Return the CLI scene argument for *scene*, or raise ValueError."""
    if scene in BUILTIN_SCENES:
        return scene
    p = Path(scene)
    if p.is_absolute():
        if not p.is_file():
            raise ValueError(f"scene file does not exist: {scene}")
        return str(p)
    cand = (REPO_ROOT / scene).resolve()
    if cand.is_file() and _is_within(cand, REPO_ROOT):
        return str(cand)
    raise ValueError(
        f"unknown scene '{scene}': use a built-in ({', '.join(BUILTIN_SCENES)}) "
        f"or a path to a scene file inside the repo")


def resolve_output(output: str | None, default_name: str) -> Path:
    """Resolve an output path inside OUTPUT_DIR (or an explicit absolute one)."""
    OUTPUT_DIR.mkdir(parents=True, exist_ok=True)
    if not output:
        return OUTPUT_DIR / default_name
    p = Path(output)
    if p.suffix.lower() not in OUTPUT_EXTS:
        raise ValueError(f"output must end in {OUTPUT_EXTS}, got '{output}'")
    if p.is_absolute():
        p.parent.mkdir(parents=True, exist_ok=True)
        return p
    return OUTPUT_DIR / p.name


def _run_cli(args: list[str], timeout: float) -> subprocess.CompletedProcess:
    return subprocess.run([NORA_CLI, *args], capture_output=True, text=True,
                          timeout=timeout)


def _cli_available() -> tuple[bool, str]:
    try:
        r = subprocess.run([NORA_CLI, "--help"], capture_output=True,
                           text=True, timeout=10)
        first = (r.stdout.splitlines() or [""])[0]
        return r.returncode == 0, first
    except (OSError, subprocess.TimeoutExpired) as exc:
        return False, str(exc)


# ---------------------------------------------------------------- MCP server

from mcp.server.fastmcp import FastMCP  # noqa: E402  (after helpers, by design)

mcp = FastMCP("nora")


@mcp.tool()
def get_capabilities() -> dict:
    """What this Nora build can do: integrators, modes, materials, lights,
    cameras, scene and output formats, and whether nora-cli is reachable."""
    ok, banner = _cli_available()
    return {
        "renderer": "Nora",
        "version": "0.2.0",
        "cli": NORA_CLI,
        "cli_available": ok,
        "cli_banner": banner,
        "integrators": list(INTEGRATORS),
        "modes": list(MODES),
        "materials": list(MATERIAL_TYPES),
        "light_types": list(LIGHT_TYPES),
        "camera_types": list(CAMERA_TYPES),
        "scene_formats": list(SCENE_EXTS),
        "builtin_scenes": list(BUILTIN_SCENES),
        "output_formats": list(OUTPUT_EXTS),
        "output_dir": str(OUTPUT_DIR),
        "features": [
            "checkpoints (.nrck) via nora-cli --checkpoint/--resume",
            "AOVs, LightMix, bake, tiles, animation frames via nora-cli",
            "OSL shaders (--shader) and shader graphs (--graph)",
            "environment maps, analytic sky, participating media",
        ],
        "limits": {
            "max_width": MAX_WIDTH, "max_height": MAX_HEIGHT,
            "max_spp": MAX_SPP, "max_time_seconds": MAX_TIME_SECONDS,
        },
    }


@mcp.tool()
def list_scenes() -> dict:
    """List the scenes Nora can render: the two built-ins plus the .nora
    scene files and mesh files bundled in the repo."""
    scenes: list[dict] = [
        {"name": name, "kind": "builtin", "path": name}
        for name in BUILTIN_SCENES
    ]
    for pattern in ("examples/scenes/*.nora", "scenes/*"):
        for p in sorted((REPO_ROOT / pattern.split("/")[0]).rglob(
                "/".join(pattern.split("/")[1:]))):
            if p.suffix.lower() in SCENE_EXTS:
                scenes.append({
                    "name": p.stem,
                    "kind": "nora-scene" if p.suffix == ".nora" else "mesh",
                    "path": str(p.relative_to(REPO_ROOT)),
                    "size_bytes": p.stat().st_size,
                })
    return {"repo_root": str(REPO_ROOT), "scenes": scenes}


@mcp.tool()
def get_scene_info(scene: str) -> dict:
    """Describe a scene. For .nora JSON files this parses objects,
    materials, lights, camera and render settings. For built-ins and mesh
    files it returns file metadata only — no details are invented."""
    arg = resolve_scene(scene)
    if scene in BUILTIN_SCENES:
        return {
            "name": scene, "kind": "builtin",
            "note": ("Built-in Cornell box (cornell-glass adds a dispersive "
                     "glass sphere). No scene file exists; use render() or "
                     "create_scene_variant() to work with it."),
        }
    p = Path(arg)
    info: dict = {
        "name": p.stem,
        "kind": "nora-scene" if p.suffix == ".nora" else "mesh",
        "path": str(p.relative_to(REPO_ROOT)) if _is_within(p, REPO_ROOT)
                else str(p),
        "size_bytes": p.stat().st_size,
    }
    if p.suffix != ".nora":
        info["note"] = ("Mesh file: object/material detail is only known "
                        "after the renderer loads it; render it to inspect.")
        return info
    data = json.loads(p.read_text())
    info.update({
        "scene_name": data.get("name"),
        "objects": [
            {"name": o.get("name"), "mesh": o.get("mesh"),
             "translation": o.get("translation"),
             "rotation": o.get("rotation"), "scale": o.get("scale")}
            for o in data.get("objects", [])
        ],
        "materials": [
            {"name": m.get("name"), "type": m.get("type"),
             "color": m.get("color"), "roughness": m.get("roughness"),
             "ior": m.get("ior"), "emission": m.get("emission"),
             "emission_strength": m.get("emission_strength")}
            for m in data.get("materials", [])
        ],
        "lights": data.get("lights", []),
        "camera": data.get("camera"),
        "environment": data.get("environment"),
        "render": data.get("render"),
    })
    return info


@mcp.tool()
def render(scene: str = "cornell", integrator: str = "pt",
           mode: str = "rgb", width: int = 128, height: int = 128,
           spp: int = 4, time_seconds: float | None = None,
           output: str | None = None, fov: float | None = None,
           camera_pos: str | None = None, camera_target: str | None = None,
           seed: int | None = None, threads: int | None = None) -> dict:
    """Render a scene with nora-cli and return the output file, elapsed
    time and settings used. Cheap defaults (PT, 128x128, 4 spp) so a smoke
    test is fast; pass time_seconds instead of spp for MLT time budgets."""
    scene_arg = resolve_scene(scene)
    if integrator not in INTEGRATORS:
        raise ValueError(f"integrator must be one of {INTEGRATORS}")
    if mode not in MODES:
        raise ValueError(f"mode must be one of {MODES}")
    if not (1 <= width <= MAX_WIDTH and 1 <= height <= MAX_HEIGHT):
        raise ValueError(f"width/height must be 1..{MAX_WIDTH}")
    if not (1 <= spp <= MAX_SPP):
        raise ValueError(f"spp must be 1..{MAX_SPP}")
    if time_seconds is not None and not (0 < time_seconds <= MAX_TIME_SECONDS):
        raise ValueError(f"time_seconds must be 0..{MAX_TIME_SECONDS}")
    if threads is not None and not (1 <= threads <= MAX_THREADS):
        raise ValueError(f"threads must be 1..{MAX_THREADS}")
    out = resolve_output(output, f"{Path(scene).stem}_{integrator}_{width}x{height}.png")
    args = [scene_arg, "--integrator", integrator, "--mode", mode,
            "--width", str(width), "--height", str(height),
            "--spp", str(spp), "-o", str(out), "-q"]
    if time_seconds is not None:
        args += ["--time", str(time_seconds)]
    if fov is not None:
        args += ["--fov", str(fov)]
    if camera_pos:
        args += ["--camera-pos", camera_pos]
    if camera_target:
        args += ["--camera-target", camera_target]
    if seed is not None:
        args += ["--seed", str(seed)]
    if threads is not None:
        args += ["--threads", str(threads)]
    timeout = (time_seconds or 60.0) + RENDER_TIMEOUT_SLACK
    t0 = time.monotonic()
    try:
        r = _run_cli(args, timeout=timeout)
    except subprocess.TimeoutExpired:
        return {"ok": False, "error": f"render timed out after {timeout:.0f}s",
                "scene": scene, "output": str(out)}
    elapsed = time.monotonic() - t0
    if r.returncode != 0:
        return {"ok": False, "error": (r.stderr or r.stdout).strip()[-2000:],
                "scene": scene, "output": str(out),
                "elapsed_seconds": round(elapsed, 2)}
    return {
        "ok": True, "scene": scene, "output": str(out),
        "size_bytes": out.stat().st_size if out.is_file() else 0,
        "elapsed_seconds": round(elapsed, 2),
        "settings": {"integrator": integrator, "mode": mode,
                     "width": width, "height": height, "spp": spp,
                     "time_seconds": time_seconds, "fov": fov,
                     "camera_pos": camera_pos, "camera_target": camera_target,
                     "seed": seed, "threads": threads},
        "cli_output": (r.stdout or "").strip()[-1000:],
    }


@mcp.tool()
def create_scene_variant(scene: str, output_name: str,
                         camera_pos: str | None = None,
                         camera_target: str | None = None,
                         fov: float | None = None,
                         width: int | None = None, height: int | None = None,
                         integrator: str | None = None, mode: str | None = None,
                         spp: int | None = None,
                         environment: str | None = None,
                         object_name: str | None = None,
                         object_translation: str | None = None,
                         object_rotation: str | None = None,
                         object_scale: str | None = None,
                         material_name: str | None = None,
                         material_color: str | None = None) -> dict:
    """Create an edited *copy* of a scene as a new .nora file (bundled
    scenes are never modified). Works for any scene: built-ins and meshes
    are first exported with ``nora-cli --save-scene``. Returns the copy's
    path; render it with render()."""
    scene_arg = resolve_scene(scene)
    if not output_name.endswith(".nora"):
        raise ValueError("output_name must end in .nora")
    if "/" in output_name or "\\" in output_name:
        raise ValueError("output_name must be a plain file name")
    VARIANT_DIR.mkdir(parents=True, exist_ok=True)
    dest = VARIANT_DIR / output_name
    tmp = VARIANT_DIR / f".{output_name}.tmp.nora"
    # 1. Obtain a full .nora file for the source scene.
    if Path(scene_arg).suffix == ".nora":
        data = json.loads(Path(scene_arg).read_text())
    else:
        r = _run_cli([scene_arg, "--save-scene", str(tmp), "--no-render", "-q"],
                     timeout=120)
        if r.returncode != 0 or not tmp.is_file():
            raise ValueError(f"could not export scene '{scene}': "
                             f"{(r.stderr or r.stdout).strip()[-500:]}")
        data = json.loads(tmp.read_text())
        tmp.unlink(missing_ok=True)
    # 2. Apply edits.
    changes: list[str] = []
    if camera_pos or camera_target or fov is not None:
        cam = data.setdefault("camera", {})
        if camera_pos:
            cam["position"] = [float(v) for v in camera_pos.split(",")]
            changes.append(f"camera.position={camera_pos}")
        if camera_target:
            cam["target"] = [float(v) for v in camera_target.split(",")]
            changes.append(f"camera.target={camera_target}")
        if fov is not None:
            cam["fov"] = fov
            changes.append(f"fov={fov}")
    if width or height or integrator or mode or spp is not None:
        rnd = data.setdefault("render", {})
        if width:
            rnd["width"] = width; changes.append(f"width={width}")
        if height:
            rnd["height"] = height; changes.append(f"height={height}")
        if integrator:
            if integrator not in INTEGRATORS:
                raise ValueError(f"integrator must be one of {INTEGRATORS}")
            rnd["integrator"] = integrator; changes.append(f"integrator={integrator}")
        if mode:
            if mode not in MODES:
                raise ValueError(f"mode must be one of {MODES}")
            rnd["mode"] = mode; changes.append(f"mode={mode}")
        if spp is not None:
            rnd["spp"] = spp; changes.append(f"spp={spp}")
    if environment:
        data["environment"] = [float(v) for v in environment.split(",")]
        changes.append(f"environment={environment}")
    if object_name and (object_translation or object_rotation or object_scale):
        for obj in data.get("objects", []):
            if obj.get("name") == object_name:
                if object_translation:
                    obj["translation"] = [float(v) for v in object_translation.split(",")]
                if object_rotation:
                    obj["rotation"] = [float(v) for v in object_rotation.split(",")]
                if object_scale:
                    obj["scale"] = [float(v) for v in object_scale.split(",")]
                changes.append(f"object {object_name} moved/rotated/scaled")
                break
        else:
            raise ValueError(f"no object named '{object_name}' in scene")
    if material_name and material_color:
        for mat in data.get("materials", []):
            if mat.get("name") == material_name:
                mat["color"] = [float(v) for v in material_color.split(",")]
                changes.append(f"material {material_name} color={material_color}")
                break
        else:
            raise ValueError(f"no material named '{material_name}' in scene")
    data["name"] = f"{data.get('name', scene)} (variant)"
    dest.write_text(json.dumps(data, indent=2))
    return {"ok": True, "source_scene": scene, "variant": str(dest),
            "changes": changes}


@mcp.tool()
def list_outputs() -> dict:
    """List recent render outputs in the MCP output directory."""
    OUTPUT_DIR.mkdir(parents=True, exist_ok=True)
    files = []
    for p in sorted(OUTPUT_DIR.iterdir(), key=lambda x: x.stat().st_mtime,
                    reverse=True):
        if p.is_file():
            files.append({"name": p.name, "path": str(p),
                          "size_bytes": p.stat().st_size,
                          "modified": time.strftime("%Y-%m-%dT%H:%M:%S",
                                                    time.localtime(p.stat().st_mtime))})
    return {"output_dir": str(OUTPUT_DIR), "outputs": files}


@mcp.tool()
def status() -> dict:
    """Server status: is nora-cli reachable, where outputs go, recent output count."""
    ok, banner = _cli_available()
    OUTPUT_DIR.mkdir(parents=True, exist_ok=True)
    n_out = sum(1 for p in OUTPUT_DIR.iterdir() if p.is_file())
    return {"server": "nora-mcp v1", "cli": NORA_CLI, "cli_available": ok,
            "cli_banner": banner, "repo_root": str(REPO_ROOT),
            "output_dir": str(OUTPUT_DIR), "output_count": n_out}


@mcp.resource("nora://readme")
def readme_resource() -> str:
    """Nora README (project overview, CLI examples, roadmap)."""
    return (REPO_ROOT / "README.md").read_text()


@mcp.resource("nora://api-docs")
def api_docs_resource() -> str:
    """Nora API guide (C API, CLI integration, tile protocol)."""
    return (REPO_ROOT / "docs" / "API.md").read_text()


def main() -> None:
    mcp.run()


if __name__ == "__main__":
    main()
