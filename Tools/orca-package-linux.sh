#!/bin/bash
# Builds YG Dolphin (YG Baiji in 0.3.40 and 0.3.41, Orca before) for Linux (x86-64) and zips it
# the way the YouGame app's linux-x64 build unpacks it:
#   yg-dolphin/yg-dolphin  the NoGUI program ("yg-baiji/yg-baiji" in 0.3.40 and 0.3.41;
#                         "Orca/orca" before)
#   yg-dolphin/Sys/      Dolphin's and Orca's data, read from beside the program (Sys/Orca/ keeps its
#                      name: installed apps check Sys/Orca/<profile>.ini)
#   yg-dolphin/COPYING, LICENSES/, THIRD_PARTY/, SOURCE.txt, VERSION.txt
#
#   Tools/orca-package-linux.sh [build-dir] [out-dir]
#     build-dir  default <repo>/build-orca-linux (configured for a release on every run)
#     out-dir    default <build-dir>/package
#
# Linux has no code signing the app checks: it trusts the zip by the manifest's SHA-256 and every
# file by the hashes it records when it unpacks it (desktop/src/orca-policy.ts treeProblem).
#
# A release sets ORCA_VERSION (X.Y.Z) and ORCA_SOURCE_URL (the public repository's URL, which
# players fetch the source from: GPL) and builds the private repository at the release commit, like
# the Windows build: that commit is in the compatibility key (scmrev.h), so a build of the public
# snapshot would never meet a Mac or a PC. The tree must be clean before and after the build.
# VERSION.txt and SOURCE.txt link <ORCA_SOURCE_URL>/tree/<tag>, the tag being yg-dolphin-<version>
# from 0.3.42, yg-baiji-<version> in 0.3.40 and 0.3.41, and orca-<version> before. The script
# warns while that tag is not public yet. Without ORCA_VERSION the zip is a *-dev.zip.
#
# Build it on the oldest distribution it must run on (ORCA_GLIBC_MAX, default 2.35: Ubuntu 22.04,
# Debian 12, SteamOS 3 and everything since): glibc is the one library it cannot carry. Needs git,
# cmake, ninja, pkg-config, zip, binutils, GCC 12 or newer (Orca's CMakeLists refuses 11; on Ubuntu
# 22.04 install gcc-12 g++-12 and run with CC=gcc-12 CXX=g++-12), and the headers of X11, Xi, Xext,
# Xrandr, EGL/OpenGL and the sound servers Cubeb opens at run time (Debian/Ubuntu: libx11-dev
# libxi-dev libxext-dev libxrandr-dev libegl-dev libgl-dev libpulse-dev libasound2-dev). Without the
# PulseAudio headers Cubeb has no Linux backend and Orca would play silent, so the build is refused.
#
# ORCA_BO_HERS_FULL_LIVE=1 builds Brawl Online mode for a hand test of hers-full on the live
# servers (omc-linux-build's bo_hers_full_live): -DORCA_BRAWL_ONLINE=ON
# -DORCA_BO_SERVERS=hers-full -DORCA_BO_LIVE=ON, BrawlOnline/Resources beside the program. Only with
# ORCA_STAGING_BUILD=1, YOUGAME_STAGING=ON in the cache and the STAGING key pinned; never a release
# (ORCA_VERSION). Its zip is named bo-hersfull-*. The program never goes to brawlonline.net on an
# agent or test seat (Core/Orca/BrawlOnline/BoMode.cpp).
# Without ORCA_STAGING_BUILD, ORCA_BO_HERS_FULL_LIVE=1 is the public direct build: the
# PRODUCTION key pinned, YOUGAME_STAGING off, a release (ORCA_VERSION, ORCA_SOURCE_URL) or not.
# ORCA_BO_OWN_ENGINE=1 builds that mode as an engine of its own, as orca-package-macos.sh: with
# ORCA_BO_HERS_FULL_LIVE=1 under the same rules; alone it is the stand-in-only twin
# (ORCA_BO_LIVE=OFF), staging only, which cannot reach brawlonline.net.
set -euo pipefail
# readelf and objdump print what is parsed below in the C locale only.
export LC_ALL=C

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${1:-$ROOT/build-orca-linux}"
OUT_DIR="${2:-$BUILD_DIR/package}"
GLIBC_MAX="${ORCA_GLIBC_MAX:-2.35}"

