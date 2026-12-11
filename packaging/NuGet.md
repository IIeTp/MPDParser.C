# MPDParser.C

This package contains the native C23 MPEG-DASH and HLS parser for Windows and Linux (glibc) on x64 and ARM64.

Extract the `.nupkg` as a ZIP and use these paths in your C build:

| Path | Contents |
| --- | --- |
| `build/native/include/` | C headers. Start with `mpdparser.h`. |
| `build/native/<rid>/lib/` | Windows import library `mpdparser.lib`. |
| `runtimes/<rid>/native/` | Windows DLL or Linux shared object. |

The runtime IDs are `win-x64`, `win-arm64`, `linux-x64` and `linux-arm64`.

The C session API in `mpd-hls-session.h` handles asynchronous HLS loading, selected tracks, TTL, cache and failover. Pass your loader and allocator when creating a session. Use `mpd-log-stderr.h` to attach the optional stderr sink, or install your own C callback. See the [native API guide](https://github.com/IIeTp/MPDParser.C/blob/main/native/MPDParser.C/README.md).
