#!/bin/bash
# bo-core-revendor.sh: move Externals/BrawlOnlineCore to another Brawl Online client release, so the
# hers-full build keeps playing stock players after each of her releases.
#
#   Tools/orca/bo-core-revendor.sh --repo <her client repo clone> [--commit <sha>] [--version x.y.z] [--run <n>]
#
# --commit defaults to the head of her newest successful client.yml run on main (the release her
# launchers' update feed serves; client.yml publishes every successful run, in push order), read
# from GitHub's public API with gh. --version defaults to client.yml's formula at that commit:
# 0.2.<run number - VERSION_FIRST_RUN>. A run started by hand can carry a version typed in instead: read
# it from the run's own log and pass --version and --run. Nothing here talks to her servers.
#
# It replaces core/ with her tree, refreshes every MANIFEST.txt file from the same commit, writes PIN.txt
# and ORCA_BO_APP_VERSION, runs bo-core-check.sh and prints what changed in the files the gameplay
# session and matchmaking depend on. It commits nothing: review, build hers-full, run the stand-in
# pass (setup-hash barrier and a full match against stock), then commit.
set -euo pipefail
cd "$(dirname "$0")/../.."
REPO=""; COMMIT=""; VERSION=""; RUN=""; GH_REPO=$(sed -n '1s|.* github[.]com/\(.*\)[.]$|\1|p' Externals/BrawlOnlineCore/PIN.txt)  # Brawl Online's repository
while [ $# -gt 0 ]; do case $1 in
  --repo) REPO=$2; shift 2;; --commit) COMMIT=$2; shift 2;; --version) VERSION=$2; shift 2;; --run) RUN=$2; shift 2;;
  *) echo "usage: $0 --repo <her client clone> [--commit <sha>] [--version x.y.z] [--run <n>]" >&2; exit 2;; esac; done
[ -d "$REPO/.git" ] || [ -f "$REPO/.git" ] || { echo "--repo must be a git clone of her client repo" >&2; exit 2; }
E=Externals/BrawlOnlineCore
if [ -z "$COMMIT" ]; then
  read -r RUN COMMIT < <(gh run list -R $GH_REPO -w client.yml -b main -s success -L 1 \
    --json number,headSha --jq '.[0] | "\(.number) \(.headSha)"')
  git -C "$REPO" cat-file -e "$COMMIT^{commit}" 2>/dev/null || git -C "$REPO" fetch -q origin main 2>/dev/null ||
    git -C "$REPO" fetch -q upstream main
fi
COMMIT=$(git -C "$REPO" rev-parse "$COMMIT^{commit}")
if [ -z "$VERSION" ]; then
  [ -n "$RUN" ] || RUN=$(gh run list -R $GH_REPO -w client.yml -s success -L 100 --json number,headSha \
    --jq ".[] | select(.headSha == \"$COMMIT\") | .number" | head -1)
  [ -n "$RUN" ] || { echo "no successful client.yml run for $COMMIT; pass --version" >&2; exit 1; }
  FIRST=$(git -C "$REPO" show "$COMMIT:.github/workflows/client.yml" | sed -n 's/^ *VERSION_FIRST_RUN: *"\([0-9]*\)".*/\1/p' | head -1)
  [ -n "$FIRST" ] || { echo "no VERSION_FIRST_RUN in client.yml at $COMMIT; pass --version" >&2; exit 1; }
  VERSION="0.2.$((RUN - FIRST))"
fi
[[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || { echo "bad version $VERSION" >&2; exit 2; }
OLD=$(awk '$1=="commit"{print $2}' $E/PIN.txt)
TREE=$(git -C "$REPO" rev-parse "$COMMIT:core")
echo "her release: $COMMIT (client.yml run ${RUN:-?}, $VERSION); vendored now: $OLD"

rm -rf $E/core
git -C "$REPO" archive "$COMMIT" core | tar -x -C $E
{
  echo "# Her files outside core/, copied unchanged from $COMMIT: git blob id, path here, path in her repo."
  echo "# Tools/orca/bo-core-check.sh re-hashes each one."
  grep -v '^#' $E/MANIFEST.txt | while read -r _ rel _ src; do
    [ -n "$rel" ] || continue
    blob=$(git -C "$REPO" rev-parse -q --verify "$COMMIT:$src") || { echo "GONE in her repo: $src" >&2; exit 1; }
    git -C "$REPO" cat-file blob "$blob" > "$E/$rel"
    echo "$blob $rel <- $src"
  done
} > $E/MANIFEST.txt.new
mv $E/MANIFEST.txt.new $E/MANIFEST.txt
python3 - "$E/PIN.txt" "$COMMIT" "$TREE" "$VERSION" "${RUN:-?}" <<'EOF'
import re, sys
p, commit, tree, version, run = sys.argv[1:]
s = open(p).read()
s = re.sub(r'^commit .*$', f'commit  {commit}   (release {version}, client.yml run {run})', s, count=1, flags=re.M)
s = re.sub(r'^tree .*$', f'tree    {tree}   (git rev-parse <commit>:core)', s, count=1, flags=re.M)
open(p, 'w').write(s)
EOF
: # ORCA_BO_APP_VERSION is read from PIN.txt at configure (CMakeLists.txt); nothing to edit here
bash Tools/orca/bo-core-check.sh

echo "--- what changed since $OLD (files the gameplay session and matchmaking depend on)"
git -C "$REPO" diff --stat "$OLD" "$COMMIT" -- core/include/BrawlOnline/Engine.h core/src/Rollback \
  core/include/BrawlOnline/Rollback core/src/Online/Matchmaking.cpp core/src/Online/OnlineClient.cpp \
  core/include/BrawlOnline/Online core/src/Online/GameBridge.cpp \
  dolphin/Source/Core/Core/Rollback/GameplayOnlineBackend.cpp dolphin/Source/Core/Core/Rollback/DolphinEngine.cpp \
  dolphin/Source/Core/Core/HLE/HLE_Misc.cpp Data/Sys/Rollback | tail -40
if ! git -C "$REPO" diff --quiet "$OLD" "$COMMIT" -- core/include/BrawlOnline/Engine.h; then
  echo "NOTE: Engine.h changed: OrcaEngine.cpp must follow it"
fi
if ! git -C "$REPO" diff --quiet "$OLD" "$COMMIT" -- dolphin/Source/Core/Core/Rollback/DolphinEngine.cpp dolphin/Source/Core/Core/HLE/HLE_Misc.cpp; then
  echo "NOTE: her engine or loop hooks changed: compare OrcaEngine.cpp and BoMode.cpp's hooks with them"
fi
echo "next: build hers-full, then the stand-in pass against stock (setup-hash barrier, a full match both ways)"