fail() {
  echo "orca-package: $*" >&2
  exit 1
}

[ "$(uname -s)" = Linux ] || fail "Linux only"
[ "$(uname -m)" = x86_64 ] || fail "x86-64 only (the app's linux-x64 build)"
for tool in git cmake ninja pkg-config zip readelf objdump objcopy strip strings; do
  command -v "$tool" >/dev/null || fail "needs $tool"
done
mkdir -p "$OUT_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"

HEAD_COMMIT="$(git -C "$ROOT" rev-parse HEAD)"
# A build of the public snapshot (the public repo's manual workflow) names the private release commit:
# ORCA_SOURCE_COMMIT (40 hex) goes into scmrev.h and so into the compatibility key (CMake/ScmRevGen.cmake).
COMMIT="${ORCA_SOURCE_COMMIT:-$HEAD_COMMIT}"
[[ "$COMMIT" =~ ^[0-9a-f]{40}$ ]] || fail "ORCA_SOURCE_COMMIT must be a full 40-hex commit"
# Changed or untracked paths. A git status that fails (a broken submodule link, say) counts as
# dirty, never as clean.
tree_state() {
  local out
  out="$(git -C "$ROOT" status --porcelain --untracked-files=normal)" ||
    { echo "git status failed"; return 0; }
  printf '%s' "$out"
}
STATE="$(tree_state)"
DIRTY=""
if [ "$STATE" = "git status failed" ]; then
  DIRTY=" (tree state unknown: git status failed)"
elif [ -n "$STATE" ]; then
  DIRTY=" (with local changes)"
fi

# Flat bundles (ORCA.md "Flat bundles"), as in orca-package-macos.sh: ORCA_BUNDLE_PUBLIC_KEY (64
# lowercase hex digits) is the key they must be signed with; unset, the build trusts none and refuses
# every bundle. The TEST key is never trusted in a package: the build turns it off, CMake's cache is
# checked for it, and the program is checked for the key's text. ORCA_STAGING_BUILD=1 marks a
# staging build (YouGame's staging scripts set it): only such a build may pin the STAGING key; any
# other build refuses that key, as ORCA_BUNDLE_PUBLIC_KEY and in the program, as it refuses the TEST key.
# The bundle-flat TEST key (Source/Core/Core/Orca/Bundle.cpp).
TEST_BUNDLE_KEY=afb9463d5c16f0f617432d76f75f37a8c649e36d7c626088ba00b19dea115a43
# The STAGING flat-bundle key's public half (orca-package-macos.sh and orca/bundle-key-guard.py carry it).
STAGING_BUNDLE_KEY=8422b8b28b82aff024427d77e6c72a38d9ea75bcb6533fe706c61006f742c0ab
STAGING=0
case "${ORCA_STAGING_BUILD:-}" in
"" | 0) ;;
1) STAGING=1 ;;
*) fail "ORCA_STAGING_BUILD is 1 or unset, not ${ORCA_STAGING_BUILD}" ;;
esac
BUNDLE_KEY="${ORCA_BUNDLE_PUBLIC_KEY:-}"
if [ -n "$BUNDLE_KEY" ]; then
  [[ "$BUNDLE_KEY" =~ ^[0-9a-f]{64}$ ]] || fail "ORCA_BUNDLE_PUBLIC_KEY is not 64 lowercase hex digits"
  [ "$BUNDLE_KEY" != "$TEST_BUNDLE_KEY" ] || fail "ORCA_BUNDLE_PUBLIC_KEY is the TEST key"
  [ "$BUNDLE_KEY" != "$STAGING_BUNDLE_KEY" ] || [ "$STAGING" = 1 ] ||
    fail "ORCA_BUNDLE_PUBLIC_KEY is the STAGING key: only a staging build (ORCA_STAGING_BUILD=1) pins it"
fi

