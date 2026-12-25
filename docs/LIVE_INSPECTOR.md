# Live inspector and script output

The optional inspector is an in-process, second SDL3 window. It reads the current `App` / `LevelData` / `Stage` /
`GameObject` / Ni scene graph / script VM objects after each game frame and presents a bounded, read-only snapshot.
It does not reopen NIF files, reparse the level from disc, or feed changes back into the game.

## Start it

Pass the options after the ISO or extracted-disc path:

```text
FuturamaRecomp.exe "D:\Games\Futurama" --inspector
FuturamaRecomp.exe "D:\Games\Futurama" --viewer
FuturamaRecomp.exe "D:\Games\Futurama" --inspector --viewer
FuturamaRecomp.exe "D:\Games\Futurama" --script-log
FuturamaRecomp.exe "D:\Games\Futurama" --script-log --console
```

When launched from a terminal, `--script-log` writes to that terminal. When a Windows GUI-subsystem launch has no
console attached, script logging opens one automatically. `--console` explicitly opens/attaches a console.
`--inspector` opens the separate state window and enables script logging automatically. `--viewer` opens a separate
window that renders the live Ni scene through the game's existing NiXBoxRenderer and D3D11 device; it owns an
independent camera, render texture and swap chain, not a second graphics device. Combine it with `--inspector` to use
both windows. The command-line options
can also be used without an explicit disc path; the usual disc picker/remembered path is used.

## Inspector pages

- **Overview (F1):** active context, level, current stage, player position/health, stages and aggregate counts.
- **Objects (F2):** live objects owned by the level or its stages, definitions, IDs, world positions, state flags and
  character health/type.
- **Scene (F3):** the current Ni scene graph, indented by parent/child depth, with world transforms, flags and child
  counts.
- **Scripts (F4):** the active level program's threads, tags, PCs relative to the bytecode start, timers, waits and
  end/finish flags; the global VM thread and memory counters are shown above the list.
- **Console (F5):** a rolling buffer of the most recent `FsDebugPrint` calls.

The inspector opens on **Console** by default. The collection bar directly below the page tabs contains clickable
switches for **Overview**, **Objects**, **Scene**, and **Scripts**. The switches are also available using number keys
**1–4** while the inspector has focus. All four game-state collectors start disabled, so opening the inspector to
watch script output does not walk the object list, scene graph, stages, or VM threads.

A switch means that a page is *allowed* to collect when selected. Collection remains page-specific: enabling Objects
while viewing Console does not collect objects in the background; it starts only after switching to Objects. Turning
a switch off immediately pauses that collector. The Console is different: it is an event-driven message stream, is
always drained independently of state snapshots, and does not need any of the game-state collectors enabled.

Use **Tab** to cycle pages and **F1–F5** to select a page directly. **Up/Down** moves the selected row. Lists are capped
to protect the running game from pathological levels.

## Live 3D viewer

The optional 3D viewer is a separate SDL window, but it reuses the game's `NiXBoxRenderer`, its D3D11 device and the
already-loaded Ni scene. It renders the scene a second time from its own `NiCamera` into a `NiRenderedTexture`, then
presents that texture through a second swap chain created on the same D3D11 device. Scene meshes, geometry buffers,
textures and material state are consumed by the existing game rendering path; the viewer does not rebuild geometry
or create a second graphics device/context.

The viewer camera defaults to a 90-degree vertical field of view. Use `[` and `]` to adjust the vertical FOV from 10 to 120 degrees. Near/far clipping scales with the active scene bounds; the near plane respects the NiCamera far/near precision limit without using a fixed 100,000-unit far plane. The render texture is aspect-fitted in the viewer window rather than stretched.

The viewer camera is independent. In particular, it does not borrow or overwrite the gameplay camera or the HUD
player-head cameras (`headCamera` and `maskCamera`), which continue to render as part of the normal game frame. The
auxiliary culling pass avoids changing the gameplay pass's `framesNotDrawn` counters, active switch/LOD selections,
billboard orientations, and room hint. It renders the game-selected switch/LOD frame and existing billboard pose;
choosing a different LOD or billboard orientation specifically for the viewer is intentionally deferred until those
updates can be made without mutating live game state.

