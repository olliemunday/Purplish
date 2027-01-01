<#
Build the core for Windows x64 as command line programs (ios-user.exe, purplish.exe). Experimental: BUILDING-WINDOWS.md.
  tools\windows-core.ps1 [-Build DIR] [-CMakeArgs '-DX=Y',...] [TARGET...]   prepare, configure, build
  tools\windows-core.ps1 -Guest Purplish-0.8.2.apk [-Build DIR]              take the guest helpers out of the Android app
The build folder gets run-purplish.cmd: purplish.exe with its DLLs and guest helpers set up.
-Build is ~\Developer\ios-windows-core when not given. Env: PURPLISH_MSYS2 (C:\msys64), JOBS (ninja's own default).
Works with Windows PowerShell 5.1 and PowerShell 7.
#>
[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$Build = (Join-Path $HOME 'Developer\ios-windows-core'),
    [string[]]$CMakeArgs = @(),
    [string]$Guest,
    [Parameter(ValueFromRemainingArguments = $true)][string[]]$Rest = @()
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$msys = if ($env:PURPLISH_MSYS2) { $env:PURPLISH_MSYS2 } else { 'C:\msys64' }
$bin = Join-Path $msys 'clang64\bin'

function Fail([string]$why) { [Console]::Error.WriteLine("windows-core: $why"); exit 1 }

# A program whose failure ends the script. Its stderr is not an error by itself (PowerShell 5.1 would make it one).
function Invoke-Tool([string]$program, [string[]]$arguments) {
    $ErrorActionPreference = 'Continue'
    & $program @arguments
    if ($LASTEXITCODE -ne 0) { Fail "$program failed ($LASTEXITCODE)" }
}

if (-not (Test-Path (Join-Path $bin 'clang++.exe'))) { Fail "no clang64 toolchain in $bin (set PURPLISH_MSYS2; see BUILDING-WINDOWS.md)" }
$Build = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Build)
$helpers = Join-Path $Build 'guest'
$oldPath = $env:PATH
$env:PATH = "$bin;$env:PATH"

try {
    if ($Guest) {
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        New-Item -ItemType Directory -Force $helpers | Out-Null
        $zip = [IO.Compression.ZipFile]::OpenRead((Resolve-Path $Guest).ProviderPath)
        try {
            $files = @($zip.Entries | Where-Object { $_.FullName -like 'assets/guest/*' -and $_.Name })
            if (-not $files) { Fail "$Guest has no assets/guest" }
            foreach ($f in $files) {
                [IO.Compression.ZipFileExtensions]::ExtractToFile($f, (Join-Path $helpers $f.Name), $true)
            }
        } finally { $zip.Dispose() }
        Invoke-Tool 'python' @((Join-Path $root 'tools\fix-guest-gl-plane.py'), (Join-Path $helpers 'OpenGLES.guest'))
        Write-Host "windows-core: $($files.Count) guest helpers in $helpers"
        exit 0
    }

    # Sources: the submodules this build uses, and dynarmic's Windows changes (a patch until its fork has them).
    $dyn = Join-Path $root 'external-sources\dynarmic'
    $patch = Join-Path $root 'tools\patches\dynarmic-windows-x64.patch'
    if (-not (Test-Path (Join-Path $dyn 'CMakeLists.txt'))) {
        Invoke-Tool 'git' @('-C', $root, 'submodule', 'update', '--init', 'external-sources/dynarmic')
    }
    foreach ($m in 'speex', 'mbedtls') {
        if (-not (Get-ChildItem (Join-Path $root "external-sources\$m") -ErrorAction SilentlyContinue)) {
            Invoke-Tool 'git' @('-C', $root, 'submodule', 'update', '--init', "external-sources/$m")
        }
    }
    if (-not (Test-Path (Join-Path $dyn 'externals\xbyak\CMakeLists.txt'))) {
        Invoke-Tool 'git' @('-C', $dyn, 'submodule', 'update', '--init', '--recursive')
    }
    $ErrorActionPreference = 'Continue'
    & git -C $dyn apply --reverse --check $patch 2>$null
    $applied = $LASTEXITCODE -eq 0
    $ErrorActionPreference = 'Stop'
    if (-not $applied) {
        Invoke-Tool 'git' @('-C', $dyn, 'apply', $patch)
        Write-Host 'windows-core: applied tools\patches\dynarmic-windows-x64.patch to external-sources\dynarmic'
    }

    Invoke-Tool 'cmake' (@('-S', (Join-Path $root 'native'), '-B', $Build, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
            '-DCMAKE_C_COMPILER=clang', '-DCMAKE_CXX_COMPILER=clang++', '-DIOS_USER_GUEST_VD=OFF') + $CMakeArgs)
    $targets = if ($Rest) { $Rest } else { @('ios-user', 'purplish') }
    $jobs = if ($env:JOBS) { @("-j$env:JOBS") } else { @() }
    Invoke-Tool 'ninja' (@('-C', $Build) + $jobs + $targets)
    Set-Content -Encoding Oem (Join-Path $Build 'run-purplish.cmd') @(
        '@echo off'
        'setlocal'
        "set `"PATH=$bin;%PATH%`""
        'if not defined PURPLISH_GUEST_DIR set "PURPLISH_GUEST_DIR=%~dp0guest"'
        '"%~dp0purplish.exe" --resources "%PURPLISH_GUEST_DIR%" %*'
    )
} finally {
    $env:PATH = $oldPath
}
