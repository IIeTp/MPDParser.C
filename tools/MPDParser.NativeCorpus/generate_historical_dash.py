"""Deterministic DASH stress fixtures reconstructed from the historical byte inventory."""

XMLNS = ' xmlns="urn:mpeg:dash:schema:mpd:2011"'
VIDEO = '<AdaptationSet mimeType="video/mp4">'
CLOSE = '</AdaptationSet></Period></MPD>'
STATIC = '<MPD mediaPresentationDuration="PT131072S">'
LIVE = '<MPD type="dynamic" availabilityStartTime="1970-01-01" timeShiftBufferDepth="PT32S">'
TIMELINE = '<SegmentTemplate timescale="1000" media="s-$Time$.m4s"><SegmentTimeline>'
END_TIMELINE = '</SegmentTimeline></SegmentTemplate>'


def rows(values):
    return ''.join(f'<S d="{duration}"/>' for duration in values)


def representations(count, bandwidth=1000000):
    return ''.join(f'<Representation id="{i}" bandwidth="{bandwidth}"/>' for i in range(count))


def shared_timeline(root, segment_rows, tracks, solo_last=False):
    result = root + '<Period>' + VIDEO + TIMELINE + segment_rows + END_TIMELINE
    result += representations(tracks - solo_last)
    if solo_last:
        result += (f'<Representation id="{tracks - 1}" bandwidth="1000000">'
                   '<SegmentTemplate><SegmentTimeline><S t="12" d="3993" r="60"/>'
                   + END_TIMELINE + '</Representation>')
    return result + CLOSE


def signed_list():
    return (f'<MPD{XMLNS}><Period>{VIDEO}<Representation id="v" bandwidth="1000000">'
            '<SegmentList><Initialization sourceURL="header.m4s"/>'
            + ''.join(f'<SegmentURL media="../video/{i}.m4s?auth=a%2F{i}&amp;exp=123#track"/>'
                      for i in range(32768))
            + '</SegmentList></Representation>' + CLOSE)


def comment():
    return ('<!--' + 'x' * (4 * 1024 * 1024)
            + f'--><MPD{XMLNS} mediaPresentationDuration="PT6S"><Period>{VIDEO}'
            '<SegmentTemplate duration="2" media="p-$Number$.m4s"/>'
            '<Representation id="v" bandwidth="1000000"/>' + CLOSE)


def number(template):
    return ('<MPD mediaPresentationDuration="PT32768S"><Period>' + VIDEO
            + '<SegmentTemplate duration="1" timescale="1" startNumber="22999" '
            'initialization="init-$RepresentationID$.mp4" '
            f'media="s-{template}.m4s?auth=a%2Fb&amp;exp=123#track"/>'
            '<Representation id="v" bandwidth="1000000"/>' + CLOSE)


def clocked_periods():
    start = ('<MPD type="dynamic" availabilityStartTime="1970-01-01" '
             'timeShiftBufferDepth="PT128S" mediaPresentationDuration="PT128S">')
    period = (VIDEO + '<SegmentTemplate timescale="1" duration="1" '
              'initialization="init-$RepresentationID$.mp4" media="seg-$Number%04d$.m4s"/>'
              + representations(4, 1000) + '</AdaptationSet></Period>')
    clock = ['duration="PT4S"'] + [f'duration="PT4S" start="PT{i}S"' for i in range(8, 128, 8)]
    return start + ''.join(f'<Period {attrs}>{period}<Period >{period}' for attrs in clock) + '</MPD>'


def fallback_timeline():
    tracks = []
    for i, last_duration in enumerate((4001, 4001, 4201, 4301)):
        tracks.append(f'<Representation id="v{i}" bandwidth="1">'
                      '<SegmentTemplate timescale="1000" media="$RepresentationID$-$Time$.m4s">'
                      '<SegmentTimeline>' + rows([4000, 4001] * 95 + [4000, last_duration])
                      + END_TIMELINE + '</Representation>')
    return f'<MPD{XMLNS}><Period>{VIDEO}' + ''.join(tracks) + CLOSE


