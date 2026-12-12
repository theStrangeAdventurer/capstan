#!/usr/bin/env bash
set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
CYAN='\033[0;36m'
NC='\033[0m'

banner()  { echo -e "\n${CYAN}═══ $* ═══${NC}"; }
ok()      { echo -e "  ${GREEN}✓${NC} $*"; }
warn()    { echo -e "  ${YELLOW}⚠${NC} $*"; }
die()     { echo -e "${RED}✗ $*${NC}" >&2; exit 1; }

OS=$(uname -s)
ARCH=$(uname -m)

case "$OS" in
    Darwin)
        JOBS=$(sysctl -n hw.ncpu)
        OS_NAME="macOS"
        ;;
    Linux)
        JOBS=$(nproc)
        OS_NAME="Linux"
        ;;
    *)
        die "Unsupported OS: $OS"
        ;;
esac

echo -e "${CYAN}╔══════════════════════════════════════════╗"
printf "\033[0;36m║  %-8s %-29s║\n" "build:" "${OS_NAME} ${ARCH}"
printf "║  %-8s %-29s║\n" "jobs:" "${JOBS}"
echo -e "╚══════════════════════════════════════════╝${NC}"

# ── 1. Check system dependencies ────────────────────────────────
banner "[1/5] Checking system dependencies"

# Compiler
CC=$(which gcc 2>/dev/null || which cc 2>/dev/null || echo "")
if [ -z "$CC" ]; then
    case "$OS" in
        Darwin) die "No C compiler found. Install Xcode Command Line Tools:  xcode-select --install" ;;
        Linux)  die "No C compiler found. Install:  sudo apt install build-essential   (or equivalent)" ;;
    esac
fi
ok "Compiler: $($CC --version | head -1)"

# make
if ! command -v make &>/dev/null; then
    die "make not found"
fi
ok "make: $(make --version | head -1)"

# libcurl
check_curl() {
    if ld -lcurl -o /dev/null 2>/dev/null; then
        return 0
    fi
    if [ "$OS" = "Darwin" ]; then
        local sdk
        sdk=$(xcrun --sdk macosx --show-sdk-path 2>/dev/null) || return 1
        [ -f "$sdk/usr/lib/libcurl.tbd" ] && return 0
        [ -f "$sdk/usr/lib/libcurl.4.tbd" ] && return 0
    fi
    return 1
}
if check_curl; then
    ok "libcurl: available"
else
    case "$OS" in
        Darwin) die "libcurl not found. Install:  brew install curl   or   xcode-select --install" ;;
        Linux)  die "libcurl not found. Install:  sudo apt install libcurl4-openssl-dev   (or equivalent)" ;;
    esac
fi

# macOS-specific: SDK check
if [ "$OS" = "Darwin" ]; then
    SDK_PATH=$(xcrun --sdk macosx --show-sdk-path 2>/dev/null) || {
        die "macOS SDK not found. Install:  xcode-select --install"
    }
    ok "macOS SDK: $SDK_PATH"
fi

# ── 2. Build ncurses from source ─────────────────────────────────
banner "[2/5] Building ncurses"

NCURSES_SRC="vendor/ncurses-src"
NCURSES_BUILD="vendor/ncurses-build"
NCURSES_INSTALL="vendor/ncurses-install"
NCURSES_FALLBACKS="xterm-256color,tmux-256color,screen-256color,xterm,screen,ansi,vt100"
NCURSES_TERMINFO_DIRS="/usr/share/terminfo:/usr/share/lib/terminfo:/usr/local/share/terminfo:/opt/homebrew/share/terminfo"
NCURSES_DEFAULT_TERMINFO_DIR="/usr/share/terminfo"
NCURSES_FALLBACK_SRC="capstan-fallback.src"
NCURSES_BUILD_MARKER="$NCURSES_INSTALL/.capstan-build-flags"
NCURSES_EXPECTED_FLAGS="fallbacks=$NCURSES_FALLBACKS terminfo_dirs=$NCURSES_TERMINFO_DIRS default=$NCURSES_DEFAULT_TERMINFO_DIR database=$NCURSES_FALLBACK_SRC disable_db_install=1 single_job=1 out_of_tree=1 raw_mouse_events=1"

if [ -f "$NCURSES_INSTALL/lib/libncursesw.a" ] && \
   [ -f "$NCURSES_INSTALL/lib/libtinfow.a" ] && \
   [ -f "$NCURSES_BUILD_MARKER" ] && \
   [ "$(cat "$NCURSES_BUILD_MARKER")" = "$NCURSES_EXPECTED_FLAGS" ]; then
    ok "ncurses already built, skipping"
