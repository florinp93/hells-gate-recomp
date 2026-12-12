#!/usr/bin/env bash
set -euo pipefail

# Dependencias para hells-gate-recomp + ReXGlue en Fedora/Bazzite.
# Toolchain conocido como funcional para este proyecto: Clang 22 + libstdc++.
#
# Fedora 44+:
#   instala directamente con DNF.
#
# Bazzite (y Fedora < 44):
#   usa un Distrobox Fedora 44 para NO layerizar docenas de paquetes de desarrollo
#   sobre el sistema inmutable. El HOME se comparte con el contenedor.

DISTROBOX_NAME="${DANTES_DISTROBOX_NAME:-dantes-fedora44}"
DISTROBOX_IMAGE="${DANTES_DISTROBOX_IMAGE:-registry.fedoraproject.org/fedora:44}"
PWSH_VERSION="${PWSH_VERSION:-7.6.5}"
PWSH_RPM="https://github.com/PowerShell/PowerShell/releases/download/v${PWSH_VERSION}/powershell-${PWSH_VERSION}-1.rh.x86_64.rpm"

if [[ ! -r /etc/os-release ]]; then
  echo "ERROR: No se pudo leer /etc/os-release."
  exit 1
fi

# shellcheck disable=SC1091
source /etc/os-release

is_bazzite=false
if [[ "${ID:-}" == "bazzite" ]] || [[ "${NAME:-}" == *Bazzite* ]]; then
  is_bazzite=true
fi

fedora_major=0
if [[ "${VERSION_ID:-}" =~ ^[0-9]+ ]]; then
  fedora_major="${BASH_REMATCH[0]}"
fi

install_inside_fedora() {
  local dnf_cmd
  if command -v dnf5 >/dev/null 2>&1; then
    dnf_cmd=dnf5
  elif command -v dnf >/dev/null 2>&1; then
    dnf_cmd=dnf
  else
    echo "ERROR: No se encontró dnf5 ni dnf."
    exit 1
  fi

  echo "==> Instalando herramientas de compilación..."
  sudo "$dnf_cmd" install -y \
    gcc \
    gcc-c++ \
    make \
    cmake \
    ninja-build \
    pkgconf-pkg-config \
    git \
    python3 \
    wget \
    curl \
    ca-certificates

  echo "==> Instalando librerías de desarrollo X11/Wayland, audio, Vulkan y GTK..."
  sudo "$dnf_cmd" install -y \
    gtk3-devel \
    libXScrnSaver-devel \
    libX11-devel \
    libXext-devel \
    libXrandr-devel \
    libXcursor-devel \
    libXi-devel \
    libXinerama-devel \
    libXtst-devel \
    libxcb-devel \
    libxkbcommon-devel \
    libxkbcommon-x11-devel \
    wayland-devel \
    wayland-protocols-devel \
    alsa-lib-devel \
    pulseaudio-libs-devel \
    vulkan-loader \
    vulkan-loader-devel \
    mesa-vulkan-drivers \
    glibc-devel \
    libstdc++-devel \
    fontconfig-devel

  echo "==> Instalando LLVM/Clang y librerías C++..."
  sudo "$dnf_cmd" install -y \
    clang \
    lld \
    libcxx-devel \
    libcxxabi-devel

  # Fedora 44 actualmente proporciona clang-22 y clang++-22 además de los
  # nombres genéricos clang/clang++.
  if ! command -v clang-22 >/dev/null 2>&1 || ! command -v clang++-22 >/dev/null 2>&1; then
    echo
    echo "ERROR: La instalación de Fedora no proporciona clang-22/clang++-22."
    echo "Este proyecto está fijado al toolchain que ya comprobamos: Clang 22."
    echo "En Fedora 44 el paquete 'clang' proporciona esos binarios."
    echo "Si estás en una versión anterior, usa el modo Distrobox Fedora 44."
    exit 1
  fi

  if ! command -v pwsh >/dev/null 2>&1; then
    echo "==> Instalando PowerShell ${PWSH_VERSION} desde el RPM universal de Microsoft..."
    sudo "$dnf_cmd" install -y "$PWSH_RPM"
  else
    echo "==> PowerShell ya está instalado: $(pwsh --version)"
  fi

  # ReXGlue requiere CMake >= 3.25.
  local cmake_version
  cmake_version="$(cmake --version | awk 'NR==1 {print $3}')"
  if ! printf '3.25\n%s\n' "$cmake_version" | sort -V -C; then
    echo "ERROR: CMake ${cmake_version} es menor que 3.25."
    exit 1
  fi

  echo
  echo "===== Toolchain ====="
  clang-22 --version | head -n 1
  clang++-22 --version | head -n 1
  cmake --version | head -n 1
  printf "Ninja: "
  ninja --version
  pwsh --version
  echo
  echo "Dependencias listas."
  echo "Compila con /usr/bin/clang-22 y /usr/bin/clang++-22."
  echo 'Mantén: -stdlib=libstdc++ -I$(pwd)/thirdparty/rexglue-sdk/thirdparty/imgui -mssse3 -mavx2'
}

