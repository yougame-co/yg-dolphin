#!/bin/bash
# bo-core-check.sh: exit 0 only if Externals/BrawlOnlineCore is byte for byte the upstream copy:
# core/ is the tree PIN.txt names, and every file MANIFEST.txt lists has the blob id it names.
# Hashes as git would (a scratch index, nothing written to the repository's own index or objects).
set -euo pipefail
cd "$(dirname "$0")/../.."
E=Externals/BrawlOnlineCore
want=$(awk '$1=="tree"{print $2}' $E/PIN.txt)
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
export GIT_INDEX_FILE=$tmp/index GIT_OBJECT_DIRECTORY=$tmp/objects GIT_ALTERNATE_OBJECT_DIRECTORIES=
mkdir -p $tmp/objects
git -c core.sparseCheckout=false --work-tree="$PWD/$E/core" add -f -A .
got=$(git --work-tree="$PWD/$E/core" write-tree)
if [ "$got" != "$want" ]; then
  echo "BrawlOnlineCore/core differs: tree $got, PIN.txt wants $want" >&2; exit 1
fi
# CMake applies these only to build-directory copies. Check applicability without changing files.
# CMake copies the link header to include/ and the translation units to core/src/.
for patch in "$PWD"/Tools/orca/bo-core-patches/*.patch; do
  root=$E
  if [ "${patch##*/}" = orca-ProtoLink.patch ]; then root=$E/core; fi
  git -C "$root" apply --no-index --check "$patch"
done
bad=0; n=0
while read -r blob rel _; do
  case "$blob" in ''|\#*) continue;; esac
  n=$((n+1))
  have=$(git hash-object --no-filters "$E/$rel" 2>/dev/null || echo missing)
  if [ "$have" != "$blob" ]; then echo "differs: $rel ($have, want $blob)" >&2; bad=1; fi
done < $E/MANIFEST.txt
[ $bad = 0 ] || exit 1
echo "BrawlOnlineCore matches: core/ tree $want, $n manifest files"
