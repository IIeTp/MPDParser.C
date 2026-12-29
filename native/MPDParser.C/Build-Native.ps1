[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string] $LlvmBin,

    [Parameter(Mandatory)]
    [string] $OutputDirectory,
    [ValidateSet('x64', 'arm64')]
    [string] $Architecture = 'x64'
)

$ErrorActionPreference = 'Stop'
$llvm = (Resolve-Path -LiteralPath $LlvmBin).Path
$output = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Force -Path $output | Out-Null
$library = Join-Path $output 'mpdparser_c.dll'
$pdb = Join-Path $output 'mpdparser_c.pdb'
$units = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'sources.txt')

$linkArguments = @('/dll', '/noentry', '/nodefaultlib', '/debug:full', '/opt:ref', '/opt:icf',
    "/out:$library", "/pdb:$pdb", "/implib:$output/mpdparser.lib")
$target = if ($Architecture -eq 'arm64') { 'aarch64-pc-windows-msvc' } else { 'x86_64-pc-windows-msvc' }
$compileArguments = @("--target=$target", '-std=c23', '-O3', '-ffreestanding', '-fno-builtin',
    '-Wall', '-Wextra', '-Werror', '-pedantic-errors', '-c', '-g', '-gcodeview')
$compiler = Join-Path $llvm 'clang.exe'
$exports = Join-Path $PSScriptRoot 'exports.def'
$linkArguments += "/def:$exports"
$threads = Join-Path $output 'kernel32-threads.lib'
& (Join-Path $llvm 'lld-link.exe') /lib "/machine:$Architecture" "/def:$PSScriptRoot/kernel32-threads.def" "/out:$threads"
if ($LASTEXITCODE -ne 0) { throw 'Creating the Windows thread import library failed.' }
$linkArguments += $threads

foreach ($unit in $units) {
    $source = Join-Path $PSScriptRoot $unit
    $object = Join-Path $output ([IO.Path]::GetFileNameWithoutExtension($unit) + '-c.obj')
    & $compiler @compileArguments $source -o $object
    if ($LASTEXITCODE -ne 0) { throw "Compiling $source failed." }
    $linkArguments += $object
}

& (Join-Path $llvm 'lld-link.exe') @linkArguments
if ($LASTEXITCODE -ne 0) { throw 'Linking the Win64 C parsers failed.' }

Get-Item -LiteralPath $library
