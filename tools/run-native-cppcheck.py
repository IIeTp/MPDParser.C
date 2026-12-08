import argparse
import json
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
import xml.etree.ElementTree as ET


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
NATIVE_SOURCE = REPOSITORY_ROOT / "native" / "MPDParser.C"
ANALYSIS_FAILURES = {"internalAstError", "internalError", "unknownMacro"}


def compiled_sources(database):
    entries = json.loads(database.read_text(encoding="utf-8"))
    sources = {(Path(entry["directory"]) / entry["file"]).resolve() for entry in entries}
    manifest = (NATIVE_SOURCE / "sources.txt").read_text(encoding="utf-8").splitlines()
    expected = {(NATIVE_SOURCE / source).resolve() for source in manifest if source.endswith(".c")}
    missing = expected - sources
    if not expected or missing:
        names = ", ".join(str(path.relative_to(REPOSITORY_ROOT)) for path in sorted(missing))
        raise ValueError(f"Incomplete compile database {database} (missing sources: {names})")
    return expected


def read_findings(report):
    results = ET.parse(report).getroot()
    errors = results.find("errors")
    if results.tag != "results" or results.get("version") != "2" or errors is None:
        raise ValueError(f"Invalid Cppcheck XML report {report}")

    findings = []
    failures = []
    for diagnostic in errors:
        identifier = diagnostic.attrib["id"]
        message = diagnostic.attrib["msg"]
        location = diagnostic.find("location")
        if (
            identifier in ANALYSIS_FAILURES
            or identifier.startswith(("syntaxError", "preprocessorErrorDirective"))
            or message.startswith(("Bailing out from analysis", "Syntax Error:"))
        ):
            path = location.get("file", "") if location is not None else ""
            line = location.get("line", "") if location is not None else ""
            failures.append(f"{path}:{line}: {identifier}: {message}")
            continue

        if location is None:
            failures.append(f"Cppcheck diagnostic has no location: {identifier}: {message}")
            continue
        path = (REPOSITORY_ROOT / location.attrib["file"]).resolve()
        line = int(location.attrib["line"])
        if not path.is_relative_to(REPOSITORY_ROOT) or line < 1:
            failures.append(f"Invalid Cppcheck diagnostic location: {path}:{line}: {identifier}: {message}")
            continue
        findings.append({
            "tool": "cppcheck",
            "path": path.relative_to(REPOSITORY_ROOT).as_posix(),
            "line": line,
            "identifier": identifier,
            "message": message,
        })

    if failures:
        raise ValueError("\n".join(failures))
    return sorted(findings, key=lambda finding: (
        finding["path"], finding["line"], finding["identifier"], finding["message"]
    ))


def run_cppcheck(executable, build_dir):
    database = build_dir / "compile_commands.json"
    sources = compiled_sources(database)
    report = build_dir / "cppcheck.xml"
    progress = build_dir / "cppcheck.log"
    output = build_dir / "cppcheck-findings.json"
    output.unlink(missing_ok=True)

    command = [
        executable, f"--project={database}", "--std=c23", "--platform=unix64",
        "--enable=warning,style,performance,portability", "--xml", "--xml-version=2",
        f"--relative-paths={REPOSITORY_ROOT}", f"-j{min(os.cpu_count() or 1, 4)}",
        # Cppcheck does not import the Clang Linux x64 built-ins from the compile database.
        "-D__SSE2__=1", "-D__clang__=1", "-D__x86_64__=1",
        "-D__BYTE_ORDER__=1234", "-D__ORDER_LITTLE_ENDIAN__=1234",
    ]
    # A fresh build directory enables whole-program analysis with parallel workers.
    with TemporaryDirectory(prefix="cppcheck-", dir=build_dir) as analysis_dir:
        with progress.open("wb") as stdout, report.open("wb") as stderr:
            subprocess.run(
                [*command, f"--cppcheck-build-dir={analysis_dir}"],
                cwd=REPOSITORY_ROOT, stdout=stdout, stderr=stderr, check=True,
            )

    findings = read_findings(report)
    checked = {
        (REPOSITORY_ROOT / line.removeprefix("Checking ").removesuffix(" ...")).resolve()
        for line in progress.read_text(encoding="utf-8").splitlines()
        if line.startswith("Checking ") and line.endswith(" ...")
    }
    missing = sources - checked
    if missing:
        names = ", ".join(str(path.relative_to(REPOSITORY_ROOT)) for path in sorted(missing))
        raise ValueError(f"Cppcheck skipped translation units: {names}. See {progress}")

    output.write_text(json.dumps(findings, indent=2) + "\n", encoding="utf-8")
    for finding in findings:
        print(f"{finding['path']}:{finding['line']}: {finding['message']} [{finding['identifier']}]")
    print(f"Cppcheck analyzed {len(sources)} translation units and reported {len(findings)} findings.")
    return 1 if findings else 0


def main():
    parser = argparse.ArgumentParser(description="Run Cppcheck in C23 mode on the native parser")
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--cppcheck", default="cppcheck")
    args = parser.parse_args()
    build_dir = args.build_dir.resolve()

    try:
        return run_cppcheck(args.cppcheck, build_dir)
    except (OSError, KeyError, ValueError, ET.ParseError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Cppcheck failed: {error}\nReports: {build_dir}\n")


if __name__ == "__main__":
    raise SystemExit(main())
