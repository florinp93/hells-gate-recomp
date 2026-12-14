using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;

namespace DantesInferno
{
    public class GameConfig
    {
        private readonly Dictionary<string, string> _values = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        private readonly string _path;

        public GameConfig(string path)
        {
            _path = path ?? string.Empty;
        }

        public static GameConfig Load(string path)
        {
            var cfg = new GameConfig(path);
            if (File.Exists(path))
            {
                foreach (var line in File.ReadAllLines(path))
                {
                    var trimmed = line.Trim();
                    if (string.IsNullOrEmpty(trimmed) || trimmed.StartsWith("#"))
                        continue;

                    int eq = trimmed.IndexOf('=');
                    if (eq <= 0) continue;

                    string key = trimmed.Substring(0, eq).Trim();
                    string raw = trimmed.Substring(eq + 1).Trim();
                    string value = Unquote(raw);
                    cfg._values[key] = value;
                }
            }
            return cfg;
        }

        public void Save()
        {
            var sb = new StringBuilder();

            var keys = _values.Keys.OrderBy(k => k, StringComparer.OrdinalIgnoreCase).ToList();
            foreach (var key in keys)
            {
                string value = _values[key];
                if (value == null) continue;

                if (IsBool(value))
                    sb.AppendLine($"{key} = {value.ToLowerInvariant()}");
                else if (IsNumber(value))
                    sb.AppendLine($"{key} = {value}");
                else
                    sb.AppendLine($"{key} = \"{Escape(value)}\"");
            }

            try
            {
                Directory.CreateDirectory(Path.GetDirectoryName(_path) ?? ".");
                File.WriteAllText(_path, sb.ToString(), new UTF8Encoding(false));
            }
            catch (UnauthorizedAccessException ex)
            {
                throw new IOException("Cannot save the settings to " + _path + ": the game folder is not writable. " +
                    "Reinstall with the latest installer, or install the game outside Program Files.", ex);
            }
        }

        public string this[string key]
        {
            get { return _values.TryGetValue(key, out var v) ? v : null; }
            set { _values[key] = value ?? string.Empty; }
        }

        public T Get<T>(string key, T defaultValue) where T : IConvertible
        {
            if (!_values.TryGetValue(key, out var raw) || raw == null)
                return defaultValue;
            try
            {
                return (T)Convert.ChangeType(raw, typeof(T), CultureInfo.InvariantCulture);
            }
            catch
            {
                return defaultValue;
            }
        }

        public void Set<T>(string key, T value) where T : IConvertible
        {
            _values[key] = value?.ToString() ?? string.Empty;
        }

        private static string Unquote(string raw)
        {
            if (raw.Length >= 2 && raw.StartsWith("\"") && raw.EndsWith("\""))
            {
                var inner = raw.Substring(1, raw.Length - 2);
                return inner.Replace("\\\"", "\"").Replace("\\\\", "\\");
            }
            return raw;
        }

        private static string Escape(string value)
        {
            return value.Replace("\\", "\\\\").Replace("\"", "\\\"");
        }

        private static bool IsNumber(string value)
        {
            if (string.IsNullOrEmpty(value)) return false;
            return double.TryParse(value, NumberStyles.Any, CultureInfo.InvariantCulture, out _);
        }

        private static bool IsBool(string value)
        {
            return value.Equals("true", StringComparison.OrdinalIgnoreCase) ||
                   value.Equals("false", StringComparison.OrdinalIgnoreCase);
        }

        public string GameDataRoot
        {
            get { return this["game_data_root"]; }
            set { this["game_data_root"] = value; }
        }

        // "WIDTHxHEIGHT"; empty = the display's resolution.
        public string RenderResolution
        {
            get { return this["render_resolution"] ?? ""; }
            set { this["render_resolution"] = value; }
        }

        public string Aspect
        {
            get { return DisplayOptions.NormalizeAspect(this["aspect"]); }
            set { this["aspect"] = DisplayOptions.NormalizeAspect(value); }
        }

        public int FrameRate
        {
            get { return DisplayOptions.NormalizeFrameRate(Get("frame_rate", DisplayOptions.DefaultFrameRate)); }
            set { Set("frame_rate", DisplayOptions.NormalizeFrameRate(value)); }
        }

