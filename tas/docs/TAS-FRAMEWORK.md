# TAS framework overview

Toolchain for tool-assisted speedruns of **Grand Theft Auto: Vice City**, Capcom
2004 Japanese x86 retail build. The design goal is frame-exact recording and
replay of a long run (NoSSU category, target ≈47:50 ≈ 86,100 frames at 30 Hz)
using checkpoint-based authoring, while keeping the original executable untouched
and the savestate provider unmodified.

Related documents:

* [Savestate fixes and evidence](SAVESTATE-FIXES.md) — every repair the controller
  applies after a checkpoint load, with measurements.
* [../README.md](../README.md) — the detailed working log, per-feature history and
  investigation notes.
* [../HANDOFF.md](../HANDOFF.md) — current session handoff.

## Components

| Binary / script | Role |
| --- | --- |
| `tas-jp-probe.dll` | Injected into the game. Hooks the frame pipeline, captures input, applies checkpoint state, records gameplay digests and RNG samples, exposes a shared `jp::Report` to the controller. |
| `tas-probe.exe` | The controller. Owns the TAS loop: freeze/step/run, checkpoint save/load, recording, replay, verification, HUD and timeline windows. |
| `tas-launcher.exe` (`recording_launcher.cs`) | Recording library UI: stages a run directory, copies movie/checkpoint inputs, sets provider options, launches the game and the controller. |
| `tas-inspect.exe` | Offline movie inspector: frame counts, settings, input traces, digests. |
| `tas-compare.exe` | Offline movie comparison: settings, inputs, frame counts and gameplay digests; exit 0/1/2. |
| `tas-extract-trace.exe` | Extracts the input stream of a movie into a control-trace TSV for replay (`tas-extract-trace movie.vctas out.tsv [start] [end]`). |
| `launch-jp.ps1` | PowerShell entry point used by the launcher and by scripts; stages the run folder and starts the game + controller. |
| `probe-jp.ps1`, `seek-jp.ps1`, `new-drive-trace.ps1`, `compare-player-traces.ps1` | Helper scripts for control runs, seeking, trace authoring and comparisons. |
| `build.cmd` | Builds everything with MSVC x86 (`/W4 /WX /std:c++20`), runs `tas-test.exe`. |

The controller and the DLL communicate through a single shared-memory `jp::Report`.
New fields are appended at the end of the struct so a stale binary pair cannot
silently shift existing offsets.

## Frame pipeline

The probe hooks these call sites in order:

```
Idle 0x4A5500 -> Frontend 0x4A5512 -> Timer 0x4A56A7 -> Process 0x4A56C0
   inside Process: Pads 0x4A3D32 -> population hooks -> World 0x4A3EE8
```

A **frame boundary** is captured when the game reaches a stable point after the
world update. The controller only changes state at boundaries: this is what makes
single-frame stepping, freeze/resume and checkpoint saves deterministic.

Each boundary carries a `ControlBoundary`: cursor (absolute movie frame), timer
frame, game milliseconds, player sample, memory telemetry and an optional barrier.
`AdvancedFrames` verifies that a step/replay advanced exactly the requested number
of updates, and that the timer/clock did not drift.

## Movie format

* `*.vctas` files, schemas `0x4A500001..5` (drafts `0x4A50D002`).
* Header: settings, frame count, then per-frame input samples; optional per-frame
  gameplay digest and RNG samples.
* `movieFrameLimit = 100,000` frames (≈55:33 at 30 Hz). The limit applies to the
  **absolute** movie cursor, not to a branch length.
* A take is exported as `movie.vctas` (the base movie) and `branch.vctas`
  (`prefix + corrected branch`, where the prefix is the original movie up to
  `branchAt`). Retakes therefore splice into one seamless movie that still starts
  at frame 0.

### Verification

`CompareFrames` compares, per frame: input samples, gameplay digest, and RNG
samples. Replays run in batches (`-BatchFrames 1000`); each batch prints
`movie batch verification frames=A-B: N frames match` or names the first differing
frame and the component that differed. `retake verification: checkpoint=…
target=… replayed=… frames match` is the summary line.

### RNG

The game uses a per-thread CRT rand state in TLS (`jp::rngTlsIndex = 0x6DBB18`,
lookup `0x668560`, seed at `+8`). The probe samples it before and after each
world update and records the seed chain. A `-ConstantRng` diagnostic reseeds to 42
at pads/process/world entry; it is never used for real verification.

## Checkpoint model

* Ten provider slots. One slot is the writable working slot; the rest can hold
  archived checkpoints or frame markers.
