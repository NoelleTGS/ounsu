// ounsu! (osu! on Switch 2): the "Switch 2" section of the in-game settings.
//
// Display, gyro aiming, Joy-Con mouse and USB keyboard/mouse options live only here (LX_NO_KBMOUSE=1 in lx-env is the
// one escape hatch). The audio output queue and the diagnostics are here too but keep their lx-env lines, because a bad
// value can break things before the settings can be reached: the lx-env value is the default of the setting, and a
// value changed in the game is saved and wins from then on (the revert button goes back to the lx-env value).
// Everything is stored in switch2.ini next to osu!'s own config, changed values only. Startup-only options stay in
// lx-env (/switch/ounsu/lx-env on the SD card, then the .nro's built-in defaults).
//
// The values reach the C shims through small setters (shim/lx_input.c, lx_audio_out.c, lx_gc.c, lx_osu.c). On the
// desktop comparison build the setters do nothing, so the section can be looked at there.

using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using osu.Framework.Bindables;
using osu.Framework.Configuration;
using osu.Framework.Graphics;
using osu.Framework.Graphics.Sprites;
using osu.Framework.Localisation;
using osu.Framework.Platform;
using osu.Game.Graphics.UserInterfaceV2;
using osu.Game.Overlays.Settings;

public enum Switch2Setting
{
    GyroButton,
    GyroSpeedX,
    GyroSpeedY,
    GyroInvertX,
    GyroInvertY,
    UsbKeyboardMouse,
    DirectKeyboard,
    MouseSpeed,
    JoyConMouse,
    JoyConMouseSpeed,
    AudioPeriod,
    AudioBuffers,
    LogGarbageCollections,
    ImportAutoCheck,
    ImportCheckInterval,
    HandheldResolution,
    DockedResolution,
    FrameRate,
    SeparateUIScale,
    UIScaleHandheld,
    UIScaleDocked,
    CpuBoost,
}

public partial class Switch2Config : IniConfigManager<Switch2Setting>
{
    /// <summary>Gyro buttons in the order of ounsu_input_set_gyro's index (shim/lx_input.c).</summary>
    public static readonly string[] GYRO_BUTTONS = { "Off", "B", "L", "R", "ZL", "ZR", "L3", "R3" };

    /// <summary>Joy-Con mouse choices; the index is ounsu_input_set_joymouse's side mask (bit 0 left, bit 1 right).</summary>
    public static readonly string[] JOYCON_MOUSE = { "Off", "Left Joy-Con only", "Right Joy-Con only", "Both Joy-Cons" };

    /// <summary>Display choices and the window height each one asks the host for (0: the console's default).</summary>
    public static readonly string[] HANDHELD_RESOLUTION = { "1080p (native)", "900p", "720p" };

    private static readonly int[] handheld_heights = { 1080, 900, 720 };

    public static readonly string[] DOCKED_RESOLUTION = { "Automatic (TV output)", "2160p (4K)", "1440p", "1080p", "720p" };

    private static readonly int[] docked_heights = { 0, 2160, 1440, 1080, 720 };

    /// <summary>Frame rate choices and the cap each one asks the host for (0: every refresh at the highest rate).</summary>
    public static readonly string[] FRAME_RATE = { "Highest (120 Hz where available)", "60 fps" };

    private static readonly int[] frame_rates = { 0, 60 };

    /// <summary>CPU boost choices in the order of the host's modes (lx/host/lx_cpu.c).</summary>
    public static readonly string[] CPU_BOOST = { "Off", "When docked", "Always" };

    private const string filename = "switch2.ini";

    protected override string Filename => filename;

    // The file only ever holds this enum's keys; unknown lines are dropped instead of becoming string settings.
    protected override bool AddMissingEntries => false;

    private readonly Storage storage;

    /// <summary>LX_GC_LOG's threshold (ms) for the log line per collection; the setting only turns the line on and off.</summary>
    private int gcLogMinPause;

    public Switch2Config(Storage storage)
        : base(storage)
    {
        this.storage = storage;
    }

