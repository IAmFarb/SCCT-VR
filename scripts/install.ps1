# Installs the mod into the game's System folder. Touches only files the mod owns:
#   System\d3d9.dll and System\SCCTVR\ (settings, logs, flag files).
# Never modifies splintercell3.exe or Ubisoft Connect files.
param([ValidateSet('Release', 'Debug')] [string]$Config = 'Release')
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\common.ps1"
Assert-GameClosed

$dll = Join-Path $ProjectDir "build\x86\$Config\d3d9.dll"
if (-not (Test-Path $dll)) { throw "No build at $dll. Run scripts\build.cmd first." }
if ((Get-FileHash (Join-Path $SystemDir 'splintercell3.exe')).Hash -ne $ExeSha256) {
  throw 'splintercell3.exe is not the v1.05 build this mod targets. Not installing.'
}

# Don't overwrite someone else's d3d9.dll (another mod or wrapper).
$target = Join-Path $SystemDir 'd3d9.dll'
if ((Test-Path $target) -and -not (Test-Path $Receipt)) {
  throw "A d3d9.dll that isn't ours is already in System. Move it out (or tell Claude what it is) first."
}

New-Item -ItemType Directory -Force $DataDir | Out-Null
Copy-Item $dll $target -Force
Copy-Item (Join-Path $ProjectDir 'config\schema.json') $DataDir -Force
Copy-Item (Join-Path $ProjectDir 'config\defaults.json') $DataDir -Force
Copy-Item (Join-Path $ProjectDir 'config\bindings.json') $DataDir -Force
$SimDir = Join-Path $DataDir 'sim'
New-Item -ItemType Directory -Force $SimDir | Out-Null
Copy-Item (Join-Path $ProjectDir 'docs\playtests\sim\*.json') $SimDir -Force  # Desktop simulator scripts
$MarkerDir = Join-Path $DataDir 'markers'
New-Item -ItemType Directory -Force $MarkerDir | Out-Null
Copy-Item (Join-Path $ProjectDir 'assets\markers\*.png') $MarkerDir -Force  # Interaction marker logo (Stage 5)
# 8h: the desktop hand tool (fingers and item placement, live), with a desktop shortcut.
$handTool = Join-Path $ProjectDir "build\x86\$Config\SCCTVR-HandTool.exe"
if (Test-Path $handTool) {
  Copy-Item $handTool $DataDir -Force
  Copy-Item (Join-Path $ProjectDir 'tools\editor\editor.html') $DataDir -Force  # 8h: the 3D hand editor page
  try {
    $lnk = (New-Object -ComObject WScript.Shell).CreateShortcut((Join-Path ([Environment]::GetFolderPath('Desktop')) 'SCCT-VR Hand Tool.lnk'))
    $lnk.TargetPath = Join-Path $DataDir 'SCCTVR-HandTool.exe'
    $lnk.WorkingDirectory = $DataDir
    $lnk.Save()
  } catch { Write-Output "Hand tool installed, but the desktop shortcut couldn't be made: $_" }
}
$user = Join-Path $DataDir 'user.json'
if (-not (Test-Path $user)) {
  # Personal overrides; edit while the game runs and they reload live.
  Set-Content $user -Encoding utf8 -Value @'
{
  "$comment": "Your personal settings. Anything here overrides defaults.json. Saved changes reload while the game runs.",
  "profile": "slick",
  "diag.log_level": "debug"
}
'@
}

@{ installed = (Get-Date).ToString('s'); config = $Config; d3d9_sha256 = (Get-FileHash $target).Hash } |
  ConvertTo-Json | Set-Content $Receipt -Encoding utf8
Write-Output "Installed SCCT-VR ($Config) into $SystemDir"
Write-Output "Settings and log: $DataDir"
