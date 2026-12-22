#!/bin/bash
# Build script for V1Simple
# Builds the embedded web interface, stages audio, builds firmware, and optionally uploads

set -euo pipefail

# Colors for output
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m' # No Color

# Script directory
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

RESET_SKIP_REASON=""

reset_device_via_rts() {
    local port="$1"

    if [ -z "$port" ]; then
        RESET_SKIP_REASON="upload target was auto-detected; skipping post-upload reset"
        return 1
    fi
    case "$port" in
        *'*'*|*'?'*|*'['*)
            RESET_SKIP_REASON="upload target is a pattern; skipping post-upload reset"
            return 1
            ;;
    esac

    if ! command -v python3 >/dev/null 2>&1; then
        RESET_SKIP_REASON="python3 not found; skipping post-upload reset"
        return 1
    fi

    if ! python3 - <<'PY' >/dev/null 2>&1
import importlib.util
import sys

raise SystemExit(0 if importlib.util.find_spec("serial") else 1)
PY
    then
        RESET_SKIP_REASON="pyserial not installed for python3; skipping post-upload reset"
        return 1
    fi

    if ! python3 - "$port" <<'PY' >/dev/null 2>&1
import serial
import sys

port = sys.argv[1]
ser = serial.Serial(port, 115200)
ser.setRTS(True)
ser.setRTS(False)
ser.close()
PY
    then
        RESET_SKIP_REASON="failed to toggle RTS on $port"
        return 1
    fi

    RESET_SKIP_REASON=""
    return 0
}

DEFAULT_ENV="waveshare-349"

# Parse arguments
CLEAN=false
FACTORY_RESET=false
UPLOAD_FS=false
UPLOAD_FW=false
MONITOR=false
SKIP_WEB=false
PIO_ENV="$DEFAULT_ENV"
UPLOAD_PORT=""
PIO_JOBS=""