    protected override void InitialiseDefaults()
    {
        SetDefault(Switch2Setting.GyroButton, "B");
        SetDefault(Switch2Setting.GyroSpeedX, 2.5f, 0.1f, 10f, 0.1f);
        SetDefault(Switch2Setting.GyroSpeedY, 1.5f, 0.1f, 10f, 0.1f);
        SetDefault(Switch2Setting.GyroInvertX, false);
        SetDefault(Switch2Setting.GyroInvertY, false);

        // LX_NO_KBMOUSE=1 in lx-env still forces both off in the shim (escape hatch), whatever this says.
        SetDefault(Switch2Setting.UsbKeyboardMouse, true);
        SetDefault(Switch2Setting.DirectKeyboard, false);
        SetDefault(Switch2Setting.MouseSpeed, 1f, 0.1f, 10f, 0.1f);

        SetDefault(Switch2Setting.JoyConMouse, "Both Joy-Cons");
        SetDefault(Switch2Setting.JoyConMouseSpeed, 1f, 0.1f, 10f, 0.1f);

        // The import folder on the SD card (ConsoleOsuGame.importFromFolder): checked every N seconds for new files.
        SetDefault(Switch2Setting.ImportAutoCheck, true);
        SetDefault(Switch2Setting.ImportCheckInterval, 15, 5, 300);

        SetDefault(Switch2Setting.HandheldResolution, HANDHELD_RESOLUTION[0]);
        SetDefault(Switch2Setting.DockedResolution, DOCKED_RESOLUTION[0]);
        SetDefault(Switch2Setting.FrameRate, FRAME_RATE[0]);

        // osu!'s UI scale per console mode (TrackUIScale); 0 = not set in that mode yet.
        SetDefault(Switch2Setting.SeparateUIScale, true);
        SetDefault(Switch2Setting.UIScaleHandheld, 0f);
        SetDefault(Switch2Setting.UIScaleDocked, 0f);

        // LX_CPU_BOOST (0 to 2) is the default, for test builds.
        SetDefault(Switch2Setting.CpuBoost, CPU_BOOST[envInt("LX_CPU_BOOST", 0, 0, 2)]);

        // The audio queue and the diagnostics keep their lx-env lines, which are the defaults here.
        SetDefault(Switch2Setting.AudioPeriod, envInt("LX_AUDIO_PERIOD", 128, 16, 1024), 16, 1024);
        SetDefault(Switch2Setting.AudioBuffers, envInt("LX_AUDIO_BUFFERS", 2, 1, 16), 1, 16);

        // LX_GC_LOG: unset = every collection, 0 = off, N = only pauses of N ms and longer.
        string? gcLog = env("LX_GC_LOG");
        gcLogMinPause = gcLog != null && int.TryParse(gcLog, NumberStyles.Integer, CultureInfo.InvariantCulture, out int ms) && ms > 0 ? ms : 0;
        SetDefault(Switch2Setting.LogGarbageCollections, gcLog != "0");
    }

    /// <summary>
    /// Only settings that differ from their default are written, so an untouched setting keeps following lx-env.
    /// </summary>
    protected override bool PerformSave()
    {
        try
        {
            using (var stream = storage.CreateFileSafely(Filename))
            using (var w = new StreamWriter(stream))
            {
                foreach (var p in ConfigStore)
                {
                    if (p.Value is IHasDefaultValue d && d.IsDefault)
                        continue;

                    w.WriteLine("{0} = {1}", p.Key, p.Value.ToString(null, CultureInfo.InvariantCulture)?.Replace("\n", "").Replace("\r", ""));
                }
            }
        }
        catch
        {
            return false;
        }

        return true;
    }

    /// <summary>The queue length the audio shim reported after the last change, in ms (0: its output isn't open).</summary>
    public readonly BindableDouble AudioQueueMs = new BindableDouble();

