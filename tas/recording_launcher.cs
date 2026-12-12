using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Threading.Tasks;
using System.Web.Script.Serialization;
using System.Windows.Forms;

[assembly: System.Runtime.Versioning.TargetFramework(".NETFramework,Version=v4.8")]

internal sealed class Recording
{
    public string MoviePath { get; private set; }
    public string Folder { get { return Path.GetDirectoryName(MoviePath); } }
    public string FileName { get { return Path.GetFileName(MoviePath); } }
    public bool IsAlternate { get { return FileName == "branch.vctas"; } }
    public string Name { get; private set; }
    public int Frames { get; private set; }
    public long MovieBytes { get; private set; }
    public DateTime Modified { get; private set; }
    public bool HasClock { get; private set; }
    public bool CanRetake { get; private set; }
    public bool HideFade { get; private set; }

    private string NamePath { get { return Path.ChangeExtension(MoviePath, ".name.txt"); } }
    private string NotesPath { get { return Path.ChangeExtension(MoviePath, ".notes.txt"); } }

    public static IEnumerable<Recording> ReadFolder(string folder)
    {
        var recordings = new List<Recording>();
        foreach (var required in new[] { "manifest.json", "movie-configuration.json", "checkpoint.v1", @"savestates\slot01.sast" })
            if (!File.Exists(Path.Combine(folder, required)))
                return recordings;

        foreach (var file in new[] { "movie.vctas", "branch.vctas" })
        {
            string path = Path.Combine(folder, file);
            if (!File.Exists(path))
                continue;
            try
            {
                using (var reader = new BinaryReader(File.Open(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete)))
                {
                    // Read only the VCTAS001 header. The controller verifies the full movie on launch.
                    if (Encoding.ASCII.GetString(reader.ReadBytes(8)) != "VCTAS001")
                        continue;
                    reader.BaseStream.Seek(3 * 32, SeekOrigin.Current); // Executable, configuration and snapshot hashes.
                    ulong schema = reader.ReadUInt64() & ~0x00070000UL;
                    reader.ReadUInt64(); // Rerecord count.
                    ulong frames = reader.ReadUInt64();
                    if (frames == 0 || frames > 100000 || schema < 0x4A500001 || schema > 0x4A500005)
                        continue;
                    var recording = new Recording {
                        MoviePath = path, Frames = (int)frames, MovieBytes = reader.BaseStream.Length,
                        Modified = File.GetLastWriteTime(path),
                        HasClock = schema >= 0x4A500003, CanRetake = schema >= 0x4A500004,
                        HideFade = File.Exists(Path.Combine(folder, "preview-without-fade.v1"))
                    };
                    var folderName = new DirectoryInfo(folder).Name;
                    Guid runId;
                    recording.Name = folderName.StartsWith("jp-", StringComparison.OrdinalIgnoreCase) &&
                        Guid.TryParseExact(folderName.Substring(3), "N", out runId) ?
                        "Run " + folderName.Substring(3, 8) : folderName;
                    if (File.Exists(recording.NamePath))
                    {
                        var name = File.ReadLines(recording.NamePath).FirstOrDefault();
                        if (!String.IsNullOrWhiteSpace(name))
                            recording.Name = name;
                    }
                    recordings.Add(recording);
                }
            }
            catch (IOException) { } // The next refresh can pick up an export still being published or moved.
            catch (UnauthorizedAccessException) { }
        }
        return recordings;
    }

    public void Rename(string name)
    {
        WriteText(NamePath, name + Environment.NewLine);
        Name = name;
    }

    public string ReadNotes()
    {
        return File.Exists(NotesPath) ? File.ReadAllText(NotesPath, Encoding.UTF8) : "";
    }

    public void SaveNotes(string notes)
    {
        WriteText(NotesPath, notes);
    }

    private static void WriteText(string path, string content)
    {
        string temporary = path + "." + Guid.NewGuid().ToString("N") + ".tmp";
        try
        {
            File.WriteAllText(temporary, content, new UTF8Encoding(false));
            if (File.Exists(path))
                File.Replace(temporary, path, null);
            else
                File.Move(temporary, path);
        }
        finally
        {
            if (File.Exists(temporary))
                File.Delete(temporary);
        }
    }
}

internal sealed class LaunchResult
{
    public bool ControlReady { get; set; }
    public bool SettingsChanged { get; set; }
    public bool PluginsChanged { get; set; }
    public string RunDirectory { get; set; }
}

internal sealed class InstallFolders
{
    public string GameDirectory { get; set; }
    public string SavestateDirectory { get; set; }
    public string Language { get; set; }
    public string GameWindowStyle { get; set; }
    public bool SetGameWindowPosition { get; set; }
    public int GameWindowX { get; set; }
    public int GameWindowY { get; set; }

    public string MissingFile(Func<string, string, string> text, bool optionalPatches)
    {
        if (String.IsNullOrWhiteSpace(GameDirectory) || String.IsNullOrWhiteSpace(SavestateDirectory))
            return text("Choose the JP game and savestate provider folders.", "请选择日版游戏文件夹和即时存档工具文件夹。");
        var gameFiles = new[] { "gta-vc.exe", "Mss32.dll", @"data\main.scm" };
        if (!optionalPatches)
            gameFiles = gameFiles.Concat(RecordingLauncher.PatchFiles).ToArray();
        foreach (string file in gameFiles)
            if (!File.Exists(Path.Combine(GameDirectory, file)))
                return String.Format(text("The Vice City folder needs {0}.", "游戏文件夹中缺少 {0}。"), file);
        foreach (string file in new[] { "GTAVC-Savestates.exe", "savestate.dll", "savestate.ini" })
            if (!File.Exists(Path.Combine(SavestateDirectory, file)))
                return String.Format(text("The savestate provider folder needs {0}.", "即时存档工具文件夹中缺少 {0}。"), file);
        return null;
    }
}

internal sealed class RecordingLauncher : Form
{
    private static readonly Color Background = Color.FromArgb(18, 24, 33);
    private static readonly Color Surface = Color.FromArgb(28, 38, 51);
    private static readonly Color Outline = Color.FromArgb(57, 74, 93);
    private static readonly Color Ink = Color.FromArgb(239, 245, 250);
    private static readonly Color Muted = Color.FromArgb(166, 186, 205);
    private static readonly Color Accent = Color.FromArgb(119, 231, 204);
    private enum LaunchMode { Replay, Retake, Preview }
    private static readonly string[] LanguageCodes = { "auto", "en", "zh-CN" };
    private static readonly string[] WindowStyles = { "Default", "Framed", "Borderless" };
    internal static readonly string[] PatchFiles = { "d3d8.dll", "ddraw.dll", "SpeedrunSilentPatchVC.asi", "SpeedrunSilentPatchVC.ini" };

