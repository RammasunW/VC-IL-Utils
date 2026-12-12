# Vice City TAS developer handoff

Status checked December 11, 2026, New York time. Start with [the transfer prompt](HANDOFF-PROMPT.md). [README.md](README.md) is the detailed engineering journal. [SHARING.md](SHARING.md), [the Simplified Chinese guide](README.zh-CN.md), and [optional plugin notes](OPTIONAL-PATCHES.md) describe setup and daily use.

## Folder map

| Purpose | Windows path |
| --- | --- |
| Existing Git workspace for ILUtils and this work | `C:\Users\XYZ\Documents\ChatGPT\revc` |
| TAS source and build scripts | `C:\Users\XYZ\Documents\ChatGPT\revc\tas` |
| Workspace build output and historical test runs | `C:\Users\XYZ\Documents\ChatGPT\revc\tas\build` |
| Evidence and QA helpers | `C:\Users\XYZ\Documents\ChatGPT\revc\tas\build\timeline-qa` |
| Isolated SSP game copy used for scripted tests | `C:\Users\XYZ\Documents\ChatGPT\revc\tas\build\game-window-qa\ssp` |
| Active launcher installation | `E:\GTAStuff\ViceCity-TAS-JP-Asset-Restore-Test` |
| Launcher executable | `E:\GTAStuff\ViceCity-TAS-JP-Asset-Restore-Test\build\tas-launcher.exe` |
| Active run library | `E:\GTAStuff\ViceCity-TAS-JP-Asset-Restore-Test\build` |
| Previous launcher and older recordings | `E:\GTAStuff\ViceCity-TAS-JP-Persistent-Checkpoints-2026-12-06` |
| Game installation | `E:\GTAVCjpcopy` |
| Standalone savestate provider | `E:\GTA Vice City Savestates` |
| Active game settings | `C:\Users\XYZ\Documents\GTA Vice City User Files` |
| Raw Windows crash dumps | `C:\Users\XYZ\AppData\Local\CrashDumps` |
| Local reVC reference | `E:\GTAStuff\re3-miami` |
| Local mission-script reference | `E:\GTAStuff\UndefinifiedMiami-master` |

`tas` is untracked in the existing ILUtils repository. `tas/build` is ignored. Cloning the ILUtils repository alone will miss both the TAS source and the evidence. The source handoff ZIP contains the independent TAS sources, selected logs and diagnostic scripts under `evidence\timeline-qa`, excerpts of the two most recent Cop Land runs in `evidence\run-excerpts`, and the matching opening fixture under `fixtures\opening-reference-ssp`. On this PC, use the original `tas\build\timeline-qa` folder for live QA. The complete recordings and test environment remain at their paths above. The QA game has junctions to retail assets and some scripts rely on that local layout.

## Decisions and scope

- Use the original Capcom 2004 Japan x86 executable. Match the exact executable before using the JP addresses. INTL can be added later with per-version tables modeled on ILUtils. Keep reVC, plugin-sdk, and the decompilations as references.
- Target an editable NoSSU speedrun. Keep retail behavior, frame timing and RNG faithful. Manipulate RNG in a verification movie through legal recorded inputs. Checkpoint restoration can restore exactly captured state. Do not force spawns, force seeds, or silently edit gameplay data to make a replay pass.
- Prioritize dependable load/save and verifiable replay. Keep the old take and its checkpoints when branching. Full editor automation, Love Juice, and support for other executables are later work.
- The provider's public repository showed no explicit license at the handoff. Keep independent code separate. Obtain permission before distributing a modified provider or incorporating its implementation. The provider interface currently uses its launcher, configurable default hotkeys, log acknowledgements, and verified `.sast` files. Do not distribute the game, its assets, personal saves, provider binaries, or raw dumps as part of the source handoff.

## Build and launch

