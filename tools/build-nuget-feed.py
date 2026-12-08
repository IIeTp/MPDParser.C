"""Build a NuGet restore feed from stable, public MPDParser.C GitHub releases."""

import argparse
from hashlib import sha256
from io import BytesIO
from itertools import count
import json
import os
from pathlib import Path
import re
from urllib.parse import urlsplit
from urllib.request import Request, urlopen
import xml.etree.ElementTree as ET
from zipfile import BadZipFile, ZipFile


PACKAGE_ID = "MPDParser.C"
PACKAGE_PATH = PACKAGE_ID.lower()
COMPONENT = r"(?:0|[1-9][0-9]*)"
STABLE_TAG = re.compile(rf"v({COMPONENT}\.{COMPONENT}\.{COMPONENT})")


def release_packages(repository):
    token = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")
    packages = {}
    for page in count(1):
        request = Request(
            f"https://api.github.com/repos/{repository}/releases?per_page=100&page={page}",
            headers={"Accept": "application/vnd.github+json", "User-Agent": "MPDParser.C-feed"},
        )
        if token:
            request.add_unredirected_header("Authorization", f"Bearer {token}")
        with urlopen(request, timeout=30) as response:
            releases = json.load(response)

        for release in releases:
            match = STABLE_TAG.fullmatch(release["tag_name"])
            if not match or release["draft"] or release["prerelease"]:
                continue
            version = match[1]
            for asset in release["assets"]:
                if asset["name"] != f"{PACKAGE_ID}.{version}.nupkg":
                    continue
                if version in packages or asset["state"] != "uploaded":
                    raise ValueError(f"Invalid or duplicate release asset {asset['name']}.")
                packages[version] = asset
        if len(releases) < 100:
            return packages


def download_package(repository, version, asset):
    name = asset["name"]
    # This request may redirect to GitHub's asset host. It carries no API token.
    with urlopen(f"https://github.com/{repository}/releases/download/v{version}/{name}", timeout=60) as response:
        package = response.read()
    if len(package) != asset["size"]:
        raise ValueError(f"Size mismatch for release asset {name}.")
    digest = asset.get("digest")
    if digest and digest != f"sha256:{sha256(package).hexdigest()}":
        raise ValueError(f"SHA-256 mismatch for release asset {name}.")

    with ZipFile(BytesIO(package)) as archive:
        nuspec = archive.read(f"{PACKAGE_ID}.nuspec")
    metadata = ET.fromstring(nuspec).find("{*}metadata")
    if metadata is None or (metadata.findtext("{*}id"), metadata.findtext("{*}version")) != (PACKAGE_ID, version):
        raise ValueError(f"Package ID or version mismatch for release asset {name}.")
    return package, nuspec


def write_json(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8", newline="\n")


def build_feed(repository, base_url, output):
    packages = release_packages(repository)
    if not packages:
        raise ValueError(f"No stable public {PACKAGE_ID} packages found in {repository}.")

    package_root = output / "flatcontainer" / PACKAGE_PATH
    versions = sorted(packages, key=lambda version: tuple(map(int, version.split("."))))
    for version in versions:
        package, nuspec = download_package(repository, version, packages[version])
        directory = package_root / version
        directory.mkdir(parents=True, exist_ok=True)
        (directory / f"{PACKAGE_PATH}.{version}.nupkg").write_bytes(package)
        (directory / f"{PACKAGE_PATH}.nuspec").write_bytes(nuspec)

    write_json(package_root / "index.json", {"versions": versions})
    write_json(output / "index.json", {
        "version": "3.0.0",
        "resources": [{"@id": f"{base_url.rstrip('/')}/flatcontainer/", "@type": "PackageBaseAddress/3.0.0"}],
    })
    return versions


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repository", required=True, help="GitHub repository in OWNER/NAME form.")
    parser.add_argument("--base-url", required=True, help="Public URL of the feed directory, without index.json.")
    parser.add_argument("--output", type=Path, required=True, help="Directory to generate.")
    args = parser.parse_args()
    if not re.fullmatch(r"[A-Za-z0-9-]+/[A-Za-z0-9_.-]+", args.repository):
        parser.error("--repository must be a GitHub repository in OWNER/NAME form")

    try:
        base = urlsplit(args.base_url)
        if base.scheme not in {"http", "https"} or not base.hostname or base.username is not None or base.query or base.fragment:
            parser.error("--base-url must be an absolute HTTP(S) URL without credentials, query, or fragment")
        versions = build_feed(args.repository, args.base_url, args.output)
    except (OSError, ValueError, KeyError, ET.ParseError, BadZipFile) as error:
        parser.exit(1, f"Could not build NuGet feed: {error}\n")
    print(f"Built {PACKAGE_ID} restore feed for {', '.join(versions)}.")


if __name__ == "__main__":
    main()
