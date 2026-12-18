#!/bin/bash
# Builds the macOS app (arm64; ORCA_MAC_ARCH=x64 for Intel Macs) as a self-contained bundle and zips it as YG Dolphin.app
# (YG Baiji.app in 0.3.40 and 0.3.41, Orca.app before). CMake still names its bundle Orca.app,
# and the program inside stays
# Contents/MacOS/Orca: installed YouGame apps let only that path run in their sandbox.
#
#   ORCA_UNSIGNED_ONLY=1 Tools/orca-package-macos.sh [build-dir] [out-dir]
#     Only an explicit third argument --diagnostic produces a diagnostic unsigned arm64 kit.
#     ORCA_UNSIGNED_ONLY=1 skips all signing and notarization (local development).
#     build-dir  default <repo>/build-orca-release (configured for a release on every run)
#     out-dir    default <build-dir>/package
#
# Without credentials the bundle stays unsigned (the executable keeps the linker's ad-hoc
# signature) and the zip is named *-unsigned.zip: it runs on this Mac, not through Gatekeeper on
# another. A release signs and notarizes, and needs all of:
#   CSC_LINK (Developer ID Application .p12) and CSC_KEY_PASSWORD
#   APPLE_API_KEY (.p8 path), APPLE_API_KEY_ID, APPLE_API_ISSUER
#   ORCA_SOURCE_URL: the public repository players can fetch the source from (GPL); its
#     yg-dolphin-<version> tag (yg-baiji-<version> in 0.3.40 and 0.3.41, orca-<version> before)
#     must point at HEAD, and the tree must be clean before and after the build.
# ORCA_INTERNAL=1 instead signs and notarizes an internal test build from the private repository:
# the same credentials and clean tree, but no ORCA_SOURCE_URL or tag. SOURCE.txt says it is not for
# public distribution and the zip is named *-internal.zip. Such a build only goes to testers.
# ORCA_BUNDLE_PUBLIC_KEY (64 lowercase hex digits) is the key flat bundles must be signed with
# (ORCA.md "Flat bundles"); unset, the build trusts none and refuses every bundle. The TEST key is
# never trusted in a package: the build turns it off and the executable is checked for it.
# ORCA_STAGING_BUILD=1 marks a staging build (YouGame's staging scripts set it): only such a build
# may pin the STAGING flat-bundle key, and it is never a public release. Any other build refuses
# that key, as ORCA_BUNDLE_PUBLIC_KEY and in the executable, the same way it refuses the TEST key.
# ORCA_BO_HERS_FULL_LIVE=1 builds Brawl Online mode for Luis's hand test of hers-full on her live
# servers (orca-lead, 12-12; omc-mac-build's bo_hers_full_live): -DORCA_BRAWL_ONLINE=ON
# -DORCA_BO_SERVERS=hers-full -DORCA_BO_LIVE=ON. Only with ORCA_STAGING_BUILD=1, YOUGAME_STAGING=ON
# in the cache and the STAGING key pinned; never signed, internal or a release. Its zip is named
# bo-hersfull-*. The program still goes to brawlonline.net only with the player's opt-in file and
# never on an agent or test seat (Core/Orca/BrawlOnline/BoMode.cpp).
# ORCA_BO_OWN_ENGINE=1 builds that mode as an engine of its own (-DORCA_BO_OWN_ENGINE=ON), which the
# YouGame app installs for one test build. With ORCA_BO_HERS_FULL_LIVE=1 it is the same live build
# under the same rules; alone it is hers-full without the live transport (ORCA_BO_LIVE=OFF), staging
# only, for agents to test offline.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# arm64 (Apple silicon, the default) or x64 (Intel): the zip's name says which.
MAC_ARCH="${ORCA_MAC_ARCH:-arm64}"
case "$MAC_ARCH" in
arm64) CMAKE_ARCH=arm64 ;;
x64) CMAKE_ARCH=x86_64 ;;
*) echo "orca-package: ORCA_MAC_ARCH must be arm64 or x64, not $MAC_ARCH" >&2; exit 1 ;;
esac
BUILD_DIR="${1:-$ROOT/build-orca-release}"
OUT_DIR="${2:-$BUILD_DIR/package}"
ENTITLEMENTS="$ROOT/Source/Core/DolphinNoGUI/Orca.entitlements"
BUILT="$BUILD_DIR/Binaries/Orca.app"
# What ships: the name players see. The program keeps its name (CFBundleExecutable).
APP="$BUILD_DIR/stage/YG Dolphin.app"
EXE="$APP/Contents/MacOS/Orca"