From an **x86 Native Tools Command Prompt for Visual Studio**, run `tas\build.cmd` from the workspace root. From an extracted ZIP, run the same command from the directory containing `tas`. The installed toolset used here was MSVC 14.44. If needed, initialize it with `vcvarsall.bat x86 -vcvars_ver=14.44`. On this machine `vcvarsall.bat` is under `C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build`. A desktop C++ workload, Windows SDK, and the Windows .NET Framework C# compiler are used. `build.cmd` runs the offline fixture tests and builds the launcher, probe, controller, comparator and input inspector.

```powershell
.\tas\inspect-exe.ps1 -Path 'E:\GTAVCjpcopy\gta-vc.exe'
.\tas\build\tas-test.exe
.\tas\build\tas-launcher.exe
```

The existing `tas-test.exe` passed on December 11. Two 1,000-frame fixture replays matched and the deliberate mismatch at frame 437 was detected. `inspect-exe.ps1` confirmed machine `014C`, timestamp `40758BC6`, and base `00400000`. The workspace and deployed `tas-probe.exe` and `tas-jp-probe.dll` had matching hashes at handoff. No new runtime build was deployed for this handoff.

| Baseline dependency | SHA-256 |
| --- | --- |
| `E:\GTAVCjpcopy\gta-vc.exe` | `D3415027499D15589A33FEF4ACDE90B940D17FD6D47A5B617D791CC361E5AAF8` |
| `GTAVC-Savestates.exe` | `4D9FC44AF857E34D1659C25C23A9DD564AE8A725F820CE8116640A64BDAE6806` |
| `savestate.dll` | `99B6C0EDD7F50B5D03C86C359A0884D24362E8854D6219F0492A934F8CB3E8E3` |
| `gta_vc.set` for current verified repros | `373CDABDBE188486DA2DA9F9B16231DCDE8B1E11889129F72576F2FDC6A14051` |
| Active `tas-probe.exe` | `E3E83F1F162AD2E22442972714DF3D0E8A1132822FDD4BC74F4DAB6DFE8BA870` |
| Active `tas-jp-probe.dll` | `0A0E2BC5A20E8238B2F6C411E852F8989B1E65A71B1C2C96846CF344A9856CF2` |

The active install has Speedrun SilentPatch and its `ddraw.dll`, with no local `d3d8.dll` or `dinput8.dll` in `E:\GTAVCjpcopy`. Baseline snapshot graphics recreation was tested at 1440 × 1080. The historical standard package and optional-plugin builds have different requirements. SSP, d3d8to9, dinput8 and VC-Mouse-Fix can be optional in the experimental package. Cross-plugin support is an opt-in playback experiment with verification still active. Match the take's exact plugins, provider and user settings for debugging. Use **Setup** in the launcher to choose runtime folders, English or Simplified Chinese, window style and position.

`package-jp.ps1` exports a TAS-only user package, with `-OpeningReference` and optional plugin switches. The active installation has the SSP/no-d3d8 opening reference at `E:\GTAStuff\ViceCity-TAS-JP-Asset-Restore-Test\build\opening-reference-3\fresh-opening.log` with the matching manifest. It verifies 300 frames and accepts the intro skip at frame 17. Use the matching reference when packaging. The source handoff ZIP is separate from a launcher release.

## What is implemented