Controls follow the web viewer's fly-camera scheme: hold **right mouse** and move to look around; **WASD** or the
**arrow keys** move along the view direction; **Q / E** move down / up; hold **Shift** for a 4x speed boost; and the
**mouse wheel** changes movement speed. Click the on-screen **Teleport to Player** button (or press **P**) to move the
viewer camera behind and above the active player and look back toward them. The button is disabled when no level player
is active. **F / Home** frames the current scene, **G** toggles wireframe, **L** toggles the viewer's lighting override,
and **Space** pauses/resumes the auxiliary render pass while keeping the last image visible. The viewer presents at up
to 30 Hz with swap interval disabled so it does not add a second VSync wait to the game loop.

### Object inspection and level overlays

Left-click a visible mesh or marker in the viewer to select it. The right-hand Object Inspector panel shows its Ni class
and name, parent chain, flags, local/world transforms, world bounds, mesh counts, material diffuse/emissive values,
texture name, properties, extra data, controllers, and relevant type-specific details for rooms, walls, portals, switches,
LODs and UDS markers. **Focus Selected** or **O** moves the viewer camera to the selected object's bounds; **Clear** or
**Esc** removes the selection. Selection is read-only and holds a reference to the selected Ni object so a streaming
removal cannot leave a dangling pointer.

The right-hand panel can switch between **Object Inspector** and **Scene Hierarchy**. Click **TREE (H)** or press **H**
to browse the active scene as an expandable parent/child tree. Click a disclosure marker (`[+]` / `[-]`) to collapse or
expand a node; click its name to select that live Ni object. The selected row stays highlighted, the viewer draws its
selection bounds, and the selected object's script references/pseudocode update just as they do after 3D picking.
The search field accepts text input and filters by object name or Ni class while retaining matching ancestors as context.
Use the mouse wheel over the tree to scroll, **R** or **REFRESH** to rebuild it after streamed scene changes, and
**OBJECT** or **H** to return to the property inspector. The hierarchy includes inactive switch/LOD branches and hidden
nodes so they can still be found and inspected. The tree is built only when opened/refreshed, is capped at 50,000 nodes,
and caches its visible rows rather than rescanning the scene each frame.

The **View Layers** panel contains independent switches for **Object Pick**, **Box Triggers**, **Spheres**, **Entities**,
**Links**, **Other Markers**, **Rooms**, **Walls**, **Portals** and **Ledges**. The same switches are available on keys
**1–0**, in that order. Trigger/entity/link markers are classified from the live `NiUDSNode` names and use their world
transforms and size vectors. A marker category that is hidden is also excluded from 3D mouse picking (and its selection outline
is suppressed); the scene hierarchy remains available for deliberately selecting hidden or inactive nodes. Room outlines are
reconstructed from the active `NiRoom` wall half-spaces; wall lines include their wall-normal indicators; portal outlines
use the portal's current world vertices; ledge edges come from the live `LevelData::edgeSets`, with active and inactive edges
drawn in different colours. The world-space lines and marker positions are projected into the viewer image and composited by
the same D3D11 device. Static overlay data is cached per level/scene and refreshed infrequently (or when streamed edge-set
counts change); triangle picking runs only in response to a left click. Selecting `NiTriShape`/triangle-strip geometry draws
a yellow mesh wireframe over the selected triangles instead of a bounding sphere. Skinned meshes use the renderer's own
`SkinDeform` routine to place the outline on the current deformed vertices; non-mesh objects retain their trigger bounds or
world-bound sphere fallback.

### Script references and pseudocode

When an object or trigger is selected, the viewer searches the active level's already-loaded `.ful` bytecode for
string constants matching the selected Ni node's name, its script-facing suffix (for names such as
`Box::CheckpointA`), string extra-data labels, and the names of its parent nodes. It then lists the calling functions
and the call/native associated with each match, following the same string-to-call association used by the web viewer.

Click **SCRIPT REFERENCES** in the Object Inspector or press **V** to open the pseudocode panel. Select a reference
from the left-hand list to display its decompiled function. Use the small **UP / DOWN** controls to page through
references and **Page Up / Page Down** to scroll through long functions. **Escape** closes the panel; selecting a
different object refreshes the references. The decompiler uses the level's `.dbg` sidecar for function, class and
variable names when `scripts\<level>.dbg` is available through the game's VFS. Without it, references still work,
but the pseudocode uses generated function/address names and less descriptive variable names.

