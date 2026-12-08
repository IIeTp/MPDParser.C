# MPDParser.C

MPDParser.C provides a C23 library for parsing UTF-8 MPEG-DASH manifests and HLS playlists. The package supplies native binaries for Windows, Linux (glibc) and macOS on x64 and ARM64.

Add a `PackageReference` to `MPDParser.C` and use the library name `mpdparser_c` in your P/Invoke declarations. .NET selects the binary for the runtime identifier.

```csharp
using System.Runtime.InteropServices;

internal static class MpdParser
{
    [DllImport("mpdparser_c", CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
    internal static extern int mpd_validate_utf8([In] byte[] input, int length);
}
```

`mpd_validate_utf8` returns zero for valid UTF-8 and -1 for invalid UTF-8. See the [C header](https://github.com/IIeTp/MPDParser.C/blob/main/native/MPDParser.C/mpdparser.h) and [buffer ownership contract](https://github.com/IIeTp/MPDParser.C/blob/main/docs/native-port.md) for the parser API.