enter_fedora44_distrobox() {
  if ! command -v distrobox >/dev/null 2>&1; then
    if [[ "$is_bazzite" == true ]]; then
      echo "ERROR: Bazzite debería incluir Distrobox, pero no se encontró el comando 'distrobox'."
      echo "Instálalo desde las herramientas recomendadas de Bazzite y vuelve a ejecutar este script."
      exit 1
    fi

    echo "==> Instalando Podman y Distrobox en Fedora..."
    local host_dnf
    if command -v dnf5 >/dev/null 2>&1; then
      host_dnf=dnf5
    else
      host_dnf=dnf
    fi
    sudo "$host_dnf" install -y podman distrobox
  fi

  echo "==> Preparando Distrobox '${DISTROBOX_NAME}' con Fedora 44..."
  if ! distrobox-list --no-color 2>/dev/null | grep -qE "(^|[[:space:]|])${DISTROBOX_NAME}([[:space:]|]|$)"; then
    distrobox-create --yes --name "$DISTROBOX_NAME" --image "$DISTROBOX_IMAGE"
  else
    echo "==> El Distrobox '${DISTROBOX_NAME}' ya existe."
  fi

  # Copiamos el instalador a HOME porque Distrobox comparte HOME con el host.
  local shared_script="$HOME/.cache/install_dantes_fedora_bazzite.sh"
  mkdir -p "$HOME/.cache"
  cp -f "$(realpath "$0")" "$shared_script"
  chmod +x "$shared_script"

  echo
  echo "==> Instalando dependencias dentro de ${DISTROBOX_NAME}..."
  distrobox-enter "$DISTROBOX_NAME" -- \
    env DANTES_INSIDE_DISTROBOX=1 bash "$shared_script"

  echo
  echo "============================================================"
  echo "Entorno listo. Para compilar Dante's Inferno en Bazzite usa:"
  echo "  distrobox enter ${DISTROBOX_NAME}"
  echo
  echo "Tu carpeta HOME es compartida, así que ~/hells-gate-recomp"
  echo "es la misma carpeta dentro y fuera del contenedor."
  echo "============================================================"
}

if [[ "${DANTES_INSIDE_DISTROBOX:-0}" == "1" ]]; then
  echo "==> Instalación dentro de Fedora 44 Distrobox."
  install_inside_fedora
  exit 0
fi

if [[ "$is_bazzite" == true ]]; then
  echo "==> Detectado Bazzite: ${PRETTY_NAME:-Bazzite}"
  echo "==> Usaremos Distrobox (recomendado para desarrollo) y evitaremos rpm-ostree layering."
  enter_fedora44_distrobox
  exit 0
fi

if [[ "${ID:-}" != "fedora" && " ${ID_LIKE:-} " != *" fedora "* ]]; then
  echo "ERROR: Este instalador está hecho para Fedora/Bazzite."
  echo "Distribución detectada: ${PRETTY_NAME:-desconocida}"
  exit 1
fi

if (( fedora_major > 0 && fedora_major < 44 )); then
  echo "==> Fedora ${fedora_major} detectado. Sus repositorios no traen Clang 22 como toolchain principal."
  echo "==> Usaremos un Distrobox Fedora 44 para mantener exactamente Clang 22."
  enter_fedora44_distrobox
  exit 0
fi

echo "==> Fedora detectado: ${PRETTY_NAME:-Fedora}"
install_inside_fedora