| Area | Code and behavior |
| --- | --- |
| Replay format and offline verification | `replay.h/.cpp`, `jp_movie*.h`, `compare.cpp`, `test.cpp`. `VCTAS001` stores old/new keyboard, mouse and controller, frontend events, timing and dialogue data, retail replay transitions, and per-frame gameplay and RNG verification. Setup fingerprints tie inputs to the game, configured files, and starting snapshot. |
| Live JP frame adapter | `jp_probe.cpp`, `jp_probe.h`, `jp_input.h`. Signature-checked JP hooks, freeze at a gameplay boundary, exact single step, recorded input injection, 30 Hz virtual time for normal authoring, recorded retail timer calls for unusual paths, original TLS RNG, population budget decisions, audio and streaming traces. |
| Controller and checkpoint archive | `probe_control.cpp`, `probe_run.cpp`, `launch-jp.ps1`, `probe-jp.ps1`. Same-session rewind/seek, fresh-process retakes, rolling provider slot with archived snapshots, verified prefixes and branch export, replay in batches, crash auto-export. `ReadCheckpointTables`, `ApplyCheckpoint` and `beginRetake` are key entry points for restore work. |
| User interface | `recording_launcher.cs`, `control_hud.cpp`, `inspect_movie.cpp`, `jp_telemetry.h`, `ui_language.h`. High-DPI bilingual library, names and notes, playback progress, checkpoint browsing, precise and live mouse input, cursor lock, external timeline, input view and live gameplay monitor. |
| Route tooling | Timed mission/phone dialogue, ready and accepted cutscene skip cues, visual fade preview, movement/vehicle telemetry, weapon tracking, pickup update phase, kept car timers, on-mission flag and local script position. In-game F1/F2/F3 playback and clip data are part of the movie. |

The original request included a 1,000-frame repeatability milestone. The offline fixture passes, and the engineering journal records JP driving, opening, individual mission, replay-clip, rewind, and cross-process tests. A complete fresh-launch NoSSU run has not been verified. The newest take is an authoring export with an independently checked prefix segment, not evidence of whole-run determinism. Existing hashes cover selected fields and did not catch the PCJ threshold change. Async stream completion, Miles timing, focus, rendering-dependent RNG and startup/TLS state remain relevant. The JP authoring limit is 100,000 frames, with a 192 MiB reader cap. A 47-minute run is about 84,600 updates at 30 Hz.

## Run files and daily workflow

The launcher scans `build` and its immediate child folders. **Refresh** picks up newly exported runs. **Add run folder** can import a run from elsewhere. The source take is `movie.vctas` for Original or `branch.vctas` for Alternate. Keep `manifest.json`, `movie-configuration.json`, `checkpoint.v1` and `savestates\slot01.sast` with it. Keep `retail-clips` for any in-game replay used. On each take, `*.vctas.checkpoints.v1` is the marker index, and `*.vctas.snapshots.v1` ties loadable checkpoints to the exact movie hash. The matching `checkpoint-snapshots\<SHA>.sast` and `checkpoint-snapshots\<SHA>.v1` hold the actual snapshot and boundary metadata. Frame markers alone can replay from an earlier snapshot. Same-volume hard links keep duplicate archives from taking extra space. Each copied archive can take hundreds of MiB per checkpoint and the current 84-snapshot set is about **22 GiB** if transferred independently. Copy selectively, preserve timestamped logs, and leave originals in place.

- **New recording** or **NoSSU opening** enters authoring. Freeze with **Insert**, set the start checkpoint from the timeline, then use **Page Down** for one frame or **Home** for continuous 30 FPS recording. **Page Down** while continuous switches to single-step. **Page Up** verifies one recorded frame. **F10** exports. The timeline can add a checkpoint, select Original or Alternate, **Seek**, **Play from here**, and **Export take**. Use **Ctrl+F10** to show the TAS windows and **Ctrl+Alt+Insert** to toggle the optional frame-step cursor lock. **Ctrl+Insert** toggles mouse modes.
- In **Retake from frame**, enter the desired frame explicitly. Enter gameplay and press **Insert**. With a loadable archived checkpoint the controller can automatically stage and restore it, then verify the gap. If it stays at the ordinary imported start prompt, use **F8 → F9** as indicated. Wait for `retake ready` before continuing. The earlier markers appear in the timeline when that handoff succeeds. Browse with **Previous / Next**, select a checkpoint, and **Seek** to jump. A direct load logs `replayFrames=0` or `replayedFrames=0`.
- **Replay** verifies the selected input movie. For ordinary replay, in gameplay press **Insert**, then **F8 → F9**. To play from an archived point without replaying the whole run, open a retake at that point and then use **Play from here**.
- **F1** plays or exits retail replay, **F2** saves a clip, and **F3** loads the clip. Hold the key and tap **Page Down** to use it in a step. Its gameplay updates are recorded in the movie. Keep checkpoints outside active retail replay.
- Keep the game focused during a pass. For manual tests, give the user the full sequence before they focus the game. When game control fails, read the `control-*.log`, `savestate.log`, and any `drive-*.log` or `gameplay-*.log` in **Last run folder**. Logs report the last complete movie cursor. Windows Application Error and WER events plus the local `.dmp` can identify the true exception when the game dialog fails.

