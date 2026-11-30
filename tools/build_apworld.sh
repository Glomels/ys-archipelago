#!/bin/bash
# Build script for Ys Chronicles AP mod
#
# Usage: tools/build_apworld.sh [--game-dir <path>]
#   --game-dir, -g   also install into this folder (the one with ys1plus.exe):
#                    copies aphook.dll, and installs the steam_api.dll proxy
#                    (backing up Steam's original as steam_api_orig.dll first)

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

GAME_DIR=""
while [ $# -gt 0 ]; do
    case "$1" in
        -g|--game-dir)
            GAME_DIR="$2"
            shift 2
            ;;
        *)
            echo "Unknown argument: $1"
            echo "Usage: $0 [--game-dir <path>]"
            exit 1
            ;;
    esac
done

if [ -n "$GAME_DIR" ] && [ ! -f "$GAME_DIR/ys1plus.exe" ]; then
    echo "ERROR: ys1plus.exe not found in: $GAME_DIR"
    exit 1
fi
[ -n "$GAME_DIR" ] && GAME_DIR="$(cd "$GAME_DIR" && pwd)"   # absolute, survives later cd

# Close the game first: Windows locks loaded DLLs, so copies would fail
if [ -n "$GAME_DIR" ] && tasklist.exe /FI "IMAGENAME eq ys1plus.exe" 2>/dev/null | grep -qi ys1plus; then
    GAME_WAS_RUNNING=1
    echo "Closing ys1plus.exe..."
    taskkill.exe /IM ys1plus.exe /F >/dev/null 2>&1
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        tasklist.exe /FI "IMAGENAME eq ys1plus.exe" 2>/dev/null | grep -qi ys1plus || break
        sleep 0.5
    done
fi

cd "$ROOT_DIR"

CC=i686-w64-mingw32-gcc

# Cross-compile DLLs (requires mingw-w64)
echo "Building aphook.dll..."
$CC -shared -O2 -static-libgcc -Isrc/tinf -Isrc/cjson -o player/aphook.dll src/aphook.c src/tinf/tinflate.c src/cjson/cJSON.c src/tls.c -lws2_32 -lsecur32 -lkernel32
if [ $? -eq 0 ]; then
    echo "  Built: player/aphook.dll"
    if [ -n "$GAME_DIR" ]; then
        if cp player/aphook.dll "$GAME_DIR/aphook.dll"; then
            echo "  Copied to: $GAME_DIR/aphook.dll"
        else
            echo "  WARNING: copy failed (is the game still running?)"
        fi
    fi
else
    echo "  WARNING: aphook.dll build failed (need: brew install mingw-w64)"
fi

echo "Building steam_api.dll (proxy)..."
$CC -shared -O2 -static-libgcc -o player/steam_api.dll src/steam_api_proxy.c src/steam_api_proxy.def -lkernel32
if [ $? -eq 0 ]; then
    echo "  Built: player/steam_api.dll"
    if [ -n "$GAME_DIR" ]; then
        # Keep Steam's original before replacing it — the proxy forwards to it
        if [ ! -f "$GAME_DIR/steam_api_orig.dll" ]; then
            if cp "$GAME_DIR/steam_api.dll" "$GAME_DIR/steam_api_orig.dll"; then
                echo "  Backed up original: $GAME_DIR/steam_api_orig.dll"
            else
                echo "  WARNING: could not back up steam_api.dll, proxy not installed"
            fi
        fi
        if [ -f "$GAME_DIR/steam_api_orig.dll" ]; then
            if cmp -s player/steam_api.dll "$GAME_DIR/steam_api.dll"; then
                echo "  Proxy already installed"
            elif cp player/steam_api.dll "$GAME_DIR/steam_api.dll"; then
                echo "  Copied to: $GAME_DIR/steam_api.dll"
            else
                echo "  WARNING: proxy copy failed (is the game still running?)"
            fi
        fi
    fi
else
    echo "  WARNING: steam_api.dll build failed"
fi

# Remove old apworld
rm -f player/ys_chronicles.apworld

# Package world files from root into ys_chronicles/ inside the zip
mkdir -p /tmp/ys_apworld/ys_chronicles
cp "$ROOT_DIR"/__init__.py "$ROOT_DIR"/items.py "$ROOT_DIR"/locations.py \
   "$ROOT_DIR"/regions.py "$ROOT_DIR"/options.py "$ROOT_DIR"/client.py \
   "$ROOT_DIR"/archipelago.json \
   "$ROOT_DIR/en_Ys I Chronicles.md" \
   "$ROOT_DIR/en_setup_Ys I Chronicles.md" \
   /tmp/ys_apworld/ys_chronicles/

cd /tmp/ys_apworld
zip -r "$ROOT_DIR/player/ys_chronicles.apworld" ys_chronicles -x "*.pyc" -x "*/__pycache__/*" -x "*.DS_Store"
rm -rf /tmp/ys_apworld

echo ""
echo "Built: player/ys_chronicles.apworld"
echo ""
echo "To install, copy to:"
echo "  ~/Library/Application Support/Archipelago/worlds/"

# Reopen the game if we closed it above
if [ -n "$GAME_WAS_RUNNING" ]; then
    echo ""
    echo "Reopening ys1plus.exe..."
    (cd "$GAME_DIR" && setsid ./ys1plus.exe >/dev/null 2>&1 &)
fi
