# Vice City JP Retail TAS

Toolchain for tool-assisted speedruns of **Grand Theft Auto: Vice City** on the
**Capcom 2004 Japanese x86 retail build** — frame control, checkpoint-based
authoring, and frame-exact verification of long runs.

The target category is NoSSU (no save-loading inside the run), at roughly 47:50
(≈86,100 frames at 30 Hz). The original executable is never patched; the savestate
provider is used unmodified.

## Status

| Area | State |
| --- | --- |
| Frame stepping, freeze/resume, 30 fps continuous recording | Working |
| Checkpoint save/load, retakes, timeline playback | Working |
| Movie format, offline inspector/comparer, batched verification | Working |
| Savestate damage repairs (transmission, streaming, entities, model arrays, collision, path tables) | Working |
| Long-run verification | 20,166-frame take replayed frame-exact |
| Checkpoint cleanliness | `tainted=0` across repeated save/load cycles |
| Ped pool / ped instance state | Not covered |
| HUD message state (e.g. mission banner) | Cosmetic, not part of the gameplay digest |

## Features

- **Frame-exact control** — step one frame, freeze at a verified boundary, resume
  at 30 fps; the controller only mutates state at boundaries.
- **Checkpoint-based authoring** — save a checkpoint at any verified frame, retake
  from it after an error, and keep the take continuous: the exported movie is
  `prefix + corrected branch`, so it still starts at frame 0.
- **Verification** — per-frame input, gameplay-digest and RNG comparison in
  1,000-frame batches, with the first differing frame and component reported.
- **Savestate repair layer** — after every load the controller repairs the damage
  caused by the provider's word-pattern graphics remap. See
  [docs/SAVESTATE-FIXES.md](docs/SAVESTATE-FIXES.md).
- **Script command monitor** — `-TraceScriptCommands` shows every script command
  executed in the last frame, making `WAIT 0` polling loops and cutscene/mission
  skip windows visible instead of a frozen instruction pointer.
- **Tooling** — movie inspector, movie comparer, control-trace extractor for
  replaying an old movie's inputs into a new take.

## Requirements

- Windows, 32-bit target.
- Grand Theft Auto: Vice City, Capcom 2004 Japanese x86 retail executable.
- [gta_savestates](https://github.com/Crab1k/gta_savestates) savestate provider
  installed separately. It is **not** bundled here and carries its own terms; this
  repository only contains code that cooperates with it.
- Visual Studio with the Desktop C++ workload (MSVC 14.44 used here) and the
  Windows SDK. The launcher builds with the .NET Framework C# compiler included in
  Windows.

## Build

From an **x86 Native Tools Command Prompt**:

```cmd
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x86 -vcvars_ver=14.44
tas\build.cmd
```

The build produces `tas-probe.exe`, `tas-jp-probe.dll`, `tas-launcher.exe`,
`tas-inspect.exe`, `tas-compare.exe` and `tas-extract-trace.exe` under `tas\build`,
then runs `tas-test.exe` (fixture replays; the reported mismatch at frame 437 is the
deliberate negative case).

## Quick start

1. Build, then open `tas\build\tas-launcher.exe`.
2. Point the launcher at the game folder and the provider folder; choose the run
   mode (New recording / Replay / Retake / NoSSU opening).
3. Launch. In gameplay:
   - **Insert** — freeze / resume at a boundary
   - **Page Down** — advance one frame (starts recording)
   - **Home** or **Shift+Home** — start / stop continuous 30 fps recording
   - **F4** then **F5** — save checkpoint into the selected slot
   - **F8** then **F9** — load the selected checkpoint
   - **F10** — finish and export
4. Export produces `movie.vctas` and, for retakes, `branch.vctas`.

Full key list and workflows: [docs/TAS-FRAMEWORK.md](docs/TAS-FRAMEWORK.md).

## Repository layout

```
tas/
  build.cmd                 build entry point
  jp_probe.cpp/.h           injected probe DLL: hooks, capture, checkpoint state
  probe_control.cpp/.h      controller: TAS loop, HUD, timeline, verification
  probe_run.cpp             probe harness entry
  control_hud.cpp/.h        overlay windows
  jp_movie.h, replay.*      movie format and replay core
  inspect_movie.cpp         offline movie inspector
  compare.cpp               offline movie comparer
  extract_trace.cpp         movie -> control-trace TSV
  recording_launcher.cs     recording library launcher
  launch-jp.ps1             staging and launch script
  docs/                     documentation (see below)
```

## Documentation

- [Framework overview](docs/TAS-FRAMEWORK.md) — components, frame pipeline, movie
  format, checkpoint model, UI, workflows, build.
- [Savestate fixes and evidence](docs/SAVESTATE-FIXES.md) — the damage classes the
  controller repairs after every load, with measurements and known gaps.
- [Working log](docs/WORKING-LOG.md) — per-feature history and investigation notes.

## Notes

- `movieFrameLimit` is 100,000 frames (≈55:33 at 30 Hz) and applies to the absolute
  movie cursor. A 47:50 run uses ≈86,100 frames.
- With `ForceRecreate` the provider recreates graphics objects at new addresses on
  every load, so all repairs are validated structurally before writing; address-only
  restoration is unsafe and is disabled behind a marker.
- Keep the game window focused: focus loss has been observed to crash inside the
  audio and D3D layers.

## License

No license file is present yet. Third-party components (the savestate provider and
the game itself) are not distributed with this project.
