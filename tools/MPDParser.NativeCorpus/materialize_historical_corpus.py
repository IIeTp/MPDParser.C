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
PAYLOAD = CORPUS / 'historical-dash-inputs.zip'
GENERATORS = DASH_GENERATORS | HLS_GENERATORS
MPEG_ROOT = ('https://raw.githubusercontent.com/MPEGGroup/DASHSchema/'
             'cc941bd4e2e4fb3ea6c7b1c37d3d5edf2ef3fbfe/')


def load_bytes(row, payload, mpeg_source, hls_source, documents):
    filename = PurePosixPath(row['archive_name']).name
    limit = int(row['bytes']) + 1
    if row['source'] == 'generate':
        return GENERATORS[filename]().encode('ascii')
    if row['source'] == 'mpeg':
        name = filename.removeprefix('mpeg-')
        if mpeg_source is not None:
            with (mpeg_source / name).open('rb') as fixture:
                return fixture.read(limit)
        return fetch(MPEG_ROOT + name, limit)
    if row['source'] == 'payload':
        with payload.open(row['archive_name']) as fixture:
            return fixture.read(limit)
    if row['source'] in ('apple', 'hls-document'):
        if hls_source is not None:
            with (hls_source / filename).open('rb') as fixture:
                return fixture.read(limit)
        if row['source'] == 'hls-document':
            return documents[filename]
        return fetch(row['provenance'], limit)
    raise ValueError(f"unknown source for {row['archive_name']}")


def materialize(row, payload, path, mpeg_source, hls_source, documents):
    identifier = row['fixture']
    data = load_bytes(row, payload, mpeg_source, hls_source, documents)
    digest = hashlib.sha256(data).hexdigest()
    if len(data) != int(row['bytes']) or digest != row['sha256']:
        raise ValueError(f"{identifier} yielded {len(data)} bytes/{digest}, "
                         f"expected {row['bytes']} bytes/{row['sha256']}")
    path.write_bytes(data)
    return identifier + '\t' + path.as_posix()


def read_catalog(name):
    with (CORPUS / name).open(encoding='utf-8', newline='') as stream:
        rows = list(csv.DictReader(stream))
    if not rows or len({row['fixture'] for row in rows}) != len(rows):
        raise ValueError(f'{name} must contain distinct fixtures')
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mpeg-source', type=Path, help='Use a local checkout of the pinned MPEG examples')
    parser.add_argument('--hls-source', type=Path, help='Use a local copy of the official HLS playlists')
    parser.add_argument('--output', required=True, type=Path, help='Directory for verified fixtures and additional.tsv')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    output = args.output.resolve()
    dash = read_catalog('historical-dash.csv')
    hls = read_catalog('historical-hls.csv')
    index = output / 'additional.tsv'
    index.unlink(missing_ok=True)
    rows = dash + hls
    if len({row['fixture'] for row in rows}) != len(rows):
        raise ValueError('DASH and HLS catalogs overlap')
    paths = []
    for row in rows:
        path = (output / row['fixture']).resolve()
        if not path.is_relative_to(output):
            raise ValueError(f"path escapes output directory for {row['fixture']}")
        path.parent.mkdir(parents=True, exist_ok=True)
        paths.append(path)
    documents = {} if args.hls_source else read_document_examples()
    with ZipFile(PAYLOAD) as payload, ThreadPoolExecutor(max_workers=8) as pool:
        entries = list(pool.map(lambda row, path: materialize(
            row, payload, path, args.mpeg_source, args.hls_source, documents), rows, paths))
    with index.open('w', encoding='utf-8', newline='\n') as stream:
        stream.write('\n'.join(entries) + '\n')
    print(f'Verified {len(dash)} additional DASH and {len(hls)} additional HLS fixtures. Index {index}')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(f'Historical corpus preparation failed. {error}')
