# Turns safe mode on or off. Safe mode = the mod steps aside and the game runs flat.
# Same effect as creating or deleting the file System\SCCTVR\SAFE_MODE by hand.
param([Parameter(Mandatory)] [ValidateSet('on', 'off')] [string]$State)
. "$PSScriptRoot\common.ps1"
$flag = Join-Path $DataDir 'SAFE_MODE'
if ($State -eq 'on') {
  New-Item -ItemType Directory -Force $DataDir | Out-Null
  Set-Content $flag 'Delete this file to turn the VR mod back on.'
  Write-Output 'Safe mode ON: next launch runs flat.'
} else {
  Remove-Item $flag -ErrorAction SilentlyContinue
  Write-Output 'Safe mode OFF: next launch loads the mod.'
}
