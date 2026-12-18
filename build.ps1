# build.ps1 [-Preset msvc-debug] [-NoTest]: configure, build and run the unit
# tests inside the VS 2022 Build Tools environment.
#
# On this machine vcvars does not find the Windows SDK in the registry, so the
# SDK's include, lib and bin folders are added here (newest SDK installed).
#
# build.local.cfg beside this script, if present, holds NAME=value cache variables
# for this machine. They are passed to the configure step and then checked back
# against the CMake cache: a configure that silently drops one (which is what
# happened to LARP_AGILITY_INCLUDE_DIR and LARP_AVX2 across the t15 merge, where
# the build still compiled and every unit test passed while the binary lost the
# Agility preview path and /arch:AVX2) stops the build here instead.
param([string]$Preset = 'msvc-debug', [switch]$NoTest)
$ErrorActionPreference = 'Stop'
$repo = $PSScriptRoot
$installer = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer"
$env:PATH = "$installer;$env:PATH"
$vs = & "$installer\vswhere.exe" -latest -products * -property installationPath
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'

$kits = "${env:ProgramFiles(x86)}\Windows Kits\10"
$sdk = (Get-ChildItem "$kits\Include" -Directory | Where-Object { Test-Path "$($_.FullName)\ucrt" } |
        Sort-Object { [version]$_.Name } | Select-Object -Last 1).Name
$inc = 'ucrt', 'um', 'shared', 'winrt', 'cppwinrt' | ForEach-Object { "$kits\Include\$sdk\$_" }
$lib = 'ucrt', 'um' | ForEach-Object { "$kits\Lib\$sdk\$_\x64" }

# ---- this machine's cache variables, and the check that they survived ----
$local = @()
$localFile = Join-Path $repo 'build.local.cfg'
if (Test-Path -LiteralPath $localFile) {
    foreach ($line in Get-Content -LiteralPath $localFile) {
        $t = $line.Trim()
        if (-not $t -or $t.StartsWith('#')) { continue }
        $k, $v = $t -split '=', 2
        if ($null -ne $v) { $local += ,@($k.Trim(), $v.Trim()) }
    }
}
$defs = ($local | ForEach-Object { "-D$($_[0])=$($_[1])" }) -join ' '

# Where the preset puts its cache, so the check below reads the right file.
$presets = Get-Content -LiteralPath (Join-Path $repo 'CMakePresets.json') -Raw | ConvertFrom-Json
$cfg = $presets.configurePresets | Where-Object { $_.name -eq $Preset }
if (-not $cfg) { throw "no configure preset named $Preset" }
$buildDir = $cfg.binaryDir.Replace('${sourceDir}', $repo.Replace('\', '/'))

$cmd = "`"$vcvars`" >nul && set `"INCLUDE=!INCLUDE!;$($inc -join ';')`" && set `"LIB=!LIB!;$($lib -join ';')`" && " +
       "set `"PATH=$kits\bin\$sdk\x64;!PATH!`" && cmake --preset $Preset $defs >nul && cmake --build --preset $Preset"
if (-not $NoTest) { $cmd += " && ctest --preset $Preset" }
cmd /v:on /c $cmd
$rc = $LASTEXITCODE
if ($rc -ne 0) { exit $rc }

# The configure step is what drops variables, so check right after the build: the
# cache must say what build.local.cfg said it would.
$cacheFile = Join-Path $buildDir 'CMakeCache.txt'
$missing = @()
if ($local.Count) {
    if (-not (Test-Path -LiteralPath $cacheFile)) { throw "no CMake cache at $cacheFile after configure" }
    $cache = @{}
    foreach ($line in Get-Content -LiteralPath $cacheFile) {
        if ($line -match '^([A-Za-z0-9_]+):[A-Za-z]+=(.*)$') { $cache[$matches[1]] = $matches[2] }
    }
    foreach ($kv in $local) {
        if (-not $cache.ContainsKey($kv[0]) -or $cache[$kv[0]] -ne $kv[1]) {
            $got = if ($cache.ContainsKey($kv[0])) { $cache[$kv[0]] } else { '<absent>' }
            $missing += "  $($kv[0]): wanted '$($kv[1])', the cache holds '$got'"
        }
    }
    if ($missing.Count) {
        throw (@("build.local.cfg variables the configure step did not apply ($Preset):") + $missing) -join "`n"
    }
    Write-Host "build.local.cfg: $($local.Count) machine variables confirmed in the cache" -ForegroundColor Green
}

# The cache holding a flag is not the same as the compiler using it: an option that
# only feeds target_compile_options can be set and still reach nothing, which is how
# LARP_AVX2=OFF read as a clean cache entry. So check the lines the compiler ran.
$cc = Join-Path $buildDir 'compile_commands.json'
if (Test-Path -LiteralPath $cc) {
    $ccText = Get-Content -LiteralPath $cc -Raw
    foreach ($kv in $local) {
        switch ($kv[0]) {
            'LARP_AVX2' {
                if ($kv[1] -eq 'ON') {
                    $n = ([regex]::Matches($ccText, '/arch:AVX2')).Count
                    # Third-party opus carries three AVX2 files of its own, so "more than
                    # three" is what says our five targets got the flag.
                    if ($n -le 3) { throw "LARP_AVX2=ON but compile_commands.json has $n /arch:AVX2 lines" }
                    Write-Host "LARP_AVX2: /arch:AVX2 on $n compile lines" -ForegroundColor Green
                }
            }
            'LARP_AGILITY_INCLUDE_DIR' {
                if ($kv[1] -and $ccText -notmatch 'agility') {
                    throw "LARP_AGILITY_INCLUDE_DIR set but no compile line includes it: the Agility preview " +
                          "headers are not on the include path, so DIRECT3D_PREVIEW_BUILD is undefined and " +
                          "D3D12EnableExperimentalFeatures is compiled out of the binary"
                }
                if ($kv[1]) { Write-Host "LARP_AGILITY_INCLUDE_DIR: on the include path" -ForegroundColor Green }
            }
        }
    }
}
exit $rc