fail() {
  echo "orca-package: $*" >&2
  exit 1
}

# Never implicitly package a diagnostic cache, including one left over from a local run.
DIAG=OFF
if [ "${3:-}" = --diagnostic ]; then
  [ "${ORCA_UNSIGNED_ONLY:-0}" = 1 ] && [ "$MAC_ARCH" = arm64 ] &&
    [ -z "${ORCA_INTERNAL:-}${ORCA_SOURCE_URL:-}" ] ||
    fail "--diagnostic is only for unsigned arm64 tests"
  DIAG=ON
fi
if [ "$DIAG" = OFF ]; then
  case "${ORCA_DIAG_ENV_OVERRIDE:-OFF}" in
    OFF|0) ;;
    *) fail "diagnostic environment overrides are forbidden in packages" ;;
  esac
  if [ -f "$BUILD_DIR/CMakeCache.txt" ] &&
     grep -q '^ORCA_DIAG_ENV_OVERRIDE:' "$BUILD_DIR/CMakeCache.txt" &&
     ! grep -qx 'ORCA_DIAG_ENV_OVERRIDE:BOOL=OFF' "$BUILD_DIR/CMakeCache.txt"; then
    fail "refusing a diagnostic build directory"
  fi
fi

[ "$(uname -s)" = Darwin ] || fail "macOS only"

