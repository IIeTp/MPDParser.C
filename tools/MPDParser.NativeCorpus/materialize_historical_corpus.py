"""Materialize the historical DASH and HLS corpora and verify every input's bytes."""

import argparse
import csv
import hashlib
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path, PurePosixPath
from zipfile import ZipFile

from fetch_historical_hls import fetch, read_document_examples
from generate_historical_dash import GENERATORS as DASH_GENERATORS
from generate_historical_hls import GENERATORS as HLS_GENERATORS

CORPUS = Path(__file__).parent
REPOSITORY = CORPUS.parents[1].resolve()
FIXTURES = REPOSITORY / 'tests' / 'fixtures'
DASH_PAYLOAD = CORPUS / 'historical-dash-inputs.zip'
HLS_PAYLOAD = CORPUS / 'historical-hls-inputs.zip'
GENERATORS = DASH_GENERATORS | HLS_GENERATORS
MPEG_ROOT = ('https://raw.githubusercontent.com/MPEGGroup/DASHSchema/'
             'cc941bd4e2e4fb3ea6c7b1c37d3d5edf2ef3fbfe/')


def load_bytes(row, payloads, mpeg_source, hls_source, documents):
    filename = PurePosixPath(row['archive_name']).name
    limit = int(row['bytes']) + 1
    if row['source'] == 'generate':
        return GENERATORS[filename]().encode('ascii')
    if row['source'] == 'normalize-lf':
        fixture = (REPOSITORY / row['archive_name']).resolve()
        if not fixture.is_relative_to(FIXTURES) or fixture.suffix != PurePosixPath(row['fixture']).suffix:
            raise ValueError(f"{row['fixture']} must reference a local manifest fixture of the same type")
        with fixture.open('rb') as stream:
            return stream.read(2 * limit).replace(b'\r\n', b'\n')
    if row['source'] == 'mpeg':
        name = filename.removeprefix('mpeg-')
        if mpeg_source is not None:
            with (mpeg_source / name).open('rb') as fixture:
                return fixture.read(limit)
        return fetch(MPEG_ROOT + name, limit)
    if row['source'] in payloads:
        with payloads[row['source']].open(row['archive_name']) as fixture:
            return fixture.read(limit)
    if row['source'] in ('apple', 'hls-document'):
        if hls_source is not None:
            with (hls_source / filename).open('rb') as fixture:
                return fixture.read(limit)
        if row['source'] == 'hls-document' or filename in documents:
            return documents[filename]
        return fetch(row['provenance'], limit)
    raise ValueError(f"unknown source for {row['archive_name']}")


def materialize(row, payloads, path, previous_path, mpeg_source, hls_source, documents):
    identifier = row['fixture']
    data = load_bytes(row, payloads, mpeg_source, hls_source, documents)
    digest = hashlib.sha256(data).hexdigest()
    if len(data) != int(row['bytes']) or digest != row['sha256']:
        raise ValueError(f"{identifier} yielded {len(data)} bytes/{digest}, "
                         f"expected {row['bytes']} bytes/{row['sha256']}")
    path.write_bytes(data)
    fields = [identifier, path.as_posix()]
    if previous_path is not None:
        fields.append(previous_path.as_posix())
    return '\t'.join(fields)


def read_catalog(name):
    with (CORPUS / name).open(encoding='utf-8', newline='') as stream:
        rows = list(csv.DictReader(stream))
    if not rows or len({row['fixture'] for row in rows}) != len(rows):
        raise ValueError(f'{name} must contain distinct fixtures')
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mpeg-source', type=Path, help='Use a local checkout of the pinned MPEG examples')
    local = parser.add_mutually_exclusive_group()
    local.add_argument('--hls-source', type=Path, help='Use a local copy of the official HLS playlists')
    local.add_argument('--rfc-source', type=Path, help='Extract seven playlists from a local RFC 8216 text file')
    parser.add_argument('--allow-unavailable-hls', action='store_true',
                        help='Report official HLS download failures separately during local profiling')
    parser.add_argument('--output', required=True, type=Path, help='Directory for verified fixtures and additional.tsv')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    output = args.output.resolve()
    dash = read_catalog('historical-dash.csv')
    hls = read_catalog('historical-hls.csv')
    index = output / 'additional.tsv'
    index.unlink(missing_ok=True)
    (output / 'unavailable.csv').unlink(missing_ok=True)
    rows = dash + hls
    if len({row['fixture'] for row in rows}) != len(rows):
        raise ValueError('DASH and HLS catalogs overlap')
    paths = {}
    for row in rows:
        path = (output / row['fixture']).resolve()
        if not path.is_relative_to(output):
            raise ValueError(f"path escapes output directory for {row['fixture']}")
        path.parent.mkdir(parents=True, exist_ok=True)
        paths[row['fixture']] = path
    standalone_hls = {row['fixture'] for row in hls if not row.get('previous')}
    for row in hls:
        previous = row.get('previous')
        if previous and previous not in standalone_hls:
            raise ValueError(f"{row['fixture']} needs a standalone HLS fixture as its previous snapshot")
    unavailable = {} if args.allow_unavailable_hls and not args.hls_source else None
    documents = {} if args.hls_source else read_document_examples(unavailable, args.rfc_source)
    # Keep transport errors distinct from hash failures, corrupt examples
    # and failed writes. Only downloads may be omitted in a local run.
    if unavailable is not None:
        for row in hls:
            if row['source'] == 'apple':
                filename = PurePosixPath(row['archive_name']).name
                try:
                    documents[filename] = fetch(row['provenance'], int(row['bytes']) + 1)
                except OSError as error:
                    unavailable[filename] = str(error)
        skipped = {}
        for row in hls:
            filename = PurePosixPath(row['archive_name']).name
            if row['source'] in ('apple', 'hls-document') and filename in unavailable:
                skipped[row['fixture']] = unavailable[filename]
        with (output / 'unavailable.csv').open('w', encoding='utf-8', newline='') as stream:
            writer = csv.writer(stream)
            writer.writerow(('fixture', 'error'))
            writer.writerows(skipped.items())
        if skipped:
            if any(row.get('previous') in skipped for row in hls):
                raise ValueError('A previous snapshot is unavailable')
            print(f'Partial local corpus, {len(skipped)} HLS downloads unavailable. See unavailable.csv', file=sys.stderr)
            hls = [row for row in hls if row['fixture'] not in skipped]
            rows = dash + hls
    with (ZipFile(DASH_PAYLOAD) as dash_payload, ZipFile(HLS_PAYLOAD) as hls_payload,
          ThreadPoolExecutor(max_workers=8) as pool):
        payloads = {'payload': dash_payload, 'hls-payload': hls_payload}
        entries = list(pool.map(lambda row: materialize(row, payloads, paths[row['fixture']],
            paths.get(row.get('previous')), args.mpeg_source, args.hls_source, documents), rows))
    with index.open('w', encoding='utf-8', newline='\n') as stream:
        stream.write('\n'.join(entries) + '\n')
    print(f'Verified {len(dash)} additional DASH and {len(hls)} additional HLS fixtures. Index {index}')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(f'Historical corpus preparation failed. {error}')
