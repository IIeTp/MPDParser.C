"""Extract the archived playlist examples from the official HLS documents."""

import json
import re
from urllib.request import urlopen

RFC_TEXT = 'https://www.rfc-editor.org/rfc/rfc8216.txt'
APPLE_LL_HLS = ('https://developer.apple.com/tutorials/data/documentation/http-live-streaming/'
                'enabling-low-latency-http-live-streaming-hls.json')


def fetch(url, limit):
    for attempt in range(3):
        try:
            with urlopen(url, timeout=30) as response:
                return response.read(limit)
        except OSError:
            if attempt == 2:
                raise


def extract_rfc_playlists(document):
    sections = {}
    lines = None
    playlist = False
    continued = False
    for raw in document.split('\n'):
        line = raw.lstrip('\f').rstrip('\r')
        if line.startswith('8.8.'):
            break
        heading = re.match(r'^8\.([1-7])\.\s+\S', line)
        if heading:
            lines = sections.setdefault(heading[1], [])
            playlist = continued = False
        elif lines is not None and line.strip() == '#EXTM3U':
            lines.append('#EXTM3U')
            playlist = True
        elif playlist and re.match(r'^\d+\.', line):
            playlist = False
        elif playlist and line.startswith('   ') and line.strip():
            value = re.sub(r'\s+\\$', '', line.strip())
            if re.match(r'^(Pantos\s*&\s*May|RFC 8216)\b', value):
                continue
            # The RFC wraps long attributes across lines and page breaks.
            if continued or (lines[-1].startswith('#EXT-X-') and lines[-1].endswith(',') and not value.startswith('#')):
                lines[-1] += value
            else:
                lines.append(value)
            continued = line.rstrip().endswith('\\')
    if len(sections) != 7 or any(len(lines) < 2 for lines in sections.values()):
        raise ValueError('Expected seven playlist examples in RFC 8216')
    return {f'rfc8216-8-{section}.m3u8': ('\n'.join(lines) + '\n').encode('utf-8')
            for section, lines in sections.items()}


def extract_apple_playlist(document):
    pending = list(reversed(document['primaryContentSections']))
    while pending:
        item = pending.pop()
        if isinstance(item, dict):
            code = item.get('code')
            if (isinstance(code, list) and code and code[0].strip() == '#EXTM3U'
                    and any(line.startswith('#EXT-X-PART:') for line in code)
                    and any(line.startswith('#EXT-X-PRELOAD-HINT:') for line in code)):
                return ('\n'.join(code) + '\n').encode('utf-8')
            pending.extend(reversed(item.values()))
        elif isinstance(item, list):
            pending.extend(reversed(item))
    raise ValueError('Apple LL-HLS playlist example was not found')


def read_document_examples(unavailable=None, rfc_source=None):
    limit = 4 * 1024 * 1024
    examples = {}
    if rfc_source is not None:
        # A supplied file must be readable even in a partial run.
        examples.update(extract_rfc_playlists(rfc_source.read_text(encoding='utf-8')))
    else:
        try:
            examples.update(extract_rfc_playlists(fetch(RFC_TEXT, limit).decode('utf-8')))
        except OSError as error:
            if unavailable is None:
                raise
            for i in range(1, 8):
                unavailable[f'rfc8216-8-{i}.m3u8'] = str(error)
    try:
        examples['apple-ll-hls.m3u8'] = extract_apple_playlist(json.loads(fetch(APPLE_LL_HLS, limit)))
    except OSError as error:
        if unavailable is None:
            raise
        unavailable['apple-ll-hls.m3u8'] = str(error)
    return examples