def long_list(distinct):
    media = 'https://cdn.example.test/video/clip.m4s?sig=' + 'a' * 65536 + '&amp;v=1'
    segments = []
    for i in range(128):
        query = f'&amp;n={i}' if distinct else ''
        segments.append(f'<SegmentURL media="{media}{query}" mediaRange="{32*i}-{32*i+31}"/>')
    return ('<MPD><Period><AdaptationSet><SegmentList><Initialization sourceURL="init.m4s"/>'
            + ''.join(segments) + '</SegmentList><Representation id="v" bandwidth="1000"/>' + CLOSE)


def dense_inherited():
    return ('<MPD><BaseURL>https://CDN.example.test:443/root/</BaseURL><Period><SegmentList>'
            + ''.join(f'<SegmentURL media="../common/{i}.m4s?sig=z%2F{i}&amp;exp=456#seg"/>'
                      for i in range(1024))
            + '</SegmentList><AdaptationSet><BaseURL>one/two/</BaseURL><Representation id="one"/>'
            '<Representation id="two"><BaseURL>other/path/</BaseURL></Representation></AdaptationSet>'
            '<AdaptationSet><BaseURL>three/four/</BaseURL><Representation id="three"/>'
            '<Representation id="four"/>' + CLOSE)


def dense_short_ranges():
    segments = []
    for i in range(8192):
        index = i // 4
        start = i * 4096 + 1024
        byte_range = '' if i % 4 == 1 else f' mediaRange="{start}-{start+4095}"'
        segments.append(f'<SegmentURL media="../video/{index}.m4s?auth=q%2F{index}&amp;exp=123#track"{byte_range}/>')
    return ('<MPD><Period><AdaptationSet><SegmentList><Initialization sourceURL="video.mp4" range="0-1023"/>'
            + ''.join(segments) + '</SegmentList><Representation id="ranges"/>' + CLOSE)


def irregular_rows(count):
    return rows(4000 + i % 3 for i in range(count))


GENERATORS = {
    'segmentlist-signed-32768.mpd': signed_list,
    'comment-4mib.mpd': comment,
    'number-decimal-32768.mpd': lambda: number('$Number%08d$'),
    'number-lower-32768.mpd': lambda: number('$Number%08x$'),
    'number-upper-32768.mpd': lambda: number('$Number%08X$'),
    'number-time-32768.mpd': lambda: number('$Number%08d$-$Time$'),
    'clocked-periods.mpd': clocked_periods,
    'irregular-timeline.mpd': lambda: shared_timeline(STATIC, irregular_rows(32768), 4),
    'recipe-run-capacity-fallback.mpd': fallback_timeline,
    'implicit-timeline.mpd': lambda: shared_timeline(STATIC, '<S d="4000"/>' * 32768, 4),
    'live-implicit-timeline.mpd': lambda: shared_timeline(LIVE, '<S d="4000"/>' * 32768, 4),
    'live-explicit-timeline.mpd': lambda: shared_timeline(
        LIVE, ''.join(f'<S t="{i*4000}" d="4000"/>' for i in range(32768)), 4),
    'live-repeat-timeline.mpd': lambda: shared_timeline(LIVE, '<S t="0" d="4000" r="-1"/>', 4),
    'long-repeated-list.mpd': lambda: long_list(False),
    'long-unique-list.mpd': lambda: long_list(True),
    'shared-irregular-513-tracks.mpd': lambda: shared_timeline(STATIC, irregular_rows(64), 513, True),
    'shared-irregular-one-track.mpd': lambda: shared_timeline(STATIC, irregular_rows(32768), 1),
    'shared-irregular-split-4-tracks.mpd': lambda: shared_timeline(STATIC, irregular_rows(32768), 4, True),
    'dense-short-inherited.mpd': dense_inherited,
    'dense-short-ranges.mpd': dense_short_ranges,
}