    /// <summary>
    /// Sends every setting to the shims, now and on each change. Called once, before the game loads: the audio queue is
    /// then in place before the output device opens.
    /// </summary>
    public void Apply()
    {
        var gyroButton = GetBindable<string>(Switch2Setting.GyroButton);
        var gyroSpeedX = GetBindable<float>(Switch2Setting.GyroSpeedX);
        var gyroSpeedY = GetBindable<float>(Switch2Setting.GyroSpeedY);
        var gyroInvertX = GetBindable<bool>(Switch2Setting.GyroInvertX);
        var gyroInvertY = GetBindable<bool>(Switch2Setting.GyroInvertY);

        void gyro() => Switch2Native.SetGyro(Math.Max(0, Array.IndexOf(GYRO_BUTTONS, gyroButton.Value)), gyroSpeedX.Value, gyroSpeedY.Value,
            gyroInvertX.Value, gyroInvertY.Value);

        gyroButton.ValueChanged += _ => gyro();
        gyroSpeedX.ValueChanged += _ => gyro();
        gyroSpeedY.ValueChanged += _ => gyro();
        gyroInvertX.ValueChanged += _ => gyro();
        gyroInvertY.ValueChanged += _ => gyro();
        gyro();

        var usb = GetBindable<bool>(Switch2Setting.UsbKeyboardMouse);
        var mouseSpeed = GetBindable<float>(Switch2Setting.MouseSpeed);

        void kbMouse() => Switch2Native.SetKeyboardMouse(usb.Value, mouseSpeed.Value);

        usb.ValueChanged += _ => kbMouse();
        mouseSpeed.ValueChanged += _ => kbMouse();
        kbMouse();

        var direct = GetBindable<bool>(Switch2Setting.DirectKeyboard);

        void directKeyboard() => Switch2Native.SetDirectKeyboard(usb.Value && direct.Value);

        usb.ValueChanged += _ => directKeyboard();
        direct.ValueChanged += _ => directKeyboard();
        directKeyboard();

        var joyMouse = GetBindable<string>(Switch2Setting.JoyConMouse);
        var joyMouseSpeed = GetBindable<float>(Switch2Setting.JoyConMouseSpeed);

        void joyConMouse() => Switch2Native.SetJoyConMouse(Math.Max(0, Array.IndexOf(JOYCON_MOUSE, joyMouse.Value)), joyMouseSpeed.Value);

        joyMouse.ValueChanged += _ => joyConMouse();
        joyMouseSpeed.ValueChanged += _ => joyConMouse();
        joyConMouse();

        var period = GetBindable<int>(Switch2Setting.AudioPeriod);
        var buffers = GetBindable<int>(Switch2Setting.AudioBuffers);

        void audio() => AudioQueueMs.Value = Switch2Native.SetAudioQueue(period.Value, buffers.Value) / 1000.0;

        period.ValueChanged += _ => audio();
        buffers.ValueChanged += _ => audio();
        audio();

        GetBindable<bool>(Switch2Setting.LogGarbageCollections).BindValueChanged(e => Switch2Native.SetGcLog(e.NewValue ? gcLogMinPause : -1), true);

        // The display was set before the window was made (ApplyDisplayEarly); only changes are sent from here on.
        var handheld = GetBindable<string>(Switch2Setting.HandheldResolution);
        var docked = GetBindable<string>(Switch2Setting.DockedResolution);
        var frameRate = GetBindable<string>(Switch2Setting.FrameRate);

        void display() => setDisplay(handheld.Value, docked.Value, frameRate.Value);

        handheld.ValueChanged += _ => display();
        docked.ValueChanged += _ => display();
        frameRate.ValueChanged += _ => display();

        var cpuBoost = GetBindable<string>(Switch2Setting.CpuBoost);
        cpuBoost.ValueChanged += e => setCpuBoost(e.NewValue);

        // Keeps the bindables (and their handlers) alive as long as the config.
        applied = new IBindable[] { gyroButton, gyroSpeedX, gyroSpeedY, gyroInvertX, gyroInvertY, usb, mouseSpeed, joyMouse, joyMouseSpeed, period, buffers, handheld, docked, frameRate, cpuBoost };
    }

    private IBindable[]? applied;

    private Bindable<float>? uiScale, uiScaleHandheld, uiScaleDocked;
    private Bindable<bool>? separateUIScale;
    private bool docked;

    private Bindable<float> uiScaleSlot => docked ? uiScaleDocked! : uiScaleHandheld!;