# No build-machine paths in the binary: __FILE__ (asserts, logs) and debug info name the sources from
# the checkout ("./Source/..."), not from the builder's home folder (0.3.30's executable had 400-odd).
# The flags are a plain string on the compilers' command lines, so the paths can't hold a space.
case "$ROOT$BUILD_DIR" in
*[[:space:]]*) fail "the checkout or build path has a space; build from one without" ;;
esac
PREFIX_MAP="-ffile-prefix-map=$ROOT=. -fdebug-prefix-map=$ROOT=."
case "$BUILD_DIR/" in
"$ROOT"/*) ;;
*) PREFIX_MAP="$PREFIX_MAP -ffile-prefix-map=$BUILD_DIR=build -fdebug-prefix-map=$BUILD_DIR=build" ;;
esac

# The bundle-flat TEST key (Source/Core/Core/Orca/Bundle.cpp).
TEST_BUNDLE_KEY=afb9463d5c16f0f617432d76f75f37a8c649e36d7c626088ba00b19dea115a43
# The STAGING flat-bundle key's public half (staging builds only, 2026-10-12; its private half never
# leaves the lead's staging folder). orca-package-linux.sh and orca/bundle-key-guard.py carry it too.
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

# The STAGING-only hand-test build (ORCA_BO_HERS_FULL_LIVE=1, above): never with the PRODUCTION key.
PRODUCTION_BUNDLE_KEY=3b658bd504fde78f3ddd9bcb04a93a095df737fbbe657e83ba373f994cfcd87f
HERS_FULL_LIVE=0
case "${ORCA_BO_HERS_FULL_LIVE:-}" in
"" | 0) ;;
1) HERS_FULL_LIVE=1 ;;
*) fail "ORCA_BO_HERS_FULL_LIVE is 1 or unset, not ${ORCA_BO_HERS_FULL_LIVE}" ;;
esac
if [ "$HERS_FULL_LIVE" = 1 ]; then
  [ "$STAGING" = 1 ] || fail "ORCA_BO_HERS_FULL_LIVE=1 is a staging build only (ORCA_STAGING_BUILD=1)"
  [ "$BUNDLE_KEY" != "$PRODUCTION_BUNDLE_KEY" ] || fail "ORCA_BO_HERS_FULL_LIVE=1 never pins the PRODUCTION key"
  [ "$BUNDLE_KEY" = "$STAGING_BUNDLE_KEY" ] || fail "ORCA_BO_HERS_FULL_LIVE=1 pins the STAGING key only"
  [ "${ORCA_UNSIGNED_ONLY:-0}" = 1 ] || fail "ORCA_BO_HERS_FULL_LIVE=1 is never signed (set ORCA_UNSIGNED_ONLY=1)"
  [ -z "${ORCA_SOURCE_URL:-}" ] && [ -z "${ORCA_INTERNAL:-}" ] ||
    fail "ORCA_BO_HERS_FULL_LIVE=1 is never a release or an internal build"
  BO_ARGS=(-DORCA_BRAWL_ONLINE=ON -DORCA_BO_SERVERS=hers-full -DORCA_BO_LIVE=ON)
else
  BO_ARGS=(-DORCA_BO_LIVE=OFF)
fi
BO_OWN_ENGINE=0
case "${ORCA_BO_OWN_ENGINE:-}" in
"" | 0) BO_ARGS+=(-DORCA_BO_OWN_ENGINE=OFF) ;;
1)
  BO_OWN_ENGINE=1
  [ "$STAGING" = 1 ] || fail "ORCA_BO_OWN_ENGINE=1 is a staging build only (ORCA_STAGING_BUILD=1)"
  [ "$BUNDLE_KEY" = "$STAGING_BUNDLE_KEY" ] || fail "ORCA_BO_OWN_ENGINE=1 pins the STAGING key only"
  [ "${ORCA_UNSIGNED_ONLY:-0}" = 1 ] || fail "ORCA_BO_OWN_ENGINE=1 is not signed here (set ORCA_UNSIGNED_ONLY=1)"
  BO_ARGS+=(-DORCA_BO_OWN_ENGINE=ON -DORCA_BRAWL_ONLINE=ON -DORCA_BO_SERVERS=hers-full -DYOUGAME_STAGING=ON)
  ;;
*) fail "ORCA_BO_OWN_ENGINE is 1 or unset, not ${ORCA_BO_OWN_ENGINE}" ;;
esac

RELEASE=0
INTERNAL=0
# Force a development package without consulting or using signing credentials.
if [ "${ORCA_UNSIGNED_ONLY:-0}" != 1 ]; then
case "${ORCA_INTERNAL:-}" in
"" | 0) ;;
1) INTERNAL=1 ;;
*) fail "ORCA_INTERNAL is 1 or unset, not ${ORCA_INTERNAL}" ;;
esac
if [ "$INTERNAL" = 1 ]; then
  [ -z "${ORCA_SOURCE_URL:-}" ] || fail "ORCA_INTERNAL=1 is a private build; unset ORCA_SOURCE_URL"
  for var in CSC_LINK CSC_KEY_PASSWORD APPLE_API_KEY APPLE_API_KEY_ID APPLE_API_ISSUER; do
    [ -n "${!var:-}" ] || fail "an internal build is signed and needs $var"
  done
  RELEASE=1
elif [ -n "${CSC_LINK:-}${CSC_KEY_PASSWORD:-}${APPLE_API_KEY:-}${APPLE_API_KEY_ID:-}${APPLE_API_ISSUER:-}" ]; then
  for var in CSC_LINK CSC_KEY_PASSWORD APPLE_API_KEY APPLE_API_KEY_ID APPLE_API_ISSUER ORCA_SOURCE_URL; do
    [ -n "${!var:-}" ] || fail "a signed build is a release and also needs $var"
  done
  RELEASE=1
fi

fi

COMMIT="$(git -C "$ROOT" rev-parse HEAD)"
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
# yg-dolphin-<version> from 0.3.42; yg-baiji-<version> in 0.3.40 and 0.3.41; orca-<version> before.
TAG="$(git -C "$ROOT" tag --points-at HEAD --list 'yg-dolphin-*' | head -n 1)"
[ -n "$TAG" ] || TAG="$(git -C "$ROOT" tag --points-at HEAD --list 'yg-baiji-*' | head -n 1)"
[ -n "$TAG" ] || TAG="$(git -C "$ROOT" tag --points-at HEAD --list 'orca-*' | head -n 1)"
TAG_VERSION="${TAG#yg-dolphin-}"
TAG_VERSION="${TAG_VERSION#yg-baiji-}"
TAG_VERSION="${TAG_VERSION#orca-}"
VERSION="${ORCA_VERSION:-$TAG_VERSION}"
# Else the source's own version (Source/Core/CMakeLists.txt).
SOURCE_VERSION="$(sed -n 's/^set(ORCA_VERSION "\([0-9.]*\)".*/\1/p' "$ROOT/Source/Core/CMakeLists.txt")"
VERSION="${VERSION:-$SOURCE_VERSION}"
[ "$DIAG" = OFF ] || VERSION="$VERSION-diagnostic"
# Info.plist versions are one to three integers: 0.2.0-rc1 shows as 0.2.0.
PLIST_VERSION="$(echo "$VERSION" | grep -Eo '^[0-9]+(\.[0-9]+){0,2}' || true)"
PLIST_VERSION="${PLIST_VERSION:-$SOURCE_VERSION}"

