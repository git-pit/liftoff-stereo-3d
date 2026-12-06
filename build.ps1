<#
.SYNOPSIS
  Builds Liftoff Stereo 3D (BepInEx plugin + OpenXR API layer) and optionally installs it.

.EXAMPLE
  .\build.ps1             # build and test into .\dist
  .\build.ps1 -Install    # build, test, then install BepInEx and the plugin into the game
  .\build.ps1 -Uninstall  # remove the plugin, and BepInEx if no other mod uses it, from the game
#>
param(
    [switch]$Install,
    [switch]$Uninstall,
    [string]$GameDir = 'C:\Program Files (x86)\Steam\steamapps\common\Liftoff'
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$managed = Join-Path $GameDir 'Liftoff_Data\Managed'
$bepinex = Join-Path $root 'vendor\BepInEx_5.4.23.5'
$pluginInstallDir = Join-Path $GameDir 'BepInEx\plugins\LiftoffStereo3D'
$bepinexFiles = @('winhttp.dll', 'doorstop_config.ini', '.doorstop_version', 'changelog.txt')
# Unity graphics jobs move most of the per-eye render work off the main thread (stereo needs it for 90 fps).
$bootConfig = Join-Path $GameDir 'Liftoff_Data\boot.config'
$graphicsJobsLine = 'gfx-enable-gfx-jobs=1'

# Checked for -Uninstall too, so a wrong -GameDir can't delete another game's BepInEx.
if (-not (Test-Path (Join-Path $managed 'Assembly-CSharp.dll'))) { throw "Liftoff not found at $GameDir (use -GameDir)." }

if ($Uninstall) {
    if (Get-Process Liftoff -ErrorAction SilentlyContinue) { throw 'Close Liftoff first.' }
    $gameBepInEx = Join-Path $GameDir 'BepInEx'
    $ours = @($pluginInstallDir, (Join-Path $gameBepInEx 'config\local.liftoff.stereo3d.cfg'), (Join-Path $gameBepInEx 'stereo3d-snapshot.png'))
    foreach ($p in $ours) {
        if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Recurse -Force }
    }
    # BepInEx itself goes only if no other mod still uses it (their files and configs would go with it).
    $modDirs = @('plugins', 'patchers') | ForEach-Object { Join-Path $gameBepInEx $_ } | Where-Object { Test-Path -LiteralPath $_ }
    $otherMods = @($modDirs | ForEach-Object { Get-ChildItem -LiteralPath $_ -Recurse -File -Force })
    if ($otherMods.Count -eq 0) {
        foreach ($f in $bepinexFiles) {
            $p = Join-Path $GameDir $f
            if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Force }
        }
        if (Test-Path -LiteralPath $gameBepInEx) { Remove-Item -LiteralPath $gameBepInEx -Recurse -Force }
        $removed = 'Liftoff Stereo 3D and BepInEx'
    } else {
        Write-Host "Other BepInEx mods found in $gameBepInEx ($($otherMods.Count) files); BepInEx stays installed."
        $removed = 'Liftoff Stereo 3D'
    }
    if (Test-Path $bootConfig) {
        $lines = @(Get-Content $bootConfig | Where-Object { $_ -ne $graphicsJobsLine })
        [System.IO.File]::WriteAllLines($bootConfig, [string[]]$lines)
    }
    Write-Host "Removed $removed from the game, and switched graphics jobs back off."
    return
}

$dist = Join-Path $root 'dist\LiftoffStereo3D'
$buildDir = Join-Path $root 'build'
New-Item -ItemType Directory -Force $dist, "$buildDir\layer", "$buildDir\plugin" | Out-Null

# ---- OpenXR layer (C++, MSVC) ----
$vswhere = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) { throw 'Visual Studio C++ build tools not found.' }
$vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat'
$layerSrc = Join-Path $root 'src\Layer'
$layerOut = Join-Path $buildDir 'layer'
$cmd = "`"$vcvars`" >nul && cd /d `"$layerOut`" && " +
       "cl /nologo /std:c++17 /O2 /W4 /EHsc /MT /LD `"$layerSrc\stereo_layer.cpp`" `"$layerSrc\eye_swapchains.cpp`" `"$layerSrc\gpu_timing.cpp`" /Fe:LiftoffStereo3DLayer.dll /link /NOLOGO && " +
       "cl /nologo /std:c++17 /W4 /EHsc /MT /D_CRT_SECURE_NO_WARNINGS `"$layerSrc\test_layer.cpp`" `"$layerSrc\gpu_timing.cpp`" /Fe:test_layer.exe /link /NOLOGO"
# vcvars writes harmless notes to stderr; only the exit code decides success.
$ErrorActionPreference = 'Continue'
cmd /c "$cmd 2>&1"
$ErrorActionPreference = 'Stop'
if ($LASTEXITCODE -ne 0) { throw 'Building the OpenXR layer failed.' }