# ORCA_BO_HERS_FULL_LIVE=1 (above): the STAGING key in a staging build, the PRODUCTION key otherwise.
PRODUCTION_BUNDLE_KEY=3b658bd504fde78f3ddd9bcb04a93a095df737fbbe657e83ba373f994cfcd87f
HERS_FULL_LIVE=0
case "${ORCA_BO_HERS_FULL_LIVE:-}" in
"" | 0) ;;
1) HERS_FULL_LIVE=1 ;;
*) fail "ORCA_BO_HERS_FULL_LIVE is 1 or unset, not ${ORCA_BO_HERS_FULL_LIVE}" ;;
esac
if [ "$HERS_FULL_LIVE" = 1 ]; then
  if [ "$STAGING" = 1 ]; then
    [ "$BUNDLE_KEY" = "$STAGING_BUNDLE_KEY" ] || fail "a staging ORCA_BO_HERS_FULL_LIVE=1 build pins the STAGING key only"
    [ -z "${ORCA_VERSION:-}" ] && [ -z "${ORCA_SOURCE_URL:-}" ] ||
      fail "a staging ORCA_BO_HERS_FULL_LIVE=1 build is never a release (unset ORCA_VERSION and ORCA_SOURCE_URL)"
  else
    [ "$BUNDLE_KEY" = "$PRODUCTION_BUNDLE_KEY" ] || fail "a public ORCA_BO_HERS_FULL_LIVE=1 build pins the PRODUCTION key only"
  fi
  BO_ARGS=(-DORCA_BRAWL_ONLINE=ON -DORCA_BO_SERVERS=hers-full -DORCA_BO_LIVE=ON)
else
  BO_ARGS=(-DORCA_BO_LIVE=OFF)
fi
BO_OWN_ENGINE=0
case "${ORCA_BO_OWN_ENGINE:-}" in
"" | 0) BO_ARGS+=(-DORCA_BO_OWN_ENGINE=OFF) ;;
1)
  BO_OWN_ENGINE=1
  if [ "$STAGING" = 1 ]; then
    [ "$BUNDLE_KEY" = "$STAGING_BUNDLE_KEY" ] || fail "a staging ORCA_BO_OWN_ENGINE=1 build pins the STAGING key only"
    [ -z "${ORCA_VERSION:-}" ] || fail "a staging ORCA_BO_OWN_ENGINE=1 build is never a release (unset ORCA_VERSION)"
  else
    # The public direct build only, whose key was checked above.
    [ "$HERS_FULL_LIVE" = 1 ] || fail "ORCA_BO_OWN_ENGINE=1 without ORCA_BO_HERS_FULL_LIVE=1 is a staging build only"
  fi
  BO_ARGS+=(-DORCA_BO_OWN_ENGINE=ON -DORCA_BRAWL_ONLINE=ON -DORCA_BO_SERVERS=hers-full)
  [ "$STAGING" = 0 ] || BO_ARGS+=(-DYOUGAME_STAGING=ON)
  ;;
*) fail "ORCA_BO_OWN_ENGINE is 1 or unset, not ${ORCA_BO_OWN_ENGINE}" ;;
esac
# Never a staging setting left in a reused cache.
[ "$HERS_FULL_LIVE" = 0 ] || [ "$STAGING" = 1 ] || BO_ARGS+=(-DYOUGAME_STAGING=OFF)

RELEASE=0
VERSION="${ORCA_VERSION:-}"
if [ -n "$VERSION" ]; then
  [[ "$VERSION" =~ ^[0-9]{1,4}\.[0-9]{1,4}\.[0-9]{1,4}$ ]] || fail "ORCA_VERSION must be X.Y.Z, not $VERSION"
  [ -z "$DIRTY" ] || fail "a release needs a clean tree (untracked files included)$DIRTY"
  PUBLIC="${ORCA_SOURCE_URL:-}"
  PUBLIC="${PUBLIC%/}"
  [ -n "$PUBLIC" ] || fail "a release needs ORCA_SOURCE_URL, the public repository players get the source from"
  RELEASE=1
  # The public tag: yg-dolphin-<version> from 0.3.42; the older tags keep their names.
  if [ "$(printf '%s\n%s\n' 0.3.42 "$VERSION" | sort -V | head -n 1)" = 0.3.42 ]; then
    TAG="yg-dolphin-$VERSION"
  elif [ "$(printf '%s\n%s\n' 0.3.40 "$VERSION" | sort -V | head -n 1)" = 0.3.40 ]; then
    TAG="yg-baiji-$VERSION"
  else
    TAG="orca-$VERSION"
  fi
  SOURCE="$PUBLIC/tree/$TAG"
  # Anonymous, so a private repository can't pass: players must be able to fetch it.
  GIT_TERMINAL_PROMPT=0 git -c credential.helper= ls-remote --exit-code "$PUBLIC" \
    "refs/tags/$TAG" >/dev/null 2>&1 ||
    echo "orca-package: WARNING: $TAG is not public yet at $PUBLIC" >&2