if [ "$RELEASE" = 1 ]; then
  [ -z "$DIRTY" ] || fail "a signed build needs a clean tree (untracked files included)$DIRTY"
fi
[ "$STAGING" = 0 ] || [ "$RELEASE" = 0 ] || [ "$INTERNAL" = 1 ] ||
  fail "a staging build (ORCA_STAGING_BUILD=1) is never a public release"
[ "$HERS_FULL_LIVE" = 0 ] || [ "$RELEASE" = 0 ] ||
  fail "ORCA_BO_HERS_FULL_LIVE=1 is never a release or an internal build"
if [ "$RELEASE" = 1 ] && [ "$INTERNAL" = 0 ]; then
  [ -n "$TAG" ] || fail "a release needs its version tag on HEAD"
  # Anonymous, so a private repository can't pass: players must be able to fetch it.
  PUBLISHED="$(GIT_TERMINAL_PROMPT=0 git -c credential.helper= ls-remote "$ORCA_SOURCE_URL" \
    "refs/tags/$TAG" "refs/tags/$TAG^{}" 2>/dev/null | awk '{print $1}' | tail -n 1)" ||
    fail "can't read $ORCA_SOURCE_URL without credentials"
  [ "$PUBLISHED" = "$COMMIT" ] ||
    fail "$TAG at $ORCA_SOURCE_URL is ${PUBLISHED:-missing}, not HEAD ($COMMIT)"
fi

# A release links nothing outside macOS: bundled libraries (not Homebrew's), macOS's own iconv (so
# no LGPL code is bundled), no frame-dump encoder and none of the frontends' extras. Configured on
# every run so an older cache can't slip other settings in, and the bundle is rebuilt from nothing
# so files deleted from Sys don't linger in it.
# Compiler cache (velocity plan #19, 11-12): each version builds in a new checkout, so without a
# shared cache every kit compiled all of Dolphin again. ccache hands back the compiler's own output
# for the same input, so the bundle is unchanged. CCACHE_BASEDIR (with the prefix maps above) lets a
# new checkout hit what an old one compiled. ORCA_CCACHE=0 builds without it.
CCACHE_OPT=-DENABLE_CCACHE=OFF
if [ "${ORCA_CCACHE:-1}" != 0 ] && command -v ccache >/dev/null; then
  export CCACHE_DIR="${CCACHE_DIR:-/Volumes/YGWorktrees/ccache}" CCACHE_BASEDIR="$ROOT"
  CCACHE_OPT=-DENABLE_CCACHE=ON