    private readonly string build = AppDomain.CurrentDomain.BaseDirectory;
    private readonly List<string> extraFolders = new List<string>();
    private List<Recording> recordings = new List<Recording>();
    private readonly ListView library = new ListView();
    private readonly TextBox filter = new TextBox();
    private readonly ComboBox mode = new ComboBox();
    private readonly NumericUpDown frame = new NumericUpDown();
    private readonly NumericUpDown batch = new NumericUpDown();
    private readonly CheckBox hideFade = new CheckBox();
    private readonly CheckBox lockStepCursor = new CheckBox();
    private readonly CheckBox diskCheckpointLoads = new CheckBox();
    private readonly CheckBox traceMission = new CheckBox();
    private readonly CheckBox allowSettings = new CheckBox();
    private readonly CheckBox allowPlugins = new CheckBox();
    private readonly CheckBox dialogue = new CheckBox();
    private readonly Label recordingName = new Label();
    private readonly Label details = new Label();
    private readonly Label help = new Label();
    private readonly Label status = new Label();
    private readonly Button launch = new Button();
    private readonly Button rename = new Button();
    private readonly Button notes = new Button();
    private readonly Button inspect = new Button();
    private readonly Button folder = new Button();
    private readonly Button runFolder = new Button();
    private readonly Button newRecording = new Button();
    private readonly Button opening = new Button();
    private readonly Button setup = new Button();
    private InstallFolders installs = new InstallFolders {
        GameDirectory = @"E:\GTAVCjpcopy", SavestateDirectory = @"E:\GTA Vice City Savestates"
    };
    private Recording selected;
    private string lastRun;
    private bool launching;
    private bool populating;
    private bool fadePreferenceEdited;
    private readonly bool chinese;
    private bool reopenForLanguage;

    [STAThread]
    public static void Main()
    {
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        bool reopen;
        do
        {
            using (var view = new RecordingLauncher())
            {
                Application.Run(view);
                reopen = view.reopenForLanguage;
            }
        } while (reopen);
    }

    private static bool UsesChinese(string language)
    {
        if (language == "zh-CN")
            return true;
        if (language == "en")
            return false;
        for (var culture = CultureInfo.CurrentUICulture; culture.Name.Length != 0; culture = culture.Parent)
            if (culture.Name == "zh-Hans" || culture.Name == "zh-CN" || culture.Name == "zh-SG")
                return true;
        return false;
    }

    private string L(string english, string simplified) { return chinese ? simplified : english; }
    private string TakeText(Recording item) { return item.IsAlternate ? L("Alternate", "分支") : L("Original", "原版"); }
    private string NativeLanguage { get { return chinese ? "zh-CN" : "en"; } }
    private LaunchMode Mode { get { return (LaunchMode)mode.SelectedIndex; } }
    private bool OptionalPatches { get { return File.Exists(Path.Combine(build, "experimental-optional-patches.v1")); } }
    private bool CrossPluginReplay { get { return File.Exists(Path.Combine(build, "experimental-cross-plugin-replay.v1")); } }

    private RecordingLauncher()
    {
        var settingsError = ReadInstalls();
        chinese = UsesChinese(installs.Language);
        SuspendLayout();
        Text = L("Vice City TAS Launcher", "《罪恶都市》TAS 启动器") +
            (CrossPluginReplay ? L(" — Cross-plugin replay", " — 跨插件回放") :
                OptionalPatches ? L(" — Experimental", " — 实验版") : "");
        StartPosition = FormStartPosition.CenterScreen;
        Font = new Font(L("Segoe UI", "Microsoft YaHei UI"), 10);
        ClientSize = new Size(1010, 642);
        BackColor = Background;
        ForeColor = Ink;

        var page = new TableLayoutPanel { Dock = DockStyle.Fill, Padding = new Padding(24, 16, 24, 14), RowCount = 3 };
        page.RowStyles.Add(new RowStyle(SizeType.Absolute, 65));
        page.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
        page.RowStyles.Add(new RowStyle(SizeType.Absolute, 50));
        Controls.Add(page);

        var header = Columns(0);
        var title = new Label { Text = L("Vice City TAS Launcher", "《罪恶都市》TAS 启动器"), AutoSize = true,
            Font = new Font(L("Segoe UI", "Microsoft YaHei UI"), 22, FontStyle.Bold), Margin = new Padding(0, 2, 0, 0) };
        header.Controls.Add(title, 0, 0);
        var starts = Buttons();
        ConfigureButton(newRecording, L("New recording", "新建录像"), 128, delegate { StartNewRecording(); });
        ConfigureButton(opening, L("NoSSU opening", "NoSSU 开局"), 128, delegate { StartOpening(); });
        ConfigureButton(setup, L("Setup\u2026", "设置…"), 78, delegate { ConfigureInstalls(); });
        starts.Controls.Add(newRecording);
        starts.Controls.Add(opening);
        starts.Controls.Add(setup);
        header.Controls.Add(starts, 1, 0);
        page.Controls.Add(header, 0, 0);

        var body = Columns(350);
        body.Controls.Add(BuildLibrary(), 0, 0);
        body.Controls.Add(BuildOptions(), 1, 0);
        page.Controls.Add(body, 0, 1);

        var footer = Columns(0);
        status.Dock = DockStyle.Fill;
        status.TextAlign = ContentAlignment.MiddleLeft;
        status.ForeColor = Muted;
        status.AutoEllipsis = true;
        footer.Controls.Add(status, 0, 0);
        ConfigureButton(runFolder, L("Last run folder", "上次运行文件夹"), 132, delegate { OpenPath(lastRun); });
        runFolder.Anchor = AnchorStyles.Right;
        footer.Controls.Add(runFolder, 1, 0);
        page.Controls.Add(footer, 0, 2);

        AutoScaleDimensions = new SizeF(96, 96);
        AutoScaleMode = AutoScaleMode.Dpi;
        ResumeLayout(true);
        Shown += delegate {
            FitWorkArea();
            RefreshLibrary();
            ResizeLibraryColumns();
            if (settingsError != null)
                ShowProblem(L("Could not read launcher setup.", "无法读取启动器设置。") + Environment.NewLine + settingsError);
        };
        DpiChanged += delegate { BeginInvoke((MethodInvoker)delegate { FitWorkArea(); ResizeLibraryColumns(); }); };
    }

    private int DpiPixels(int pixels)
    {
        return (pixels * DeviceDpi + 48) / 96;
    }

    private void FitWorkArea()
    {
        var area = Screen.FromControl(this).WorkingArea;
        MinimumSize = new Size(Math.Min(DpiPixels(810), area.Width), Math.Min(DpiPixels(440), area.Height));
        if (WindowState != FormWindowState.Normal)
            return;
        int width = Math.Min(Width, area.Width), height = Math.Min(Height, area.Height);
        int left = Math.Max(area.Left, Math.Min(Left, area.Right - width));
        int top = Math.Max(area.Top, Math.Min(Top, area.Bottom - height));
        var fitted = new Rectangle(left, top, width, height);
        if (fitted != Bounds)
            Bounds = fitted;
    }