else
  # A development build reports the source's own version (Source/Core/CMakeLists.txt).
  VERSION="$(sed -n 's/^set(ORCA_VERSION "\([0-9.]*\)".*/\1/p' "$ROOT/Source/Core/CMakeLists.txt")"
  [[ "$VERSION" =~ ^[0-9]{1,4}\.[0-9]{1,4}\.[0-9]{1,4}$ ]] || fail "no X.Y.Z ORCA_VERSION in Source/Core/CMakeLists.txt"
  SOURCE="not published (a development build)"
fi

# The same switches as the Windows and macOS releases (no frame-dump encoder, none of the
# frontends' extras), plus what keeps the program to libraries every desktop Linux has: no ALSA or
# PulseAudio backends of Dolphin's own (Cubeb, the default, opens the sound server at run time), no
# BlueZ, evdev or udev (the app hands Orca its controllers; libusb and hidapi would link libudev
# whenever its headers are there), glibc's own iconv (not the bundled LGPL libiconv, linked in
# statically otherwise), and libstdc++ linked in. -g: symbols for the .debug file beside the zip,
# which change no generated code; -ffile-prefix-map: no path of the build machine in them or in the
# program. Configured on every run so an older cache can't slip other settings in.
cmake -S "$ROOT" -B "$BUILD_DIR" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_QT=OFF -DENABLE_NOGUI=ON -DORCA_VERSION="$VERSION" \
  -DORCA_BUILD_DISC_TOOLS=ON \
  -DUSE_SYSTEM_LIBS=OFF -DENCODE_FRAMEDUMPS=OFF -DENABLE_LLVM=OFF \
  -DENABLE_ANALYTICS=OFF -DENABLE_AUTOUPDATE=OFF -DUSE_DISCORD_PRESENCE=OFF \
  -DUSE_RETRO_ACHIEVEMENTS=OFF -DUSE_MGBA=OFF -DUSE_UPNP=OFF -DENABLE_VULKAN=ON \
  -DENABLE_CLI_TOOL=OFF -DENABLE_TESTS=OFF -DUSE_SANITIZERS=OFF \
  -DORCA_BUNDLE_TRUST_TEST_KEY=OFF -DORCA_BUNDLE_PUBLIC_KEY="$BUNDLE_KEY" \
  -DORCA_SIGNIN_PREVIEW=OFF "${BO_ARGS[@]}" \
  -DENABLE_ALSA=OFF -DENABLE_PULSEAUDIO=OFF -DENABLE_BLUEZ=OFF -DENABLE_EVDEV=OFF \
  -DENABLE_HWDB=OFF -DCMAKE_DISABLE_FIND_PACKAGE_LIBUDEV=ON -DUSE_SYSTEM_ICONV=ON \
  -DCMAKE_C_FLAGS="-g -ffile-prefix-map=$ROOT=." -DCMAKE_CXX_FLAGS="-g -ffile-prefix-map=$ROOT=." \
  -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc" >/dev/null
grep -q '^ORCA_BUNDLE_TRUST_TEST_KEY:BOOL=OFF$' "$BUILD_DIR/CMakeCache.txt" ||
  fail "CMake's cache still trusts the bundle-flat TEST key"
grep -q '^ORCA_SIGNIN_PREVIEW:BOOL=OFF$' "$BUILD_DIR/CMakeCache.txt" ||
  fail "CMake's cache still builds the sign-in screen's screenshot preview"
if [ "$HERS_FULL_LIVE" = 1 ]; then
  for line in ORCA_BO_LIVE:BOOL=ON ORCA_BO_SERVERS:STRING=hers-full ORCA_BRAWL_ONLINE:BOOL=ON \
    "YOUGAME_STAGING:BOOL=$([ "$STAGING" = 1 ] && echo ON || echo OFF)"; do
    grep -qx "$line" "$BUILD_DIR/CMakeCache.txt" || fail "the live hers-full build's cache lacks $line"
  done
else
grep -q '^ORCA_BO_LIVE:BOOL=OFF$' "$BUILD_DIR/CMakeCache.txt" ||
  fail "CMake's cache lets the Brawl Online sign-in reach Brawl Online's real servers"
