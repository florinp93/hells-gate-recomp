#!/usr/bin/env bash
# Starts the game with the native renderer, at a frame rate matched to the
# display.
#
#   ./scripts/dantes_inferno_exe.sh                                 # safe: at most the display's rate
#   ./scripts/dantes_inferno_exe.sh --experimental                  # rounds up past the display's rate
#   ./scripts/dantes_inferno_exe.sh --video_mode_refresh_rate=60    # manual
#   ./scripts/dantes_inferno_exe.sh --renderer=xenos                # fallback renderer
#
# On Bazzite the game runs inside the Distrobox 'dantes-fedora44' (or
# $DANTES_DISTROBOX_NAME); DANTES_NO_DISTROBOX=1 runs it on the host.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
export LD_LIBRARY_PATH="$PWD/thirdparty/rexglue-sdk/out/linux-amd64${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

in_container() { [[ -e /run/.containerenv || -e /.dockerenv || -n "${CONTAINER_ID:-}" ]]; }

# Runs a display tool. Inside a Distrobox, where it is often missing, the
# host's copy is used through distrobox-host-exec.
have_tool() {
  command -v "$1" >/dev/null 2>&1 && return
  in_container && command -v distrobox-host-exec >/dev/null 2>&1 &&
    distrobox-host-exec sh -c 'command -v "$1"' sh "$1" >/dev/null 2>&1
}
tool() {
  if command -v "$1" >/dev/null 2>&1; then "$@"; else distrobox-host-exec "$@"; fi
}

# Refresh rate of the current mode, in Hz (decimals allowed); empty if unknown.
detect_refresh() {
  local hz=""

  # X11 / XWayland: the primary output's current mode (marked with *).
  if have_tool xrandr && [[ -n "${DISPLAY:-}" ]]; then
    hz=$(tool xrandr --current 2>/dev/null | awk '
      / connected/ { primary = ($3 == "primary") }
      /\*/ { for (i = 2; i <= NF; i++) if ($i ~ /\*/) { r = $i; gsub(/[*+]/, "", r)
               if (primary) { print r; exit } if (first == "") first = r } }
      END { if (first != "") print first }' | head -n1)
  fi

  # GNOME (Wayland): Mutter's current modes; the highest one.
  if [[ -z "$hz" ]] && have_tool gdbus; then
    hz=$(tool gdbus call --session --dest org.gnome.Mutter.DisplayConfig \
          --object-path /org/gnome/Mutter/DisplayConfig \
          --method org.gnome.Mutter.DisplayConfig.GetCurrentState 2>/dev/null |
        grep -oE "'[0-9]+x[0-9]+@[0-9.]+'[^{]*\{[^}]*'is-current': <true>" |
        grep -oE '@[0-9.]+' | tr -d @ | sort -rn | head -n1 || true)
  fi

  # KDE Plasma (Wayland).
  if [[ -z "$hz" ]] && have_tool kscreen-doctor; then
    hz=$(tool kscreen-doctor -o 2>/dev/null | sed 's/\x1b\[[0-9;]*m//g' |
        grep -oE '@[0-9.]+\*' | tr -d '@*' | sort -rn | head -n1 || true)
  fi

  # wlroots compositors (Sway, Hyprland...).
  if [[ -z "$hz" ]] && have_tool wlr-randr; then
    hz=$(tool wlr-randr 2>/dev/null | grep -E 'current' | grep -oE '[0-9.]+ Hz' |
        awk '{print $1}' | sort -rn | head -n1 || true)
  fi

  echo "$hz"
}

# to_game_rate HZ MODE: the game's UI runs at 60 Hz, so only multiples of 60
# work (60-240).
#   safe:          round down (80 -> 60, 144 -> 120). Above the display's rate
#                  the driver can hold presents and slow the game down.
#   experimental:  round up (80 -> 120, 144 -> 180).
# Displays report e.g. 59.94 for 60, so both allow a little slack.
to_game_rate() {
  awk -v hz="$1" -v mode="$2" 'BEGIN {
    if (hz == "" || hz + 0 <= 0) { print 60; exit }
    if (mode == "experimental") r = int((hz - 2) / 60 + 0.999999) * 60
    else r = int((hz + 1) / 60) * 60
    if (r < 60) r = 60; if (r > 240) r = 240
    print r }'
}

# --experimental is for this script only, so it is not passed to the game. A
# --video_mode_refresh_rate given by hand is used as is, in either mode.
mode=safe
manual=""
renderer=""
args=()
for arg in "$@"; do
  case "$arg" in
    --experimental) mode=experimental; continue ;;
    --video_mode_refresh_rate=*) manual="${arg#*=}" ;;
    --renderer=*) renderer="${arg#*=}" ;;
  esac
  args+=("$arg")
done

if [[ -n "$manual" ]]; then
  echo "Refresh rate: $manual Hz (--video_mode_refresh_rate)"
else
  detected=$(detect_refresh)
  rate=$(to_game_rate "$detected" "$mode")
  echo "Refresh rate: display ${detected:-unknown} Hz -> game $rate Hz ($mode)"
  args=(--video_mode_refresh_rate="$rate" "${args[@]}")
fi

# Passed only if not given by hand: the game takes each option once.
add_default() {
  local arg
  for arg in "${args[@]}"; do
    [[ "$arg" == "${1%%=*}="* ]] && return
  done
  args+=("$1")
}

# dante, unless the game was built without it.
if [[ -z "$renderer" ]]; then
  renderer=dante
  if grep -qs '^DANTESINFERNO_NATIVE_RENDERER:BOOL=OFF' out/build/linux-release/CMakeCache.txt; then
    renderer=xenos
  fi
  args+=("--renderer=$renderer")
fi
if [[ "$renderer" == xenos ]]; then
  # dante turns these off, and the game may save that to dantes_inferno.toml;
  # without them xenos draws nothing.
  add_default --gpu_host_rendering=true
  add_default --occlusion_query_enable=true
  add_default --store_shaders=true
fi
echo "Renderer: $renderer"

game=./out/build/linux-release/dantes_inferno

# Bazzite: the game is built in a Fedora Distrobox (see
# install_dantes_fedora_bazzite.sh), so it runs there too. The refresh rate is
# detected above, on the host, where the display tools are. Set
# DANTES_NO_DISTROBOX=1 to run on the host anyway.
is_bazzite() { grep -qsi '^\(ID\|NAME\|VARIANT_ID\)=.*bazzite' /etc/os-release; }

if is_bazzite && ! in_container && [[ "${DANTES_NO_DISTROBOX:-0}" != 1 ]]; then
  box="${DANTES_DISTROBOX_NAME:-dantes-fedora44}"
  if ! command -v distrobox >/dev/null 2>&1; then
    echo "ERROR: Bazzite detected but 'distrobox' was not found." >&2
    exit 1
  fi
  echo "Bazzite: running inside Distrobox '$box'"
  exec distrobox enter "$box" -- bash -c 'cd "$1" && shift && exec "$@"' \
    bash "$PWD" env LD_LIBRARY_PATH="$LD_LIBRARY_PATH" "$game" "${args[@]}"
fi

exec "$game" "${args[@]}"
