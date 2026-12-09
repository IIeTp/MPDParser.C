"""Reproduce the exact bytes of the synthetic historical HLS fixtures."""

MASTER = "#EXTM3U\n#EXT-X-VERSION:7\n"
MEDIA = "#EXTM3U\n#EXT-X-VERSION:9\n#EXT-X-TARGETDURATION:4\n#EXT-X-MEDIA-SEQUENCE:"
PART_INFO = "#EXT-X-PART-INF:PART-TARGET=1\n"
CDN_PATH = "https://cdn.example.test/live/"
INIT_MAP = f'#EXT-X-MAP:URI="{CDN_PATH}init.mp4",BYTERANGE="110@0"\n'
LOWER_OPAQUE = "abcdefghijklmnopqrstuvwxyz0123456789-_" * 29
UPPER_OPAQUE = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ_-" * 29
LONG_QUERY = "a" * 1100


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


GENERATORS = {
    "master-small.m3u8": lambda: master(8),
    "master-large.m3u8": lambda: master(1024),
    "master-aux-large.m3u8": master_aux,
    "interleaved.m3u8": interleaved,
    "late-wide.m3u8": late_wide,
    "wide-unique-relative-4k.m3u8": wide,
    "wide-repeated-absolute-4k.m3u8": lambda: wide(relative=False),
    "wide-ll-hls-4k.m3u8": lambda: wide(parts=True),
}
