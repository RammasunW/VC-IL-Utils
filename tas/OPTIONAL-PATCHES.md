# Optional plugins experiment for JP Vice City

Extract this archive into a separate folder. In **Setup**, select a separate copy of your Capcom JP installation and the usual Vice City savestate provider. The launcher accepts a game folder with either patch installed, both installed, or neither installed. Keep the original game folder intact for existing movies.

To try native Direct3D 8, use a game copy without the local `d3d8.dll`. To remove Speedrun SilentPatch, omit its `ddraw.dll`, `SpeedrunSilentPatchVC.asi`, and `SpeedrunSilentPatchVC.ini` from that copy. With no SSP plugin installed, the launcher defaults to the savestate provider's windowed mode, including with the mouse fix and ASI loader. A local `ddraw.dll` alone does not change this choice. For a setup with an external windowing tool, the PowerShell launch option `-SavestateWindowed:$false` leaves windowing to that tool.

Move the pointer into the focused game window to confine it during play or 30 FPS recording. This also works in borderless mode with SSP. Free the pointer for the desktop controls by freezing the TAS or switching windows.

For mouse sensitivity fixes without SSP, place the Win32 `dinput8.dll` from [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases/latest) and [VC-Mouse-Fix](https://github.com/MhmdFVC/VC-Mouse-Fix)'s `.asi` beside `gta-vc.exe`. DLLs with the same filename can come from different projects. In particular, the `dinput8.dll` shipped with VC-LocalUserFiles requires its companion `zz_VC-LocalUserFiles.asi`.

Use **New recording** to start from gameplay. **NoSSU opening** starts at frame zero when you have a verified opening log from the same plugin setup. The original intro movies can make startup longer without SSP.

The included references cover the four d3d8to9/SSP test combinations and the tested Win32 Ultimate ASI Loader + VC-Mouse-Fix setup without SSP or d3d8to9. With the mouse-fix setup, the 300-frame opening test completed and a 38-frame checkpoint movie matched across two launches.

Record and replay under the same configuration. The experimental launcher records installed `.asi`, `.dll`, and `.cxx` files and their matching root settings files, plus loader settings and plugin files and settings under `scripts`, `plugins`, `update`, and `modloader`. **Allow changed game settings** applies to the user settings file and leaves plugin checks enabled. Plugin files are checked on disk. A plugin's private runtime state may be outside the savestate provider's coverage.

In the **Cross-plugin replay** build, select **Replay** and check **Try with different plugins** to try a saved movie with your current setup. The launcher logs changed files in the new run's `manifest.json`. The original checkpoint, movie inputs and frame checks still apply. A different setup can fail to restore the checkpoint or produce a replay mismatch. Use the original resolution. **Retake from frame** and **NoSSU opening** continue to require a matching setup.

When the movie came from a different game folder, the cross-plugin build reconnects Vice City's restored file manager to your local installation before the first replay update. The savestate provider may still report that it could not reopen individual audio files from the sender's path. Review the replay result and the provider log separately when checking audio.

On the test PC, all four configurations completed the same 300-frame scripted opening and reached the same final player and vehicle positions. With neither patch installed, a 38-frame movie recorded from a gameplay checkpoint verified across two game processes. Runtime clocks and traffic varied across fresh launches, including repeats with both patches installed. In one stock launch, **NoSSU opening** stopped at verification because the initial RNG state differed from the reference. If you see that error, use **New recording** to start from gameplay.

Native Direct3D 8 and SSP removal can change compatibility on modern Windows. [d3d8to9](https://github.com/crosire/d3d8to9) translates graphics calls and can affect VSync and rendering. [Speedrun SilentPatch](https://ssp.gta.run/vice-city/) also affects mouse sensitivity, startup, and some New Game state, including respray and emergency dispatch resets.

## 简体中文

请将实验版解压到独立文件夹。复制日版游戏，在启动器的**设置**中选择副本和原有的即时存档工具。两项补丁均为可选。请保留原游戏文件夹，用于回放已有的录像。

要测试原生 Direct3D 8，请使用不含 `d3d8.dll` 的游戏副本。要移除 Speedrun SilentPatch，请在副本中省略其 `ddraw.dll`、`SpeedrunSilentPatchVC.asi` 和 `SpeedrunSilentPatchVC.ini`。未安装 SSP 插件时，启动器默认使用即时存档工具的窗口模式，包括使用鼠标修复和 ASI 加载器的情况。单独存在 `ddraw.dll` 不会改变此设置。如果使用外部窗口化工具，可以在 PowerShell 启动时指定 `-SavestateWindowed:$false`，由该工具管理窗口。

将鼠标移入处于前台的游戏窗口后，游戏运行或以 30 FPS 连续录制时，鼠标会限制在游戏窗口内。安装 SSP 并使用无边框模式时同样适用。冻结 TAS 或切换窗口即可释放鼠标，使用桌面控件。

如果不用 SSP 但需要鼠标灵敏度修复，把 [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases/latest) 的 Win32 版 `dinput8.dll` 和 [VC-Mouse-Fix](https://github.com/MhmdFVC/VC-Mouse-Fix) 的 `.asi` 放在 `gta-vc.exe` 旁。不同项目可能使用相同的 DLL 文件名。VC-LocalUserFiles 附带的同名 DLL 需要配套的 `zz_VC-LocalUserFiles.asi`。

点击**新建录像**可从游戏中开始录制。**NoSSU 开局**需要与插件配置匹配且已验证的日志，才能从第 0 帧开始。没有 SSP 时，原版开场影片可能延长启动时间。

压缩包附有 d3d8to9 与 SSP 四种组合的开局参考，以及不安装这两项补丁、只使用 Win32 Ultimate ASI Loader 和 VC-Mouse-Fix 的开局参考。鼠标修复组合完成了 300 帧开局测试，另有一段从游戏内即时存档录制的 38 帧录像在另一次启动中逐帧校验通过。

录制和回放时应使用同一套配置。实验版会记录游戏目录中的 `.asi`、`.dll`、`.cxx` 及对应设置文件，也会记录加载器设置，以及 `scripts`、`plugins`、`update` 和 `modloader` 内的插件与配置。**允许游戏设置不同**仅适用于用户设置文件，不会跳过插件校验。即时存档工具可能无法还原插件自身的运行状态。

使用**跨插件回放**版时，选择**回放**并勾选**尝试使用不同插件回放**，即可用当前插件配置尝试播放已有录像。不同的文件会记录在本次运行的 `manifest.json` 中。回放仍使用原始存档和输入，并进行逐帧校验。更换插件后可能无法读取存档，也可能出现帧校验不匹配。请保持原录像的分辨率。**从指定帧续录**和 **NoSSU 开局**仍需要匹配的配置。

来自不同游戏目录的录像在读取即时存档后，会在回放第一帧前将游戏文件管理器切换到你的本地游戏目录。即时存档工具仍可能报告无法按对方的路径重新打开个别音频文件。检查音频时，请同时查看回放结果和即时存档日志。

在测试电脑上，四种补丁组合均完成了相同的 300 帧开局测试，最终的玩家和车辆位置一致。两项补丁均未安装时，从游戏内即时存档录制的 38 帧录像在另一次启动中逐帧校验通过。即使使用相同补丁，重新启动游戏时，游戏计时和车流也可能不同。有一次原版开局因初始随机状态与参考日志不同而停止校验。遇到这种情况时，可通过**新建录像**从游戏中开始录制。