Write-Host '--- layer tests ---'
& (Join-Path $layerOut 'test_layer.exe') (Join-Path $layerOut 'LiftoffStereo3DLayer.dll')
if ($LASTEXITCODE -ne 0) { throw 'Layer tests failed.' }

# ---- BepInEx plugin (C#, Roslyn from the .NET SDK, against the game's own assemblies) ----
$sdk = (& dotnet --list-sdks | Select-Object -Last 1) -replace '^(\S+) \[(.+)\]$', '$2\$1'
$csc = Join-Path $sdk 'Roslyn\bincore\csc.dll'
if (-not (Test-Path $csc)) { throw "csc.dll not found at $csc" }
$refs = @(
    'mscorlib.dll', 'netstandard.dll', 'System.dll', 'System.Core.dll',
    'UnityEngine.dll', 'UnityEngine.CoreModule.dll', 'UnityEngine.UI.dll', 'UnityEngine.UIModule.dll',
    'UnityEngine.ScreenCaptureModule.dll', 'UnityEngine.InputLegacyModule.dll', 'UnityEngine.TextRenderingModule.dll',
    'UnityEngine.IMGUIModule.dll', 'UnityEngine.ImageConversionModule.dll', 'UnityEngine.PhysicsModule.dll', 'Unity.TextMeshPro.dll', 'Assembly-CSharp.dll'
) | ForEach-Object { '-r:' + (Join-Path $managed $_) }
$refs += '-r:' + (Join-Path $bepinex 'BepInEx\core\BepInEx.dll')
$refs += '-r:' + (Join-Path $bepinex 'BepInEx\core\0Harmony.dll')
$sources = Get-ChildItem (Join-Path $root 'src\Plugin') -Filter *.cs | ForEach-Object { $_.FullName }
$pluginDll = Join-Path $buildDir 'plugin\LiftoffStereo3D.dll'
& dotnet $csc -nologo -noconfig -nostdlib -target:library -langversion:9 -optimize -deterministic -warnaserror+ `
    "-out:$pluginDll" @refs @sources
if ($LASTEXITCODE -ne 0) { throw 'Building the plugin failed.' }

Copy-Item -Force $pluginDll, (Join-Path $layerOut 'LiftoffStereo3DLayer.dll'), (Join-Path $layerSrc 'XR_APILAYER_LIFTOFF_stereo3d.json') $dist
Write-Host "Built into $dist"

if ($Install) {
    if (Get-Process Liftoff -ErrorAction SilentlyContinue) { throw 'Close Liftoff before installing.' }
    foreach ($f in $bepinexFiles) { Copy-Item -Force (Join-Path $bepinex $f) $GameDir }
    $gameCore = Join-Path $GameDir 'BepInEx\core'
    New-Item -ItemType Directory -Force $gameCore, (Join-Path $GameDir 'BepInEx\config') | Out-Null
    Copy-Item -Force (Join-Path $bepinex 'BepInEx\core\*') $gameCore
    # Keep an existing BepInEx.cfg; a fresh one must hide the manager object or Liftoff destroys plugins.
    $cfg = Join-Path $GameDir 'BepInEx\config\BepInEx.cfg'
    if (-not (Test-Path $cfg)) { Copy-Item (Join-Path $bepinex 'BepInEx\config\BepInEx.cfg') $cfg }
    if (-not (Select-String -Path $cfg -Pattern '^HideManagerGameObject = true' -Quiet)) {
        Write-Warning "Set HideManagerGameObject = true in $cfg, or Liftoff will destroy the plugin."
    }
    New-Item -ItemType Directory -Force $pluginInstallDir | Out-Null
    Copy-Item -Force (Join-Path $dist '*') $pluginInstallDir
    if (Test-Path $bootConfig) {
        $lines = @(Get-Content $bootConfig)
        $jobsLines = @($lines | Where-Object { $_ -match '^gfx-enable-gfx-jobs=' })
        if ($jobsLines.Count -eq 0) {
            [System.IO.File]::WriteAllLines($bootConfig, [string[]]($lines + $graphicsJobsLine))
            Write-Host 'Enabled Unity graphics jobs in Liftoff_Data\boot.config.'
        } elseif ($jobsLines -notcontains $graphicsJobsLine) {
            # A second, conflicting key would leave the result up to Unity's parser.
            Write-Warning "$bootConfig sets graphics jobs itself ($($jobsLines -join ', ')); left unchanged. Stereo 3D needs $graphicsJobsLine for 90 fps."
        }
    } else {
        Write-Warning "$bootConfig not found; graphics jobs stay off and stereo 3D will need lower detail for 90 fps."
    }
    Write-Host "Installed into $GameDir"
}