## Recordings to preserve

All folders in this table are under `E:\GTAStuff\ViceCity-TAS-JP-Asset-Restore-Test\build`. Scan for newer exports first. Movie coordinates below are timeline frames, independent of JP timer frames.

| Folder and file | Status |
| --- | --- |
| `jp-a3b5c7aeb3ed40deb45555814798bdb8\movie.vctas` | Newest observed export, **63,828** frames, 84 archived snapshots. `control-20261211-003337-534.log` verified 83 frames from 62,200 to 62,283, then recorded 1,545 more with `issues=no`. At export the mission was still `protec3`. The provider logged `0xC0000005` reading null at `0x004878A5` at 00:34:56 after export and focus/menu activity. The call stack includes `mss32.dll`. This later fault has not been analyzed and should remain distinct from the transmission stack overflow. Full replay of this export is unverified. |
| `jp-2533d6e8019648108c71d09ca5f4359c\branch.vctas` | **62,283**-frame auto-export from the Cop Land crash, 84 archived snapshots. Use this **Alternate** take for the direct load tests at 57,718 and 59,515. Its `movie.vctas` is the older 62,808-frame input take. |
| `jp-4ad5d5de34bb49ea9ab784f7789ced43\branch.vctas` | **62,808**-frame alternate used for repeated forward replays. Several fresh runs and a same-session seek crashed around last cursor 62,287. It provides source inputs over the original failure. |
| `Bar Brawl recovery with checkpoints\branch.vctas` | **57,704**-frame recovery, 76 archived checkpoints plus start. Contains the repaired 56,451 snapshot and 63 earlier snapshots from `jp-0d1df481338749dca7bd9d667e44157d`, whose inputs/state matched through 43,516. The direct seek to 42,362 loaded with zero replayed frames. This copy ends at the tested handoff so the launcher defaults to it. |
| `jp-7cfcf85c32244fecb9f455bc7461e846\branch.vctas` | **58,376**-frame original Bar Brawl softlock. Its `control-20261210-222751-685.log` shows the PROTEC2 loop. The older recovery `Bar Brawl recovery 56451` keeps this full input history and has fewer archives. |
| `E:\GTA Vice City Savestates\savestates\slot02.sast` | Standalone provider test case supplied for already-corrupted graphics. Test a copy. |

The largest Cop Land archive is already present in the E: library. Its 63,828-frame movie SHA-256 is `1EF10322BB554705DAC26FF4A9070E897E673AB6088D4FE3984E5E8AB66EC6FE`. The crash alternate through 62,283 is `D68ADAF5F4141842779B15DA978DD6B283B7C2F5862EBD97FDBA9CB9D5C84327`. The 57,704-frame Bar Brawl recovery is `DD3D7F3DDA9BC7E965F46293E28154A7F5602D04BAB8BAE659640FF64DBA3C30`.

## Main issue to fix

**Graphics pointer remapping corrupts ordinary numeric data on load.** When the provider recreates D3D8 objects, its broad remap can replace a 32-bit word merely because its bits match an old graphics object address in the snapshot's `GPU8` catalog. The same bytes might encode a float, packed streaming flags, path indices, allocation flags, vertex data or animation keys. Later saves can persist the replacement. The rebuilt pointers vary by process, so the same checkpoint can fail in different places or appear to work temporarily. This is separate from the provider's retained GPU allocations and virtual-memory exhaustion during save/load stress.

### Cop Land transmission reproduction