* Saving a checkpoint writes a provider `.sast` plus TAS verification metadata.
  Loading it restores the snapshot, then the controller applies the repairs in
  [SAVESTATE-FIXES.md](SAVESTATE-FIXES.md) before the next update.
* A **retake** loads the nearest archived checkpoint at or before the requested
  frame, replays the movie inputs from there to that frame (verifying each batch),
  and hands control back so recording can continue.
* **Play from here** replays a selected checkpoint/frame in-session at 30 fps.
* Export ties checkpoint indexes to the exact movie hash.

## User interface

Two always-on-top windows plus the timeline:

* **Control panel** — phase, frame, selected slot, checkpoint state, hotkey hints.
* **Gameplay monitor** — live telemetry: position/velocity, weapon and ammo, phone
  and dialogue state, kept vehicles, mission script name and local offset, and the
  **Commands** block (see below). Panel height 660 px.
* **Timeline** — frame track, checkpoints, take/original selection, record and
  export buttons, retake/review controls.

### Commands block

When `-TraceScriptCommands` is active, the gameplay monitor shows every script
command the VM executed in the last frame that executed any:

```
generl1 n=7
04A2(00D6) 04B8(0038) 04C4(00D6)
04E6(00DB) 04FF(00D6) 0508(0002)
```

The list is **sticky**: it keeps the last non-empty frame so it does not flicker
while stepping. It exists because a single IP sample only shows the last command of
a frame; inside a `WAIT 0` polling loop the offset looks frozen. Seeing the full
command list makes script skip windows visible (for example the `general1` cutscene
skip: the loop's command count changes when the player enters the trigger area, and
the next button press takes the `GOTO` branch).

### Hotkeys

| Key | Action |
| --- | --- |
| `Insert` | Freeze / resume (parks at a boundary) |
| `Page Down` | Advance exactly one frame (starts recording) |
| `Home` / `Shift+Home` | Start/stop continuous 30 fps recording |
| `F4` then `F5` | Save checkpoint into the selected slot |
| `F8` then `F9` | Load the selected checkpoint |
| `F6` / `F7` | Previous / next slot |
| `F10` | Finish and export |
| `F11` then `F9` | Rewind one frame (while frozen) |
| `Ctrl+F10` | Show/hide the TAS windows |
| `Ctrl+Insert` | Toggle mouse mode |

## Workflows

**Start a run from frame 0.** New game → `Insert` → `F4`/`F5` to save the anchor at
the earliest gameplay frame → `F8`/`F9` to restore → `Home` to record.
Save further checkpoints at mission boundaries.

**Retake an error.** `Insert` → `F8`/`F9` on a checkpoint → play the correction →
keep recording. The branch splices into the same movie.

**Recover controls from an old movie.** `tas-extract-trace` produces a TSV; launch
with `-Retake -PreviewFrame <start> -ControlTrace <tsv>`. The controller replays the
recorded inputs into a fresh take and records the result. Useful to avoid re-playing
long verified stretches; expect RNG divergence at some point after which manual
recording resumes.

**Verify a take.** Launch with `-Retake -PreviewFrame <end> -BatchFrames 1000`; the
controller replays from the nearest checkpoint and prints per-batch matches.

## Diagnostic flags

| Flag | Purpose |
| --- | --- |
| `-TraceScriptCommands` | Per-frame script command list in the HUD/log. |
| `-NoRestore` | Disable all checkpoint repairs (A/B control). |
| `-NoDonorRestore` | Disable only the start-snapshot donor repairs. |
| `-ConstantRng` | Reseed RNG to 42 each phase; determinism probing only. |
| `-DiskCheckpointLoads` | Force re-creation of graphics objects on load (default for authoring). |
| `-AllowUserSettingsChange` | Relax the `gta_vc.set` fingerprint check. |
| `-TraceRngFrame <frame>` | Detailed RNG trace at one absolute frame. |

## Build and test

From an x86 Native Tools Command Prompt with the C++ workload and Windows SDK:

```cmd
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x86 -vcvars_ver=14.44
tas\build.cmd
```

`build.cmd` compiles the probe DLL, controller, inspector, comparer, trace
extractor and launcher, then runs `tas-test.exe` (fixture replays; a deliberate
mismatch at frame 437 is part of the test). MSVC 14.44, `/W4 /WX`, C++20.

## Status

Verified on the JP retail build: frame-exact replay of a 20,166-frame take,
three clean save/load cycles with `tainted=0`, continuous recording at 29.98 fps,
and the model-array repair eliminating stretched-limb corruption. Open items are
listed at the end of [SAVESTATE-FIXES.md](SAVESTATE-FIXES.md).
