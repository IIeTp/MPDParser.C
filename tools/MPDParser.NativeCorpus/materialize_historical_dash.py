"""Append byte-locked historical DASH files to the existing native corpus format."""

import argparse
import csv
import hashlib
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path, PurePosixPath
from urllib.request import urlopen
from zipfile import ZipFile

from generate_historical_dash import GENERATORS

CATALOG = Path(__file__).with_name('historical-dash.csv')
PAYLOAD = CATALOG.with_name('historical-dash-inputs.zip')
MPEG_ROOT = ('https://raw.githubusercontent.com/MPEGGroup/DASHSchema/'
             'cc941bd4e2e4fb3ea6c7b1c37d3d5edf2ef3fbfe/')


def load_bytes(row, payload, mpeg_source):
    filename = PurePosixPath(row['archive_name']).name
    limit = int(row['bytes']) + 1
    if row['source'] == 'generate':
        return GENERATORS[filename]().encode('ascii')
    if row['source'] == 'mpeg':
        name = filename.removeprefix('mpeg-')
        if mpeg_source is not None:
            with (mpeg_source / name).open('rb') as fixture:
                return fixture.read(limit)
        for attempt in range(3):
            try:
                with urlopen(MPEG_ROOT + name, timeout=30) as response:
                    return response.read(limit)
            except OSError:
                if attempt == 2:
                    raise
    if row['source'] == 'payload':
        with payload.open(row['archive_name']) as fixture:
            return fixture.read(limit)
    raise ValueError(f"unknown source for {row['archive_name']}")


def materialize(row, payload, path, mpeg_source):
    identifier = row['fixture']
    data = load_bytes(row, payload, mpeg_source)
    digest = hashlib.sha256(data).hexdigest()
    if len(data) != int(row['bytes']) or digest != row['sha256']:
        raise ValueError(f"{identifier} yielded {len(data)} bytes/{digest}, "
                         f"expected {row['bytes']} bytes/{row['sha256']}")
    path.write_bytes(data)
    return identifier + '\t' + path.as_posix()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mpeg-source', type=Path, help='Use a local checkout of the pinned MPEG examples')
    parser.add_argument('--output', required=True, type=Path, help='Directory for verified fixtures and additional.tsv')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    output = args.output.resolve()
    with CATALOG.open(encoding='utf-8', newline='') as stream:
        rows = list(csv.DictReader(stream))
    if len(rows) != 68 or len({row['fixture'] for row in rows}) != len(rows):
        raise ValueError('Historical DASH catalog must contain 68 distinct additional fixtures')
    index = output / 'additional.tsv'
    index.unlink(missing_ok=True)
    paths = []
    for row in rows:
        path = (output / row['fixture']).resolve()
        if not path.is_relative_to(output):
            raise ValueError(f"path escapes output directory for {row['fixture']}")
        path.parent.mkdir(parents=True, exist_ok=True)
        paths.append(path)
    with ZipFile(PAYLOAD) as payload, ThreadPoolExecutor(max_workers=8) as pool:
        entries = list(pool.map(lambda row, path: materialize(row, payload, path, args.mpeg_source), rows, paths))
    with index.open('w', encoding='utf-8', newline='\n') as stream:
        stream.write('\n'.join(entries) + '\n')
    print(f'Verified {len(entries)} additional DASH fixtures. Index {index}')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(f'Historical DASH corpus preparation failed. {error}')