1. Use the 62,283-frame **Alternate** take in `jp-2533d6e8019648108c71d09ca5f4359c`. Keep the recorded settings, use a fresh process, and enable **Load checkpoints from disk**. Use **Retake from frame 59515**. Keep the game parked after `retake ready`; this test requires zero input updates.
2. The archived snapshot hash for 59,515 is `e8e5acdba2b73382c3708d8a2bcb862acbb24163b5d34917d3e9363b6f38332b`. The JP PCJ600 first-gear upshift lives at `0x00976228`. Its snapshot word is `0x3DDCA630` (`0.10773885`) and is also present in that snapshot's GPU catalog. In the reproduced live restore, it became `0x1E6D8C90` before any movie frame. The replacement address will vary. The independent controller reported success because it does not hash this word. The same catalog collision exists at 58,914.
3. Checkpoint **57,718**, hash `eb4a2f6416f9720559f47c17bc7214066d1e47baca08375a8e8bf364406eb7cc`, retains `0x3DDCA630` on disk and after a tested fresh restore. This is a fallback for this issue. The full drive from that point is untested. Later archived snapshots 59,909, 60,003, 60,135, 60,301 and beyond had already stored altered thresholds in at least one take. The 62,200 snapshot has `0x2E632190`.
4. At the bridge the PCJ600 reached a speed above the corrupted first-gear upshift and below the still-valid second-gear downshift at `0x00976238`. Gear selection kept shifting both ways in `CalculateDriveAcceleration`. Five dumps contain the same two recursive return addresses (`0x005B2CDA`, `0x005B2D2C`) and primary exception `0xC00000FD` at `0x005B2D1B`. The secondary stack-space failure drawing the dialog is what WER reports as `gdi32full.dll+0x5CF3F`, `0xC0000005`. Do not treat the secondary code as a graphics-driver diagnosis. The latest crash preserved the complete alternate through 62,283.

Key files in the evidence folder are `cop-land-59515-restore-corruption.log` (lines 39 and 48–50), `cop-land-safe-checkpoint.log` (38–47), `cop-land-checkpoint-restore-risk.log`, `cop-land-bridge-checkpoints.log`, and `cop-land-bridge-crash-dumps.log` (36–38 and entry records for the other PIDs). `read-cop-land-dump.ps1` reads the original local dumps by PID 3596, 20964, 13584, 1904 and 26696. `verify-cop-land-restore-corruption.ps1` and `verify-cop-land-safe-checkpoint.ps1` are local live QA scripts using `verify-f3-replay.ps1` and `verify.ps1`. They launch their own test game, temporarily use matching settings, and create a test run. Read and adapt the paths before executing them. The portable bundle includes their source and output evidence, not the local test installation or settings files.

### Bar Brawl, earlier cases and existing safeguards

- Bar Brawl (`protec2`) repeatedly waited at local offset **1383** for UZI, BRASSKNUCKLE, M4, PCJ600, OCEANIC and SENTINEL. `brassknuckle.txd` was present in the IMG, but JP streaming entry **6721** held `0x2F4E02A0`, with invalid load-state byte `0xA0`. Its original value was `0x1A550000`. The bad entry was already present in archived snapshots back to 43,516. A separate copy of checkpoint **56,451** restores that four-byte word from the same movie's start snapshot. The 1,253 recorded frames through **57,704** matched. A new input branch loaded all six and passed the loop at **57,721**. Two unrelated TXD entries also had invalid states in those archives. Keep the original movie and the repair distinct. See `bar-brawl-56451-recovery.log` (91, 108, 333) and `bar-brawl-checkpoint-history.log` (66, 83).
- Earlier examples include packed path changes at frame **15,230**, missing streamed objects and crashes at `0x0040BED2`, Baron3's screwdriver texture softlock and boat-path crash at `0x00437B3D`, and sector-pool corruption behind `0x0050CFED`. Stretching geometry, elongated pedestrian faces and bad animation have also occurred with the standalone provider. The journal records targeted evidence and active safeguards for path links, path indices, streaming records, sector pool flags, and selected vertex/normal and animation arrays. The map, renderer and pink tint symptoms are not all proven to share a single cause.
- Disk recreation reduces a different repeated-load graphics problem. It makes the pointer-remap issue relevant even within the same process. The 32-bit address space can also run out when multiple checkpoints pin resources. The launcher reduces typical disk-mode arena reservation to 128 MiB and the controller reuses a writable provider slot. This improves headroom. It does not repair snapshots or all provider object lifetime issues.
- A late replay may still differ despite a clean restore. For example, replaying the old Bar Brawl branch all the way to 58,376 stopped on an engine-audio call mismatch at 58,017. The published recovery ends at the verified earlier handoff. Avoid assuming every replay divergence comes from the pointer remap.