    /// <summary>
    /// Makes osu!'s own UI scale setting (Graphics > Layout) remember one value per console mode: whatever it is set to
    /// is kept for the mode the console is in, and docking or undocking (<see cref="UpdateConsoleMode"/>) brings back
    /// the other mode's value. A mode whose value was never set takes the current one.
    /// </summary>
    public void TrackUIScale(Bindable<float> scale)
    {
        uiScale = scale;
        uiScaleHandheld = GetBindable<float>(Switch2Setting.UIScaleHandheld);
        uiScaleDocked = GetBindable<float>(Switch2Setting.UIScaleDocked);
        separateUIScale = GetBindable<bool>(Switch2Setting.SeparateUIScale);

        uiScale.ValueChanged += e =>
        {
            if (separateUIScale.Value)
                uiScaleSlot.Value = e.NewValue;
        };

        // Turned on: the current value becomes this mode's; the other mode keeps what it had.
        separateUIScale.ValueChanged += e =>
        {
            if (e.NewValue)
                uiScaleSlot.Value = uiScale.Value;
        };

        docked = Switch2Native.Docked();
        loadUIScale();
    }

    /// <summary>Called a few times a second: switches the UI scale when the console is docked or undocked.</summary>
    public void UpdateConsoleMode()
    {
        if (uiScale == null)
            return;

        bool now = Switch2Native.Docked();
        if (now == docked)
            return;

        docked = now;
        loadUIScale();
    }

    private void loadUIScale()
    {
        if (uiScale == null || separateUIScale?.Value != true)
            return;

        var slot = uiScaleSlot;

        if (slot.Value > 0)
            uiScale.Value = slot.Value;
        else
            slot.Value = uiScale.Value;

        Program.Log($"switch2 settings: {(docked ? "docked" : "handheld")}, UI scale {uiScale.Value.ToString(CultureInfo.InvariantCulture)}");
    }

    private static int pick(string[] names, int[] values, string? name) => values[Math.Max(0, Array.IndexOf(names, name))];

    private static void setDisplay(string? handheld, string? docked, string? frameRate) =>
        Switch2Native.SetDisplay(pick(HANDHELD_RESOLUTION, handheld_heights, handheld), pick(DOCKED_RESOLUTION, docked_heights, docked),
            pick(FRAME_RATE, frame_rates, frameRate));

    private static void setCpuBoost(string? choice) => Switch2Native.SetCpuBoost(Math.Max(0, Array.IndexOf(CPU_BOOST, choice)));

    /// <summary>
    /// Sends the display settings (and the CPU boost, so that it helps the start-up too) to the host before the game host makes its window, so the first swapchain already has
    /// the right size. Reads switch2.ini directly (the config manager needs the game's storage, which comes later); a
    /// missing file or line means the default.
    /// </summary>
    public static void ApplyDisplayEarly()
    {
        string? handheld = null, docked = null, frameRate = null;
        string cpuBoost = CPU_BOOST[envInt("LX_CPU_BOOST", 0, 0, 2)];

        try
        {
            string path = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "osu", filename);

            if (File.Exists(path))
            {
                foreach (string line in File.ReadAllLines(path))
                {
                    int eq = line.IndexOf('=');
                    if (eq < 0) continue;

                    string key = line[..eq].Trim(), value = line[(eq + 1)..].Trim();

                    if (key == nameof(Switch2Setting.HandheldResolution)) handheld = value;
                    else if (key == nameof(Switch2Setting.DockedResolution)) docked = value;
                    else if (key == nameof(Switch2Setting.FrameRate)) frameRate = value;
                    else if (key == nameof(Switch2Setting.CpuBoost)) cpuBoost = value;
                }
            }
        }
        catch (Exception e)
        {
            Program.Log($"switch2 settings: display settings unreadable, using the defaults: {e.Message}");
        }

        setDisplay(handheld, docked, frameRate);
        setCpuBoost(cpuBoost);
    }

    private static string? env(string name)
    {
        string? value = Environment.GetEnvironmentVariable(name)?.Trim();
        return string.IsNullOrEmpty(value) ? null : value;
    }

    private static int envInt(string name, int fallback, int min, int max) =>
        int.TryParse(env(name), NumberStyles.Integer, CultureInfo.InvariantCulture, out int v) ? Math.Clamp(v, min, max) : fallback;
}

internal static partial class Switch2Native
{
#if OUNSU
    [LibraryImport("ounsu", EntryPoint = "ounsu_input_set_gyro")]
    private static partial void ounsu_input_set_gyro(int button, float speedX, float speedY, int invertX, int invertY);