        public int AnisotropicOverride
        {
            get
            {
                int value = Get("anisotropic_override", -1);
                if (value == 16) return 5;
                if (value == 8) return 4;
                return Math.Max(-1, Math.Min(5, value));
            }
            set { Set("anisotropic_override", Math.Max(-1, Math.Min(5, value))); }
        }

        // Shadow map resolution relative to the frame's: 1, 2 or 4.
        public int ShadowScale
        {
            get { return DisplayOptions.NormalizeShadowScale(Get("shadow_scale", DisplayOptions.DefaultShadowScale)); }
            set { Set("shadow_scale", DisplayOptions.NormalizeShadowScale(value)); }
        }

        public bool Smaa
        {
            get { return Get("smaa", true); }
            set { Set("smaa", value); }
        }

        // 0 off, 1 DLAA, 2 quality, 3 balanced, 4 performance, 5 ultra performance.
        public int Dlss
        {
            get { return Math.Max(0, Math.Min(5, Get("dlss", 0))); }
            set { Set("dlss", Math.Max(0, Math.Min(5, value))); }
        }

        // DLSS 5; needs the user's own nvngx_dlssnr.dll.
        public bool DlssNeural
        {
            get { return Get("dlss_nr", false); }
            set { Set("dlss_nr", value); }
        }

        public bool Hdr
        {
            get { return Get("hdr", false); }
            set { Set("hdr", value); }
        }

        public int HdrPeakNits
        {
            get { return Math.Max(400, Math.Min(4000, Get("hdr_peak_nits", 1000))); }
            set { Set("hdr_peak_nits", value); }
        }

        public int HdrPaperWhiteNits
        {
            get { return Math.Max(80, Math.Min(500, Get("hdr_paper_white_nits", 200))); }
            set { Set("hdr_paper_white_nits", value); }
        }

        public int HdrUiNits
        {
            get { return Math.Max(80, Math.Min(500, Get("hdr_ui_nits", 200))); }
            set { Set("hdr_ui_nits", value); }
        }

        public bool ShowFpsOverlay
        {
            get { return Get("show_fps_overlay", false); }
            set { Set("show_fps_overlay", value); }
        }

        public bool Fullscreen
        {
            get { return Get("fullscreen", true); }
            set { Set("fullscreen", value); }
        }

        public string InputBackend
        {
            get { return this["input_backend"] ?? "sdl"; }
            set { this["input_backend"] = value; }
        }

        public string GlyphFamily
        {
            get { return this["glyph_family"] ?? "auto"; }
            set { this["glyph_family"] = value; }
        }

        // The game always logs at info level; this adds debug detail.
        public bool DetailedLogging
        {
            get { return Get("detailed_logging", false); }
            set { Set("detailed_logging", value); }
        }

        // Hidden troubleshooting fallback: "xenos" runs the SDK's D3D12
        // renderer instead of the native one. Not shown in the launcher.
        public string RendererOverride
        {
            get { return this["renderer_override"] ?? ""; }
            set { this["renderer_override"] = value; }
        }

        public uint UserLanguage
        {
            get { return Get("user_language", 1u); }
            set { Set("user_language", value); }
        }

        public string LauncherLanguage
        {
            get { return this["launcher_language"] ?? LauncherLocalizer.DefaultLanguage; }
            set { this["launcher_language"] = LauncherLocalizer.NormalizeLanguage(value); }
        }

