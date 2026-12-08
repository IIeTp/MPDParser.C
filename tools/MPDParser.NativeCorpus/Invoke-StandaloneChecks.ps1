[CmdletBinding()]
param(
    [string] $LlvmBin,
    [string] $Compiler,
    [Parameter(Mandatory)]
    [string] $BuildDirectory,
    [Parameter(Mandatory)]
    [string] $WorkDirectory
)

$ErrorActionPreference = 'Stop'
$windows = [Environment]::OSVersion.Platform -eq [PlatformID]::Win32NT
if (!$Compiler) {
    $name = if ($windows) { 'clang.exe' } else { 'clang' }
    $Compiler = if ($LlvmBin) { Join-Path $LlvmBin $name } else { (Get-Command $name -CommandType Application).Source }
}
$native = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../native/MPDParser.C')).Path
$libraryName = if ($windows) { 'mpdparser_c.dll' } elseif ($IsMacOS) { 'libmpdparser_c.dylib' } else { 'libmpdparser_c.so' }
$library = (Resolve-Path -LiteralPath (Join-Path $BuildDirectory $libraryName)).Path
$staticInputs = @(
    if ($windows) {
        (Get-ChildItem -LiteralPath $BuildDirectory -Filter '*-c.obj' -File).FullName
    } else {
        (Resolve-Path -LiteralPath (Join-Path $BuildDirectory 'libmpdparser_c_test.a')).Path
    }
)
$checks = @(Get-ChildItem -LiteralPath $PSScriptRoot -Filter '*-check.c' -File)
if (!$staticInputs) { throw 'No parser build objects found.' }
if (!$checks.Count) { throw 'No standalone C23 checks found.' }

$work = [IO.Path]::GetFullPath($WorkDirectory)
New-Item -ItemType Directory -Force -Path $work | Out-Null
$common = @('-std=c23', '-O3', '-Wall', '-Wextra', '-Werror', '-I', $native,
    '-I', "$native/dash-c", '-I', "$native/hls-c")
$loaderFlags = @(if ($windows) { '-municode' } elseif ($IsLinux) { '-ldl' })
$extension = if ($windows) { '.exe' } else { '' }

foreach ($check in $checks) {
    $target = Join-Path $work ($check.BaseName + $extension)
    $loadsLibrary = Select-String -LiteralPath $check.FullName -Pattern '^int test_main\(' -Quiet
    if ($loadsLibrary) {
        & $Compiler @common $check.FullName @loaderFlags -o $target
    } else {
        & $Compiler @common $check.FullName @staticInputs -o $target
    }
    if ($LASTEXITCODE -ne 0) { throw "Compilation failed for $($check.Name)." }

    if ($loadsLibrary) { & $target $library } else { & $target }
    if ($LASTEXITCODE -ne 0) { throw "Check failed for $($check.Name)." }
}

"Passed $($checks.Count) standalone C23 checks."