    [LibraryImport("ounsu", EntryPoint = "ounsu_input_set_kbmouse")]
    private static partial void ounsu_input_set_kbmouse(int enabled, float speed);

    [LibraryImport("ounsu", EntryPoint = "ounsu_input_set_rawkeys")]
    private static partial void ounsu_input_set_rawkeys(int enabled);

    [LibraryImport("ounsu", EntryPoint = "ounsu_input_set_joymouse")]
    private static partial void ounsu_input_set_joymouse(int sides, float speed);

    [LibraryImport("ounsu", EntryPoint = "ounsu_audio_set_queue")]
    private static partial int ounsu_audio_set_queue(int period, int buffers);

    [LibraryImport("ounsu", EntryPoint = "ounsu_gc_log_set")]
    private static partial void ounsu_gc_log_set(int minPauseMs);

    [LibraryImport("ounsu", EntryPoint = "ounsu_display_set")]
    private static partial int ounsu_display_set(int handheldHeight, int dockedHeight, int fps);

    public static void SetGyro(int button, float speedX, float speedY, bool invertX, bool invertY) =>
        ounsu_input_set_gyro(button, speedX, speedY, invertX ? 1 : 0, invertY ? 1 : 0);

    public static void SetKeyboardMouse(bool enabled, float speed) => ounsu_input_set_kbmouse(enabled ? 1 : 0, speed);

    public static void SetDirectKeyboard(bool enabled) => ounsu_input_set_rawkeys(enabled ? 1 : 0);

    public static void SetJoyConMouse(int sides, float speed) => ounsu_input_set_joymouse(sides, speed);

    /// <summary>Returns the queue length in microseconds, 0 while the shim's output isn't open.</summary>
    public static int SetAudioQueue(int period, int buffers) => ounsu_audio_set_queue(period, buffers);

    public static void SetGcLog(int minPauseMs) => ounsu_gc_log_set(minPauseMs);

    public static void SetDisplay(int handheldHeight, int dockedHeight, int fps)
    {
        int r = ounsu_display_set(handheldHeight, dockedHeight, fps);
        Program.Log($"switch2 settings: display handheld {handheldHeight}, docked {dockedHeight}, {fps} fps: {r}");
    }

    [LibraryImport("ounsu", EntryPoint = "ounsu_cpu_boost_set")]
    private static partial void ounsu_cpu_boost_set(int mode);

    public static void SetCpuBoost(int mode)
    {
        ounsu_cpu_boost_set(mode);
        Program.Log($"switch2 settings: CPU boost {mode}");
    }

    [LibraryImport("ounsu", EntryPoint = "ounsu_display")]
    private static unsafe partial void ounsu_display(uint* out5);

    /// <summary>Whether the console is on a TV now (shim/lx_osu.c: width, height, docked, frame rate, serial).</summary>
    public static unsafe bool Docked()
    {
        uint* d = stackalloc uint[5];
        ounsu_display(d);
        return d[2] != 0;
    }
#else
    public static void SetGyro(int button, float speedX, float speedY, bool invertX, bool invertY) =>
        Program.Log($"switch2 settings: gyro button {button}, speed {speedX} / {speedY}, invert {invertX} / {invertY}");

    public static void SetKeyboardMouse(bool enabled, float speed) => Program.Log($"switch2 settings: usb keyboard/mouse {enabled}, mouse speed {speed}");

    public static void SetDirectKeyboard(bool enabled) => Program.Log($"switch2 settings: read the keyboard directly {enabled}");

    public static void SetJoyConMouse(int sides, float speed) => Program.Log($"switch2 settings: joy-con mouse sides {sides}, speed {speed}");

    public static int SetAudioQueue(int period, int buffers)
    {
        Program.Log($"switch2 settings: audio queue {buffers} x {period} frames");
        return (int)((long)period * buffers * 1000000 / 48000);
    }

    public static void SetGcLog(int minPauseMs) => Program.Log($"switch2 settings: gc log {minPauseMs}");

    public static void SetDisplay(int handheldHeight, int dockedHeight, int fps) =>
        Program.Log($"switch2 settings: display handheld {handheldHeight}, docked {dockedHeight}, {fps} fps");

    public static void SetCpuBoost(int mode) => Program.Log($"switch2 settings: CPU boost {mode}");

