import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import shlex
import subprocess


TIDY_CHECKS = (
    "-*,bugprone-sizeof-expression,bugprone-suspicious-memory-comparison,"
    "bugprone-suspicious-memset-usage,bugprone-suspicious-semicolon"
)
EXTRA_ANALYZER_CHECKS = (
    "core.DivideZero",
    "core.VLASize",
    "core.uninitialized.ArraySubscript",
    "security.ArrayBound",
    "unix.Malloc",
    "unix.MallocSizeof",
)
SOURCE_LOCATION = r"(?P<path>.+?):(?P<line>\d+):(?P<column>\d+)"
DIAGNOSTIC = re.compile(
    rf"^(?:{SOURCE_LOCATION}: |[^:\n/\\]+: )?"
    r"(?P<level>warning|(?:fatal )?error): (?P<message>.+)$",
    re.MULTILINE,
)
TRACE_NOTE = re.compile(rf"^{SOURCE_LOCATION}: note: ", re.MULTILINE)
CHECKER_ID = re.compile(r"\s+\[([a-zA-Z0-9._-]+)(?:,\s*-warnings-as-errors)?\]$")
REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
NATIVE_SOURCE = REPOSITORY_ROOT / "native" / "MPDParser.C"


def analyzer_arguments(entry):
    command = entry.get("arguments") or shlex.split(entry["command"])
    arguments = iter(command[1:])
    result = []
    for argument in arguments:
        if argument in ("-o", "-MF", "-MT", "-MQ"):
            next(arguments)
        elif argument not in ("-c", "-MD", "-MMD"):
            result.append(argument)
    return result


def source_finding(tool, entry, diagnostic, checker, trace):
    if not diagnostic["path"]:
        return None, None
    directory = Path(entry["directory"])
    location = diagnostic
    path = (directory / location["path"]).resolve()
    if not path.is_relative_to(REPOSITORY_ROOT) and tool == "clang-static-analyzer" and checker:
        # A diagnostic in an intrinsic header belongs to the last project call
        # site in the analyzer's path. Keep the original trace in the text log.
        for note in TRACE_NOTE.finditer(trace):
            note_path = (directory / note["path"]).resolve()
            if note_path.is_relative_to(REPOSITORY_ROOT):
                path, location = note_path, note
    if not path.is_relative_to(REPOSITORY_ROOT):
        return None, None
    message = diagnostic["message"]
    return {
        "tool": tool,
        "path": path.relative_to(REPOSITORY_ROOT).as_posix(),
        "line": int(location["line"]),
        "identifier": checker[1] if checker else "compiler",
        "message": message[:checker.start()] if checker else message,
    }, location["column"]


def run_analysis(entries, label, tool, command, report):
    def analyze(entry):
        return subprocess.run(
            command(entry),
            cwd=entry["directory"],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
        )

    print(f"Running {label} on {len(entries)} translation units.", flush=True)
    report.write(f"\n{label}\n")
    failed = 0
    findings = set()
    source_findings = {}
    with ThreadPoolExecutor(max_workers=min(4, os.cpu_count() or 1)) as workers:
        for entry, result in zip(entries, workers.map(analyze, entries), strict=True):
            if result.stdout:
                report.write(f"\n{entry['file']}\n{result.stdout}")
            diagnostics = list(DIAGNOSTIC.finditer(result.stdout))
            for index, diagnostic in enumerate(diagnostics):
                match = CHECKER_ID.search(diagnostic["message"])
                end = diagnostics[index + 1].start() if index + 1 < len(diagnostics) else len(result.stdout)
                trace = result.stdout[diagnostic.end():end]
                finding, column = source_finding(tool, entry, diagnostic, match, trace)
                displayed = diagnostic[0]
                if finding is not None:
                    displayed = (
                        f"{finding['path']}:{finding['line']}:{column}: "
                        f"{diagnostic['level']}: {diagnostic['message']}"
                    )
                    source_findings[displayed] = finding
                findings.add(displayed)
            if result.returncode or diagnostics:
                failed += 1
                if result.returncode and not diagnostics:
                    print(f"{entry['file']}: {label} exited with status {result.returncode}.")

    for diagnostic in sorted(findings):
        print(diagnostic)
    print(f"{label}: {len(findings)} distinct diagnostics, {failed} failed translation units.")
    return failed, [source_findings[displayed] for displayed in sorted(source_findings)]


def main():
    parser = argparse.ArgumentParser(description="Run native static analysis with the CMake compile flags.")
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--clang", default="clang")
    parser.add_argument("--clang-tidy", default="clang-tidy")
    options = parser.parse_args()

    build_dir = options.build_dir.resolve()
    entries = json.loads((build_dir / "compile_commands.json").read_text(encoding="utf-8"))
    if not entries:
        parser.error("The CMake compilation database is empty.")

    report_path = build_dir / "static-analysis.log"
    with report_path.open("w", encoding="utf-8") as report:
        analyzer_failures, analyzer_findings = run_analysis(
            entries,
            "Clang Static Analyzer",
            "clang-static-analyzer",
            lambda entry: [
                options.clang,
                *analyzer_arguments(entry),
                "--analyze",
                "--analyzer-output",
                "text",
                "-Xanalyzer",
                f"-analyzer-checker={','.join(EXTRA_ANALYZER_CHECKS)}",
                "-fno-color-diagnostics",
            ],
            report,
        )
        tidy_failures, tidy_findings = run_analysis(
            entries,
            "clang-tidy",
            "clang-tidy",
            lambda entry: [
                options.clang_tidy,
                "-p",
                str(build_dir),
                f"--checks={TIDY_CHECKS}",
                "--warnings-as-errors=*",
                r"--header-filter=[/\\]MPDParser\.C[/\\]",
                entry["file"],
            ],
            report,
        )
    findings_path = build_dir / "clang-findings.json"
    findings_path.write_text(json.dumps(analyzer_findings + tidy_findings, indent=2) + "\n", encoding="utf-8")
    print(f"Source findings: {findings_path}")
    print(f"Full diagnostics: {report_path}")
    return 1 if analyzer_failures or tidy_failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