## Plan for the next implementation

1. Establish the failing and clean baselines on independent game processes with the same settings. Capture the snapshot word, graphics catalog match, live word immediately after restore and the first later mismatch. Repeat both the same-process disk path and a fresh launch. Keep the diagnostics observational until the baseline is established.
2. Fix the provider boundary with the author's permission or an independent implementation. Prefer a versioned list of actual graphics-reference field locations with their expected original values and object kinds. Validate locations against the correct live regions and owner/layout before remapping, including legitimate aliases and references inside the arena. Cover textures, surfaces, vertex/index buffers and device bindings exercised by JP. For legacy files without field metadata, use proven reference layouts or keep support explicitly limited. Avoid scanning all words or disabling remapping globally.
3. If an interim TAS-side checkpoint safeguard is needed, read the original numeric fields from the verified snapshot and apply only that set at the frozen boundary. Extend checkpoint verification to surface a failure before `retake ready` rather than silently continuing. Historical snapshots with already-tainted bytes need a clean donor with provenance or an earlier retake. Do not change the game's transmission algorithm to hide the resulting crash.
4. Pass multiple restore/save/restore cycles in one process and across new processes, confirm graphics references resolve, and check unrelated data is stable before stepping. Use the two Cop Land checkpoints above plus archived known-good cases. Verify Bar Brawl exits the wait and replay Cop Land through/after the bridge with recorded inputs wherever they still verify. Compare the first failing frame and saved state across runs, and document intentional edits and any unrecoverable pieces. Keep the newest 63,828-frame movie as a separate test and investigate its late exception independently.
5. After restore is reliable, run the saved 1,000-frame driving comparison, verify consecutive NoSSU missions with retail replay and dialogue, join the verified cold-start handoff to an authored movie, then verify a full run across independent processes. Earlier trace tools and evidence in `README.md` cover population timing and RNG, voice timing, input, stream worker visibility, and fade/retail-replay edge cases.

## References

- Provider, including its JP-specific `src3/main3.cpp`, `hooks3.cpp`, `state3.cpp`, `game3.h/.cpp`, `lab3.cpp`, and `dist3/README-VC.md`. [Crab1k/gta_savestates](https://github.com/Crab1k/gta_savestates)
- Retail behavior references, including `Timer.cpp`, `Pad.cpp`, `Game.cpp`, `main.cpp`, `Streaming.cpp`, `General.h`, and `Transmission.cpp`. [reVC](https://github.com/mrxenginner/reVC) · [Vice City plugin-sdk](https://github.com/DK22Pac/plugin-sdk/tree/master/plugin_vc/game_vc) · [Miami decomp branch](https://github.com/VideogameSources/gta3-decomp/tree/miami)
- JP mission scripts for PROTEC2 (Bar Brawl), PROTEC3 (Cop Land), BARON3, phone calls and the other route missions. Use the version matching local `data/main.scm`. [UndefinifiedMiami](https://github.com/Sergeanur/UndefinifiedMiami/tree/pc_jp)
- Optional alternate mouse plugin. [VC-Mouse-Fix](https://github.com/MhmdFVC/VC-Mouse-Fix)