    // OUNSU_DOCKED=1 pretends to be docked, to try the per-mode UI scale on the desktop build.
    public static bool Docked() => Environment.GetEnvironmentVariable("OUNSU_DOCKED") == "1";
#endif
}

public partial class Switch2Section : SettingsSection
{
    public override LocalisableString Header => "Switch 2";

    public override Drawable CreateIcon() => new SpriteIcon { Icon = FontAwesome.Solid.Gamepad };

    public override IEnumerable<LocalisableString> FilterTerms => base.FilterTerms.Concat(new LocalisableString[] { "console", "nintendo", "ounsu" });

    public Switch2Section(Switch2Config config, Action importNow)
    {
        Children = new Drawable[]
        {
            new DisplaySettings(config),
            new PerformanceSettings(config),
            new ImportSettings(config, importNow),
            new GyroSettings(config),
            new JoyConMouseSettings(config),
            new KeyboardMouseSettings(config),
            new AudioOutputSettings(config),
            new DiagnosticsSettings(config),
        };
    }

    private static string speed(float v) => v.ToString("0.0", CultureInfo.InvariantCulture) + "x";

    private partial class DisplaySettings : SettingsSubsection
    {
        protected override LocalisableString Header => "Display";

        public DisplaySettings(Switch2Config config)
        {
            Children = new Drawable[]
            {
                new SettingsItemV2(new FormDropdown<string>
                {
                    Caption = "Resolution in handheld mode",
                    HintText = "The screen is 1080p. A lower resolution is scaled up to it: less sharp, less work for the GPU.",
                    Items = Switch2Config.HANDHELD_RESOLUTION,
                    Current = config.GetBindable<string>(Switch2Setting.HandheldResolution),
                })
                {
                    Keywords = new[] { "resolution", "handheld", "screen", "sharp", "blurry" },
                },
                new SettingsItemV2(new FormDropdown<string>
                {
                    Caption = "Resolution when docked",
                    HintText = "Automatic renders at the console's TV output resolution (System Settings > TV Output). Anything else is scaled to that.",
                    Items = Switch2Config.DOCKED_RESOLUTION,
                    Current = config.GetBindable<string>(Switch2Setting.DockedResolution),
                })
                {
                    Keywords = new[] { "resolution", "docked", "tv", "4k", "1440p", "sharp", "blurry" },
                },
                new SettingsItemV2(new FormDropdown<string>
                {
                    Caption = "Frame rate",
                    HintText = "Highest runs at 120 Hz on the handheld screen (and on a TV that takes 120 Hz), with variable refresh rate. Use the Frame limiter setting (Graphics) set to VSync.",
                    Items = Switch2Config.FRAME_RATE,
                    Current = config.GetBindable<string>(Switch2Setting.FrameRate),
                })
                {
                    Keywords = new[] { "fps", "120", "hz", "refresh", "vrr", "framerate" },
                },
                new SettingsItemV2(new FormCheckBox
                {
                    Caption = "Separate UI scale for handheld and docked",
                    HintText = "The UI scale setting (Graphics > Layout) remembers its value for each console mode: set it once handheld and once on the TV.",
                    Current = config.GetBindable<bool>(Switch2Setting.SeparateUIScale),
                })
                {
                    Keywords = new[] { "ui", "scale", "size", "zoom", "docked", "handheld", "tv" },
                },
            };
        }
    }

    private partial class PerformanceSettings : SettingsSubsection
    {
        protected override LocalisableString Header => "Performance";

        public PerformanceSettings(Switch2Config config)
        {
            Children = new Drawable[]
            {
                new SettingsItemV2(new FormDropdown<string>
                {
                    Caption = "CPU boost",
                    HintText = "Runs the CPU at 1.5 GHz instead of 1.0 (docked) or 1.1 (handheld), the speed the console itself uses while games load. Loading and stutters get shorter; the console gets warmer and the battery drains faster.",
                    Items = Switch2Config.CPU_BOOST,
                    Current = config.GetBindable<string>(Switch2Setting.CpuBoost),
                })
                {
                    Keywords = new[] { "cpu", "clock", "speed", "boost", "performance", "stutter", "lag", "battery" },
                },
            };
        }
    }

    private partial class ImportSettings : SettingsSubsection
    {
        protected override LocalisableString Header => "Import";