The `.ful`/`.dbg` reader runs once when the level script is loaded. Decompilation is performed only when an object is
selected or a reference is chosen. Right-click an executable pseudocode line to toggle a non-pausing tracepoint. The
VM checks the corresponding bytecode address as it executes; each hit is queued to the stdout logger and the
inspector Console, and does not pause a thread or alter game scheduling. Tracepoint lines are gold, and the most
recently hit line is highlighted green in the pseudocode view.

On wide layouts, the **LIVE VARIABLES** column samples the selected function's active and saved caller frames. It
shows the `.dbg` argument/local names and types where available, or generated `arg_` / `local_` word slots when the
sidecar is missing. Variable names and values are rendered on separate, wrapped full-width rows so long debug symbols
cannot squeeze or truncate the value column. Scroll within **LIVE VARIABLES** to inspect wrapped names and long string
values. Drag the visible vertical grip between the pseudocode and **LIVE VARIABLES** columns to resize the inspector;
it can be widened to give values more room or narrowed to give pseudocode more room. String, float, integer, boolean
and `FuPoint3` values are decoded; values of other types are shown as raw VM words. This is a read-only snapshot of
the live VM memory and is refreshed with the viewer; it does not write to script frames.

The viewer's transparent UI/debug overlay is composited with the D3D11 blit pixel shader, which must preserve the
sampled texture alpha. If `fixedfunction.hlsl` is changed, regenerate the checked-in shader bytecode before building:

```powershell
py tools/compile_shaders.py
```

Run this from the `Recomp` directory with the Windows SDK installed (the script locates `fxc.exe`). This updates
`src/render/xd3d/ShaderBlobs.h`; then build the normal Release configuration.

The viewer uses the features currently implemented by the recomp's D3D11 renderer. Any renderer features that are
not yet ported in the game itself (for example, unsupported geometry/effect types) will also be absent from the viewer.
The HUD player-head/mask passes remain part of `App::Frame`; the viewer pass runs after the normal game frame and its
main-window presentation.

## Script-print instrumentation

The retail native table contains `FsDebugPrint` overloads for a format string followed by a small number of string,
integer or float arguments. The recomp's retail implementation returned without printing. With logging enabled, the
native now formats those arguments into host-side text and appends them to the rolling log/stdout. The native still
returns the same result and keeps the same VM stack effect; logging is opt-in and does not alter game state.

`FsPrintAt` is still left as the original no-op. The native 3D viewer is a separate window backed by the game's live D3D11 renderer. Its object-linked script
pseudocode panel uses the level's `.ful` bytecode and optional `.dbg` symbols as described above.

## Performance behaviour

The live inspector uses two independent cadences: the window is redrawn at 30 Hz, while enabled state snapshots are page-specific: Overview 10 Hz, Objects 5 Hz, Scene 2 Hz, and Scripts 10 Hz. A page switch or collection-switch change forces an immediate snapshot only when that page's collector is enabled. If the active page is disabled, the game-state snapshot builder is not called at all. The Console has no game-state polling cadence because its messages are drained as they are produced. Formatted object/scene/script rows are cached until the corresponding snapshot changes.

`FsDebugPrint` capture is a separate message stream. Messages receive monotonic sequence numbers, are drained every game frame regardless of the state-snapshot cadence or which collection switches are enabled, and are retained in the inspector's 512-line scrollback. Standard-output writes and flushing happen on a dedicated worker thread in batches, rather than blocking the script VM for each print. The stdout stream still receives every captured line.


### Animation preview materials and textures

The isolated animation preview reuses the game's D3D11/NiXBoxRenderer texture pipeline. `NiClone` intentionally
shares immutable geometry, texture and property objects, but it does not copy the renderer's pushed-down
`NiPropertyState` / `NiDynamicEffectState`. The preview therefore copies the selected object's ancestor property
references (root-most ancestor first) onto its private preview root and calls `UpdateProperties()` /
`UpdateEffects()` after attaching the clone. This restores inherited `NiTexturingProperty`, material, alpha and
vertex-colour state without changing the live level. Ancestor dynamic effects are retained as non-owning references;
they are not attached to the live effects' affected-node lists. Animation preview continues to suppress unsupported
property/texture controllers, since those may mutate properties or texture data shared with the running game.