fi
# Compile jobs: 2 under the old machine rule; heavy-slot.sh now keeps the machine-wide limit, so run
# kit builds through it. ORCA_BUILD_JOBS overrides.
JOBS="${ORCA_BUILD_JOBS:-6}"
rm -rf "$BUILT" "$BUILD_DIR/stage"
cmake -S "$ROOT" -B "$BUILD_DIR" -G Ninja \
  "$CCACHE_OPT" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES="$CMAKE_ARCH" \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=11.0 \
  -DENABLE_QT=OFF -DENABLE_NOGUI=ON -DORCA_MACOS_BUNDLE=ON -DORCA_VERSION="$PLIST_VERSION" \
  -DORCA_BUILD_DISC_TOOLS=ON \
  -DUSE_SYSTEM_LIBS=OFF -DUSE_SYSTEM_ICONV=ON -DENCODE_FRAMEDUMPS=OFF -DENABLE_LLVM=OFF \
  -DENABLE_ANALYTICS=OFF -DENABLE_AUTOUPDATE=OFF -DUSE_DISCORD_PRESENCE=OFF \
  -DUSE_RETRO_ACHIEVEMENTS=OFF -DUSE_MGBA=OFF -DUSE_UPNP=OFF -DENABLE_VULKAN=OFF \
  -DENABLE_CLI_TOOL=OFF -DENABLE_TESTS=OFF -DUSE_SANITIZERS=OFF \
  -DORCA_BUNDLE_TRUST_TEST_KEY=OFF -DORCA_BUNDLE_PUBLIC_KEY="$BUNDLE_KEY" \
  -DORCA_DIAG_ENV_OVERRIDE="$DIAG" -DORCA_VCLOCK_TEST=OFF -DORCA_SIGNIN_PREVIEW=OFF "${BO_ARGS[@]}" \
  -DCMAKE_C_FLAGS="$PREFIX_MAP" -DCMAKE_CXX_FLAGS="$PREFIX_MAP" \
  -DCMAKE_OBJC_FLAGS="$PREFIX_MAP" -DCMAKE_OBJCXX_FLAGS="$PREFIX_MAP" >/dev/null
grep -q '^ORCA_BUNDLE_TRUST_TEST_KEY:BOOL=OFF$' "$BUILD_DIR/CMakeCache.txt" ||
  fail "CMake's cache still trusts the bundle-flat TEST key"
grep -qx "ORCA_DIAG_ENV_OVERRIDE:BOOL=$DIAG" "$BUILD_DIR/CMakeCache.txt" ||
  fail "unexpected diagnostic environment override setting"
grep -q '^ORCA_VCLOCK_TEST:BOOL=OFF$' "$BUILD_DIR/CMakeCache.txt" ||
  fail "CMake's cache does not disable the virtual-clock test signer"
grep -q '^ORCA_SIGNIN_PREVIEW:BOOL=OFF$' "$BUILD_DIR/CMakeCache.txt" ||
  fail "CMake's cache still builds the sign-in screen's screenshot preview"
if [ "$HERS_FULL_LIVE" = 1 ]; then
  for line in ORCA_BO_LIVE:BOOL=ON ORCA_BO_SERVERS:STRING=hers-full ORCA_BRAWL_ONLINE:BOOL=ON \
    YOUGAME_STAGING:BOOL=ON; do
    grep -qx "$line" "$BUILD_DIR/CMakeCache.txt" || fail "the hers-full hand-test build's cache lacks $line"
  done
else
grep -q '^ORCA_BO_LIVE:BOOL=OFF$' "$BUILD_DIR/CMakeCache.txt" ||
  fail "CMake's cache lets the Brawl Online sign-in reach Brawl Online's real servers"
fi
cmake --build "$BUILD_DIR" --target dolphin-nogui orca-disc-tool --parallel "$JOBS"

if [ "$RELEASE" = 1 ]; then
  # The source must not have moved under the build.
  [ "$(git -C "$ROOT" rev-parse HEAD)" = "$COMMIT" ] && [ -z "$(tree_state)" ] ||
    fail "the tree changed during the build; start again from a clean checkout of ${TAG:-$COMMIT}"
fi

[ -d "$BUILT" ] || fail "no $BUILT"
mkdir -p "$BUILD_DIR/stage"
ditto "$BUILT" "$APP"
[ -x "$EXE" ] || fail "no $EXE"
ONLINE="$APP/Contents/MacOS/libyougame_online.dylib"
[ -s "$ONLINE" ] && [ -x "$ONLINE" ] || fail "no executable $ONLINE"
install -m 755 "$BUILD_DIR/Binaries/orca-disc-tool" "$APP/Contents/MacOS/orca-disc-tool"
# strings on its own, so a strings that fails can't read as "no leaks".
STRINGS_OUT="$(mktemp)"
strings -a "$EXE" > "$STRINGS_OUT" || { rm -f "$STRINGS_OUT"; fail "strings could not read $EXE"; }
[ -s "$STRINGS_OUT" ] || { rm -f "$STRINGS_OUT"; fail "strings found nothing in $EXE"; }
# No release carries the sign-in screen's screenshot preview (the cache check above, and the
# program itself: only the preview reads ORCA_BO_SIGNIN_PREVIEW).
if grep -qF ORCA_BO_SIGNIN_PREVIEW "$STRINGS_OUT"; then
  rm -f "$STRINGS_OUT"
  fail "the executable carries the sign-in screen's screenshot preview"
