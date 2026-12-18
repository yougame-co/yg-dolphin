#!/bin/bash
# Offline only: fake sites, fake app and C ABI/loader; no real platform is instantiated.
set -e
# Runs from the online folder: in YouGame's repo the link sources are desktop/native/link/src, in a
# bundle (yougame-co/yougame-native) they are vendor/link.
cd "$(dirname "$0")/.."
N=.; if [ -d vendor/link ]; then L=vendor/link; else L=../../../desktop/native/link/src; fi
O=$(mktemp -d "$PWD/tests/build.XXXXXX"); trap 'rm -rf "$O"' EXIT
export TMPDIR="$O"
export CLANG_MODULE_CACHE_PATH="$O/module-cache"
flags=()
if [ "${YGONLINE_SANITIZE:-0}" = 1 ]; then flags=(-fsanitize=address,undefined -g -fno-omit-frame-pointer); fi
cc "${flags[@]}" -std=c99 -fPIC -fvisibility=hidden -I $N/third_party/monocypher -I $N/third_party/omc/include -c $N/third_party/monocypher/monocypher.c -o "$O/mono.o"
cc "${flags[@]}" -std=c99 -fPIC -fvisibility=hidden -I $N/third_party/monocypher -I $N/third_party/omc/include -c $N/third_party/monocypher/monocypher-ed25519.c -o "$O/ed.o"
cc "${flags[@]}" -std=c99 -fPIC -fvisibility=hidden -I $N/third_party/omc/include -c $N/third_party/omc/room_relay.c -o "$O/room_relay.o"
objects=("$O/mono.o" "$O/ed.o" "$O/room_relay.o")
for src in "$N"/src/{host,receipts,rooms,together,links,player_key,match,match_link,replays}.cpp "$L/json.cpp"; do
  obj="$O/$(basename "${src%.cpp}").o"
  c++ "${flags[@]}" -std=c++17 -Wall -Wextra -fPIC -fvisibility=hidden -I $N/src -I $N/third_party/monocypher -I $N/third_party/omc/include -I $L -c "$src" -o "$obj"
  objects+=("$obj")
done
for t in host rooms together player_key match guest runtime faults receipts; do
  c++ "${flags[@]}" -std=c++17 -Wall -Wextra -I $N/src -I $N/.. -I $N/third_party/monocypher -I $N/third_party/omc/include -I $L "$N/tests/${t}_test.cpp" "${objects[@]}" -pthread -o "$O/$t"
  "$O/$t"
done
# The actual POSIX replay file operations, with no networking or credential-store implementation.
c++ "${flags[@]}" -std=c++17 -Wall -Wextra -DYGONLINE_REPLAY_FILES_ONLY -I $N/src -I $L -c "$N/src/posix.cpp" -o "$O/replay_files.o"
c++ "${flags[@]}" -std=c++17 -Wall -Wextra -I $N/src -I $L "$N/tests/replays_test.cpp" "$O/replay_files.o" "${objects[@]}" -pthread -o "$O/replays"
"$O/replays"
if [ "$(uname -s)" = Darwin ]; then
  shared=(-dynamiclib); library=libyougame_online.dylib; dl=()
else
  shared=(-shared); library=libyougame_online.so; dl=(-ldl)
fi
c++ "${flags[@]}" -std=c++17 -Wall -Wextra -fPIC -fvisibility=hidden -I $N/src -I $N/.. -I $L -I $N/third_party/monocypher -I $N/third_party/omc/include \
  "${shared[@]}" "$N/src/online.cpp" "$N/tests/api_platform.cpp" "${objects[@]}" -pthread "${dl[@]}" -o "$O/$library"
cc "${flags[@]}" -std=c99 -Wall -Wextra -pedantic -I $N -I $N/.. "$N/tests/api_test.c" "${dl[@]}" -o "$O/api_test"
"$O/api_test"
# The stdio relay (yg_host relay): a game the app started sends the library's Find through its own stdio.
mkdir "$O/relay"
c++ "${flags[@]}" -std=c++17 -Wall -Wextra -fPIC -fvisibility=hidden -I $N/src -I $N/.. -I $L -I $N/third_party/monocypher -I $N/third_party/omc/include \
  "${shared[@]}" "$N/src/online.cpp" "$N/tests/relay_platform.cpp" "${objects[@]}" -pthread "${dl[@]}" -o "$O/relay/$library"
cc "${flags[@]}" -std=c99 -Wall -Wextra -I $N -I $N/.. "$N/tests/relay_test.c" "${dl[@]}" -pthread -o "$O/relay/relay_test"
"$O/relay/relay_test"
mv "$O/$library" "$O/$library.hidden"
"$O/api_test" absent