        public ImportSettings(Switch2Config config, Action importNow)
        {
            Children = new Drawable[]
            {
                new SettingsButtonV2
                {
                    Text = "Import everything in the import folder now",
                    TooltipText = "Beatmaps (.osz, .olz), skins (.osk) and replays (.osr) in the import folder on the SD card. Imported skins and replays are moved to its imported folder.",
                    Keywords = new[] { "import", "beatmap", "skin", "replay", "osz", "folder" },
                    Action = importNow,
                },
                new SettingsItemV2(new FormCheckBox
                {
                    Caption = "Import new files automatically",
                    HintText = "Looks into the import folder every few seconds (not during gameplay) and imports what is new.",
                    Current = config.GetBindable<bool>(Switch2Setting.ImportAutoCheck),
                })
                {
                    Keywords = new[] { "import", "scan", "folder" },
                },
                new SettingsItemV2(new FormSliderBar<int>
                {
                    Caption = "Look every",
                    Current = config.GetBindable<int>(Switch2Setting.ImportCheckInterval),
                    KeyboardStep = 5,
                    LabelFormat = v => $"{v} s",
                })
                {
                    Keywords = new[] { "import", "scan", "interval" },
                },
            };
        }
    }

    private partial class GyroSettings : SettingsSubsection
    {
        protected override LocalisableString Header => "Gyro aiming";

        public GyroSettings(Switch2Config config)
        {
            Children = new Drawable[]
            {
                new SettingsItemV2(new FormDropdown<string>
                {
                    Caption = "Hold to aim",
                    HintText = "While this button is held, turning the controller moves the cursor. The button then sends no key to osu!.",
                    Items = Switch2Config.GYRO_BUTTONS,
                    Current = config.GetBindable<string>(Switch2Setting.GyroButton),
                })
                {
                    Keywords = new[] { "gyro", "motion", "button" },
                },
                new SettingsItemV2(new FormSliderBar<float>
                {
                    Caption = "Horizontal sensitivity",
                    Current = config.GetBindable<float>(Switch2Setting.GyroSpeedX),
                    KeyboardStep = 0.1f,
                    LabelFormat = v => speed(v),
                })
                {
                    Keywords = new[] { "gyro", "motion", "sensitivity" },
                },
                new SettingsItemV2(new FormSliderBar<float>
                {
                    Caption = "Vertical sensitivity",
                    Current = config.GetBindable<float>(Switch2Setting.GyroSpeedY),
                    KeyboardStep = 0.1f,
                    LabelFormat = v => speed(v),
                })
                {
                    Keywords = new[] { "gyro", "motion", "sensitivity" },
                },
                new SettingsItemV2(new FormCheckBox
                {
                    Caption = "Invert horizontal",
                    Current = config.GetBindable<bool>(Switch2Setting.GyroInvertX),
                })
                {
                    Keywords = new[] { "gyro", "motion" },
                },
                new SettingsItemV2(new FormCheckBox
                {
                    Caption = "Invert vertical",
                    Current = config.GetBindable<bool>(Switch2Setting.GyroInvertY),
                })
                {
                    Keywords = new[] { "gyro", "motion" },
                },
            };
        }
    }

    private partial class JoyConMouseSettings : SettingsSubsection
    {
        protected override LocalisableString Header => "Joy-Con mouse";

        public JoyConMouseSettings(Switch2Config config)
        {
            Children = new Drawable[]
            {
                new SettingsItemV2(new FormDropdown<string>
                {
                    Caption = "Use as a mouse",
                    HintText = "A Joy-Con sliding on a surface moves the cursor; its stick then scrolls and its L/ZL or R/ZR click. Picked up, it is an ordinary controller again.",
                    Items = Switch2Config.JOYCON_MOUSE,
                    Current = config.GetBindable<string>(Switch2Setting.JoyConMouse),
                })
                {
                    Keywords = new[] { "joycon", "mouse", "pointer", "cursor" },
                },
                new SettingsItemV2(new FormSliderBar<float>
                {
                    Caption = "Joy-Con mouse sensitivity",
                    Current = config.GetBindable<float>(Switch2Setting.JoyConMouseSpeed),
                    KeyboardStep = 0.1f,
                    LabelFormat = v => speed(v),
                })
                {
                    Keywords = new[] { "joycon", "mouse", "speed", "cursor" },
                },
            };
        }
    }