while [[ $# -gt 0 ]]; do
    case $1 in
        --clean|-c)
            CLEAN=true
            shift
            ;;
        --reset)
            FACTORY_RESET=true
            CLEAN=true
            UPLOAD_FS=true
            UPLOAD_FW=true
            MONITOR=true
            shift
            ;;
        --upload-fs|-f)
            UPLOAD_FS=true
            shift
            ;;
        --upload|-u)
            UPLOAD_FW=true
            shift
            ;;
        --monitor|-m)
            MONITOR=true
            shift
            ;;
        --all|-a)
            UPLOAD_FS=true
            UPLOAD_FW=true
            MONITOR=true
            shift
            ;;
        --skip-web|-s)
            SKIP_WEB=true
            shift
            ;;
        --env|-e)
            if [[ $# -lt 2 ]]; then
                echo "Missing value for --env" >&2
                exit 1
            fi
            PIO_ENV="$2"
            shift 2
            ;;
        --car)
            PIO_ENV="esp32-s3-car-install"
            shift
            ;;
        --upload-port)
            if [[ $# -lt 2 ]]; then
                echo "Missing value for --upload-port" >&2
                exit 1
            fi
            UPLOAD_PORT="$2"
            shift 2
            ;;
        --jobs|-j)
            if [[ $# -lt 2 ]]; then
                echo "Missing value for --jobs" >&2
                exit 1
            fi
            PIO_JOBS="$2"
            if ! [[ "$PIO_JOBS" =~ ^[1-9][0-9]*$ ]]; then
                echo -e "${RED}Invalid --jobs value: $PIO_JOBS${NC}"
                echo "   Expected a positive integer."
                exit 1
            fi
            shift 2
            ;;
        --help|-h)
            echo "Usage: $0 [OPTIONS]"
            echo ""
            echo "Options:"
            echo "  -c, --clean        Remove .pio/build, interface/build and interface/.svelte-kit"
            echo "  --reset            Clean, erase onboard flash, upload everything and monitor"
            echo "  -f, --upload-fs    Stage audio and overwrite LittleFS"
            echo "  -u, --upload       Upload firmware and embedded web UI, preserving stored data"
            echo "  -m, --monitor      Open serial monitor after upload"
            echo "  -a, --all          Overwrite LittleFS, upload firmware and monitor"
            echo "  -s, --skip-web     Reuse a verified web build. Incompatible with --clean or --reset"
            echo "  -e, --env ENV      PlatformIO environment (default: waveshare-349)"
            echo "  --car              Build for car-install (CAR_MODE_PWR_SHORT, env: esp32-s3-car-install)"
            echo "  -j, --jobs N       PlatformIO job count override (default: PlatformIO default)"
            echo "  --upload-port PORT COM port for upload (e.g., COM6)"
            echo "  -h, --help         Show this help"
            echo ""
            echo "Examples:"
            echo "  $0                 # Build web interface and firmware (no upload)"
            echo "  $0 --reset         # With SD removed: erase, rebuild, upload everything, and monitor"
            echo "  $0 --clean --all   # Clean build and upload everything"
            echo "  $0 --clean --all --jobs 1  # Force single-threaded PlatformIO run"
            echo "  $0 -u -m           # Build firmware, upload, and monitor"
            echo "  $0 -f              # Build, then upload filesystem"
            echo "  $0 -s -u           # Skip web build, just build and upload firmware"
            echo "  $0 --all --env waveshare-349    # Explicit env
  $0 --car --clean --all         # Car-install build + upload"
            exit 0
            ;;
        *)
            echo -e "${RED}Unknown option: $1${NC}"
            echo "Use --help for usage information"
            exit 1
            ;;
    esac
done

# Detect Windows and set PIO command accordingly. PIO_CMD may be set by callers
# that need a specific PlatformIO executable, for example /opt/homebrew/bin/pio.
if [[ -n "${PIO_CMD:-}" ]]; then
    :
elif [[ "${OSTYPE:-}" == "msys" || "${OSTYPE:-}" == "cygwin" || "${OSTYPE:-}" == "win32" ]] || \
   [[ -n "${WINDIR:-}" ]] || [[ "${OS:-}" == "Windows_NT" ]] || [[ -d "/c/Windows" ]]; then
    # Check if pio is in PATH first (e.g., pip install), then fall back to .platformio path
    if command -v pio &> /dev/null; then
        PIO_CMD="pio"
    elif [[ -f "$HOME/.platformio/penv/Scripts/pio.exe" ]]; then
        PIO_CMD="$HOME/.platformio/penv/Scripts/pio.exe"
    else
        echo -e "${RED}PlatformIO not found. Install it first.${NC}"
        echo '   Run: python3 -m pip install "$(python3 scripts/host_tools.py get pioarduino_requirement)"'
        exit 1
    fi
    echo -e "${BLUE}Detected Windows${NC}"
else
    if command -v pio &> /dev/null; then
        PIO_CMD="pio"
    else
        echo -e "${RED}PlatformIO not found in PATH.${NC}"
        echo "   Install PlatformIO CLI or use VS Code PlatformIO extension terminal."
        exit 1
    fi
fi

# Give PlatformIO/requests an explicit CA bundle before package downloads.
# This avoids macOS Python installs that fail TLS verification without certifi.
source "$SCRIPT_DIR/scripts/platformio_ca_bundle.sh"
export PIO_CMD PIO_ENV SSL_CERT_FILE REQUESTS_CA_BUNDLE

if [ "$FACTORY_RESET" = true ]; then
    echo -e "${RED}Factory reset erases all onboard settings, BLE bonds, LittleFS data, and firmware.${NC}"
    echo -e "${YELLOW}Remove the SD card first so its backup cannot restore the settings being erased.${NC}"
    if [ -n "$UPLOAD_PORT" ]; then
        echo -e "${YELLOW}Target port: ${UPLOAD_PORT}${NC}"
    else
        echo -e "${YELLOW}Target port: PlatformIO auto-detect${NC}"
    fi
    printf "Confirm the SD card is removed and erase onboard flash? [y/N] "
    if ! read -r RESET_CONFIRMATION; then
        RESET_CONFIRMATION=""
    fi
    case "$RESET_CONFIRMATION" in
        y|Y|yes|YES)
            ;;
        *)
            echo -e "${YELLOW}Factory reset cancelled; nothing was erased.${NC}"
            exit 1
            ;;
    esac
    echo ""
