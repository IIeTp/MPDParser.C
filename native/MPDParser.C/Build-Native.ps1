[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string] $LlvmBin,

    [Parameter(Mandatory)]
    [string] $OutputDirectory
)

$ErrorActionPreference = 'Stop'
$llvm = (Resolve-Path -LiteralPath $LlvmBin).Path
$output = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Force -Path $output | Out-Null
$library = Join-Path $output 'mpdparser_c.dll'
$pdb = Join-Path $output 'mpdparser_c.pdb'
$units = @(
    'hls-c/hls-attributes.c'
    'hls-c/hls-keys.c'
    'hls-c/hls-playlist.c'
    'hls-c/hls-events.c'
    'hls-c/hls-resolved.c'
    'hls-c/hls-live.c'
    'hls-c/hls-compact.c'
    'hls-c/hls-master-fields.c'
    'hls-c/hls-projection.c'
    'hls-c/hls-snapshot.c'
    'hls-c/hls-program-date-time.c'
    'hls-c/hls-codecs.c'
    'hls-c/hls-variables.c'
    'hls-c/hls-context.c'
    'hls-c/hls-variable-expansion.c'
    'hls-c/hls-byte-range.c'
    'media-c/mp4-boxes.c'
    'media-c/mp4-pssh.c'
    'media-c/mp4-init-fields.c'
    'media-c/mp4-init-segment.c'
    'media-c/mp4-sample-entry.c'
    'media-c/mp4-sidx.c'
    'media-c/webm-cues.c'
    'dash-c/dash-xml.c'
    'dash-c/dash-xml-value.c'
    'dash-c/dash-xml-names.c'
    'dash-c/dash-document.c'
    'dash-c/dash-xlink.c'
    'dash-c/dash-stream.c'
    'dash-c/dash-file.c'
    'dash-c/dash-plan.c'
    'dash-c/dash-live.c'
    'dash-c/dash-xml-cleaner.c'
    'dash-c/dash-timeline.c'
    'dash-c/dash-sequence.c'
    'dash-c/dash-typed-plan.c'
    'dash-c/dash-reference-selection.c'
    'dash-c/dash-template.c'
    'dash-c/dash-range.c'
    'dash-c/dash-track-groups.c'
    'dash-c/dash-identity.c'
    'dash-c/dash-catalog.c'
    'dash-c/dash-addressing.c'
    'mpd-url.c'
    'mpd-runtime.c'
)

$linkArguments = @('/dll', '/noentry', '/nodefaultlib', '/debug:full', '/opt:ref', '/opt:icf',
    "/out:$library", "/pdb:$pdb", "/implib:$output/mpdparser.lib")
$compileArguments = @('--target=x86_64-pc-windows-msvc', '-std=c23', '-O3', '-ffreestanding', '-fno-builtin',
    '-Wall', '-Wextra', '-Werror', '-c', '-g', '-gcodeview')
$compiler = Join-Path $llvm 'clang.exe'
$exports = Join-Path $PSScriptRoot 'exports.def'
$linkArguments += "/def:$exports"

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