    private partial class KeyboardMouseSettings : SettingsSubsection
    {
        protected override LocalisableString Header => "USB keyboard and mouse";

        public KeyboardMouseSettings(Switch2Config config)
        {
            Children = new Drawable[]
            {
                new SettingsItemV2(new FormCheckBox
                {
                    Caption = "Use USB keyboard and mouse",
                    Current = config.GetBindable<bool>(Switch2Setting.UsbKeyboardMouse),
                }),
                new SettingsItemV2(new FormCheckBox
                {
                    Caption = "Read the keyboard directly",
                    HintText = "Skips the console's 125 Hz keyboard polling, so key presses register sooner. Experimental: if the keyboard stops working, unplug it and plug it back in.",
                    Current = config.GetBindable<bool>(Switch2Setting.DirectKeyboard),
                })
                {
                    Keywords = new[] { "polling", "rate", "latency", "hz", "usb" },
                },
                new SettingsItemV2(new FormSliderBar<float>
                {
                    Caption = "USB mouse sensitivity",
                    Current = config.GetBindable<float>(Switch2Setting.MouseSpeed),
                    KeyboardStep = 0.1f,
                    LabelFormat = v => speed(v),
                })
                {
                    Keywords = new[] { "speed", "cursor" },
                },
            };
        }
    }

    private partial class AudioOutputSettings : SettingsSubsection
    {
        protected override LocalisableString Header => "Audio output";

        private readonly Bindable<int> period;
        private readonly Bindable<int> buffers;
        private readonly IBindable<double> queueMs;
        private readonly SettingsItemV2 buffersItem;

        public AudioOutputSettings(Switch2Config config)
        {
            period = config.GetBindable<int>(Switch2Setting.AudioPeriod);
            buffers = config.GetBindable<int>(Switch2Setting.AudioBuffers);
            queueMs = config.AudioQueueMs.GetBoundCopy();

            Children = new Drawable[]
            {
                // Applied when the slider is released: each change closes and reopens the console's audio output.
                new SettingsItemV2(new FormSliderBar<int>
                {
                    Caption = "Buffer size",
                    HintText = "Samples per output buffer. Smaller means less delay between a hit and its sound; raise it if the sound crackles.",
                    Current = period,
                    KeyboardStep = 16,
                    TransferValueOnCommit = true,
                    LabelFormat = v => $"{v} samples",
                })
                {
                    Keywords = new[] { "latency", "delay", "period", "crackle" },
                },
                buffersItem = new SettingsItemV2(new FormSliderBar<int>
                {
                    Caption = "Buffers queued",
                    Current = buffers,
                    KeyboardStep = 1,
                    TransferValueOnCommit = true,
                })
                {
                    Keywords = new[] { "latency", "delay", "crackle" },
                },
            };
        }

        protected override void LoadComplete()
        {
            base.LoadComplete();

            period.BindValueChanged(_ => updateNote());
            buffers.BindValueChanged(_ => updateNote());
            queueMs.BindValueChanged(_ => updateNote(), true);
        }

        private void updateNote()
        {
            // What the output really runs with, when it is open; the arithmetic otherwise (e.g. LX_AUDIO_SDL=1: not used at all).
            double ms = queueMs.Value > 0 ? queueMs.Value : period.Value * buffers.Value * 1000.0 / 48000;
            string text = $"Output delay: about {ms.ToString("0.0", CultureInfo.InvariantCulture)} ms.";
            buffersItem.Note.Value = new SettingsNote.Data(text, SettingsNote.Type.Informational);
        }
    }

    private partial class DiagnosticsSettings : SettingsSubsection
    {
        protected override LocalisableString Header => "Diagnostics";

        public DiagnosticsSettings(Switch2Config config)
        {
            Children = new Drawable[]
            {
                new SettingsItemV2(new FormCheckBox
                {
                    Caption = "Log every garbage collection",
                    HintText = "One lx-gc line per collection in the log.",
                    Current = config.GetBindable<bool>(Switch2Setting.LogGarbageCollections),
                })
                {
                    Keywords = new[] { "gc", "log" },
                },
            };
        }
    }
}