fi

python3 "$SCRIPT_DIR/scripts/check_platformio_core_version.py" --pio "$PIO_CMD"

# Pin one version across the build and all PlatformIO upload invocations.
# An explicit release build may still provide its own selected version.
if [[ -z "${V1_RELEASE_VERSION:-}" ]]; then
    V1_RELEASE_VERSION="$(python3 "$SCRIPT_DIR/scripts/prepare_release.py" --local-version)"
fi
export V1_RELEASE_VERSION
echo "Firmware version: $V1_RELEASE_VERSION (local build)"

# Build PIO arguments
PIO_ARGS=(-e "$PIO_ENV")
if [ -n "$UPLOAD_PORT" ]; then
    PIO_ARGS+=(--upload-port "$UPLOAD_PORT")
fi
PIO_RUN_ARGS=("${PIO_ARGS[@]}")
if [ -n "$PIO_JOBS" ]; then
    PIO_RUN_ARGS+=(-j "$PIO_JOBS")
fi

echo -e "${BLUE}== V1Simple build ==${NC}"
echo ""

# Clean build artifacts if requested
if [ "$CLEAN" = true ]; then
    echo -e "${YELLOW}Cleaning build artifacts...${NC}"
    rm -rf .pio/build interface/build interface/.svelte-kit
    echo -e "${GREEN}Clean complete${NC}"
    echo ""
fi

# Web interface
if [ "$SKIP_WEB" = false ]; then
    if [ "$UPLOAD_FS" = true ]; then
        echo -e "${YELLOW}Preparing filesystem deployment dependencies...${NC}"
        python3 "$SCRIPT_DIR/scripts/prepare_web_build.py" --pio "$PIO_CMD" --env "$PIO_ENV"
    fi
    echo -e "${YELLOW}Building web interface...${NC}"

    # Check if node_modules exists
    if [ ! -d "interface/node_modules" ]; then
        echo -e "${YELLOW}Installing npm dependencies (first time)...${NC}"
        cd interface
        npm install
        cd ..
    fi

    cd interface
    npm run build
    echo -e "${GREEN}Web interface built${NC}"

    # Application-only builds embed the web UI without changing audio staging.
    if [ "$UPLOAD_FS" = true ]; then
        echo -e "${YELLOW}Staging filesystem assets...${NC}"
        npm run deploy:built
        echo -e "${GREEN}Audio assets staged in data/${NC}"
    fi
    cd ..

    echo ""
else
    echo -e "${YELLOW}Skipping web interface build${NC}"
    if [ "$UPLOAD_FS" = true ]; then
        if [ ! -d "data/audio" ] || ! python3 "$SCRIPT_DIR/scripts/check_audio_asset_manifest.py"; then
            echo -e "${RED}Cannot reuse filesystem data: data/audio is missing or does not match the audio manifest.${NC}" >&2
            echo "   Run without --skip-web to rebuild and stage filesystem assets." >&2
            exit 1
        fi
    fi
    echo ""
fi

# Firmware
echo -e "${YELLOW}Building firmware (env: $PIO_ENV)...${NC}"
"$PIO_CMD" run "${PIO_RUN_ARGS[@]}"
echo -e "${GREEN}Firmware built successfully${NC}"

