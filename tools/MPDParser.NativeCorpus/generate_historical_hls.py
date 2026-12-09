"""Reproduce the exact bytes of the synthetic historical HLS fixtures."""

from generate_hls_media_profile import GENERATORS as MEDIA_PROFILE_GENERATORS

MASTER = "#EXTM3U\n#EXT-X-VERSION:7\n"
MEDIA = "#EXTM3U\n#EXT-X-VERSION:9\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:"
PART_INFO = "#EXT-X-PART-INF:PART-TARGET=1\n"
CDN_PATH = "https://cdn.example.test/live/"
INIT_MAP = f'#EXT-X-MAP:URI="{CDN_PATH}init.mp4",BYTERANGE="110@0"\n'
LOWER_OPAQUE = "abcdefghijklmnopqrstuvwxyz0123456789-_" * 29
UPPER_OPAQUE = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ_-" * 29
LONG_QUERY = "a" * 1100
TARGET_HEADER = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n"
MEDIA_ROW = "#EXTINF:4,\nmedia.mp4\n"
PART_HEADER = TARGET_HEADER + "#EXT-X-MEDIA-SEQUENCE:8\n#EXT-X-PART-INF:PART-TARGET=1.0\n"


def master(count):
    rows = [MASTER]
    for i in range(count):
        track = f"{i:04d}"
        rows.extend((
            f'#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="g{track}",NAME="Track {track}",LANGUAGE="en",'
            f'AUTOSELECT=YES,URI="audio/{track}.m3u8?token=abcdef0123456789"\n',
            f'#EXT-X-STREAM-INF:BANDWIDTH={1000000 + i * 1000},AVERAGE-BANDWIDTH={750000 + i * 500},'
            f'RESOLUTION=1920x1080,FRAME-RATE=29.97,CODECS="avc1.640028,mp4a.40.2",AUDIO="g{track}"\n',
            f'video/{track}.m3u8?quality=1080p&token=abcdef0123456789\n',
        ))
    return "".join(rows)


def master_aux():
    rows = [
        MASTER,
        '#EXT-X-SESSION-DATA:DATA-ID="app",URI="meta.json"\n',
        '#EXT-X-SESSION-KEY:METHOD=AES-128,URI="common.key"\n',
    ]
    for i in range(2048):
        rows.extend((
            f'#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="audio",NAME="Track {i}",AUTOSELECT=YES,URI="audio-{i}.m3u8"\n',
            f'#EXT-X-STREAM-INF:BANDWIDTH={200000 + i},AUDIO="audio",RESOLUTION=1920x1080,'
            'CODECS="avc1.640028,mp4a.40.2"\n',
            f"video-{i}.m3u8\n",
        ))
    return "".join(rows).replace("\n", "\r\n")


def ranged_part_and_segment(uri):
    return f'#EXT-X-PART:DURATION=1,URI="{uri}",BYTERANGE="10@0"\n#EXTINF:4.000,\n{uri}\n'


def interleaved():
    urls = [
        f"./a.ts?q={LONG_QUERY}", f"{CDN_PATH}a.ts?q={LONG_QUERY}",
        f"../../old.m4s?q={LONG_QUERY}", f"//other.test/x.m4s?q={LONG_QUERY}",
        f"/root.m4s?q={LONG_QUERY}", f"rel/{LONG_QUERY}.m4s",
    ]
    rows = [MEDIA + "0\n" + PART_INFO, '#EXT-X-KEY:METHOD=AES-128,URI="./initial.key"\n', INIT_MAP]
    for i, index in enumerate((0, 1, 2, 3, 4, 5, 0, 0, 1, 2, 3, 4, 5)):
        if i in (2, 6, 10):
            rows.extend((
                "#EXT-X-KEY:METHOD=NONE\n",
                '#EXT-X-KEY:METHOD=AES-128,URI="/root.key"\n',
                '#EXT-X-MAP:URI="./init.mp4"\n',
                '#EXT-X-DATERANGE:ID="A",START-DATE="2026-01-01T12:00:00Z",DURATION=1\n',
            ))
        rows.append(ranged_part_and_segment(urls[index]))
    rows.extend((
        '#EXT-X-PRELOAD-HINT:TYPE=PART,URI="./part-last.mp4"\n',
        '#EXT-X-RENDITION-REPORT:URI="../other.m3u8",LAST-MSN=12\n',
    ))
    return "".join(rows).replace("\n", "\r\n")


