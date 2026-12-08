[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string] $LlvmBin,
    [Parameter(Mandatory)]
    [string] $BuildDirectory,
    [Parameter(Mandatory)]
    [string] $WorkDirectory
)

$ErrorActionPreference = 'Stop'
$compiler = Join-Path $LlvmBin 'clang.exe'
$native = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../native/MPDParser.C')).Path
$library = (Resolve-Path -LiteralPath (Join-Path $BuildDirectory 'mpdparser_c.dll')).Path
$objects = @((Get-ChildItem -LiteralPath $BuildDirectory -Filter '*-c.obj' -File).FullName)
$checks = @(Get-ChildItem -LiteralPath $PSScriptRoot -Filter '*-check.c' -File)
if (!$objects.Count) { throw 'No parser build objects found.' }
if (!$checks.Count) { throw 'No standalone C23 checks found.' }

$work = [IO.Path]::GetFullPath($WorkDirectory)
New-Item -ItemType Directory -Force -Path $work | Out-Null
$common = @('-std=c23', '-O3', '-Wall', '-Wextra', '-Werror', '-I', $native,
    '-I', "$native/dash-c", '-I', "$native/hls-c")

foreach ($check in $checks) {
    $target = Join-Path $work ($check.BaseName + '.exe')
    $loadsDll = Select-String -LiteralPath $check.FullName -Pattern '^int wmain\(' -Quiet
    if ($loadsDll) {
        & $compiler @common -municode $check.FullName -o $target
    } else {
        & $compiler @common $check.FullName @objects -o $target
    }
    if ($LASTEXITCODE -ne 0) { throw "Compilation failed for $($check.Name)." }

    if ($loadsDll) { & $target $library } else { & $target }
    if ($LASTEXITCODE -ne 0) { throw "Check failed for $($check.Name)." }
}

"Passed $($checks.Count) standalone C23 checks."