    private static TableLayoutPanel Columns(int rightWidth)
    {
        var panel = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 2, RowCount = 1, Margin = Padding.Empty };
        panel.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        panel.ColumnStyles.Add(new ColumnStyle(rightWidth == 0 ? SizeType.AutoSize : SizeType.Absolute, rightWidth));
        panel.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
        return panel;
    }

    private static FlowLayoutPanel Buttons()
    {
        return new FlowLayoutPanel { AutoSize = true, WrapContents = false, Anchor = AnchorStyles.Left };
    }

    private static void ConfigureButton(Button button, string label, int width, EventHandler onClick, bool primary = false)
    {
        button.Text = label;
        button.Size = new Size(width, 34);
        button.MinimumSize = button.Size;
        button.AutoSize = true;
        button.AutoSizeMode = AutoSizeMode.GrowOnly;
        button.FlatStyle = FlatStyle.Flat;
        button.FlatAppearance.BorderColor = primary ? Accent : Outline;
        button.BackColor = primary ? Accent : Surface;
        button.ForeColor = primary ? Background : Ink;
        button.Click += onClick;
    }

    private Control BuildLibrary()
    {
        var area = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 1, RowCount = 3, Margin = new Padding(0, 0, 18, 0) };
        area.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        area.RowStyles.Add(new RowStyle(SizeType.Absolute, 45));
        area.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
        area.RowStyles.Add(new RowStyle(SizeType.AutoSize));
        var navigation = Columns(0);
        filter.Dock = DockStyle.Fill;
        filter.Margin = new Padding(0, 7, 8, 0);
        filter.AccessibleName = L("Filter recordings", "筛选录像");
        filter.BackColor = Surface;
        filter.ForeColor = Ink;
        filter.TextChanged += delegate { FillList(); };
        var search = new TableLayoutPanel { Dock = DockStyle.Fill, Margin = Padding.Empty, ColumnCount = 2 };
        search.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        search.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        var caption = new Label { Text = L("Filter", "筛选"), ForeColor = Muted, AutoSize = true, Anchor = AnchorStyles.Left,
            Margin = new Padding(0, 0, 10, 0) };
        search.Controls.Add(caption, 0, 0);
        search.Controls.Add(filter, 1, 0);
        navigation.Controls.Add(search, 0, 0);
        var refresh = new Button();
        ConfigureButton(refresh, L("Refresh", "刷新"), 78, delegate { RefreshLibrary(); });
        navigation.Controls.Add(refresh, 1, 0);
        area.Controls.Add(navigation);

        library.Dock = DockStyle.Fill;
        library.View = View.Details;
        library.FullRowSelect = true;
        library.MultiSelect = false;
        library.HideSelection = false;
        library.ShowItemToolTips = true;
        library.BackColor = Surface;
        library.ForeColor = Ink;
        library.Columns.Add(L("Recording", "录像"));
        library.Columns.Add(L("Take", "版本"));
        library.Columns.Add(L("Frames", "帧数"), 73, HorizontalAlignment.Right);
        library.Columns.Add(L("Movie size", "录像大小"), 85, HorizontalAlignment.Right);
        library.Columns.Add(L("Exported", "导出时间"));
        library.SizeChanged += delegate { ResizeLibraryColumns(); };
        library.SelectedIndexChanged += delegate { if (!populating) ReadSelection(); };
        library.KeyDown += delegate(object sender, KeyEventArgs e) { if (e.KeyCode == Keys.F2) RenameSelected(); };
        area.Controls.Add(library);

        var actions = new FlowLayoutPanel { Dock = DockStyle.Fill, AutoSize = true,
            AutoSizeMode = AutoSizeMode.GrowAndShrink, WrapContents = true, Margin = new Padding(0, 4, 0, 0) };
        ConfigureButton(rename, L("Rename", "重命名"), 76, delegate { RenameSelected(); });
        ConfigureButton(notes, L("Notes\u2026", "备注…"), 76, delegate { EditNotes(); });
        ConfigureButton(inspect, L("Inspect inputs", "查看输入"), 104, delegate { InspectSelected(); });
        ConfigureButton(folder, L("Open folder", "打开文件夹"), 94, delegate { if (selected != null) OpenPath(selected.Folder); });
        var add = new Button();
        ConfigureButton(add, L("Add run folder", "添加录像文件夹"), 109, delegate { AddFolder(); });
        actions.Controls.AddRange(new Control[] { rename, notes, inspect, folder, add });
        area.Controls.Add(actions);
        return area;
    }

    private void ResizeLibraryColumns()
    {
        var columns = library.Columns;
        columns[1].Width = Math.Max(MeasureColumn(L("Alternate", "分支")), MeasureColumn(columns[1].Text));
        columns[2].Width = MeasureColumn("100,000");
        columns[3].Width = Math.Max(MeasureColumn("192.0 MiB"), MeasureColumn(columns[3].Text));
        string date = new DateTime(2000, 12, 31, 23, 59, 0).ToString("MMM d, HH:mm");
        int dateWidth = MeasureColumn(date);
        int available = library.ClientSize.Width - DpiPixels(18) -
            columns[1].Width - columns[2].Width - columns[3].Width;
        columns[4].Width = available >= DpiPixels(100) + dateWidth ? dateWidth : 0;
        columns[0].Width = Math.Max(DpiPixels(70), available - columns[4].Width);
    }

    private int MeasureColumn(string sample)
    {
        return TextRenderer.MeasureText(sample, library.Font).Width + DpiPixels(15);
    }

    private Control BuildOptions()
    {
        var options = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 1, RowCount = 2, BackColor = Surface,
            Padding = new Padding(14, 12, 12, 8), Margin = Padding.Empty };
        options.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        options.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
        options.RowStyles.Add(new RowStyle(SizeType.AutoSize));
        var pane = new FlowLayoutPanel { Dock = DockStyle.Fill, FlowDirection = FlowDirection.TopDown, WrapContents = false,
            AutoScroll = true, Margin = Padding.Empty };
        recordingName.Font = new Font(L("Segoe UI", "Microsoft YaHei UI"), 15, FontStyle.Bold);
        recordingName.Size = new Size(294, 32);
        recordingName.AutoEllipsis = true;
        details.Size = new Size(294, 29);
        details.ForeColor = Muted;
        pane.Controls.Add(recordingName);
        pane.Controls.Add(details);

        mode.DropDownStyle = ComboBoxStyle.DropDownList;
        mode.Items.AddRange(new object[] { L("Replay", "回放"), L("Retake from frame", "从指定帧续录"), L("Preview frame", "预览指定帧") });
        mode.SelectedIndex = 0;
        mode.SelectedIndexChanged += delegate { UpdateActions(); };
        pane.Controls.Add(Field(L("Launch mode", "启动模式"), mode));
        ConfigureNumber(frame, 1, 100000, 1);
        pane.Controls.Add(Field(L("Frame", "帧"), frame));
        ConfigureNumber(batch, 1, 1000, 1000);
        pane.Controls.Add(Field(L("Batch frames", "每批帧数"), batch));

        AddCheckBox(pane, traceMission, L("Log mission activity", "记录任务活动"));
        AddCheckBox(pane, dialogue, L("Use timed dialogue for new inputs", "续录时按游戏帧计时对白"));
        dialogue.Checked = true;
        AddCheckBox(pane, allowSettings, L("Allow changed game settings", "允许游戏设置不同"));
        AddCheckBox(pane, hideFade, L("See through fades", "透过淡入淡出显示画面"));
        AddCheckBox(pane, lockStepCursor, L("Lock mouse during frame stepping", "逐帧操作时锁定鼠标"));
        AddCheckBox(pane, diskCheckpointLoads, L("Load checkpoints from disk", "从磁盘读取即时存档"));
        if (CrossPluginReplay)
            AddCheckBox(pane, allowPlugins, L("Try with different plugins", "尝试使用不同插件回放"));
        hideFade.Click += delegate { fadePreferenceEdited = true; };

        help.Width = 294;
        help.Height = 59;
        help.ForeColor = Muted;
        help.Margin = new Padding(3, 8, 3, 0);
        pane.Controls.Add(help);
        ConfigureButton(launch, L("Launch recording", "启动录像"), 304, delegate { StartSelected(); }, true);
        launch.Dock = DockStyle.Fill;
        options.Controls.Add(pane, 0, 0);
        options.Controls.Add(launch, 0, 1);
        return options;
    }

    private static Control Field(string label, Control input)
    {
        var line = new Panel { Size = new Size(294, 34), Margin = Padding.Empty };
        line.Controls.Add(new Label { Text = label, Location = new Point(3, 2), Size = new Size(112, 27),
            ForeColor = Muted, TextAlign = ContentAlignment.MiddleLeft });
        input.SetBounds(116, 3, 175, 27);
        input.AccessibleName = label;
        line.Controls.Add(input);
        return line;
    }

    private static void ConfigureNumber(NumericUpDown number, int minimum, int maximum, int value)
    {
        number.Minimum = minimum;
        number.Maximum = maximum;
        number.Value = value;
        number.ThousandsSeparator = true;
    }

    private static void AddCheckBox(Control panel, CheckBox check, string text)
    {
        check.Text = text;
        check.Margin = new Padding(3, 3, 3, 0);
        check.Size = new Size(292, 26);
        check.FlatStyle = FlatStyle.Flat;
        panel.Controls.Add(check);
    }

    private void RefreshLibrary()
    {
        var folders = RecordingFolders(build).Concat(extraFolders)
            .Select(Path.GetFullPath).Distinct(StringComparer.OrdinalIgnoreCase);
        recordings = folders.SelectMany(Recording.ReadFolder).OrderByDescending(item => item.Modified).ToList();
        FillList();
        if (!launching && lastRun == null)
            status.Text = String.Format(L("{0:N0} recordings found", "找到 {0:N0} 条录像"), recordings.Count);
    }

    private static IEnumerable<string> RecordingFolders(string launcherBuild)
    {
        var roots = new List<string> { launcherBuild };
        var release = Directory.GetParent(launcherBuild.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar));
        if (release != null && release.Parent != null && release.Parent.Name.Equals("release", StringComparison.OrdinalIgnoreCase))
        {
            var releases = release.Parent;
            if (releases.Parent != null && releases.Parent.Name.Equals("build", StringComparison.OrdinalIgnoreCase))
                roots.Add(releases.Parent.FullName);
            foreach (string version in LocalDirectories(releases.FullName, "ViceCity-TAS-JP-*"))
                roots.Add(Path.Combine(version, "build"));
        }

        foreach (string root in roots.Distinct(StringComparer.OrdinalIgnoreCase))
        {
            yield return root;
            foreach (string folder in LocalDirectories(root, "*"))
                yield return folder;
        }
    }

    private static string[] LocalDirectories(string root, string pattern)
    {
        try { return Directory.GetDirectories(root, pattern); }
        catch (IOException) { return new string[0]; }
        catch (UnauthorizedAccessException) { return new string[0]; }
    }

    private void FillList()
    {
        string currentPath = selected == null ? null : selected.MoviePath;
        string query = filter.Text.Trim();
        populating = true;
        library.BeginUpdate();
        try
        {
            library.Items.Clear();
            foreach (var item in recordings)
            {
                if (item.Name.IndexOf(query, StringComparison.CurrentCultureIgnoreCase) < 0 &&
                    Path.GetFileName(item.Folder).IndexOf(query, StringComparison.OrdinalIgnoreCase) < 0)
                    continue;
                var row = new ListViewItem(new[] { item.Name, TakeText(item), item.Frames.ToString("N0"), FormatSize(item.MovieBytes),
                    item.Modified.ToString("MMM d, HH:mm") }) {
                    Tag = item, ToolTipText = item.Name + Environment.NewLine + L("Exported ", "导出时间 ") + item.Modified.ToString("g")
                };
                library.Items.Add(row);
                if (String.Equals(currentPath, item.MoviePath, StringComparison.OrdinalIgnoreCase))
                    row.Selected = true;
            }
            if (library.SelectedItems.Count == 0 && library.Items.Count != 0)
                library.Items[0].Selected = true;
        }
        finally
        {
            library.EndUpdate();
            populating = false;
        }
        ReadSelection();
    }

    private static string FormatSize(long bytes)
    {
        if (bytes >= 1024 * 1024)
            return (bytes / (1024.0 * 1024)).ToString("N1") + " MiB";
        if (bytes >= 1024)
            return (bytes / 1024.0).ToString("N1") + " KiB";
        return bytes.ToString("N0") + " B";
    }

    private void ReadSelection()
    {
        var next = library.SelectedItems.Count == 0 ? null : (Recording)library.SelectedItems[0].Tag;
        if (next != selected)
        {
            selected = next;
            if (!fadePreferenceEdited)
                hideFade.Checked = selected != null && selected.HideFade;
            allowSettings.Checked = false;
            allowPlugins.Checked = false;
            UpdateActions();
            frame.Value = frame.Maximum;
        }
        UpdateActions();
    }

    private void UpdateActions()
    {
        bool available = selected != null && !launching;
        var action = Mode;
        bool canLaunch = available && (action == LaunchMode.Replay || (action == LaunchMode.Retake ? selected.CanRetake : selected.HasClock));
        recordingName.Text = selected == null ? L("No recording selected", "未选择录像") : selected.Name;
        details.Text = selected == null ? "" : String.Format(L("{0} take  \u00b7  {1:N0} frames  \u00b7  {2:mm\\:ss}",
            "{0}  \u00b7  {1:N0} 帧  \u00b7  {2:mm\\:ss}"), TakeText(selected), selected.Frames, TimeSpan.FromSeconds(selected.Frames / 30.0));
        frame.Maximum = selected == null ? 1 : Math.Min(action == LaunchMode.Preview ? 1000 : 99999, selected.Frames);
        frame.Enabled = available && action != LaunchMode.Replay;
        batch.Enabled = available && action != LaunchMode.Preview;
        mode.Enabled = available;
        hideFade.Enabled = traceMission.Enabled = !launching;
        lockStepCursor.Enabled = !launching;
        rename.Enabled = notes.Enabled = folder.Enabled = inspect.Enabled = available;
        allowSettings.Enabled = available;
        allowPlugins.Visible = CrossPluginReplay && action == LaunchMode.Replay;
        allowPlugins.Enabled = canLaunch;
        dialogue.Visible = action == LaunchMode.Retake;
        dialogue.Enabled = available;
        newRecording.Enabled = opening.Enabled = setup.Enabled = !launching;
        launch.Enabled = canLaunch;
        runFolder.Enabled = lastRun != null;
        help.Text = selected == null ? L("Export a take from the timeline, then click Refresh.", "在时间轴导出版本，然后点击“刷新”。") :
            action == LaunchMode.Retake && !selected.CanRetake ? L("Retakes require a recording with timing and mission audio.", "续录需要包含计时和任务音频数据的录像。") :
            action == LaunchMode.Preview && !selected.HasClock ? L("This recording has no embedded timing for a frame preview.", "此录像缺少预览所需的计时数据。") :
            L("Once in gameplay, press Insert to freeze, then F8 and F9 to load slot 1.", "进入游戏后，按 Insert 冻结，再按 F8、F9 读取存档槽 1。");
    }

    private void AddFolder()
    {
        using (var browse = new FolderBrowserDialog { Description = L("Choose a run folder or its parent recordings folder.", "请选择运行文件夹或存放多个录像的上级文件夹。"), ShowNewFolderButton = false })
        {
            if (browse.ShowDialog(this) != DialogResult.OK)
                return;
            var root = browse.SelectedPath;
            var folders = new[] { root }.Concat(LocalDirectories(root, "*")).ToList();
            var nestedBuild = Path.Combine(root, "build");
            if (Directory.Exists(nestedBuild))
                folders.AddRange(LocalDirectories(nestedBuild, "*"));
            var complete = folders.Where(folder => Recording.ReadFolder(folder).Any()).ToArray();
            if (complete.Length == 0)
            {
                ShowProblem(L("No complete recording was found. A run folder needs an exported movie.vctas or branch.vctas, manifest.json, movie-configuration.json, checkpoint.v1, and savestates\\slot01.sast.",
                    "未找到完整录像。运行文件夹中需要已导出的 movie.vctas 或 branch.vctas，以及 manifest.json、movie-configuration.json、checkpoint.v1 和 savestates\\slot01.sast。"));
                return;
            }
            extraFolders.AddRange(complete);
            RefreshLibrary();
        }
    }

    private void RenameSelected()
    {
        if (selected == null || launching)
            return;
        using (var dialog = new Form { Text = L("Rename recording", "重命名录像"), Font = Font, FormBorderStyle = FormBorderStyle.FixedDialog,
            StartPosition = FormStartPosition.CenterParent, ClientSize = new Size(420, 113), MinimizeBox = false, MaximizeBox = false, ShowInTaskbar = false })
        using (var name = new TextBox { Text = selected.Name, MaxLength = 100, Location = new Point(14, 14), Width = 392, AccessibleName = L("Recording name", "录像名称") })
        using (var save = new Button { Text = L("Save name", "保存名称"), Location = new Point(205, 60), Width = 94, DialogResult = DialogResult.OK })
        using (var cancel = new Button { Text = L("Cancel", "取消"), Location = new Point(312, 60), Width = 94, DialogResult = DialogResult.Cancel })
        {
            dialog.Controls.AddRange(new Control[] { name, save, cancel });
            dialog.AcceptButton = save;
            dialog.CancelButton = cancel;
            dialog.AutoScaleDimensions = new SizeF(96, 96);
            dialog.AutoScaleMode = AutoScaleMode.Dpi;
            name.SelectAll();
            if (dialog.ShowDialog(this) != DialogResult.OK || String.IsNullOrWhiteSpace(name.Text))
                return;
            try
            {
                selected.Rename(name.Text.Trim());
                filter.Clear();
                FillList();
            }
            catch (IOException error) { ShowProblem(error.Message); }
            catch (UnauthorizedAccessException error) { ShowProblem(error.Message); }
        }
    }

    private void EditNotes()
    {
        var recording = selected;
        if (recording == null || launching)
            return;

        string original;
        try { original = recording.ReadNotes(); }
        catch (IOException error) { ShowProblem(error.Message); return; }
        catch (UnauthorizedAccessException error) { ShowProblem(error.Message); return; }

        var area = Screen.FromControl(this).WorkingArea;
        using (var dialog = new Form {
            Text = L("Notes \u2014 ", "备注 — ") + recording.Name + " (" + TakeText(recording) + ")",
            Font = Font,
            StartPosition = FormStartPosition.CenterParent, BackColor = Background, ForeColor = Ink,
            MinimizeBox = false, ShowInTaskbar = false,
            ClientSize = new Size(Math.Min(720, area.Width * 96 / DeviceDpi - 40),
                                  Math.Min(480, area.Height * 96 / DeviceDpi - 72))
        })
        {
            var layout = new TableLayoutPanel { Dock = DockStyle.Fill, Padding = new Padding(12), ColumnCount = 1, RowCount = 2 };
            layout.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
            layout.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
            layout.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            var text = new TextBox {
                Text = original, AccessibleName = L("Recording notes", "录像备注"), Dock = DockStyle.Fill,
                Multiline = true, AcceptsReturn = true, AcceptsTab = true, WordWrap = true,
                ScrollBars = ScrollBars.Vertical, MaxLength = Int32.MaxValue, BackColor = Surface, ForeColor = Ink
            };
            var buttons = Buttons();
            buttons.Anchor = AnchorStyles.Right;
            var save = new Button();
            ConfigureButton(save, L("Save notes", "保存备注"), 110, delegate {
                try
                {
                    recording.SaveNotes(text.Text);
                    dialog.DialogResult = DialogResult.OK;
                }
                catch (IOException error) { MessageBox.Show(dialog, error.Message, dialog.Text, MessageBoxButtons.OK, MessageBoxIcon.Warning); }
                catch (UnauthorizedAccessException error) { MessageBox.Show(dialog, error.Message, dialog.Text, MessageBoxButtons.OK, MessageBoxIcon.Warning); }
            }, true);
            var cancel = new Button { DialogResult = DialogResult.Cancel };
            ConfigureButton(cancel, L("Cancel", "取消"), 84, null);
            buttons.Controls.AddRange(new Control[] { save, cancel });
            layout.Controls.Add(text, 0, 0);
            layout.Controls.Add(buttons, 0, 1);
            dialog.Controls.Add(layout);
            dialog.AutoScaleDimensions = new SizeF(96, 96);
            dialog.AutoScaleMode = AutoScaleMode.Dpi;
            dialog.CancelButton = cancel;
            dialog.Shown += delegate { text.Focus(); };
            dialog.FormClosing += delegate(object sender, FormClosingEventArgs e) {
                if (dialog.DialogResult != DialogResult.OK && text.Modified)
                    e.Cancel = MessageBox.Show(dialog, L("Discard your unsaved notes?", "放弃未保存的备注？"), dialog.Text,
                        MessageBoxButtons.YesNo, MessageBoxIcon.Question, MessageBoxDefaultButton.Button2) != DialogResult.Yes;
            };
            dialog.ShowDialog(this);
        }
    }

    private void InspectSelected()
    {
        if (selected == null)
            return;
        try
        {
            var start = new ProcessStartInfo(Path.Combine(build, "tas-inspect.exe"), Quote(selected.MoviePath)) {
                UseShellExecute = false
            };
            start.EnvironmentVariables["VCTAS_UI_LANGUAGE"] = NativeLanguage;
            Process.Start(start);
        }
        catch (System.ComponentModel.Win32Exception error) { ShowProblem(error.Message); }
    }

    private void OpenPath(string path)
    {
        if (path == null)
            return;
        try { Process.Start(new ProcessStartInfo(path) { UseShellExecute = true }); }
        catch (System.ComponentModel.Win32Exception error) { ShowProblem(error.Message); }
    }

    private string InstallsPath { get { return Path.Combine(build, "launcher-paths.json"); } }

    private string ReadInstalls()
    {
        if (!File.Exists(InstallsPath))
            return null;
        try
        {
            installs = new JavaScriptSerializer().Deserialize<InstallFolders>(File.ReadAllText(InstallsPath)) ?? installs;
        }
        catch (IOException error) { return error.Message; }
        catch (UnauthorizedAccessException error) { return error.Message; }
        catch (ArgumentException error) { return error.Message; }
        catch (InvalidOperationException error) { return error.Message; }
        return null;
    }

    private bool ConfigureInstalls(bool requireFolders = false)
    {
        using (var dialog = new Form {
            Text = L("Set up Vice City JP", "设置日版《罪恶都市》"), Font = Font, ClientSize = new Size(550, 324),
            StartPosition = FormStartPosition.CenterParent, FormBorderStyle = FormBorderStyle.FixedDialog,
            BackColor = Background, ForeColor = Ink, MinimizeBox = false, MaximizeBox = false, ShowInTaskbar = false
        })
        {
            var fields = new TableLayoutPanel { Dock = DockStyle.Fill, Padding = new Padding(14), ColumnCount = 2, RowCount = 8 };
            fields.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
            fields.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            fields.RowStyles.Add(new RowStyle(SizeType.Absolute, 25));
            fields.RowStyles.Add(new RowStyle(SizeType.Absolute, 43));
            fields.RowStyles.Add(new RowStyle(SizeType.Absolute, 25));
            fields.RowStyles.Add(new RowStyle(SizeType.Absolute, 43));
            fields.RowStyles.Add(new RowStyle(SizeType.Absolute, 34));
            fields.RowStyles.Add(new RowStyle(SizeType.Absolute, 34));
            fields.RowStyles.Add(new RowStyle(SizeType.Absolute, 40));
            fields.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
            var game = AddInstallField(fields, dialog, 0, L("Vice City JP game folder", "《罪恶都市》日版游戏文件夹"), installs.GameDirectory);
            var provider = AddInstallField(fields, dialog, 2, L("Crab1k Vice City savestate provider folder", "Crab1k《罪恶都市》即时存档工具文件夹"), installs.SavestateDirectory);
            var language = new ComboBox { DropDownStyle = ComboBoxStyle.DropDownList };
            language.Items.AddRange(new object[] { L("Auto (Windows)", "自动（跟随 Windows）"), "English", "简体中文" });
            language.SelectedIndex = Math.Max(0, Array.IndexOf(LanguageCodes, installs.Language));
            var languages = Field(L("Language", "语言"), language);
            fields.Controls.Add(languages, 0, 4);
            fields.SetColumnSpan(languages, 2);
            var windowStyle = new ComboBox { DropDownStyle = ComboBoxStyle.DropDownList };
            windowStyle.Items.AddRange(new object[] {
                L("Automatic", "自动"), L("Show title bar", "显示标题栏"), L("Borderless", "无边框")
            });
            windowStyle.SelectedIndex = Math.Max(0, Array.IndexOf(WindowStyles, installs.GameWindowStyle));
            var window = Field(L("Game window", "游戏窗口"), windowStyle);
            fields.Controls.Add(window, 0, 5);
            fields.SetColumnSpan(window, 2);

            var position = new CheckBox {
                Text = L("Set starting position (px)", "指定启动位置（像素）"), AutoSize = true,
                Checked = installs.SetGameWindowPosition, Margin = new Padding(3, 5, 8, 0)
            };
            var x = new NumericUpDown { Width = 78, AccessibleName = L("Game window X", "游戏窗口 X 坐标") };
            var y = new NumericUpDown { Width = 78, AccessibleName = L("Game window Y", "游戏窗口 Y 坐标") };
            ConfigureNumber(x, short.MinValue, short.MaxValue, Math.Max(short.MinValue, Math.Min(short.MaxValue, installs.GameWindowX)));
            ConfigureNumber(y, short.MinValue, short.MaxValue, Math.Max(short.MinValue, Math.Min(short.MaxValue, installs.GameWindowY)));
            x.Enabled = y.Enabled = position.Checked;
            position.CheckedChanged += delegate { x.Enabled = y.Enabled = position.Checked; };
            var coordinates = new FlowLayoutPanel { Dock = DockStyle.Fill, WrapContents = false, Margin = Padding.Empty };
            coordinates.Controls.AddRange(new Control[] {
                position, new Label { Text = "X", AutoSize = true, Margin = new Padding(3, 6, 1, 0) }, x,
                new Label { Text = "Y", AutoSize = true, Margin = new Padding(3, 6, 1, 0) }, y
            });
            fields.Controls.Add(coordinates, 0, 6);
            fields.SetColumnSpan(coordinates, 2);
            var buttons = Buttons();
            buttons.Anchor = AnchorStyles.Right;
            var save = new Button();
            ConfigureButton(save, L("Save setup", "保存设置"), 106, delegate {
                try
                {
                    var selection = new InstallFolders {
                        GameDirectory = String.IsNullOrWhiteSpace(game.Text) ? "" : Path.GetFullPath(game.Text.Trim()),
                        SavestateDirectory = String.IsNullOrWhiteSpace(provider.Text) ? "" : Path.GetFullPath(provider.Text.Trim()),
                        Language = LanguageCodes[language.SelectedIndex],
                        GameWindowStyle = WindowStyles[windowStyle.SelectedIndex],
                        SetGameWindowPosition = position.Checked,
                        GameWindowX = (int)x.Value, GameWindowY = (int)y.Value
                    };
                    var problem = requireFolders || selection.GameDirectory != (installs.GameDirectory ?? "") ||
                        selection.SavestateDirectory != (installs.SavestateDirectory ?? "") ?
                        selection.MissingFile(L, OptionalPatches) : null;
                    if (problem != null)
                    {
                        MessageBox.Show(dialog, problem, dialog.Text);
                        return;
                    }
                    File.WriteAllText(InstallsPath, new JavaScriptSerializer().Serialize(selection), new UTF8Encoding(false));
                    installs = selection;
                    dialog.DialogResult = DialogResult.OK;
                }
                catch (IOException error) { MessageBox.Show(dialog, error.Message, dialog.Text); }
                catch (UnauthorizedAccessException error) { MessageBox.Show(dialog, error.Message, dialog.Text); }
                catch (ArgumentException error) { MessageBox.Show(dialog, error.Message, dialog.Text); }
                catch (NotSupportedException error) { MessageBox.Show(dialog, error.Message, dialog.Text); }
            }, true);
            var cancel = new Button { DialogResult = DialogResult.Cancel };
            ConfigureButton(cancel, L("Cancel", "取消"), 82, null);
            buttons.Controls.AddRange(new Control[] { save, cancel });
            fields.Controls.Add(buttons, 0, 7);
            fields.SetColumnSpan(buttons, 2);
            dialog.Controls.Add(fields);
            dialog.AcceptButton = save;
            dialog.CancelButton = cancel;
            dialog.AutoScaleDimensions = new SizeF(96, 96);
            dialog.AutoScaleMode = AutoScaleMode.Dpi;
            if (dialog.ShowDialog(this) != DialogResult.OK)
                return false;
            if (UsesChinese(installs.Language) != chinese)
            {
                reopenForLanguage = true;
                BeginInvoke((MethodInvoker)Close);
                return false;
            }
            return true;
        }
    }

    private TextBox AddInstallField(TableLayoutPanel fields, Form dialog, int row, string label, string location)
    {
        var caption = new Label { Text = label, AutoSize = true, ForeColor = Muted };
        var path = new TextBox { Text = location, AccessibleName = label, Dock = DockStyle.Fill, Margin = new Padding(3, 9, 6, 0) };
        var browse = new Button();
        ConfigureButton(browse, L("Browse\u2026", "浏览…"), 90, delegate {
            using (var picker = new FolderBrowserDialog { Description = label, SelectedPath = path.Text, ShowNewFolderButton = false })
                if (picker.ShowDialog(dialog) == DialogResult.OK)
                    path.Text = picker.SelectedPath;
        });
        fields.Controls.Add(caption, 0, row);
        fields.SetColumnSpan(caption, 2);
        fields.Controls.Add(path, 0, row + 1);
        fields.Controls.Add(browse, 1, row + 1);
        return path;
    }

    private void StartSelected()
    {
        if (!launch.Enabled || selected == null)
            return;
        var action = Mode;
        var args = new List<string> { "-FromRun", selected.Folder, "-Movie", selected.FileName };
        if (action != LaunchMode.Replay)
            args.AddRange(new[] { "-PreviewFrame", ((int)frame.Value).ToString(CultureInfo.InvariantCulture) });
        if (action == LaunchMode.Retake)
        {
            args.Add("-Retake");
            if (dialogue.Checked)
                args.Add("-MissionAudioClock");
        }
        int length = action == LaunchMode.Replay ? selected.Frames : (int)frame.Value;
        if (action != LaunchMode.Preview && (length > 1000 || batch.Value < 1000))
            args.AddRange(new[] { "-BatchFrames", ((int)batch.Value).ToString(CultureInfo.InvariantCulture) });
        if (allowSettings.Checked)
            args.Add("-AllowUserSettingsChange");
        if (CrossPluginReplay && action == LaunchMode.Replay && allowPlugins.Checked)
            args.Add("-AllowPluginChanges");
        if (traceMission.Checked)
            args.Add("-TraceMission");
        StartGame(args, action == LaunchMode.Retake ?
            L("In gameplay, press Insert. If the retake stays waiting, press F8 and F9.", "进入游戏后按 Insert 冻结。若仍在等待续录，请按 F8、F9。") :
            L("In gameplay, freeze with Insert, then press F8 and F9 to start playback.", "进入游戏后，按 Insert 冻结，再按 F8、F9 开始回放。"));
    }

    private void StartNewRecording()
    {
        var args = new List<string> { "-RecordMovie" };
        if (traceMission.Checked)
            args.Add("-TraceMission");
        StartGame(args, L("In gameplay, freeze with Insert, then click Record from here in the timeline.", "进入游戏后，按 Insert 冻结，再点击时间轴中的“从此处录制”。"));
    }

    private static IEnumerable<string> InstalledPluginPaths(string gameDirectory)
    {
        // Keep discovery in sync with Get-PluginFiles in launch-jp.ps1.
        var comparer = StringComparer.OrdinalIgnoreCase;
        var binaries = new HashSet<string>(new[] { ".asi", ".dll", ".cxx" }, comparer);
        var configs = new HashSet<string>(new[] { ".ini", ".cfg", ".json", ".toml", ".xml", ".yaml", ".yml" }, comparer);
        var defaultConfigs = new HashSet<string>(new[] { "global.ini", "wndmode.ini", "SpeedrunSilentPatchVC.ini" }, comparer);
        var root = Directory.GetFiles(gameDirectory);
        var binaryNames = new HashSet<string>(root.Where(path => binaries.Contains(Path.GetExtension(path)))
            .Select(Path.GetFileNameWithoutExtension), comparer);
        foreach (string path in root)
        {
            string extension = Path.GetExtension(path);
            if (binaries.Contains(extension) || defaultConfigs.Contains(Path.GetFileName(path)) ||
                (configs.Contains(extension) && binaryNames.Contains(Path.GetFileNameWithoutExtension(path))))
                yield return path;
        }
        foreach (string folder in new[] { "scripts", "plugins", "update", "modloader" })
        {
            string directory = Path.Combine(gameDirectory, folder);
            if (!Directory.Exists(directory))
                continue;
            foreach (string path in Directory.EnumerateFiles(directory, "*", SearchOption.AllDirectories))
            {
                string extension = Path.GetExtension(path);
                if (binaries.Contains(extension) || configs.Contains(extension))
                    yield return path;
            }
        }
    }

    private string FindOpeningClock()
    {
        var serializer = new JavaScriptSerializer();
        var patchHashes = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        var pluginHashes = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        if (OptionalPatches && Directory.Exists(installs.GameDirectory))
        {
            string gameDirectory = Path.GetFullPath(installs.GameDirectory);
            int relativeOffset = gameDirectory.TrimEnd(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar).Length + 1;
            using (var sha256 = SHA256.Create())
            {
                foreach (string path in InstalledPluginPaths(gameDirectory))
                {
                    string name = path.Substring(relativeOffset);
                    if (String.Equals(name, "Mss32.dll", StringComparison.OrdinalIgnoreCase))
                        continue;
                    var hashes = PatchFiles.Contains(name, StringComparer.OrdinalIgnoreCase) ? patchHashes : pluginHashes;
                    using (var file = File.OpenRead(path))
                        hashes.Add(name, BitConverter.ToString(sha256.ComputeHash(file)).Replace("-", ""));
                }
            }
        }
        foreach (string candidate in Directory.EnumerateFiles(build, "fresh-*.log", SearchOption.AllDirectories)
                     .OrderByDescending(File.GetLastWriteTime))
        {
            string manifest = Path.Combine(Path.GetDirectoryName(candidate), "manifest.json");
            if (!File.Exists(manifest))
                continue;
            try
            {
                var info = serializer.Deserialize<Dictionary<string, object>>(File.ReadAllText(manifest));
                object files;
                var gameFiles = info.TryGetValue("GameFiles", out files) ? files as Dictionary<string, object> : null;
                if (OptionalPatches)
                {
                    if (gameFiles == null || PatchFiles.Any(name => gameFiles.ContainsKey(name) != patchHashes.ContainsKey(name)))
                        continue;
                    if (patchHashes.Any(patch => !String.Equals(patch.Value, gameFiles[patch.Key] as string, StringComparison.OrdinalIgnoreCase)))
                        continue;
                    object plugins;
                    var recorded = info.TryGetValue("PluginFiles", out plugins) ? plugins as Dictionary<string, object> : null;
                    if ((recorded == null ? 0 : recorded.Count) != pluginHashes.Count ||
                        (recorded != null && recorded.Any(plugin => !pluginHashes.ContainsKey(plugin.Key) ||
                            !String.Equals(pluginHashes[plugin.Key], plugin.Value as string, StringComparison.OrdinalIgnoreCase))))
                        continue;
                }
                if (!info.ContainsKey("OpeningRetakeFrame") && info.ContainsKey("OpeningTest") && Equals(info["OpeningTest"], true) &&
                    info.ContainsKey("OpeningSkipFrame") && Equals(info["OpeningSkipFrame"], 17) &&
                    File.ReadLines(candidate).Any(line => line == "playback frames=300 verified=300 expected=300 error=0"))
                    return candidate;
            }
            catch (IOException) { }
            catch (ArgumentException) { }
        }
        return null;
    }

    private void StartOpening()
    {
        string clock;
        try { clock = FindOpeningClock(); }
        catch (IOException error) { ShowProblem(error.Message); return; }
        catch (UnauthorizedAccessException error) { ShowProblem(error.Message); return; }
        if (clock == null)
        {
            using (var browse = new OpenFileDialog { Title = L("Choose the verified NoSSU opening clock log", "选择已验证的 NoSSU 开局计时日志"),
                InitialDirectory = build, Filter = L("Opening clock logs (*.log)|*.log", "开局计时日志 (*.log)|*.log"), CheckFileExists = true })
            {
                if (browse.ShowDialog(this) != DialogResult.OK)
                    return;
                clock = browse.FileName;
            }
        }
        StartGame(new[] { "-OpeningTest", "-OpeningSkipFrame", "17", "-OpeningClockLog", clock,
            "-OpeningRetakeFrame", "0", "-TraceMission" },
            L("The opening is frozen at frame 0. Click Record from here or Set start in the timeline.", "开局已冻结在第 0 帧。点击时间轴中的“从此处录制”或“设置起点”。"));
    }

    private async void StartGame(IEnumerable<string> arguments, string instructions)
    {
        if (launching || (installs.MissingFile(L, OptionalPatches) != null && !ConfigureInstalls(true)))
            return;
        var options = arguments.ToList();
        options.AddRange(new[] { "-GameDirectory", installs.GameDirectory, "-SavestateDirectory", installs.SavestateDirectory });
        if (installs.GameWindowStyle == "Framed" || installs.GameWindowStyle == "Borderless")
            options.AddRange(new[] { "-GameWindowStyle", installs.GameWindowStyle });
        if (installs.SetGameWindowPosition)
            options.AddRange(new[] { "-GameWindowX", installs.GameWindowX.ToString(CultureInfo.InvariantCulture),
                "-GameWindowY", installs.GameWindowY.ToString(CultureInfo.InvariantCulture) });
        if (hideFade.Checked)
            options.Add("-PreviewWithoutFade");
        if (lockStepCursor.Checked)
            options.Add("-LockCursorWhileStepping");
        if (diskCheckpointLoads.Checked)
            options.Add("-DiskCheckpointLoads");
        launching = true;
        UpdateActions();
        status.Text = L("Starting Vice City. Keep the game focused when it appears.", "正在启动游戏。游戏窗口出现后，请保持焦点。");
        try
        {
            var result = await Task.Run(() => RunLauncher(options));
            lastRun = result.RunDirectory;
            status.Text = result.ControlReady ? instructions : L("The controller did not confirm startup. Check the last run folder.", "控制器未确认启动。请查看上次运行文件夹中的日志。");
            if (result.ControlReady && result.SettingsChanged)
                status.Text = L("Settings differ. ", "游戏设置与录像不同。 ") + status.Text;
            if (result.ControlReady && result.PluginsChanged)
                status.Text = L("Plugins differ. ", "插件与录像不同。 ") + status.Text;
        }
        catch (Exception error)
        {
            status.Text = L("Launch failed.", "启动失败。");
            ShowProblem(error.Message);
        }
        finally
        {
            launching = false;
            if (!IsDisposed)
                UpdateActions();
        }
    }

    private LaunchResult RunLauncher(IEnumerable<string> arguments)
    {
        string script = Path.GetFullPath(Path.Combine(build, "..", "launch-jp.ps1"));
        string powershell = Path.Combine(Environment.SystemDirectory, @"WindowsPowerShell\v1.0\powershell.exe");
        var args = new[] { "-NoLogo", "-NoProfile", "-NonInteractive", "-File", script, "-ResultJson" }.Concat(arguments);
        var start = new ProcessStartInfo(powershell, String.Join(" ", args.Select(Quote))) {
            WorkingDirectory = Path.GetDirectoryName(script), UseShellExecute = false, CreateNoWindow = true,
            RedirectStandardOutput = true, RedirectStandardError = true,
            StandardOutputEncoding = Encoding.UTF8, StandardErrorEncoding = Encoding.UTF8
        };
        start.EnvironmentVariables["VCTAS_UI_LANGUAGE"] = NativeLanguage;
        using (var process = Process.Start(start))
        {
            var output = new ConcurrentQueue<string>();
            var errors = new ConcurrentQueue<string>();
            var result = new TaskCompletionSource<string>();
            var errorClosed = new TaskCompletionSource<bool>();
            process.OutputDataReceived += delegate(object sender, DataReceivedEventArgs line) {
                if (line.Data == null)
                    result.TrySetResult(null);
                else if (line.Data.StartsWith("{\"Game\":", StringComparison.Ordinal))
                    result.TrySetResult(line.Data);
                else
                    output.Enqueue(line.Data);
            };
            process.ErrorDataReceived += delegate(object sender, DataReceivedEventArgs line) {
                if (line.Data == null)
                    errorClosed.TrySetResult(true);
                else
                    errors.Enqueue(line.Data);
            };
            process.BeginOutputReadLine();
            process.BeginErrorReadLine();
            // The game can inherit the pipe. Wait for the script and its result line, without waiting for pipe EOF.
            if (!process.WaitForExit(120000))
                throw new InvalidOperationException(L("The JP launcher did not finish starting the game within two minutes.", "两分钟内未完成日版游戏的启动。"));
            if (process.ExitCode == 0 && result.Task.Wait(2000) && result.Task.Result != null)
                return new JavaScriptSerializer().Deserialize<LaunchResult>(result.Task.Result);

            errorClosed.Task.Wait(400);
            string error = String.Join(Environment.NewLine, errors.IsEmpty ? output.ToArray() : errors.ToArray()).Trim();
            // PowerShell can reject a script before it sets UTF-8. Its policy markers are ASCII.
            if (error.IndexOf("about_Execution_Policies", StringComparison.OrdinalIgnoreCase) >= 0 &&
                error.IndexOf("UnauthorizedAccess", StringComparison.OrdinalIgnoreCase) >= 0)
            {
                error = L(
                    "Windows PowerShell blocked a TAS script.\n\n" +
                    "If you trust this download, right-click the original ZIP, open Properties, and select Unblock. " +
                    "Extract it to a fresh local folder and open the launcher again.\n\n" +
                    "If there is no Unblock option, or the error persists, run Get-ExecutionPolicy -List in Windows PowerShell. " +
                    "See the troubleshooting section of README.md.",
                    "Windows PowerShell 阻止了 TAS 启动脚本。\n\n" +
                    "如果确认下载来源可信，请右键点击原始 ZIP 压缩包，打开「属性」，勾选「解除锁定」，然后点「应用」。" +
                    "重新解压到新的本地文件夹，再打开启动器。\n\n" +
                    "如果没有「解除锁定」选项，或仍然报错，请在 Windows PowerShell 中运行 Get-ExecutionPolicy -List，" +
                    "并参阅 README.zh-CN.md 中的故障排查说明。");
            }
            throw new InvalidOperationException(error.Length == 0 ? L("The JP launcher returned no result.", "日版启动脚本未返回结果。") : error);
        }
    }

    // Quote one Windows command-line argument. Paths are passed to -File as values.
    private static string Quote(string value)
    {
        var result = new StringBuilder("\"");
        int slashes = 0;
        foreach (char ch in value)
        {
            if (ch == '\\')
            {
                ++slashes;
                continue;
            }
            result.Append('\\', ch == '"' ? slashes * 2 + 1 : slashes).Append(ch);
            slashes = 0;
        }
        return result.Append('\\', slashes * 2).Append('"').ToString();
    }

    private void ShowProblem(string text)
    {
        MessageBox.Show(this, text, Text, MessageBoxButtons.OK, MessageBoxIcon.Warning);
    }
}