        public string KeybindA { get { return this["keybind_a"] ?? "Space"; } set { this["keybind_a"] = value; } }
        public string KeybindB { get { return this["keybind_b"] ?? "F"; } set { this["keybind_b"] = value; } }
        public string KeybindX { get { return this["keybind_x"] ?? "LMB"; } set { this["keybind_x"] = value; } }
        public string KeybindY { get { return this["keybind_y"] ?? "E"; } set { this["keybind_y"] = value; } }
        public string KeybindLeftShoulder { get { return this["keybind_left_shoulder"] ?? "Q"; } set { this["keybind_left_shoulder"] = value; } }
        public string KeybindRightShoulder { get { return this["keybind_right_shoulder"] ?? "RMB"; } set { this["keybind_right_shoulder"] = value; } }
        public string KeybindLeftTrigger { get { return this["keybind_left_trigger"] ?? "Shift"; } set { this["keybind_left_trigger"] = value; } }
        public string KeybindRightTrigger { get { return this["keybind_right_trigger"] ?? "Ctrl"; } set { this["keybind_right_trigger"] = value; } }
        public string KeybindLStickUp { get { return this["keybind_lstick_up"] ?? "W"; } set { this["keybind_lstick_up"] = value; } }
        public string KeybindLStickDown { get { return this["keybind_lstick_down"] ?? "S"; } set { this["keybind_lstick_down"] = value; } }
        public string KeybindLStickLeft { get { return this["keybind_lstick_left"] ?? "A"; } set { this["keybind_lstick_left"] = value; } }
        public string KeybindLStickRight { get { return this["keybind_lstick_right"] ?? "D"; } set { this["keybind_lstick_right"] = value; } }
        public string KeybindLStickPress { get { return this["keybind_lstick_press"] ?? "X"; } set { this["keybind_lstick_press"] = value; } }
        public string KeybindRStickUp { get { return this["keybind_rstick_up"] ?? "Up"; } set { this["keybind_rstick_up"] = value; } }
        public string KeybindRStickDown { get { return this["keybind_rstick_down"] ?? "Down"; } set { this["keybind_rstick_down"] = value; } }
        public string KeybindRStickLeft { get { return this["keybind_rstick_left"] ?? "Left"; } set { this["keybind_rstick_left"] = value; } }
        public string KeybindRStickRight { get { return this["keybind_rstick_right"] ?? "Right"; } set { this["keybind_rstick_right"] = value; } }
        public string KeybindRStickPress { get { return this["keybind_rstick_press"] ?? "R"; } set { this["keybind_rstick_press"] = value; } }
        public string KeybindDpadUp { get { return this["keybind_dpad_up"] ?? "Shift+Up"; } set { this["keybind_dpad_up"] = value; } }
        public string KeybindDpadDown { get { return this["keybind_dpad_down"] ?? "Shift+Down"; } set { this["keybind_dpad_down"] = value; } }
        public string KeybindDpadLeft { get { return this["keybind_dpad_left"] ?? "Shift+Left"; } set { this["keybind_dpad_left"] = value; } }
        public string KeybindDpadRight { get { return this["keybind_dpad_right"] ?? "Shift+Right"; } set { this["keybind_dpad_right"] = value; } }
        public string KeybindBack { get { return this["keybind_back"] ?? "Tab"; } set { this["keybind_back"] = value; } }
        public string KeybindStart { get { return this["keybind_start"] ?? "Escape"; } set { this["keybind_start"] = value; } }

        public void ResetKeybinds()
        {
            foreach (string key in _values.Keys.Where(k => k.StartsWith("keybind_", StringComparison.OrdinalIgnoreCase)).ToList())
                _values.Remove(key);
        }

        public void ApplyGameSettings(IEnumerable<KeyValuePair<string, string>> settings)
        {
            foreach (var kv in settings)
            {
                if (kv.Value == null)
                    _values.Remove(kv.Key);
                else
                    _values[kv.Key] = kv.Value;
            }
        }

        public bool Remove(string key)
        {
            if (string.IsNullOrEmpty(key))
                return false;
            return _values.Remove(key);
        }

        public bool ContainsKey(string key)
        {
            return !string.IsNullOrEmpty(key) && _values.ContainsKey(key);
        }

        // Settings of the old renderers and display modes, dropped from the config.
        private static readonly string[] LegacyKeys =
        {
            "aspect_ratio", "resolution", "resolution_scale",
            "render_target_path_vulkan", "swap_post_effect",
            "present_effect", "present_dither",
        };

        public bool MigrateLegacySettings()
        {
            bool changed = false;
            foreach (string key in LegacyKeys)
            {
                if (Remove(key))
                    changed = true;
            }
            // The button glyph option was disabled until 0.9 and saved "xbox" or
            // "playstation" without a choice; both now mean automatic.
            string glyphs = this["glyph_family"];
            if (glyphs == "xbox" || glyphs == "playstation")
            {
                Remove("glyph_family");
                changed = true;
            }
            return changed;
        }
    }
}
