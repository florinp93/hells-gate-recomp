#!/usr/bin/env bash
# Starts the game at a frame rate matched to the display.
#
#   ./scripts/dantes_inferno_exe.sh                                 # detected
#   ./scripts/dantes_inferno_exe.sh --video_mode_refresh_rate=60    # manual
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
export LD_LIBRARY_PATH="$PWD/thirdparty/rexglue-sdk/out/linux-amd64${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

# Refresh rate of the current mode, in Hz (decimals allowed); empty if unknown.
detect_refresh() {
  local hz=""

  # X11 / XWayland: the primary output's current mode (marked with *).
  if command -v xrandr >/dev/null 2>&1 && [[ -n "${DISPLAY:-}" ]]; then
    hz=$(xrandr --current 2>/dev/null | awk '
      / connected/ { primary = ($3 == "primary") }
      /\*/ { for (i = 2; i <= NF; i++) if ($i ~ /\*/) { r = $i; gsub(/[*+]/, "", r)
               if (primary) { print r; exit } if (first == "") first = r } }
      END { if (first != "") print first }' | head -n1)
  fi

  # GNOME (Wayland): Mutter's current modes; the highest one.
  if [[ -z "$hz" ]] && command -v gdbus >/dev/null 2>&1; then
    hz=$(gdbus call --session --dest org.gnome.Mutter.DisplayConfig \
          --object-path /org/gnome/Mutter/DisplayConfig \
          --method org.gnome.Mutter.DisplayConfig.GetCurrentState 2>/dev/null |
        grep -oE "'[0-9]+x[0-9]+@[0-9.]+'[^{]*\{[^}]*'is-current': <true>" |
        grep -oE '@[0-9.]+' | tr -d @ | sort -rn | head -n1 || true)
  fi

  # KDE Plasma (Wayland).
  if [[ -z "$hz" ]] && command -v kscreen-doctor >/dev/null 2>&1; then
    hz=$(kscreen-doctor -o 2>/dev/null | sed 's/\x1b\[[0-9;]*m//g' |
        grep -oE '@[0-9.]+\*' | tr -d '@*' | sort -rn | head -n1 || true)
  fi

  # wlroots compositors (Sway, Hyprland...).
  if [[ -z "$hz" ]] && command -v wlr-randr >/dev/null 2>&1; then
    hz=$(wlr-randr 2>/dev/null | grep -E 'current' | grep -oE '[0-9.]+ Hz' |
        awk '{print $1}' | sort -rn | head -n1 || true)
  fi

  echo "$hz"
}

# The game's UI runs at 60 Hz, so only multiples of 60 work (60-240): round up
# (80 -> 120, 144 -> 180), allowing 2 Hz of slack so 59.94 stays 60.
to_game_rate() {
  awk -v hz="$1" 'BEGIN {
    if (hz == "" || hz + 0 <= 0) { print 60; exit }
    r = int((hz - 2) / 60 + 0.999999) * 60
    if (r < 60) r = 60; if (r > 240) r = 240
    print r }'
}

# A --video_mode_refresh_rate given by hand is used as is.
manual=""
for arg in "$@"; do
  [[ "$arg" == --video_mode_refresh_rate=* ]] && manual="${arg#*=}"
done

args=("$@")
if [[ -n "$manual" ]]; then
  echo "Refresh rate: $manual Hz (--video_mode_refresh_rate)"
else
  detected=$(detect_refresh)
  rate=$(to_game_rate "$detected")
  echo "Refresh rate: display ${detected:-unknown} Hz -> game $rate Hz"
  args=(--video_mode_refresh_rate="$rate" "${args[@]}")
fi

exec ./out/build/linux-release/dantes_inferno "${args[@]}"