# Build first so a compile failure cannot leave the device blank. Only erase
# after every requested local build/test step has succeeded.
if [ "$FACTORY_RESET" = true ]; then
    echo -e "${YELLOW}Building LittleFS image before erase...${NC}"
    "$PIO_CMD" run "${PIO_RUN_ARGS[@]}" -t buildfs
    echo -e "${GREEN}LittleFS image built successfully${NC}"
    echo ""

    echo -e "${YELLOW}Erasing onboard flash (including NVS)...${NC}"
    "$PIO_CMD" run "${PIO_ARGS[@]}" -t erase
    echo -e "${GREEN}Onboard flash erased${NC}"
    echo ""
    sleep 1

    # Restore the bootloader, partition table, and application before writing
    # LittleFS. This keeps the device bootable if the filesystem upload fails.
    echo -e "${YELLOW}Uploading firmware...${NC}"
    "$PIO_CMD" run "${PIO_RUN_ARGS[@]}" -t upload
    echo -e "${GREEN}Firmware uploaded${NC}"
    echo ""

    echo -e "${YELLOW}Uploading filesystem (LittleFS)...${NC}"
    "$PIO_CMD" run "${PIO_RUN_ARGS[@]}" -t uploadfs
    echo -e "${GREEN}Filesystem uploaded${NC}"
    echo ""
fi

# Upload filesystem
if [ "$UPLOAD_FS" = true ] && [ "$FACTORY_RESET" = false ]; then
    echo -e "${YELLOW}Warning: uploadfs overwrites internal LittleFS data.${NC}"
    echo -e "${YELLOW}   If profile storage ever fell back to LittleFS, those profiles will be erased.${NC}"
    echo -e "${YELLOW}   Confirm SD is mounted in boot logs before relying on profile persistence.${NC}"
    echo -e "${YELLOW}Uploading filesystem (LittleFS)...${NC}"
    "$PIO_CMD" run "${PIO_RUN_ARGS[@]}" -t uploadfs
    echo -e "${GREEN}Filesystem uploaded${NC}"
    echo ""
fi

# Upload firmware
if [ "$UPLOAD_FW" = true ] && [ "$FACTORY_RESET" = false ]; then
    echo -e "${YELLOW}Uploading firmware...${NC}"
    "$PIO_CMD" run "${PIO_RUN_ARGS[@]}" -t upload
    echo -e "${GREEN}Firmware uploaded${NC}"

    # Reuse only a concrete upload target; the uploader owns auto-detection
    # and pattern resolution, and already performs its own reset.
    echo -e "${YELLOW}Resetting device for clean start...${NC}"
    sleep 1
    RESET_PORT="${UPLOAD_PORT:-${PLATFORMIO_UPLOAD_PORT:-}}"
    if [[ -n "${V1SIMPLE_BENCH_USB_SERIAL:-}" ]]; then
        echo -e "${YELLOW}Managed bench will verify USB identity before resetting${NC}"
    elif reset_device_via_rts "$RESET_PORT"; then
        echo -e "${GREEN}Device reset${NC}"
    else
        echo -e "${YELLOW}${RESET_SKIP_REASON}${NC}"
    fi
    echo ""
fi

if [ "$FACTORY_RESET" = true ]; then
    echo -e "${GREEN}Factory image installed.${NC}"
    echo -e "${YELLOW}Keep the SD card out until V1-Simple accepts the default password in maintenance mode.${NC}"
    echo ""
fi

# Serial monitor
if [ "$MONITOR" = true ]; then
    echo -e "${GREEN}Opening serial monitor...${NC}"
    echo -e "${BLUE}(Press Ctrl+C to exit)${NC}"
    echo ""
    sleep 1
    MONITOR_ARGS=(-e "$PIO_ENV")
    if [ -n "$UPLOAD_PORT" ]; then
        MONITOR_ARGS+=(--port "$UPLOAD_PORT")
    fi
    "$PIO_CMD" device monitor "${MONITOR_ARGS[@]}"
fi

echo ""
echo -e "${GREEN}== Build complete ==${NC}"
echo ""

if [ "$UPLOAD_FW" = false ] && [ "$UPLOAD_FS" = false ]; then
    echo -e "${YELLOW}Tip: use --upload to update firmware and web interface while preserving saved data${NC}"
    echo -e "${YELLOW}   Example: ./build.sh --upload${NC}"
fi