def late_wide():
    rows = [MEDIA + "0\n" + PART_INFO, INIT_MAP]
    rows.extend(ranged_part_and_segment(f"{CDN_PATH}stream-{i}.m4s") for i in range(21))
    rows.extend(ranged_part_and_segment(f"a-{i}.m4s?q={LONG_QUERY}") for i in range(21, 24))
    return "".join(rows).replace("\n", "\r\n")


def wide(relative=True, parts=False):
    rows = [MEDIA + "512\n"]
    if parts:
        rows.append(PART_INFO)
    for i in range(4096):
        if parts:
            rows.append(f'#EXT-X-PART:DURATION=1,URI="part-{i % 2}.m4s?opaque={UPPER_OPAQUE}"\n' * 2)
        if relative:
            rows.append(f"#EXTINF:4,\nvideo-{i}.m4s?opaque={LOWER_OPAQUE}\n")
        else:
            opaque = UPPER_OPAQUE if i % 2 else LOWER_OPAQUE
            rows.append(f"#EXTINF:4,\n{CDN_PATH}video-{i % 2}.m4s?opaque={opaque}\n")
    rows.append("#EXT-X-ENDLIST\n")
    return "".join(rows)


def unique_parts(count):
    rows = [PART_HEADER]
    for i in range(count):
        rows.append(f'#EXT-X-PART:DURATION=1,URI="part-{i:05}.mp4",INDEPENDENT=YES\n')
        if i % 4 == 3:
            rows.append(f"#EXTINF:4,\nsegment-{i // 4:05}.mp4\n")
    return "".join(rows)


def changing_key_map(count):
    rows = [TARGET_HEADER]
    for i in range(count):
        identity = i if i % 7 else i // 7
        url = f"k-{identity:05}.mp4"
        rows.append("#EXT-X-KEY:METHOD=NONE\n" if i % 8 == 3
                    else f'#EXT-X-KEY:METHOD=AES-128,URI="{url}"\n')
        rows.append(f'#EXT-X-MAP:URI="m-{identity:05}.mp4",BYTERANGE="4@0"\n')
        rows.append(f"#EXTINF:4,\n#EXT-X-BYTERANGE:32@{i * 32}\n")
        rows.append("#padding\n" * (i % 3))
        rows.append(url + "\n")
    return "".join(rows)


def key_map_part_overlap():
    rows = [PART_HEADER]
    for i in range(72):
        name = f"part-{i // 3}.mp4"
        rows.extend((
            f'#EXT-X-KEY:METHOD=AES-128,URI="{name}"\n',
            f'#EXT-X-MAP:URI="{name}",BYTERANGE="4@0"\n',
            f'#EXT-X-PART:DURATION=1,URI="{name}",BYTERANGE="32@3"\n',
            f'#EXT-X-PART:DURATION=1,URI="{name}",BYTERANGE="32"\n',
            f"#EXTINF:4,\n{name}\n",
        ))
    return "".join(rows)


def updated_date_ranges():
    rows = [TARGET_HEADER]
    rows.extend(f'#EXT-X-DATERANGE:ID="id-{i:04}",START-DATE="2026-01-01T00:00:00Z"\n' + MEDIA_ROW
                for i in range(512))
    rows.extend(f'#EXT-X-DATERANGE:ID="id-{i:04}",DURATION=8.0\n' for i in range(0, 512, 16))
    rows.extend(f'#EXT-X-DATERANGE:ID="id-{i:04}",END-DATE="2026-01-01T00:00:16Z"\n'
                for i in range(0, 512, 16))
    return "".join(rows)


