# step_stl_viewer.wlx — STEP & STL 3D Viewer Plugin for Double Commander

Interactive 3D CAD viewer (`WLX` Lister & Quick View plugin) for **Double Commander** on Linux (supports both `doublecmd-gtk` GTK2 and `doublecmd-gtk3` GTK3).

## Features

- **Full B-Rep STEP support** (`.step`, `.stp`, `.p21`, plus `.igs`/`.iges`/`.brep` via bundled OpenCascade `occt-import-js` WebAssembly engine):
  - Multi-body solids, surfaces, and mechanical/PCB assemblies
  - Per-part and per-BRep-face CAD colors
  - True topological CAD B-Rep feature edges (clean planar & cylindrical faces with zero triangulation noise)
  - Persistent background worker + binary mesh cache (`~/.cache/wlx_step_stl/`) so previously viewed STEP files open in **< 1 ms**
  - Asynchronous non-blocking loading with animated progress indicator so Double Commander never freezes during `Ctrl+Q` browsing
- **Fast native C++ STL support** (`.stl` Binary & ASCII):
  - Spatial vertex welding, 35° crease-angle normal smoothing, sharp feature edge extraction, and binary RGB555 color attributes
  - Sub-2 ms instant loading
- **High-speed multi-threaded 3D viewport**:
  - 1× interactive rasterization during mouse drag/zoom + automatic **2×2 SSAA** anti-aliased refinement when idle
  - Studio 3-point lighting with two-sided normal shading and depth-biased CAD edges
  - Live bounding-box dimensions (`ΔX × ΔY × ΔZ mm`), part/triangle counts, and 3D `XYZ` orientation triad
  - Clickable top-right viewport toolbar (works in `Ctrl+Q` Quick View without leaving the file panel!)
  - `Ctrl+C` (`lc_copy`) copies the rendered 3D view directly to the clipboard

## Controls

| Input | Action |
|---|---|
| **Left-drag** | Orbit / rotate model |
| **Shift + Left-drag** / **Middle-drag** / **Right-drag** | Pan model |
| **Mouse wheel** / **`+`** / **`-`** | Zoom in / out |
| **Double-click** / **`Home`** / **`F`** / **`R`** | Fit model to window (reset isometric view) |
| **`0`** | Isometric view |
| **`1`** / **`3`** / **`7`** | Front / Right / Top view (`Ctrl` flips to Back / Left / Bottom) |
| **`5`** / **`P`** | Toggle Perspective / Orthographic projection |
| **`W`** | Cycle display mode: `Edges` → `Shaded` → `X-Ray` → `Wireframe` |
| **`E`** | Toggle CAD feature edges |
| **`U`** | Toggle Up-axis (`Z↑` CAD vs `Y↑`) |
| **`B`** | Toggle Dark / Light studio theme |
| **`I`** | Show / hide HUD overlay |
| **`Ctrl+C`** (in Lister `F3`) | Copy rendered image to clipboard |

## Build & Install

No `-dev` GTK/Cairo header packages are required to compile — only `g++` (C++17) and `node` (for OpenCascade STEP B-Rep tessellation).

```bash
make
make test
make install
```

This installs the plugin to:
`~/.local/share/doublecmd/plugins/wlx/step_stl_viewer/step_stl_viewer.wlx`

### Adding in Double Commander (if Double Commander was running during `make install`)

1. Open **Configuration → Options → Plugins → Plugins WLX**
2. Click **Add** and select:
   `~/.local/share/doublecmd/plugins/wlx/step_stl_viewer/step_stl_viewer.wlx`
3. Click **OK** — press **`F3`** (Lister) or **`Ctrl+Q`** (Quick View) on any `.step`, `.stp`, or `.stl` file!

*(Or close Double Commander and run `./install.sh` to register it automatically in `~/.config/doublecmd/doublecmd.xml`.)*
