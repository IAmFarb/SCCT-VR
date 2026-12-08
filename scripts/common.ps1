# Shared paths for the SCCT-VR scripts.
$GameDir    = 'C:\Program Files (x86)\Ubisoft\Ubisoft Game Launcher\games\Splinter Cell Chaos Theory'
$SystemDir  = Join-Path $GameDir 'System'
$DataDir    = Join-Path $SystemDir 'SCCTVR'
$BackupDir  = 'D:\SCCT-VR-backup\game-v1.05-clean-2026-10-26'
$ProjectDir = Split-Path $PSScriptRoot -Parent
$ExeSha256  = '78898D3946381360BB0E14DC672E24F371624998C5E59E853CF44499AA7B5905'
$Receipt    = Join-Path $DataDir 'install.json'

function Assert-GameClosed {
  if (Get-Process splintercell3 -ErrorAction SilentlyContinue) {
    throw 'Splinter Cell: Chaos Theory is running. Close the game first.'
  }
}
