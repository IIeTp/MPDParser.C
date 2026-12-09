"""Reproduce the exact historical native HLS media benchmark inputs."""

from functools import partial

HISTORY_ROWS = 32768
U64_MASK = (1 << 64) - 1
TOKEN_ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
MEDIA = "#EXTM3U\n#EXT-X-VERSION:9\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:"
DEFINE = ('#EXT-X-DEFINE:NAME="cdn",VALUE="https://edge.example.net/live/"\n'
          '#EXT-X-DEFINE:NAME="session",VALUE="valid-query-token"\n')
PARTS = {"complex", "shuffled_palette", "ll_signed"}
FRACTIONS = ("0.0625", "0.125", "0.10000000000000001", "0.3333333333333333",
             "1.001", "2.75", "3.141592653589793", "0.00000000000000001")
SEGMENT_DURATIONS = ("1.125", "2.1", "3.0001", "1.000000000000001")
PART_DURATIONS = ("0.125", "0.1", "0.3333333333333333", "0.0625")


def opaque_token(ordinal, width, salt):
    # Match the historical generator's unsigned 64-bit arithmetic exactly.
    state = ((ordinal + salt) * 0x9E3779B97F4A7C15) & U64_MASK
    result = []
    for _ in range(width):
        state ^= state >> 12
        state ^= (state << 25) & U64_MASK
        state ^= state >> 27
        word = (state * 0x2545F4914F6CDD1D) & U64_MASK
        result.append(TOKEN_ALPHABET[word >> 58])
    return "".join(result)


def signed_row(ordinal, kind):
    first = ((ordinal + 0x49B8AD7B) * 0x9E3779B97F4A7C15) & U64_MASK
    second = ((first ^ (first >> 27)) * 0x94D049BB133111EB) & U64_MASK
    if kind == "signed":
        return f"#EXTINF:4,\nsegment-{ordinal:05d}.m4s?sig={first:016x}{second:016x}\n"
    signature = "".join(f"{((first ^ (second >> i)) * (second + i)) & U64_MASK:016x}" for i in range(1, 9))
    if kind == "signed_absolute":
        host = "akamai" if ordinal % 2 else "fastedge"
        uri = f"https://{host}.example.test/opaque/path/segment-{ordinal:05d}.m4s"
    else:
        prefix = "./" if ordinal % 2 else ""
        name = "segment" if ordinal % 3 else "video"
        uri = f"{prefix}{name}-{ordinal:05d}.m4s"
        signature += "-a"
    return f"#EXTINF:4,\n{uri}?signature={signature}&expires=18446744073709551615#rendition\n"


def opaque_row(ordinal, kind):
    if kind == "mixed_opaque" and ordinal % 4 == 0:
        return f"#EXTINF:4,\nsegment-{ordinal:05d}.m4s\n"
    if kind == "mixed_opaque" and ordinal % 4 == 1:
        word = (ordinal * 0x9E3779B97F4A7C15) & U64_MASK
        return f"#EXTINF:4,\nchunk-{ordinal:05d}.m4s?hash={word:016x}{word ^ 0x2545F4914F6CDD1D:016x}&view=media\n"
    width = 128 if kind == "opaque_fixed" else 84 + 4 * (ordinal % 12)
    if kind == "defined":
        prefix, tail = "{$cdn}", "&session={$session}"
    else:
        prefix, tail = ("./" if ordinal % 2 else "https://cdn.test/live/"), "&view=media#video"
    name = "segment" if ordinal % 3 else "rendition"
    token = opaque_token(ordinal, width, 0x243F6A88)
    uri = f"{prefix}{name}-{ordinal:05d}.m4s?ticket={token}{tail}\n"
    if kind != "ll_signed":
        return "#EXTINF:4,\n" + uri
    part = "part" if ordinal % 2 else "./fragment"
    part_token = opaque_token(ordinal, width, 0xB7E15163)
    return (f'#EXT-X-PART:DURATION=1,URI="{part}-{ordinal:05d}.m4s?ticket={part_token}&view=p",'
            f'BYTERANGE="8@{8 * ordinal}"\n#EXTINF:4,\n#EXT-X-BYTERANGE:32@{32 * ordinal}\n' + uri)


def media_row(ordinal, kind):
    segment = f"segment-{ordinal:05d}.m4s\n"
    if kind == "complex":
        return f'#EXT-X-PART:DURATION=1,URI="part-{ordinal:05d}.m4s"\n#EXTINF:4,\n' + segment
    if kind in {"opaque_fixed", "opaque_variable", "mixed_opaque", "ll_signed", "defined"}:
        return opaque_row(ordinal, kind)
    if kind in {"signed", "signed_absolute", "signed_relative"}:
        return signed_row(ordinal, kind)
    if kind == "ranges":
        return f"#EXTINF:4,\n#EXT-X-BYTERANGE:32@{4 + 32 * ordinal}\nchunk.mp4\n"
    if kind == "shuffled_palette":
        mix = ((ordinal ^ (ordinal >> 7)) * 0x9E3779B9) & 0xFFFFFFFF
        mix ^= mix >> 13
        part = PART_DURATIONS[(mix >> 9) & 3]
        duration = SEGMENT_DURATIONS[(mix >> 22) & 3]
        return f'#EXT-X-PART:DURATION={part},URI="part-{ordinal:05d}.m4s"\n#EXTINF:{duration},\n' + segment
    duration = "4"
    if kind == "exact_fractions":
        duration = FRACTIONS[ordinal % len(FRACTIONS)]
    elif kind == "distinct_durations":
        duration = f"2.{ordinal:05d}"
    elif kind == "descending_durations":
        duration = f"2.{HISTORY_ROWS - ordinal:05d}"
    elif kind == "shuffled_distinct":
        duration = f"2.{int(f'{ordinal:015b}'[::-1], 2):05d}"
    elif kind == "shuffled_affine":
        duration = f"2.{(ordinal * 513 + 47) % HISTORY_ROWS:05d}"
    return f"#EXTINF:{duration},\n" + segment


