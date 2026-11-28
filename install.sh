#!/usr/bin/env bash
# ==============================================================================
# Vortex Memory Profiler - Quick Installer
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/Gabry022003/vortex-mem/main/install.sh | bash
#   or:
#   ./install.sh [--uninstall] [--prefix /path]
# ==============================================================================
set -e

RED='\033[0;31m'
GREEN='\033[0;32m'
CYAN='\033[0;36m'
YELLOW='\033[1;33m'
BOLD='\033[1m'
NC='\033[0m'

BANNER="
${CYAN}${BOLD}
  __   __          _            
  \ \ / /__  _ __ | |_  ___ __  
   \ V / _ \| '__|| __|/ _ \\ \ / 
    | | (_) | |   | |_|  __/>  <  
    |_|\___/|_|    \__|\___/_/\_\ 
${NC}${BOLD}  Memory Profiler & Corruption Detector${NC}
"

echo -e "$BANNER"

# Detect OS
OS="$(uname -s)"
ARCH="$(uname -m)"

if [ "$OS" != "Linux" ]; then
    echo -e "${RED}[ERROR] Vortex currently supports Linux (x86_64 / aarch64) or Windows 10/11 via WSL2.${NC}"
    echo -e "Detected OS: $OS"
    exit 1
fi

# tag cloned by the one-liner (VORTEX_REF=main for the dev branch)
VORTEX_REF="${VORTEX_REF:-v1.3.0}"
VORTEX_REPO="${VORTEX_REPO:-https://github.com/Gabry022003/vortex-mem.git}"

ACTION="install"
PREFIX=""
while [ $# -gt 0 ]; do
    case "$1" in
        --uninstall|uninstall) ACTION="uninstall"; shift ;;
        --prefix)
            [ -n "${2:-}" ] || { echo -e "${RED}[ERROR] --prefix needs a directory${NC}"; exit 1; }
            PREFIX="$2"; shift 2 ;;
        --prefix=*) PREFIX="${1#--prefix=}"; shift ;;
        -h|--help)
            echo "Usage: install.sh [--uninstall] [--prefix DIR]   (env: VORTEX_REF=tag|branch)"
            exit 0 ;;
        *) echo -e "${RED}[ERROR] Unknown option: $1${NC}"; exit 1 ;;
    esac
done

USE_SUDO=""
if [ -z "$PREFIX" ]; then
    PREFIX="/usr/local"
    if [ "$EUID" -ne 0 ]; then
        if command -v sudo >/dev/null 2>&1; then
            USE_SUDO="sudo"
        else
            PREFIX="$HOME/.local"
        fi
    fi
elif [ "$EUID" -ne 0 ] && ! { mkdir -p "$PREFIX" 2>/dev/null && [ -w "$PREFIX" ]; }; then
    command -v sudo >/dev/null 2>&1 && USE_SUDO="sudo"
fi

# Handle uninstall
if [ "$ACTION" = "uninstall" ]; then
    echo -e "${YELLOW}[*] Uninstalling Vortex from $PREFIX...${NC}"
    $USE_SUDO rm -f "$PREFIX/bin/vortex"
    $USE_SUDO rm -f "$PREFIX/bin/vortex_server"
    $USE_SUDO rm -f "$PREFIX/lib/libvortex.so"
    $USE_SUDO rm -f "$PREFIX/include/vortex.h"
    $USE_SUDO rm -rf "$PREFIX/share/vortex"
    echo -e "${GREEN}[✓] Vortex successfully uninstalled.${NC}"
    exit 0
fi

# use the local tree only if it really is Vortex, otherwise clone
TEMP_DIR=""
is_vortex_tree() {
    [ -f "$1/Makefile" ] && [ -f "$1/src/tracker.c" ] && [ -f "$1/src/preload.c" ] && [ -f "$1/include/vortex.h" ] && [ -f "$1/vortex" ]
}
SCRIPT_DIR=""
if [ -n "${BASH_SOURCE[0]:-}" ] && [ -f "${BASH_SOURCE[0]}" ]; then
    SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
fi
if [ -n "$SCRIPT_DIR" ] && is_vortex_tree "$SCRIPT_DIR"; then
    cd "$SCRIPT_DIR"