fi
grep -q '^USE_PULSE:INTERNAL=1' "$BUILD_DIR/CMakeCache.txt" ||
  fail "Cubeb found no PulseAudio headers (libpulse-dev): Orca would play no sound"
cmake --build "$BUILD_DIR" --target dolphin-nogui orca-disc-tool --parallel 2

if [ "$RELEASE" = 1 ]; then
  # The source must not have moved under the build.
  [ "$(git -C "$ROOT" rev-parse HEAD)" = "$HEAD_COMMIT" ] && [ -z "$(tree_state)" ] ||
    fail "the tree changed during the build; start again from a clean checkout of $COMMIT"
fi

BIN="$BUILD_DIR/Binaries/dolphin-emu-nogui"
[ -x "$BIN" ] || fail "no $BIN"
[ -d "$BUILD_DIR/Binaries/Sys" ] || fail "no Sys beside $BIN"
grep -q "$COMMIT" "$BUILD_DIR/Source/Core/Common/scmrev.h" ||
  fail "scmrev.h does not name $COMMIT: the compatibility key would be another build's"
# Flat bundles: never the TEST key; the pinned key when there is one (Bundle.cpp keeps both as text).
# strings on its own, so a strings that fails can't read as "no key".
STRINGS_OUT="$(mktemp)"
strings -a "$BIN" >"$STRINGS_OUT" || { rm -f "$STRINGS_OUT"; fail "strings could not read $BIN"; }
[ -s "$STRINGS_OUT" ] || { rm -f "$STRINGS_OUT"; fail "strings found nothing in $BIN"; }
# No release carries the sign-in screen's screenshot preview (the cache check above, and the
# program itself: only the preview reads ORCA_BO_SIGNIN_PREVIEW).
if grep -qF ORCA_BO_SIGNIN_PREVIEW "$STRINGS_OUT"; then
  rm -f "$STRINGS_OUT"
  fail "the program carries the sign-in screen's screenshot preview"
fi
# Nor the Brawl Online sign-in's real client: a build without ORCA_BO_LIVE holds no host of the
# service and not the text only the live transport carries (Core/Orca/BrawlOnlineAccount.h).
# The live hers-full build (hand test or public) is the one exception, and must carry them.
if [ "$HERS_FULL_LIVE" = 1 ]; then
  if ! grep -qiF brawlonline.net "$STRINGS_OUT"; then
    rm -f "$STRINGS_OUT"
    fail "the live hers-full build holds no brawlonline.net (was it built with ORCA_BO_LIVE?)"
  fi
  echo "orca-package: live hers-full $([ "$STAGING" = 1 ] && echo "hand test (staging)" || echo "public build"): plays on Brawl Online's servers"
elif [ "$BO_OWN_ENGINE" = 1 ]; then
  # Her host's name is in the code that refuses it (BoMode.cpp); the live transport must not be.
  if grep -qF ORCA_BO_LIVE_TRANSPORT "$STRINGS_OUT"; then
    rm -f "$STRINGS_OUT"
    fail "the program has the live transport (built with ORCA_BO_LIVE)"
  fi
elif grep -qiF -e brawlonline.net -e ORCA_BO_LIVE_TRANSPORT "$STRINGS_OUT"; then
  rm -f "$STRINGS_OUT"
  fail "the program can reach Brawl Online's real servers (built with ORCA_BO_LIVE)"
fi
if grep -qF "$TEST_BUNDLE_KEY" "$STRINGS_OUT"; then
  rm -f "$STRINGS_OUT"
  fail "the program trusts the bundle-flat TEST key"
fi
if [ "$STAGING" = 0 ] && grep -qF "$STAGING_BUNDLE_KEY" "$STRINGS_OUT"; then
  rm -f "$STRINGS_OUT"
  fail "the program trusts the STAGING bundle key, and this is not a staging build"
fi
if [ -n "$BUNDLE_KEY" ] && ! grep -qF "$BUNDLE_KEY" "$STRINGS_OUT"; then
  rm -f "$STRINGS_OUT"
  fail "the program doesn't hold ORCA_BUNDLE_PUBLIC_KEY"
fi
rm -f "$STRINGS_OUT"
if [ -n "$BUNDLE_KEY" ]; then
  echo "orca-package: flat bundles: the pinned key only"
