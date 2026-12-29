[CmdletBinding()]
param(
    [ValidateSet('Native', 'Build')]
    [string] $Mode = 'Native',
    [Parameter(Mandatory)]
    [string] $WorkDirectory,
    [string] $Candidate,
    [string] $Product = (Join-Path $PSScriptRoot '../..'),
    [string] $LlvmBin,
    [string] $Compiler,
    [string] $Csv,
    [string] $MemoryCsv,
    [string] $ProcessMemoryCsv,
    [string] $SpeedCsv,
    [string] $HistoricalFixtures,
    [string] $Python,
    [switch] $Quick,
    [switch] $NoBuild
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$productPath = (Resolve-Path -LiteralPath $Product).Path.Replace('\', '/')
$work = [IO.Path]::GetFullPath($WorkDirectory)
New-Item -ItemType Directory -Force -Path $work | Out-Null
$windows = [Environment]::OSVersion.Platform -eq [PlatformID]::Win32NT
$runnerName = if ($windows) { 'utf8-corpus.exe' } else { 'utf8-corpus' }
$runner = Join-Path $work $runnerName
$synthetic = Join-Path $work 'synthetic'
New-Item -ItemType Directory -Force -Path $synthetic | Out-Null

if (-not $NoBuild) {
    if (!$Compiler) {
        $name = 'clang'
        if ($windows) {
            $architecture = [System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture
            $target = if ($architecture -eq 'Arm64') { 'aarch64' } else { 'x86_64' }
            $name = "$target-w64-mingw32-clang.exe"
        }
        $Compiler = if ($LlvmBin) {
            Join-Path $LlvmBin $name
        } else {
            (Get-Command $name -CommandType Application).Source
        }
    }
    $loaderFlags = @(if ($windows) { '-municode' } elseif ($IsLinux) { '-ldl' })
    $native = Join-Path $productPath 'native/MPDParser.C'
    $source = Join-Path $PSScriptRoot 'utf8-corpus.c'
    & $Compiler -std=c23 -Wall -Wextra -Werror -O3 "-I$native" "-I$native/dash-c" "-I$native/hls-c" $source @loaderFlags -o $runner
    if ($LASTEXITCODE -ne 0) { throw 'Native corpus harness compilation failed.' }
}

if ($Mode -eq 'Build') { return }
if (!$Candidate) { throw 'A candidate library is required.' }
$new = (Resolve-Path -LiteralPath $Candidate).Path
if ($Quick -and $HistoricalFixtures) { throw '-Quick cannot be combined with -HistoricalFixtures.' }
if (!$Python) {
    $Python = if ($windows) { 'python' } else { 'python3' }
}
if (!$Quick -and !$HistoricalFixtures) {
    $historical = Join-Path $work 'historical'
    & $Python -B (Join-Path $PSScriptRoot 'materialize_historical_corpus.py') --output $historical
    if ($LASTEXITCODE -ne 0) { throw 'Historical DASH and HLS fixture preparation failed.' }
    $HistoricalFixtures = Join-Path $historical 'additional.tsv'
}

$paths = @(git -c "safe.directory=$productPath" -c core.quotepath=false -C $productPath ls-files -- '*.mpd' '*.m3u8')
if ($LASTEXITCODE -ne 0 -or $paths.Count -eq 0) { throw 'No tracked manifest fixtures were found.' }

$entries = [Collections.Generic.List[string]]::new()
$tab = [char]9
$lf = [char]10
foreach ($path in $paths) {
    $inputFile = Join-Path $productPath $path
    if (!(Test-Path -LiteralPath $inputFile -PathType Leaf)) { throw "Tracked fixture missing: $path" }
    $entries.Add("$path$tab$inputFile")
}

function Add-Fixture([string] $Name, [string] $Text, [bool] $Bom = $false) {
    $target = Join-Path $synthetic $Name
    [IO.File]::WriteAllText($target, $Text.Replace("`r`n", "`n"), [Text.UTF8Encoding]::new($Bom, $true))
    $entries.Add("synthetic/$Name$tab$target")
}

Add-Fixture 'unicode-scopes.mpd' @'
<d:MPD xmlns:d="urn:mpeg:dash:schema:mpd:2011" xmlns:π="urn:example:γ" xml:lang="el">
  <d:Period id="indéx🙂"><d:AdaptationSet mimeType="audio/mp4" π:label="páss&amp;cat">
    <d:Representation bandwidth="36000" id="a"><d:BaseURL>café/片.mp4</d:BaseURL>
      <d:SegmentTemplate timescale="1000" media="signed-$Time$.m4s?v=1&amp;f=π">
        <d:SegmentTimeline><d:S t="0" d="4000" r="2"/><d:S t="12000" d="6000"/></d:SegmentTimeline>
      </d:SegmentTemplate>
    </d:Representation></d:AdaptationSet></d:Period>
</d:MPD>
'@ $true

Add-Fixture 'unicode-master.m3u8' @'
#EXTM3U
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="audio",NAME="Ελληνικά🙂",LANGUAGE="el",AUTOSELECT=YES,URI="café/音.m3u8"
#EXT-X-STREAM-INF:BANDWIDTH=200000,AVERAGE-BANDWIDTH=180000,RESOLUTION=384x216,FRAME-RATE=29.97,CODECS="avc1.42000d,mp4a.40.2",AUDIO="audio"
video/片.m3u8?auth=a%2Fb&exp=123
'@ $true

Add-Fixture 'unicode-media.m3u8' @'
#EXTM3U
#EXT-X-VERSION:7
#EXT-X-TARGETDURATION:6
#EXT-X-PLAYLIST-TYPE:VOD
#EXT-X-MAP:URI="café/音.mp4",BYTERANGE="4@0"
#EXT-X-KEY:METHOD=AES-128,URI="clé.bin",IV=0x00000000000000000000000000000001
#EXT-X-PROGRAM-DATE-TIME:2025-01-01T00:00:00Z
#EXTINF:4.25,δοκιμή🙂
#EXT-X-BYTERANGE:32@4
café/音.mp4?auth=a%2Fb&exp=123
#EXTINF:4.25,παράδειγμα
#EXT-X-BYTERANGE:32
café/音.mp4?auth=a%2Fb&exp=123
#EXT-X-ENDLIST
'@ $true

Add-Fixture 'repeated-media-metadata.m3u8' @'
#EXTM3U
#EXT-X-VERSION:7
#EXT-X-TARGETDURATION:4
#EXT-X-KEY:METHOD=AES-128,URI="key.bin",IV=0x1
#EXT-X-MAP:BYTERANGE="4@0",URI="init.mp4"
#EXTINF:4,
#EXT-X-BYTERANGE:32@4
media.mp4
#EXT-X-KEY:METHOD=AES-128,URI="key.bin",IV=0x1
#EXT-X-MAP:BYTERANGE="4@0",URI="init.mp4"
#EXTINF:4,
#EXT-X-BYTERANGE:32
media.mp4
#EXT-X-KEY:METHOD=NONE
#EXT-X-MAP:BYTERANGE="4@0",URI="init.mp4"
#EXTINF:4,
#EXT-X-BYTERANGE:32@68
media.mp4
#EXT-X-KEY:METHOD=NONE
#EXT-X-MAP:BYTERANGE="4@0",URI="init.mp4"
#EXTINF:4,
#EXT-X-BYTERANGE:7@100
#EXT-X-BYTERANGE:invalid
media.mp4
#EXTINF:4,
different.mp4
#EXT-X-ENDLIST
'@

$timeline = [Text.StringBuilder]::new('<MPD xmlns="urn:mpeg:dash:schema:mpd:2011"><Period><AdaptationSet mimeType="video/mp4"><Representation id="v" bandwidth="1000000"><SegmentTemplate timescale="1000" media="segment-$Time$.m4s"><SegmentTimeline>')
$ranges = [Text.StringBuilder]::new("#EXTM3U$lf#EXT-X-VERSION:7$lf#EXT-X-TARGETDURATION:4$lf" + '#EXT-X-MAP:URI="init.mp4"' + $lf)
$invariant = [Globalization.CultureInfo]::InvariantCulture
for ($index = 0; $index -lt 32768; ++$index) {
    [void]$timeline.Append('<S t="').Append(($index * 4000).ToString($invariant)).Append('" d="4000"/>')
    [void]$ranges.Append("#EXTINF:4,$lf#EXT-X-BYTERANGE:32@").Append(($index * 32).ToString($invariant)).
        Append($lf).Append("media.mp4?auth=a%2Fb&exp=123$lf")
}
[void]$timeline.Append('</SegmentTimeline></SegmentTemplate></Representation></AdaptationSet></Period></MPD>')
[void]$ranges.Append("#EXT-X-ENDLIST$lf")
Add-Fixture 'segmentlist-small-table.mpd' '<MPD><Period><AdaptationSet><Representation id="v"><BaseURL>stream.mp4</BaseURL><SegmentList><SegmentURL media="a.m4s?auth=q&amp;policy=%2Fa#part" mediaRange="10-19"/><SegmentURL media="init.MP4" mediaRange="30-39"/><Initialization sourceURL="INIT.mp4"/><SegmentURL media="a.m4s?auth=q&amp;policy=%2Fa#part" mediaRange="10-19"/><SegmentURL media="a.m4s?auth=q&amp;policy=%2Fa#part" mediaRange="20-29"/><SegmentURL media="./a.m4s?auth=q&amp;policy=%2Fa#part" mediaRange="20-29"/><SegmentURL media="a.m4s?auth=q&amp;policy=%2Fa#part"/><SegmentURL media="./a.m4s?auth=q&amp;policy=%2Fa#part" mediaRange="20-29"/><SegmentURL mediaRange="0-0"/><SegmentURL media="a.m4s?auth=q&amp;policy=%2Fa#part" mediaRange="0-0"/><SegmentURL media=""/></SegmentList></Representation></AdaptationSet></Period></MPD>'
Add-Fixture 'timeline-single-sliced.mpd' '<MPD mediaPresentationDuration="PT30S"><Period><AdaptationSet><SegmentTemplate media="seg-$Time$.m4s"><SegmentTimeline><S t="9223372036854775806" d="9" r="-1"/><S d="2"/><S t="5" d="1" r="2"/><S d="2" r="-1"/><S t="14" d="5" r="1"/><S t="30" d="5"/></SegmentTimeline></SegmentTemplate><Representation id="v"/></AdaptationSet></Period></MPD>'
Add-Fixture 'pattern-timeline.mpd' '<MPD xmlns="urn:mpeg:dash:schema:mpd:2011"><Period><AdaptationSet><SegmentTemplate timescale="1000" media="seg-$Time$.m4s"><SegmentTimeline><Pattern id="1"><P d="2"/><P d="3" r="1"/></Pattern><S t="7" r="5" p="1" pE="1"/></SegmentTimeline></SegmentTemplate><Representation id="video" bandwidth="1"/></AdaptationSet></Period></MPD>'
Add-Fixture 'timeline-32768.mpd' $timeline.ToString()
Add-Fixture 'ranges-32768.m3u8' $ranges.ToString()
Add-Fixture 'comment-4mib.mpd' ('<!--' + ('x' * (4 * 1024 * 1024)) +
    '--><MPD xmlns="urn:mpeg:dash:schema:mpd:2011"><Period/></MPD>')

# Exercise different runs of ASCII and multibyte XML with the same payload size.
$comments = [ordered]@{
    'ascii' = 'x'
    'two' = 'π'
    'three' = '漢'
    'four' = '🔷'
    'mixed' = 'π漢🔷'
    'alternating' = 'xπy漢z🔷'
}
foreach ($entry in $comments.GetEnumerator()) {
    $size = [Text.Encoding]::UTF8.GetByteCount($entry.Value)
    $repeats = [int][Math]::Floor(1048576 / $size)
    $body = ($entry.Value * $repeats) + ('x' * (1048576 % $size))
    Add-Fixture "comment-$($entry.Key)-1mib.mpd" ("<!--" + $body +
        '--><MPD xmlns="urn:mpeg:dash:schema:mpd:2011"><Period/></MPD>')
}

Add-Fixture 'dynamic-numbered.mpd' '<MPD type="dynamic" availabilityStartTime="2025-01-01T00:00:00Z" timeShiftBufferDepth="PT20S"><Period><AdaptationSet><SegmentTemplate duration="5" media="seg-$Number$.m4s"/><Representation id="video" bandwidth="1000"/></AdaptationSet></Period></MPD>'
Add-Fixture 'dynamic-timeline.mpd' '<MPD type="dynamic" availabilityStartTime="2025-01-01T00:00:00Z" timeShiftBufferDepth="PT20S"><Period><AdaptationSet><SegmentTemplate media="seg-$Number$.m4s"><SegmentTimeline><S t="0" d="5" r="-1"/></SegmentTimeline></SegmentTemplate><Representation id="video" bandwidth="1000"/></AdaptationSet></Period></MPD>'

Add-Fixture 'dynamic-offset.mpd' '<MPD type="dynamic" availabilityStartTime="2025-01-01T00:00:00Z" timeShiftBufferDepth="PT20S"><BaseURL availabilityTimeOffset="2">edge/</BaseURL><Period><AdaptationSet><SegmentTemplate duration="5" presentationTimeOffset="7" availabilityTimeOffset="3" media="seg-$Number$.m4s"/><Representation id="video" bandwidth="1000"/></AdaptationSet></Period></MPD>'

if ($HistoricalFixtures) {
    $entries.AddRange([IO.File]::ReadAllLines((Resolve-Path -LiteralPath $HistoricalFixtures).Path,
        [Text.UTF8Encoding]::new($false, $true)))
}
$list = Join-Path $work 'fixtures.tsv'
[IO.File]::WriteAllLines($list, $entries, [Text.UTF8Encoding]::new($false))
if ([string]::IsNullOrWhiteSpace($Csv)) {
    $Csv = Join-Path $work "corpus-$($Mode.ToLowerInvariant()).csv"
}
$arguments = @($new, $list)
if ($MemoryCsv) {
    $arguments += '--memory-csv', $MemoryCsv
    if ($ProcessMemoryCsv) {
        $arguments += '--process-memory-csv', $ProcessMemoryCsv
    }
} elseif ($ProcessMemoryCsv) {
    throw '-ProcessMemoryCsv requires -MemoryCsv.'
}
& $runner @arguments | Set-Content -LiteralPath $Csv -Encoding utf8
if ($LASTEXITCODE -ne 0) { throw "Native corpus verification failed. See $Csv." }
$contentOptions = @(if (!$Quick) { '--historical' })
& $Python -B (Join-Path $PSScriptRoot '../summarize-native-corpus.py') --check-content $Csv @contentOptions
if ($LASTEXITCODE -ne 0) { throw "Manifest content verification failed. See $Csv." }
if ($SpeedCsv) {
    & $runner $new $list --speed-csv $SpeedCsv
    if ($LASTEXITCODE -ne 0) { throw "Native benchmark failed. See $SpeedCsv." }
}
Get-Item -LiteralPath $Csv | Select-Object FullName, Length