fi
# Nor the Brawl Online sign-in's real client: a build without ORCA_BO_LIVE holds no host of the
# service and not the text only the live transport carries (Core/Orca/BrawlOnlineAccount.h).
# The hers-full hand-test build is the one exception, and must carry them.
if [ "$HERS_FULL_LIVE" = 1 ]; then
  if ! grep -qiF brawlonline.net "$STRINGS_OUT"; then
    rm -f "$STRINGS_OUT"
    fail "the hers-full hand-test build holds no brawlonline.net (was it built with ORCA_BO_LIVE?)"
  fi
  echo "orca-package: hers-full hand test: may reach Brawl Online's servers with the opt-in file"
elif [ "$BO_OWN_ENGINE" = 1 ]; then
  # Her host's name is in the code that refuses it (BoMode.cpp); the live transport must not be.
  if grep -qF ORCA_BO_LIVE_TRANSPORT "$STRINGS_OUT"; then
    rm -f "$STRINGS_OUT"
    fail "the executable has the live transport (built with ORCA_BO_LIVE)"
  fi
elif grep -qiF -e brawlonline.net -e ORCA_BO_LIVE_TRANSPORT "$STRINGS_OUT"; then
  rm -f "$STRINGS_OUT"
  fail "the executable can reach Brawl Online's real servers (built with ORCA_BO_LIVE)"
fi
LEAKS="$(grep -F -e "$ROOT/" -e "$BUILD_DIR/" -e "${HOME:-$ROOT}/" "$STRINGS_OUT" | sort -u | head -n 5 || true)"
# Flat bundles: never the TEST key, the STAGING key only in a staging build, and the pinned key when
# there is one (Bundle.cpp keeps them as text).
if grep -qF "$TEST_BUNDLE_KEY" "$STRINGS_OUT"; then
  rm -f "$STRINGS_OUT"
  fail "the executable trusts the bundle-flat TEST key"
fi
if [ "$STAGING" = 0 ] && grep -qF "$STAGING_BUNDLE_KEY" "$STRINGS_OUT"; then
  rm -f "$STRINGS_OUT"
  fail "the executable trusts the STAGING bundle key, and this is not a staging build"
fi
if [ -n "$BUNDLE_KEY" ] && ! grep -qF "$BUNDLE_KEY" "$STRINGS_OUT"; then
  rm -f "$STRINGS_OUT"
  fail "the executable doesn't hold ORCA_BUNDLE_PUBLIC_KEY"
fi
# Also check the shipped helpers for the virtual-clock test signer.
strings -a "$APP/Contents/MacOS/orca-disc-tool" "$ONLINE" >>"$STRINGS_OUT" || {
  rm -f "$STRINGS_OUT"
  fail "strings could not read the disc tool or online library"
}
if [ "$DIAG" = ON ]; then
  grep -qF ORCA_DIAG_ENV_OVERRIDE "$STRINGS_OUT" ||
    { rm -f "$STRINGS_OUT"; fail "diagnostic marker missing"; }
elif grep -qF ORCA_DIAG_ENV_OVERRIDE "$STRINGS_OUT"; then
  rm -f "$STRINGS_OUT"
  fail "the program carries diagnostic environment overrides"
fi
if grep -qF YG_VCLOCK_SCRIPT "$STRINGS_OUT"; then
  rm -f "$STRINGS_OUT"
  fail "the program carries the virtual-clock test signer"
fi
echo "orca-package: flat bundles: ${BUNDLE_KEY:-off (no ORCA_BUNDLE_PUBLIC_KEY: every bundle is refused)}$([ "$STAGING" = 0 ] || echo " (STAGING build)")"
rm -f "$STRINGS_OUT"
[ -z "$LEAKS" ] || fail "the executable still names build-machine paths, e.g.:
$LEAKS"
RESOURCES="$APP/Contents/Resources"
[ -d "$RESOURCES/Sys" ] && [ ! -L "$RESOURCES/Sys" ] ||
  fail "Sys is missing or a link in $APP"