else
  echo "orca-package: flat bundles: off (no ORCA_BUNDLE_PUBLIC_KEY: every bundle is refused)"
fi

# Self-contained: what the program loads ships with every desktop Linux. And it has its window: a
# build that found no X11 or EGL headers has only Dolphin's framebuffer platform, which CMake only
# warns about.
NEEDED="$(readelf -d "$BIN" | sed -n 's/.*(NEEDED).*\[\(.*\)\]$/\1/p')"
ALLOWED='^(libc|libm|libdl|libpthread|librt|ld-linux-x86-64|libX11|libXi|libXrandr|libXext|libxcb|libEGL|libOpenGL|libGL|libGLX)\.so'
FOREIGN="$(printf '%s\n' "$NEEDED" | grep -Ev "$ALLOWED" | grep -v '^$' || true)"
[ -z "$FOREIGN" ] || fail "Orca needs libraries a player may not have:
$FOREIGN"
for lib in libX11.so.6 libXi.so.6 libXext.so.6 libEGL.so.1; do
  printf '%s\n' "$NEEDED" | grep -qx "$lib" || fail "Orca does not link $lib: was it built without its headers?"
done
GLIBC="$(objdump -T "$BIN" | grep -o 'GLIBC_[0-9][0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -n 1)"
[ "$(printf '%s\n%s\n' "$GLIBC" "$GLIBC_MAX" | sort -V | tail -n 1)" = "$GLIBC_MAX" ] ||
  fail "Orca needs glibc $GLIBC, newer than $GLIBC_MAX: build it on an older distribution"

STAGE="$OUT_DIR/stage"
PKG="$STAGE/yg-dolphin"
PROGRAM="$PKG/yg-dolphin"
rm -rf "$STAGE"
mkdir -p "$PKG"
install -m 755 "$BIN" "$PROGRAM"
install -m 755 "$BUILD_DIR/Binaries/orca-disc-tool" "$PKG/orca-disc-tool"
# Symbols stay beside the zip (for a crash's addresses), not in it.
DEBUG="$OUT_DIR/yg-dolphin-$VERSION-linux-x64.debug"
objcopy --only-keep-debug "$PROGRAM" "$DEBUG"
strip --strip-unneeded "$PROGRAM"
objcopy --add-gnu-debuglink="$DEBUG" "$PROGRAM"
TOOL_DEBUG="$OUT_DIR/orca-disc-tool-$VERSION-linux-x64.debug"
objcopy --only-keep-debug "$PKG/orca-disc-tool" "$TOOL_DEBUG"
strip --strip-unneeded "$PKG/orca-disc-tool"
objcopy --add-gnu-debuglink="$TOOL_DEBUG" "$PKG/orca-disc-tool"
# Real files only (cp -L): a link would unpack differently from one player to the next. Minus what
# only the Qt UI shows, as in the macOS bundle (DolphinNoGUI/CMakeLists.txt): the themes and the
# Resources images, never the on-screen font.
cp -RL "$BUILD_DIR/Binaries/Sys" "$PKG/Sys"
rm -rf "$PKG/Sys/Themes"
find "$PKG/Sys/Resources" -maxdepth 1 -type f \
  \( -name 'Flag_*' -o -name 'Platform_*' -o -name 'achievements_*' -o -name 'dolphin_logo*' \
  -o -name 'isoproperties_*' -o -name 'nobanner*' \) -delete
[ -z "$(find "$PKG" -type l)" ] || fail "a symbolic link is left in $PKG"
for profile in RSBE01 PPLUS32; do
  [ -s "$PKG/Sys/Orca/$profile.ini" ] || fail "no Sys/Orca/$profile.ini: the app refuses an Orca without it"
done
if [ "$HERS_FULL_LIVE" = 1 ] || [ "$BO_OWN_ENGINE" = 1 ]; then
  # BO mode's fonts beside the program (BoUi.cpp UiResourcesDir: <exe dir>/BrawlOnline/Resources), and
  # its gameplay session's region set in Sys (GetSysDirectory: Sys beside the program).
  cp -RL "$BUILD_DIR/Binaries/BrawlOnline" "$PKG/BrawlOnline"
  for f in NotoSans-Regular.ttf NotoSansJP-Regular.ttf NotoSans_OFL.txt OSD_Font.ttf; do
    [ -s "$PKG/BrawlOnline/Resources/$f" ] || fail "no BrawlOnline/Resources/$f beside the program"
  done
  mkdir -p "$PKG/Sys/Rollback"
  cp "$ROOT/Externals/BrawlOnlineCore/dolphin-side/Data/Sys/Rollback/gp-v29.json" "$PKG/Sys/Rollback/gp-v29.json"
  [ -z "$(find "$PKG" -type l)" ] || fail "a symbolic link is left in $PKG"