def date_ranges(kind):
    yield "#EXT-X-PROGRAM-DATE-TIME:2026-03-05T00:00:00Z\n"
    for i in range(4096):
        identifier = (i * 2017 + 17) % 4096 if kind == "dates_shuffled_update" else i
        yield (f'#EXT-X-DATERANGE:ID="break-{identifier:04d}",START-DATE="2026-03-05T00:00:00Z",'
               'X-STABLE="kept",X-VALUE="old"\n')
    if kind != "dates_sorted":
        yield '#EXT-X-DATERANGE:ID="break-0025",X-VALUE="changed",X-NEW="added"\n'


def playlist(kind="numbered", count=HISTORY_ROWS, update=0, typed=False):
    rows = [MEDIA + f"{100 + update}\n"]
    if kind in PARTS:
        rows.append("#EXT-X-PART-INF:PART-TARGET=1\n")
    if kind == "defined":
        rows.append(DEFINE)
    if update:
        skip = f"#EXT-X-SKIP:SKIPPED-SEGMENTS={count - update}"
        if kind == "complex":
            skip += ',RECENTLY-REMOVED-DATERANGES="drop"\n#EXT-X-DATERANGE:ID="stay",X-NEW="yes"'
        rows.append(skip + "\n")
        rows.extend(media_row(i, kind) for i in range(count, count + update))
        return "".join(rows)
    if kind == "ranges":
        rows.append('#EXT-X-MAP:URI="init.mp4",BYTERANGE="4@0"\n')
    if kind == "complex":
        rows.extend((
            '#EXT-X-MAP:URI="init-a.mp4"\n#EXT-X-KEY:METHOD=AES-128,URI="key-a.bin"\n',
            '#EXT-X-DATERANGE:ID="drop",START-DATE="2026-01-01T00:00:00Z"\n',
            '#EXT-X-DATERANGE:ID="stay",START-DATE="2026-01-01T00:00:00Z",X-OLD="yes"\n',
        ))
    if kind.startswith("dates_"):
        rows.extend(date_ranges(kind))
    for i in range(count):
        if kind == "complex" and i == count // 2:
            rows.append('#EXT-X-DISCONTINUITY\n#EXT-X-KEY:METHOD=AES-128,URI="key-b.bin"\n#EXT-X-MAP:URI="init-b.mp4"\n')
        rows.append(media_row(i, kind))
    if typed:
        rows.append("#EXT-X-PLAYLIST-TYPE:EVENT\n")
    return "".join(rows)


GENERATORS = {
    "media-4096-ordinary.m3u8": partial(playlist, count=4096),
    "media-32k-ordinary.m3u8": playlist,
    "simple-32k.m3u8": playlist,
    "typed-32k.m3u8": partial(playlist, typed=True),
    "ranges-32k.m3u8": partial(playlist, "ranges"),
    "relative-signed-long-4k.m3u8": partial(playlist, "signed_relative", count=4096),
    "absolute-signed-4k.m3u8": partial(playlist, "signed_absolute", count=4096),
    "signed-32k.m3u8": partial(playlist, "signed"),
    "relative-signed-long-32k.m3u8": partial(playlist, "signed_relative"),
    "absolute-signed-32k.m3u8": partial(playlist, "signed_absolute"),
    "opaque-b64url-fixed-32k.m3u8": partial(playlist, "opaque_fixed"),
    "opaque-b64url-variable-32k.m3u8": partial(playlist, "opaque_variable"),
    "mixed-signed-numeric-32k.m3u8": partial(playlist, "mixed_opaque"),
    "complex-32k.m3u8": partial(playlist, "complex"),
    "ll-signed-parts-32k.m3u8": partial(playlist, "ll_signed"),
    "define-opaque-32k.m3u8": partial(playlist, "defined"),
    "slide-signed-32k.m3u8": partial(playlist, "signed", update=1),
    "slide-relative-signed-long-32k.m3u8": partial(playlist, "signed_relative", update=1),
    "slide-absolute-signed-32k.m3u8": partial(playlist, "signed_absolute", update=1),
    "slide-complex-32k.m3u8": partial(playlist, "complex", update=1),
    "slide-ll-signed-parts-32k.m3u8": partial(playlist, "ll_signed", update=1024),
    "slide-define-opaque-32k.m3u8": partial(playlist, "defined", update=1024),
    "exact-fractions-32k.m3u8": partial(playlist, "exact_fractions"),
    "shuffled-palette-32k.m3u8": partial(playlist, "shuffled_palette"),
    "distinct-durations-32k.m3u8": partial(playlist, "distinct_durations"),
    "descending-durations-32k.m3u8": partial(playlist, "descending_durations"),
    "shuffled-distinct-32k.m3u8": partial(playlist, "shuffled_distinct"),
    "shuffled-affine-prefix-32k.m3u8": partial(playlist, "shuffled_affine"),
    "dates-sorted-4096.m3u8": partial(playlist, "dates_sorted", count=1),
    "dates-sorted-update-4096.m3u8": partial(playlist, "dates_sorted_update", count=1),
    "dates-shuffled-update-4096.m3u8": partial(playlist, "dates_shuffled_update", count=1),
}
