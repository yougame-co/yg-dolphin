#!/bin/bash
# The macOS (and Linux) twin of adapter.cmd / adapter.ps1: drives this build for the Open Match
# Contract's conformance kit:
#
#   omc kit Tools/orca/omc/adapter.sh match.omr
#
# Same commands, arguments, settings and exit codes as adapter.ps1. Set these first. Each command
# boots its own copy, muted, with a new user folder; it writes to neither the disc nor the card.
#
#   OMC_ORCA      DolphinNoGUI (on a Mac: ".../YG Dolphin.app/Contents/MacOS/Orca", the NoGUI
#                 frontend the Mac artifact ships)
#   OMC_DISC      Brawl (USA, revision 2)
#   OMC_CARD      the Project+ SD card image
#   OMC_LAUNCHER  Project+ Netplay Launcher.dol
#   OMC_LOGS      optional: keeps each run's log there
#   OMC_VIDEO     optional: the video backend. Default: Metal on a Mac, OGL elsewhere. Null runs
#                 without a GPU (headless platform, no window); use it only where a replay is known to
#                 hold the same under Null as under a real backend.
#   OMC_PROOF     optional, passed through like every other variable: 1 also proves every frame's
#                 fighter memory (the kit's callers on a test system set it).
#
# Written for bash 3.2 (macOS's /bin/bash).

here=$(cd "$(dirname "$0")" && pwd)
command=$1
[ $# -gt 0 ] && shift

full() {
  case $1 in
    /*) printf '%s\n' "$1" ;;
    *) printf '%s\n' "$PWD/$1" ;;
  esac
}

failed=0

# play <name> <out> [KEY=VALUE ...]: exit code 0 when the build wrote its result.
play() {
  local name=$1 out=$2
  shift 2
  local v
  for v in OMC_ORCA OMC_DISC OMC_CARD OMC_LAUNCHER; do
    if [ ! -f "${!v}" ]; then
      echo "$v is not a file" >&2
      exit 1
    fi
  done

  local video=${OMC_VIDEO:-}
  local platform
  if [ -z "$video" ]; then
    if [ "$(uname -s)" = Darwin ]; then video=Metal; else video=OGL; fi
  fi
  if [ "$video" = Null ]; then
    platform=headless
  elif [ "$(uname -s)" = Darwin ]; then
    platform=macos
  else
    platform=x11
  fi

  local user="${TMPDIR:-/tmp}"
  user="${user%/}/omc-orca-$$-$name"
  mkdir -p "$user"
  out=$(full "$out")
  rm -f "$out"

  (
    cd "$(dirname "$OMC_ORCA")" || exit 1
    # Scripts accept only the explicit fixture, not a parent launch or desktop session.
    local -a isolate=()
    if [ "$command" = script ]; then
      isolate=(-i "HOME=$user" "YOUGAME_DATA=$user" ORCA_NO_LOCAL_INPUT=1 "YG_VCLOCK_PORT=$YG_VCLOCK_PORT")
    fi
    exec env "${isolate[@]}" "OMC_OUT=$out" ORCA_SESSION=1 ORCA_PROFILE=PPLUS321 "YG_INPUT=$here/menus.txt" "$@" \
      "$OMC_ORCA" -p "$platform" -v "$video" -u "$user" \
      -C "Dolphin.DSP.Backend=No Audio Output" -C Dolphin.Interface.UsePanicHandlers=False \
      -C Dolphin.Display.Fullscreen=False -C SYSCONF.IPL.AR=True \
      -C Logger.Options.WriteToFile=True -C Logger.Options.Verbosity=4 -C Logger.Logs.ROLLBACK=True \
      -C Dolphin.Core.WiiSDCard=True -C Dolphin.Core.WiiSDCardAllowWrites=False \
      -C Dolphin.Core.WiiSDCardEnableFolderSync=False \
      -C "Dolphin.General.WiiSDCardPath=$OMC_CARD" -C "Dolphin.Core.DefaultISO=$OMC_DISC" \
      -e "$OMC_LAUNCHER"
  ) &
  local game=$!
  trap 'kill "$game" 2>/dev/null' INT TERM
  wait "$game"
  local code=$?
  trap - INT TERM

  local log="$user/Logs/dolphin.log"
  if [ -f "$log" ]; then
    grep -E 'omc1?:' "$log"
    if [ -n "${OMC_LOGS:-}" ]; then cp "$log" "$OMC_LOGS/$name-$$.log"; fi
  fi
  rm -rf "$user"
  echo "$name exited $code"
  if [ "$code" -ne 0 ] || [ ! -f "$out" ]; then failed=1; fi
}

case $command in
  replay)
    i=0
    while [ $# -ge 2 ]; do
      play "replay$i" "$2" "OMC_REPLAY=$(full "$1")"
      shift 2
      i=$((i + 2))
    done
    ;;
  # Offline tests only. Even a build without the test signer must fail closed.
  script)
    case "$1" in
      OMC1) role=OMC_WIRE=OMC1 ;;
      OMC0) if [ "$2" = 0 ]; then role=OMC_HOST=virtual; else role=OMC_JOIN=virtual; fi ;;
      *) exit 77 ;;
    esac
    play "script$2" "$3" YG_VCLOCK=1 YOUGAME_AGENT_TEST=1 OMC_OWN_FP=1 OMC_DELAY=0 \
      "$role" "OMC_PORT=$2" "YG_VCLOCK_SCRIPT=$4" "YG_VCLOCK_SEED=$5" \
      "YG_VCLOCK_LAST=$6" "YG_VCLOCK_DROP=$7"
    ;;
  join) play join "$4" "OMC_JOIN=$1" "OMC_RECORD=$(full "$2")" "OMC_PORT=$3" ;;
  # Not the kit's: hosts a match on a port. The log has the join code.
  host) play host "$4" "OMC_HOST=$1" "OMC_RECORD=$(full "$2")" "OMC_PORT=$3" ;;
  fp) play fp "$2" "OMC_FP=$(full "$1")" ;;
  *) exit 77 ;; # the kit's word for "can't yet"
esac
exit $failed
