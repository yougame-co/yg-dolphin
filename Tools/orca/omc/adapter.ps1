# Drives this build for the Open Match Contract's conformance kit:
#
#   omc kit Tools\orca\omc\adapter.cmd match.omr
#
# Set these first. Each command boots its own copy, muted, with a new user folder; it writes to
# neither the disc nor the card.
#
#   OMC_ORCA      DolphinNoGUI.exe
#   OMC_DISC      Brawl (USA, revision 2)
#   OMC_CARD      the Project+ SD card image
#   OMC_LAUNCHER  Project+ Netplay Launcher.dol
#   OMC_LOGS      optional: keeps each run's log there

$ErrorActionPreference = 'Stop'
$command, $rest = $args

function Full($path) { $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($path) }

# Exit code 0 when the build wrote its result.
function Play([string]$name, [string]$out, [hashtable]$settings) {
  foreach ($v in 'OMC_ORCA', 'OMC_DISC', 'OMC_CARD', 'OMC_LAUNCHER') {
    if (-not (Test-Path -LiteralPath ([Environment]::GetEnvironmentVariable($v)))) { throw "$v is not a file" }
  }
  $user = Join-Path ([IO.Path]::GetTempPath()) "omc-orca-$PID-$name"
  New-Item -ItemType Directory -Force $user | Out-Null
  $out = Full $out
  Remove-Item -LiteralPath $out -ErrorAction SilentlyContinue
  $start = New-Object Diagnostics.ProcessStartInfo $env:OMC_ORCA
  $start.UseShellExecute = $false
  $start.WorkingDirectory = Split-Path $env:OMC_ORCA
  $start.Arguments = @('-p win32', '-v D3D11', "-u `"$user`"",
    '-C "Dolphin.DSP.Backend=No Audio Output"', '-C Dolphin.Interface.UsePanicHandlers=False',
    '-C Dolphin.Display.Fullscreen=False', '-C SYSCONF.IPL.AR=True',
    '-C Logger.Options.WriteToFile=True', '-C Logger.Options.Verbosity=4', '-C Logger.Logs.ROLLBACK=True',
    '-C Dolphin.Core.WiiSDCard=True', '-C Dolphin.Core.WiiSDCardAllowWrites=False',
    '-C Dolphin.Core.WiiSDCardEnableFolderSync=False',
    "-C `"Dolphin.General.WiiSDCardPath=$env:OMC_CARD`"", "-C `"Dolphin.Core.DefaultISO=$env:OMC_DISC`"",
    "-e `"$env:OMC_LAUNCHER`"") -join ' '
  $settings += @{ OMC_OUT = $out; ORCA_SESSION = '1'; ORCA_PROFILE = 'PPLUS321'; YG_INPUT = "$PSScriptRoot\menus.txt" }
  foreach ($key in $settings.Keys) { $start.EnvironmentVariables[$key] = $settings[$key] }
  $game = [Diagnostics.Process]::Start($start)
  try { $game.WaitForExit() } finally { if (-not $game.HasExited) { $game.Kill() } }
  $log = "$user\Logs\dolphin.log"
  if (Test-Path -LiteralPath $log) {
    Select-String -LiteralPath $log -Pattern 'omc:' | ForEach-Object { $_.Line }
    if ($env:OMC_LOGS) { Copy-Item -LiteralPath $log (Join-Path $env:OMC_LOGS "$name-$PID.log") }
  }
  Remove-Item -LiteralPath $user -Recurse -Force -ErrorAction SilentlyContinue
  "$name exited $($game.ExitCode)"
  $script:failed = $script:failed -or $game.ExitCode -ne 0 -or -not (Test-Path -LiteralPath $out)
}

$failed = $false
switch ($command) {
  'replay' {
    for ($i = 0; $i -lt $rest.Count; $i += 2) {
      Play "replay$i" $rest[$i + 1] @{ OMC_REPLAY = (Full $rest[$i]) }
    }
  }
  'join' { Play 'join' $rest[3] @{ OMC_JOIN = $rest[0]; OMC_RECORD = (Full $rest[1]); OMC_PORT = $rest[2] } }
  # Not the kit's: hosts a match on a port. The log has the join code.
  'host' { Play 'host' $rest[3] @{ OMC_HOST = $rest[0]; OMC_RECORD = (Full $rest[1]); OMC_PORT = $rest[2] } }
  'fp' { Play 'fp' $rest[1] @{ OMC_FP = (Full $rest[0]) } }
  default { exit 77 }  # the kit's word for "can't yet"
}
exit [int]$failed