else
    if [ ! -d "$NCURSES_SRC" ]; then
        die "ncurses source not found at $NCURSES_SRC"
    fi

    rm -rf "$NCURSES_INSTALL"
    rm -rf "$NCURSES_BUILD"
    mkdir -p "$NCURSES_BUILD"

    echo "  Configuring ncurses for ${OS_NAME} ${ARCH}..."
    (
        cd "$NCURSES_BUILD"

        # Ensure install directory exists so configure can resolve absolute prefix
        NCURSES_PREFIX="$(cd ../.. && pwd)/vendor/ncurses-install"
        mkdir -p "$NCURSES_PREFIX"
        NCURSES_FALLBACK_SRC_ABS="$(pwd)/$NCURSES_FALLBACK_SRC"

        echo "  Generating minimal terminfo fallback source..."
        : > "$NCURSES_FALLBACK_SRC"
        OLD_IFS=$IFS
        IFS=,
        for term in $NCURSES_FALLBACKS; do
            if ! infocmp -x "$term" >> "$NCURSES_FALLBACK_SRC"; then
                die "Cannot read terminfo entry for fallback terminal: $term"
            fi
            printf '\n' >> "$NCURSES_FALLBACK_SRC"
        done
        IFS=$OLD_IFS

        ../ncurses-src/configure \
            --enable-widec \
            --with-termlib \
            --with-fallbacks="$NCURSES_FALLBACKS" \
            --with-database="$NCURSES_FALLBACK_SRC_ABS" \
            --with-terminfo-dirs="$NCURSES_TERMINFO_DIRS" \
            --with-default-terminfo-dir="$NCURSES_DEFAULT_TERMINFO_DIR" \
            --disable-db-install \
            --without-tests \
            --without-shared \
            --without-cxx-binding \
            --prefix="$NCURSES_PREFIX"

        echo "  Preparing ncurses generated sources in build tree..."
        for generated in \
            codes.c comp_captab.c comp_userdefs.c expanded.c init_keytry.h \
            keys.list lib_gen.c lib_keyname.c link_test.c names.c unctrl.c
        do
            cp "../ncurses-src/ncurses/$generated" "ncurses/$generated"
        done
        (
            cd ncurses
            /bin/sh -e ../../ncurses-src/ncurses/tinfo/MKfallback.sh \
                "$NCURSES_DEFAULT_TERMINFO_DIR" \
                "$NCURSES_FALLBACK_SRC_ABS" \
                "/usr/bin/tic" \
                "/usr/bin/infocmp" \
                xterm-256color tmux-256color screen-256color xterm screen ansi vt100 \
                > fallback.c
        )
    )

    echo "  Compiling ncurses (single job; fallback generation is not parallel-safe)..."
    make -C "$NCURSES_BUILD" -j1

    echo "  Installing ncurses to vendor/ncurses-install..."
    make -C "$NCURSES_BUILD" install

    printf '%s' "$NCURSES_EXPECTED_FLAGS" > "$NCURSES_BUILD_MARKER"

    ok "ncurses build complete"
fi

# Verify the right libs exist
for lib in libncursesw.a libtinfow.a; do
    [ -f "$NCURSES_INSTALL/lib/$lib" ] || die "Missing: $NCURSES_INSTALL/lib/$lib"
done
ok "ncurses libraries verified"

# ── 3. Build Lua ─────────────────────────────────────────────────
banner "[3/5] Building Lua"

LUA_DIR="vendor/lua-5.5.0"
if [ ! -d "$LUA_DIR" ]; then
    echo "  Downloading Lua 5.5.0..."
    (
        cd vendor
        curl -L -R -O https://www.lua.org/ftp/lua-5.5.0.tar.gz
        tar zxf lua-5.5.0.tar.gz
    )
fi

echo "  Building Lua (${JOBS} jobs)..."
make -C "$LUA_DIR" clean 2>/dev/null || true
make -C "$LUA_DIR" -j"$JOBS" all CC="$CC"
# test can be racy with -j; run single-threaded after all
make -C "$LUA_DIR" test CC="$CC" 2>/dev/null || true

[ -f "$LUA_DIR/src/liblua.a" ] || die "Lua library not built"
ok "Lua build complete"

# ── 4. Build static OAuth crypto ─────────────────────────────────
banner "[4/5] Preparing OAuth cryptography"
if [ "$OS" = "Darwin" ]; then
    ok "Using system Security.framework and CommonCrypto (no OpenSSL build)"
else
    JOBS="$JOBS" CC="$CC" bash tools/build_crypto.sh
fi

# ── 5. Build capstan ─────────────────────────────────────────────
banner "[5/5] Building capstan"

rm -rf build
make -j"$JOBS"

if [ ! -f "build/capstan" ]; then
    die "Build failed — no binary produced"
fi

# ── Done ─────────────────────────────────────────────────────────
SIZE=$(ls -lh build/capstan | awk '{print $5}')
BIN_ARCH=$(file build/capstan | grep -o 'arm64\|x86_64' || echo "$ARCH")

echo ""
echo -e "${GREEN}╔══════════════════════════════════════════╗"
echo -e "║  Build successful!                      ║"
echo -e "╠══════════════════════════════════════════╣"
printf "\033[0;32m║  %-10s %-28s║\n" "binary:" "build/capstan"
printf "║  %-10s %-28s║\n" "size:" "$SIZE"
printf "║  %-10s %-28s║\n" "arch:" "$BIN_ARCH"
echo -e "╚══════════════════════════════════════════╝${NC}"
echo ""
echo -e "  Run:  ${GREEN}./build/capstan${NC}"
echo ""
