# Vice City TAS for Japanese PC retail

[简体中文使用说明](README.zh-CN.md)

This Windows 10/11 test build targets the 32-bit Capcom 2004 Japanese release of GTA Vice City. The launcher uses .NET Framework 4.8 and Windows PowerShell. The archive contains the TAS tools, a verified New Game timing reference, and this guide.

## Install and launch

1. Get your own matching Japanese installation. For the standard build, install [d3d8to9 v1.16.0](https://github.com/crosire/d3d8to9/releases/tag/v1.16.0) and [Speedrun SilentPatch Build 13 for Vice City](https://github.com/Grovespaz/SpeedrunSilentPatch/releases/tag/SSP-Build-13). If your archive includes `OPTIONAL-PATCHES.md`, use its experimental setup instructions. Play once to confirm the game works, set the game resolution, then close it.
2. Obtain the Vice City build of [Crab1k's savestate provider](https://github.com/Crab1k/gta_savestates) from the author. Its folder needs `GTAVC-Savestates.exe`, `savestate.dll`, and `savestate.ini`. Use the default F5, F6, F7, and F9 bindings. The provider's source documentation describes its `GTAVC-Savestates.zip` packaging workflow if you already have authorized source access.
3. Extract the whole TAS archive into a writable local folder. Keep the scripts next to `build`, and leave `tas-launcher.exe.config` beside `tas-launcher.exe`. If Windows marks a trusted copy of the ZIP as downloaded and blocks its scripts, use the ZIP's **Properties → Unblock** before extracting it. Your Windows PowerShell script policy still applies.
4. Open `build\tas-launcher.exe`. Click **Setup…** (**设置…**), select the JP game folder and the savestate provider folder, and click **Save setup**. Choose **Auto (Windows)**, **English**, or **简体中文** under **Language**. The launcher reopens when the display language changes. New TAS windows and the input inspector use that language. Keep the game focused during startup and playback.

The tested JP `gta-vc.exe` SHA-256 is `D3415027499D15589A33FEF4ACDE90B940D17FD6D47A5B617D791CC361E5AAF8`. The provider fingerprints for this test build are below. Use these exact files to reproduce recordings from the same setup.

| Provider file | SHA-256 |
| --- | --- |
| `GTAVC-Savestates.exe` | `4D9FC44AF857E34D1659C25C23A9DD564AE8A725F820CE8116640A64BDAE6806` |
| `savestate.dll` | `99B6C0EDD7F50B5D03C86C359A0884D24362E8854D6219F0492A934F8CB3E8E3` |

## Game window

In **Setup**, use **Game window** to choose **Automatic**, **Show title bar**, or **Borderless**. Enable **Set starting position (px)** and enter the X and Y of the window's top-left corner. Coordinates use desktop pixels, with `0, 0` at the top left of the primary display. A display to the left or above can have negative coordinates. The settings apply the next time you launch the game.

Window placement keeps the selected game resolution. If the saved point is outside the connected displays, the game keeps its default position. Moving the game between recordings does not require **Allow changed game settings**.

With the savestate provider's windowed mode, a window that is too tall for the desktop stays borderless at its current resolution.

## Record, retake, and review

1. Click **New recording**. Enter gameplay and press **Insert** to freeze. **NoSSU opening** starts a New Game and freezes at the first playable input automatically.
2. In the timeline, click **Record from here** to save the start and record at 30 FPS. For frame-by-frame work, click **Set start** and use **Page Down**. **Home** starts or stops continuous recording.
3. Stop recording, select the frame you want to redo, and click **Add checkpoint**. The timeline goes to that frame and saves a retry marker. Click **Record from here** to start the retake. The first changed input creates an Alternate with the original opening and the new section.
4. Stop recording, choose **Original** or **Alternate**, and select a checkpoint or frame. Click **Play from here** to review at 30 FPS through the end of that take. Select **Start** for the whole take. **Stop review** or **Home** freezes playback.
5. Click **Export take** to finish the session and save the selected take. **Refresh** in the launcher lists it. **F10** still exports both takes when an Alternate exists.

The timeline uses the savestate provider's default keys and chooses cache slots automatically. Keep the game focused while using the timeline. Each take keeps one checkpoint per frame and saves its snapshot as soon as you add it. Use **Previous** and **Next** to browse checkpoints. When reopening with **Retake from frame**, enter a frame and press **Insert** in gameplay. If a saved snapshot exists, the tool loads the nearest one at or before the requested frame and plays only the remaining input. You can also click **Seek** on the timeline afterward. Older takes with frame markers alone still use the normal replay path. Each stored snapshot uses roughly as much disk space as a standalone savestate.

For playback, select a take, choose **Replay**, and click **Launch recording**. Once in gameplay, press **Insert**, then **F8 → F9** in slot 1. **Retake from frame** uses the same load keys and freezes at the chosen verified frame. Match the source game's resolution and settings. **Last run folder** opens the controller and provider logs if something fails. The two TAS windows require room outside the game window.

If the game closes during authoring, the controller attempts to export the completed movie frames and checkpoint index to **Last run folder**. Refresh the launcher to find the recovered take. This requires a matching starting checkpoint and a controller that is still running when the game closes.

During recording, **F1** plays or exits the game's recent replay, **F2** saves a clip, and **F3** opens a saved clip. To use one of these keys while frozen, hold it and tap **Page Down**. All in-game replay updates count toward the TAS movie. Save checkpoint snapshots before or after the replay.

The controls window and timeline show elapsed movie time in **MM:SS** at 30 FPS. Frame 12,000 reads **06:40**. The separate **Gameplay monitor** updates while playing, recording at 30 FPS, or stepping. It shows vehicle and player movement, weapons, pickup checks, cutscene cues, the JP phone cooldown, both dialogue slots, the on-mission flag, kept cars and active mission scripts. If desktop space is tight, the monitor uses the upper-right corner of the game window. **Ctrl+F10** hides or shows the TAS windows.

The phone countdown estimates when the cooldown clears. The script still checks whether a call can ring. Keep timed dialogue enabled for new inputs to time all JP scripted dialogue and phone calls in simulation frames. The tool pauses active mission voice and cutscene soundtrack streams during a TAS freeze. Dialogue counts marked with `~` estimate the remaining time from the live audio position. To correct short lines in an existing movie, retake from before the affected dialogue loads. The first changed finish reply starts an Alternate even with the same controller input.

## PowerShell launch error

If Windows PowerShell blocks `launch-jp.ps1` with `UnauthorizedAccess` and mentions `about_Execution_Policies`, check the source of the download. For a trusted copy, right-click the original ZIP, select **Properties → Unblock → Apply**, and extract it again to a fresh local folder. Windows can carry the download mark over to the scripts when it extracts them.

If there is no **Unblock** option or the script is still blocked, open **Windows PowerShell** and run `Get-ExecutionPolicy -List`. On a personal PC where both `MachinePolicy` and `UserPolicy` are `Undefined`, a user who chooses to allow local scripts can set `Set-ExecutionPolicy -Scope CurrentUser RemoteSigned` and retry with the unblocked archive. For a managed PC, consult the administrator. A policy that requires signed scripts also applies to this launcher.

## Send a recording separately

When you choose to share a recording and its snapshot, make a folder with `movie.vctas` or `branch.vctas`, `manifest.json`, `movie-configuration.json`, `checkpoint.v1`, and `savestates\slot01.sast`. Keep original filenames. Include `retail-clips` if the run folder contains it. Include the matching `.vctas.checkpoints.v1` file to share timeline markers and the matching `.vctas.snapshots.v1` file plus the `checkpoint-snapshots` folder to share the saved snapshots. The matching `.name.txt` and `.notes.txt` files are optional. Recipients can add the folder with **Add run folder**. They need matching game and provider files and the same video and user settings for strict verification.

The tools archive contains the launcher and its `.config`, the x86 probe/controller, the movie inspector and comparator, and the PowerShell scripts they use. Recipients supply the game and savestate provider separately. Strict movie verification checks the installed patch files and their hashes.
