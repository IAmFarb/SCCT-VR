# Removes the mod and checks the game against the clean backup.
#   -KeepLogs  copies SCCTVR\*.log into docs\playtests\logs\ first (default on)
#   -Full      hash-compares the whole install (~1 minute), not just System\
param([switch]$Full, [bool]$KeepLogs = $true)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\common.ps1"
Assert-GameClosed

$target = Join-Path $SystemDir 'd3d9.dll'
if (Test-Path $target) {
  if (-not (Test-Path $Receipt)) { throw "System\d3d9.dll isn't ours (no install receipt). Not touching it." }
  $expected = (Get-Content $Receipt -Raw | ConvertFrom-Json).d3d9_sha256
  if ((Get-FileHash $target).Hash -ne $expected) { throw 'System\d3d9.dll changed since install. Not touching it.' }
}
if ($KeepLogs -and (Test-Path $DataDir)) {
  $logs = Join-Path $ProjectDir ('docs\playtests\logs\' + (Get-Date -Format 'yyyy-MM-dd_HHmmss'))
  $found = Get-ChildItem $DataDir -Filter '*.log' -ErrorAction SilentlyContinue
  if ($found) { New-Item -ItemType Directory -Force $logs | Out-Null; $found | Copy-Item -Destination $logs; Write-Output "Logs saved to $logs" }
}
if (Test-Path $target) { Remove-Item $target -Force }
if (Test-Path $DataDir) { Remove-Item $DataDir -Recurse -Force }
Write-Output 'Mod files removed.'

# Restore check against the clean backup.
$scope = if ($Full) { '' } else { 'System' }
$live = Join-Path $GameDir $scope
$base = Join-Path $BackupDir $scope
function Hashes($root) {
  $h = @{}
  Get-ChildItem $root -Recurse -File | ForEach-Object { $h[$_.FullName.Substring($root.Length)] = (Get-FileHash $_.FullName -Algorithm MD5).Hash }
  $h
}
$a = Hashes $base; $b = Hashes $live
$extra   = $b.Keys | Where-Object { -not $a.ContainsKey($_) }
$missing = $a.Keys | Where-Object { -not $b.ContainsKey($_) }
$changed = $a.Keys | Where-Object { $b.ContainsKey($_) -and $a[$_] -ne $b[$_] }
# The game itself rewrites its .ini files and logs while playing; that's not the mod.
$gameOwned = { param($p) $p -match '\.(ini|log)$' }
$modCaused = @($extra) + @($missing) + @($changed) | Where-Object { $_ -and -not (& $gameOwned $_) }
foreach ($p in @($changed) + @($extra) | Where-Object { $_ -and (& $gameOwned $_) }) { Write-Output "  (game-written, expected) $p" }
if ($modCaused) {
  Write-Output 'NOT STOCK. Differences from the clean backup:'
  $extra   | Where-Object { $_ -and -not (& $gameOwned $_) } | ForEach-Object { "  extra    $_" }
  $missing | Where-Object { $_ -and -not (& $gameOwned $_) } | ForEach-Object { "  missing  $_" }
  $changed | Where-Object { $_ -and -not (& $gameOwned $_) } | ForEach-Object { "  changed  $_" }
  exit 1
}
Write-Output ("STOCK: {0} matches the clean backup ({1} files compared)." -f ($(if ($Full) { 'whole install' } else { 'System folder' })), $a.Count)