if [ "$HERS_FULL_LIVE" = 1 ] || [ "$BO_OWN_ENGINE" = 1 ]; then
  for f in NotoSans-Regular.ttf NotoSansJP-Regular.ttf NotoSans_OFL.txt OSD_Font.ttf; do
    [ -s "$RESOURCES/BrawlOnline/Resources/$f" ] || fail "no BrawlOnline/Resources/$f in $APP"
  done
  [ -s "$RESOURCES/Sys/Rollback/gp-v29.json" ] || fail "no Sys/Rollback/gp-v29.json in $APP"
  [ ! -e "$APP/Contents/MacOS/BrawlOnline" ] && [ ! -e "$APP/Contents/MacOS/Sys" ] ||
    fail "BO data in Contents/MacOS would break code signing"
fi
[ "$BO_OWN_ENGINE" = 0 ] || [ -s "$RESOURCES/Sys/Orca/BrawlOnline/card-overlay.bin" ] ||
  fail "no Sys/Orca/BrawlOnline/card-overlay.bin in $APP"

# Self-contained: every library the executable loads ships with macOS.
FOREIGN="$({ otool -L "$EXE" | tail -n +2; otool -L "$ONLINE" | tail -n +3; } | awk '{print $1}' | grep -v -e '^/usr/lib/' -e '^/System/' || true)"
[ -z "$FOREIGN" ] || fail "Orca links libraries that don't ship with macOS:
$FOREIGN"

# What the GPL asks to travel with the binary: where the source is, and the bundled licences.
if [ "$INTERNAL" = 1 ]; then
  SOURCE_LINE="Internal test build of YG Dolphin $COMMIT from a private repository. Not for public distribution."
else
  SOURCE_LINE="Source:  ${ORCA_SOURCE_URL:-not published (a development build)}"
fi
cat >"$RESOURCES/SOURCE.txt" <<EOF
YG Dolphin $VERSION for macOS ($MAC_ARCH)