def repeated_metadata(count=4096, evict=False):
    rows = [MASTER + "#EXT-X-TARGETDURATION:4\n"]
    repeated = '#EXT-X-KEY:METHOD=AES-128,URI="secret.bin",IV=0x071ABCDEF,KEYFORMAT="identity"'
    keys = (
        repeated,
        '#EXT-X-KEY:METHOD=NONE,URI="ignored.bin"',
        '#EXT-X-KEY:METHOD=AES-128,URI="ignored.bin",URI="",IV=bad',
        '#EXT-X-KEY:METHOD=AES-128,URI="alternate.bin",IV=0x02',
    )
    mapping = '#EXT-X-MAP:BYTERANGE="4@0",URI="init.mp4"'
    for i in range(count):
        rotation = i % 17
        key = keys[(rotation + 1) // 2] if evict and 1 <= rotation <= 6 else repeated
        uri = f"media-{i:04d}.mp4" if evict else "media.mp4"
        map_tag = '#EXT-X-MAP:URI="alternate.mp4",BYTERANGE="6@4"' if evict and i % 9 == 0 else mapping
        rows.append(f"{key}\n{map_tag}\n#EXTINF:4,\n#EXT-X-BYTERANGE:32@{32 * i}\n{uri}\n")
    rows.append("#EXT-X-ENDLIST\n")
    return "".join(rows)


def wide_metadata():
    pad = "p" * 65536
    key = f'#EXT-X-KEY:METHOD=AES-128,OTHER="{pad}",URI="key.bin",IV=0x40\n'
    mapping = f'#EXT-X-MAP:OTHER="{pad}",URI="init.mp4",BYTERANGE="4@0"\n'
    segment = key + mapping + "#EXTINF:4,\nsegment.mp4\n"
    return MASTER + "#EXT-X-TARGETDURATION:7\n" + segment * 5 + "#EXT-X-ENDLIST\n"


def range_transitions():
    rows = [MASTER + '#EXT-X-TARGETDURATION:7\n#EXT-X-MAP:URI="init.mp4",BYTERANGE="4@0"\n']
    ranges = (("3@4", "7@4"), ("3@4", ""), ("4@11", "bad"), ("6@12",), ("5",),
              ("5@9223372036854775807",), (), ("2@28",), ("2",), ("6@-1",), ("32@0",),
              ("7 @ 9223372036854775800",), ("1@9223372036854775807",))
    for tags in ranges:
        rows.append("#EXTINF:4,\n")
        rows.extend(f"#EXT-X-BYTERANGE:{tag}\n" for tag in tags)
        rows.append("segment.mp4\n")
    rows.append("#EXT-X-ENDLIST\n")
    return "".join(rows)


GENERATORS = {
    "master-small.m3u8": lambda: master(8),
    "master-large.m3u8": lambda: master(1024),
    "master-aux-large.m3u8": master_aux,
    "interleaved.m3u8": interleaved,
    "late-wide.m3u8": late_wide,
    "wide-unique-relative-4k.m3u8": wide,
    "wide-repeated-absolute-4k.m3u8": lambda: wide(relative=False),
    "wide-ll-hls-4k.m3u8": lambda: wide(parts=True),
    "unique-parts-4096.m3u8": lambda: unique_parts(4096),
    "unique-parts-8192.m3u8": lambda: unique_parts(8192),
    "changing-key-map-64.m3u8": lambda: changing_key_map(64),
    "changing-key-map-4096.m3u8": lambda: changing_key_map(4096),
    "key-map-part-overlap.m3u8": key_map_part_overlap,
    "date-ranges-512-and-updates.m3u8": updated_date_ranges,
    "zero-retained.m3u8": lambda: TARGET_HEADER + MEDIA_ROW * 16,
    "metadata-dense.m3u8": repeated_metadata,
    "metadata-eviction.m3u8": lambda: repeated_metadata(evict=True),
    "metadata-tiny.m3u8": lambda: repeated_metadata(count=8),
    "metadata-wide.m3u8": wide_metadata,
    "range-transitions.m3u8": range_transitions,
} | MEDIA_PROFILE_GENERATORS
