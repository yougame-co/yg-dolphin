# Read-only. Only a fleet net-cut with a single permitted stand-in may run these seats.
param([ipaddress]$Server, [int]$Seconds)
$ErrorActionPreference = 'Stop'
if ([Diagnostics.Process]::GetCurrentProcess().SessionId -ne 0) { exit 1 }
if (Test-Path "$HOME\yougame-bo-her-servers.txt") { exit 2 }
if (@(Get-NetFirewallProfile | Where-Object Enabled -ne 'True').Count) { exit 3 }
$rules = @(Get-NetFirewallRule -PolicyStore ActiveStore -Group 'YouGame net-cut')
if ($rules.Count -ne 6) { exit 4 }
foreach ($label in 'internet','dns tcp','dns udp','host tcp','host udp','host icmp') {
  $r = @($rules | Where-Object DisplayName -eq "YouGame net-cut $label")
  if ($r.Count -ne 1 -or $r[0].Enabled -ne 'True' -or $r[0].Action -ne 'Block' -or
      $r[0].Direction -ne 'Outbound') { exit 5 }
  if ($label -like 'host *') {
    $remote = @(($r[0] | Get-NetFirewallAddressFilter).RemoteAddress)
    if ($remote.Count -ne 1 -or $remote[0] -ne $Server.IPAddressToString) { exit 6 }
  }
  if (($label -eq 'host tcp' -and $r[0].Description -ne '8080') -or
      ($label -eq 'host udp' -and $r[0].Description -ne '43113')) { exit 7 }
}
$expiry = (Get-ScheduledTaskInfo -TaskName YouGameNetCutRestore).NextRunTime
if ($expiry -lt (Get-Date).AddSeconds($Seconds + 30)) { exit 8 }
exit 0