YG Dolphin (formerly Orca) is free software under the GNU General Public License; see COPYING and
LICENSES/.
It is based on the Dolphin emulator source (https://github.com/dolphin-emu/dolphin).

$SOURCE_LINE
Commit:  $COMMIT$DIRTY
Tag:     ${TAG:-none}

CMake settings:
$(grep -E '^(CMAKE_BUILD_TYPE|CMAKE_OSX_ARCHITECTURES|CMAKE_OSX_DEPLOYMENT_TARGET|ENABLE_[A-Z_]+|USE_[A-Z_]+|ENCODE_FRAMEDUMPS|ORCA_[A-Z_]+):' \
  "$BUILD_DIR/CMakeCache.txt" | sed 's/^/  /')
EOF
rm -rf "$RESOURCES/THIRD_PARTY"
mkdir -p "$RESOURCES/THIRD_PARTY"
cp "$ROOT/Externals/licenses.md" "$RESOURCES/THIRD_PARTY/"
for dir in "$ROOT"/Externals/*/; do
  name="$(basename "$dir")"
  case "$name" in
  # Not in the app (libiconv: macOS's own is used).
  Qt | MoltenVK | Vulkan-Headers | VulkanMemoryAllocator | FFmpeg-bin | discord-rpc | gtest | mGBA | \
    miniupnpc | rcheevos | libadrenotools | wil | OpenAL | gettext | libiconv) continue ;;
  esac
  find "$dir" -maxdepth 2 -type f \
    \( -iname 'LICENSE*' -o -iname 'LICENCE*' -o -iname 'COPYING*' -o -iname 'COPYRIGHT*' \) |
    while read -r file; do
      mkdir -p "$RESOURCES/THIRD_PARTY/$name"
      cp "$file" "$RESOURCES/THIRD_PARTY/$name/"
    done
done

mkdir -p "$OUT_DIR"
if [ "$RELEASE" = 0 ]; then
  ZIP="$OUT_DIR/yg-dolphin-$VERSION-macos-$MAC_ARCH-unsigned.zip"
  [ "$HERS_FULL_LIVE" = 0 ] || ZIP="$OUT_DIR/bo-hersfull-yg-dolphin-$VERSION-macos-$MAC_ARCH-unsigned.zip"
  rm -f "$ZIP"
  ditto -c -k --norsrc --noextattr --keepParent "$APP" "$ZIP"
  echo "orca-package: no signing credentials; YG Dolphin.app stays unsigned"
  echo "orca-package: $ZIP"
  shasum -a 256 "$ZIP"
  exit 0
fi

KEYCHAIN_DIR="$(mktemp -d)"
KEYCHAIN="$KEYCHAIN_DIR/orca-signing.keychain-db"
KEYCHAIN_PASSWORD="$(uuidgen)"
OLD_KEYCHAINS="$(security list-keychains -d user | tr -d '"')"
cleanup() {
  security delete-keychain "$KEYCHAIN" || true
  # shellcheck disable=SC2086
  security list-keychains -d user -s $OLD_KEYCHAINS || true
  rm -rf "$KEYCHAIN_DIR"
}
trap cleanup EXIT
security create-keychain -p "$KEYCHAIN_PASSWORD" "$KEYCHAIN"
security set-keychain-settings -lut 3600 "$KEYCHAIN"
security unlock-keychain -p "$KEYCHAIN_PASSWORD" "$KEYCHAIN"
security import "$CSC_LINK" -k "$KEYCHAIN" -P "$CSC_KEY_PASSWORD" -T /usr/bin/codesign
security set-key-partition-list -S apple-tool:,apple:,codesign: -s -k "$KEYCHAIN_PASSWORD" \
  "$KEYCHAIN" >/dev/null
# shellcheck disable=SC2086
security list-keychains -d user -s "$KEYCHAIN" $OLD_KEYCHAINS
IDENTITY="$(security find-identity -v -p codesigning "$KEYCHAIN" |
  awk '/Developer ID Application/ {print $2; exit}')"
[ -n "$IDENTITY" ] || fail "no valid Developer ID Application identity in CSC_LINK (is Apple's \
Developer ID Certification Authority G2 certificate in a keychain on this Mac?)"
# Sign the online library and each helper beside the engine before sealing the bundle: hardened runtime,
# but none of the engine's entitlements (it needs no JIT). The bundle's own signature covers Orca.
for executable in "$APP"/Contents/MacOS/*; do
  [ -f "$executable" ] && [ -x "$executable" ] && [ "$executable" != "$EXE" ] || continue
  codesign --force --options runtime --timestamp \
    --keychain "$KEYCHAIN" --sign "$IDENTITY" "$executable"
done
codesign --force --options runtime --timestamp --entitlements "$ENTITLEMENTS" \
  --keychain "$KEYCHAIN" --sign "$IDENTITY" "$APP"
codesign --verify --strict --verbose=2 "$APP"

ZIP="$OUT_DIR/yg-dolphin-$VERSION-macos-$MAC_ARCH.zip"
[ "$INTERNAL" = 0 ] || ZIP="$OUT_DIR/yg-dolphin-$VERSION-macos-$MAC_ARCH-internal.zip"
RESULT="$KEYCHAIN_DIR/notary.json"
rm -f "$ZIP"
ditto -c -k --norsrc --noextattr --keepParent "$APP" "$ZIP"
xcrun notarytool submit "$ZIP" --key "$APPLE_API_KEY" --key-id "$APPLE_API_KEY_ID" \
  --issuer "$APPLE_API_ISSUER" --wait --output-format json >"$RESULT" || true
STATUS="$(plutil -extract status raw -o - "$RESULT" 2>/dev/null || echo unknown)"
if [ "$STATUS" != Accepted ]; then
  SUBMISSION="$(plutil -extract id raw -o - "$RESULT" 2>/dev/null || true)"
  [ -z "$SUBMISSION" ] || xcrun notarytool log "$SUBMISSION" --key "$APPLE_API_KEY" \
    --key-id "$APPLE_API_KEY_ID" --issuer "$APPLE_API_ISSUER" >&2 || true
  rm -f "$ZIP"
  fail "notarization: $STATUS"
fi
xcrun stapler staple "$APP"
spctl --assess --type execute --verbose "$APP"
rm -f "$ZIP"
ditto -c -k --norsrc --noextattr --keepParent "$APP" "$ZIP"
echo "orca-package: $ZIP"
shasum -a 256 "$ZIP"