elif ! is_vortex_tree "."; then
    command -v git >/dev/null 2>&1 || { echo -e "${RED}[ERROR] git is required to download Vortex.${NC}"; exit 1; }
    echo -e "${CYAN}[*] Fetching Vortex ${VORTEX_REF}...${NC}"
    TEMP_DIR=$(mktemp -d)
    trap 'rm -rf "${TEMP_DIR:?}"' EXIT
    git clone --depth 1 --branch "$VORTEX_REF" "$VORTEX_REPO" "$TEMP_DIR"
    cd "$TEMP_DIR"
fi

# Check build prerequisites
echo -e "${CYAN}[*] Checking build dependencies (gcc, g++, make)...${NC}"
MISSING=""
for cmd in gcc g++ make; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        MISSING="$MISSING $cmd"
    fi
done

if [ -n "$MISSING" ]; then
    echo -e "${YELLOW}[!] Missing tools:$MISSING${NC}"
    if command -v apt-get >/dev/null 2>&1; then
        echo -e "${CYAN}[*] Attempting to install build essentials via apt-get...${NC}"
        $USE_SUDO apt-get update && $USE_SUDO apt-get install -y build-essential
    else
        echo -e "${RED}[ERROR] Please install $MISSING using your package manager.${NC}"
        exit 1
    fi
fi

# Compile backend
echo -e "${CYAN}[*] Compiling Vortex engine & tools...${NC}"
make -j"$(nproc 2>/dev/null || echo 2)" all

# Build the web dashboard (optional: without it `vortex run` falls back to headless mode)
if [ ! -f "frontend/dist/index.html" ]; then
    if command -v npm >/dev/null 2>&1; then
        # may run as root: no install hooks
        echo -e "${CYAN}[*] Building the web dashboard (npm)...${NC}"
        if ! (cd frontend && npm ci --ignore-scripts --no-audit --no-fund && npm run build); then
            echo -e "${YELLOW}[!] Dashboard build failed: Vortex will run in headless mode (JSON/SARIF reports only).${NC}"
        fi
    else
        echo -e "${YELLOW}[!] npm not found: the web dashboard is not built. Vortex works in headless mode;${NC}"
        echo -e "${YELLOW}    install Node.js 20+ and re-run this script to get the live dashboard.${NC}"
    fi
fi

# Install
echo -e "${CYAN}[*] Installing binaries, libraries, and web assets to $PREFIX...${NC}"
$USE_SUDO install -d "$PREFIX/bin" "$PREFIX/lib" "$PREFIX/include" "$PREFIX/share/vortex"
$USE_SUDO install -m 755 bin/libvortex.so "$PREFIX/lib/libvortex.so"
$USE_SUDO install -m 755 bin/vortex_server "$PREFIX/bin/vortex_server"
$USE_SUDO install -m 755 vortex "$PREFIX/bin/vortex"
$USE_SUDO install -m 644 include/vortex.h "$PREFIX/include/vortex.h"
if [ -d "frontend/dist" ]; then
    $USE_SUDO rm -rf "$PREFIX/share/vortex/frontend_dist"
    $USE_SUDO cp -r frontend/dist "$PREFIX/share/vortex/frontend_dist"
fi

# Configure ldconfig if system-wide
if [ "$PREFIX" = "/usr/local" ] && command -v ldconfig >/dev/null 2>&1; then
    $USE_SUDO ldconfig 2>/dev/null || true
fi

# Cleanup temp dir if created
if [ -n "$TEMP_DIR" ]; then
    rm -rf "${TEMP_DIR:?}"
fi

echo -e "\n${GREEN}${BOLD}[✓] Vortex Memory Profiler successfully installed!${NC}\n"
echo -e "Quick test:"
echo -e "  ${BOLD}vortex run --ci ./your_program${NC}"
echo -e "Web dashboard:"
echo -e "  ${BOLD}vortex run ./your_program${NC}  (opens http://localhost:8000)"
echo -e "Full detection mode:"
echo -e "  ${BOLD}vortex run --heavy --guard 16 ./your_program${NC}"
echo -e "SARIF report for CI/CD:"
echo -e "  ${BOLD}vortex run --ci --sarif ./your_program${NC}"
echo -e "\nFor full documentation, visit: ${CYAN}https://gabry022003.github.io/vortex-mem/${NC}\n"