fi
[ "$BO_OWN_ENGINE" = 0 ] || [ -s "$PKG/Sys/Orca/BrawlOnline/card-overlay.bin" ] ||
  fail "no Sys/Orca/BrawlOnline/card-overlay.bin beside the program"

# What the GPL asks to travel with the binary: where the source is, and the licences.
cp "$ROOT/COPYING" "$PKG/COPYING"
cp -R "$ROOT/LICENSES" "$PKG/LICENSES"
[ "$(stat -c %s "$PKG/LICENSES/GPL-2.0-or-later.txt")" -ge 10000 ] ||
  fail "LICENSES/GPL-2.0-or-later.txt looks wrong"
mkdir -p "$PKG/THIRD_PARTY"
cp "$ROOT/Externals/licenses.md" "$PKG/THIRD_PARTY/"
for dir in "$ROOT"/Externals/*/; do
  name="$(basename "$dir")"
  case "$name" in
  # Not in this build (libiconv: glibc's own is used).
  Qt | MoltenVK | Vulkan-Headers | VulkanMemoryAllocator | FFmpeg-bin | discord-rpc | gtest | mGBA | \
    miniupnpc | rcheevos | libadrenotools | wil | OpenAL | gettext | libiconv) continue ;;
  esac
  find "$dir" -maxdepth 2 -type f \
    \( -iname 'LICENSE*' -o -iname 'LICENCE*' -o -iname 'COPYING*' -o -iname 'COPYRIGHT*' \) |
    while read -r file; do
      mkdir -p "$PKG/THIRD_PARTY/$name"
      cp "$file" "$PKG/THIRD_PARTY/$name/"
    done
done
cat >"$PKG/SOURCE.txt" <<EOF
YG Dolphin $VERSION (formerly Orca) is free software under the GNU GPL v2 or later. Source for this exact version: $SOURCE (also linked from yougame.co).

Built for Linux (x86-64) from commit $COMMIT$DIRTY. YG Dolphin is based on the Dolphin emulator
(https://github.com/dolphin-emu/dolphin). Needs glibc $GLIBC or newer, X11 (or XWayland), EGL and
OpenGL.

CMake settings:
$(grep -E '^(CMAKE_BUILD_TYPE|CMAKE_EXE_LINKER_FLAGS|ENABLE_[A-Z_]+|USE_[A-Z_]+|ENCODE_FRAMEDUMPS|ORCA_[A-Z_]+):' \
  "$BUILD_DIR/CMakeCache.txt" | sed 's/^/  /')
EOF
printf '%s\n' "YG Dolphin $VERSION (YouGame fork of Dolphin), Linux x64" "commit $COMMIT" "source $SOURCE" \
  'License: GPL-2.0-or-later (COPYING, LICENSES/GPL-2.0-or-later.txt).' >"$PKG/VERSION.txt"

if [ "$RELEASE" = 1 ]; then
  ZIP="$OUT_DIR/yg-dolphin-$VERSION-linux-x64.zip"
else
  ZIP="$OUT_DIR/yg-dolphin-$VERSION-linux-x64-dev.zip"
  [ "$HERS_FULL_LIVE" = 0 ] || ZIP="$OUT_DIR/bo-hersfull-yg-dolphin-$VERSION-linux-x64-dev.zip"
fi
rm -f "$ZIP"
# Info-ZIP keeps each file's Unix mode, so yg-dolphin/yg-dolphin unpacks executable (unzip and bsdtar
# both restore it, and the app sets it again before a run). -X: no owner ids or extra timestamps.
(cd "$STAGE" && zip -q -r -X "$ZIP" yg-dolphin)
rm -rf "$STAGE"
echo "orca-package: $ZIP (entry yg-dolphin/yg-dolphin, commit $COMMIT, glibc $GLIBC)"
sha256sum "$ZIP"
stat -c '%s bytes' "$ZIP"
