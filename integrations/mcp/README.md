# Nora MCP server (v1)

Let an AI client control Nora through the [Model Context Protocol](https://modelcontextprotocol.io/)
(stdio JSON-RPC). The server is a thin wrapper around the already-built
`nora-cli` binary: it validates arguments, runs `nora-cli` as a subprocess
(no shell), and returns the output file. No rendering code lives in Python,
and `src/core/` is untouched.

## Setup

```sh
# 1. Build Nora (from the repo root) so nora-cli exists:
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DNORA_BUILD_GUI=OFF
cmake --build build -j

# 2. Create the venv and install the official MCP Python SDK:
python3 -m venv /path/to/nora-mcp-venv
/path/to/nora-mcp-venv/bin/pip install "mcp>=1.0"
```

## Run

```sh
NORA_CLI=/path/to/build/nora-cli \
  /path/to/nora-mcp-venv/bin/python integrations/mcp/nora_mcp_server.py
```

Environment variables:

| Variable | Default | Meaning |
|---|---|---|
| `NORA_CLI` | `<repo>/build/nora-cli`, else `nora-cli` on PATH | Renderer binary |
| `NORA_REPO_ROOT` | parent of `integrations/mcp/` | Repo root (scenes live here) |
| `NORA_OUTPUT_DIR` | `<repo>/integrations/mcp/outputs` | Where renders are written |

Point your MCP client at the command above as a stdio server, e.g.
Claude Desktop `mcpServers.nora`:

```json
{
  "mcpServers": {
    "nora": {
      "command": "/path/to/nora-mcp-venv/bin/python",
      "args": ["/path/to/Nora/integrations/mcp/nora_mcp_server.py"],
      "env": { "NORA_CLI": "/path/to/Nora/build/nora-cli" }
    }
  }
}
```

## Tools

| Tool | What it does |
|---|---|
| `get_capabilities` | Integrators, modes, materials, lights, cameras, formats, limits, CLI reachability |
| `list_scenes` | Built-ins (`cornell`, `cornell-glass`) + bundled `.nora` / mesh scenes |
| `get_scene_info` | Parsed `.nora` JSON (objects, materials, lights, camera, render settings); metadata only for built-ins/meshes |
| `render` | Render a scene via `nora-cli`; cheap defaults PT / 128x128 / 4 spp. Returns output path, size, elapsed time, settings |
| `create_scene_variant` | Edit a *copy* of a scene (camera, render settings, environment, object transform, material colour) as a new `.nora` file in `variants/`; bundled scenes are never modified |
| `list_outputs` | Recent renders in the output directory |
| `status` | CLI reachability, output directory, output count |

Resources: `nora://readme` (README.md) and `nora://api-docs` (docs/API.md).

## Safety

* Scene paths must be a built-in or a file inside the repo (or an explicit
  existing absolute path). Outputs land in `NORA_OUTPUT_DIR` unless an
  explicit absolute output path is given.
* Caps: 2048x2048, 16384 spp, 1800 s render time, 64 threads.
* No shell, no arbitrary commands, no file deletion, no overwriting of
  bundled scenes.

## Not in v1

Live GUI control, in-place scene editing, streaming render progress,
checkpoints/resume, AOV/LightMix/bake passes, OSL shader assignment — all
exist in `nora-cli` and are candidates for v2 (see
`~/workspace/analysis/Nora-mcp-v1.md` in the development workspace).
