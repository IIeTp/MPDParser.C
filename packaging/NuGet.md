# MPDParser.C

MPDParser.C provides a C23 library for parsing UTF-8 MPEG-DASH manifests and HLS playlists. The package supplies native binaries for Windows and Linux (glibc) on x64 and ARM64.

Register the public GitHub Pages source and install the released package.

```sh
dotnet nuget add source https://iietp.github.io/MPDParser.C/index.json --name mpdparser-c
dotnet add package MPDParser.C --version 0.0.2
```

The package is also available from the authenticated GitHub Packages source at `https://nuget.pkg.github.com/IIeTp/index.json`.

## HLS sessions

Use `MPDParser.C.HlsSession` from .NET to inspect a master and fetch the playlists selected in your application. Supply an asynchronous loader that returns UTF-8 bytes and the final absolute URL after redirects. The loader transfers ownership of its response bytes to the session.

```csharp
using MPDParser.C;

await using var session = await HlsSession.OpenAsync(masterUrl, loadManifest, new HlsSessionOptions
{
    ManifestTtl = TimeSpan.FromMinutes(5),
    MediaTtl = TimeSpan.FromSeconds(4)
}, cancellationToken);

var catalog = await session.GetCatalogAsync(cancellationToken);
var selected = await session.LoadAsync(catalog, [videoId, additionalAudioId], cancellationToken);
```

Use IDs from `catalog.Tracks`. `RelatedTrackIds` links a variant to its rendition groups. An embedded audio or caption track shares the playlist of its selected parent variant. `LoadAsync` reuses fresh results and coalesces identical requests in a selection. Parsed media includes segments, parts, initialization references, key declarations and media playlist metadata.

TTL is measured from a successful load. `CatalogTimeRemaining` reports the remaining time. After expiry, `GetCatalogAsync` reloads the master when requested and returns a new catalog. Use that catalog and its track IDs for subsequent selections. `RefreshAsync` always retrieves a fresh master, and `RefreshMediaAsync` refreshes a single selected source. When `MediaTtl` is unspecified, completed media uses the master TTL and live media uses the part target or half the segment target. Set `MediaTtl` to zero to skip reusing media results across calls.

Call `RetrySourceAsync` with the failed track and source IDs to load another address from the same track. It can return a segment matched on the VOD timeline or by program date and discontinuity. Pass a cancellation token to each operation. Dispose the session to cancel outstanding loads and release its cached data.

## Native entry points

Use the library name `mpdparser_c` in your P/Invoke declarations. .NET selects the binary for the runtime identifier.

```csharp
using System.Runtime.InteropServices;

internal static class MpdParser
{
    [DllImport("mpdparser_c", CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
    internal static extern int mpd_validate_utf8([In] byte[] input, int length);
}
```

`mpd_validate_utf8` returns zero for valid UTF-8 and -1 for invalid UTF-8. See the [C header](https://github.com/IIeTp/MPDParser.C/blob/main/native/MPDParser.C/mpdparser.h) and [buffer ownership contract](https://github.com/IIeTp/MPDParser.C/blob/main/docs/native-port.md) for the parser API.
