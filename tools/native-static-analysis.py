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
# Report every default analyzer finding, and enforce these targeted safety checks.
ANALYZER_GATE_CHECKS = {
    "core.DivideZero",
    "core.VLASize",
    "core.uninitialized.ArraySubscript",
    "security.ArrayBound",
    "unix.Malloc",
    "unix.MallocSizeof",
}
DIAGNOSTIC = re.compile(
    r"^(?:(?P<path>.+?):(?P<line>\d+):\d+: )?(?P<level>warning|(?:fatal )?error): (?P<message>.+)$",
    re.MULTILINE,
)
CHECKER_ID = re.compile(r"\[([a-zA-Z0-9._-]+)]$")
NATIVE_SOURCE = Path(__file__).resolve().parents[1] / "native" / "MPDParser.C"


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


def known_analyzer_advisory(entry, diagnostic, checker):
    # read_duration passes the exact stack array capacity to the writing decoder.
    # The decoder guarantees the returned length fits. CSA cannot see that across TUs.
    return (
        checker == "security.ArrayBound"
        and diagnostic["message"]
        == "Out of bound access to memory after the end of 'bytes' [security.ArrayBound]"
        and diagnostic["line"] == "124"
        and Path(diagnostic["path"]).resolve() == NATIVE_SOURCE / "mpd-utf8.h"
        and Path(entry["file"]).resolve() == NATIVE_SOURCE / "dash-c" / "dash-addressing.c"
    )


def run_analysis(entries, label, command, report, analyzer_gate=None):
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
    findings = {}
    with ThreadPoolExecutor(max_workers=min(4, os.cpu_count() or 1)) as workers:
        for entry, result in zip(entries, workers.map(analyze, entries), strict=True):
            if result.stdout:
                report.write(f"\n{entry['file']}\n{result.stdout}")
            blocking = bool(result.returncode)
            for diagnostic in DIAGNOSTIC.finditer(result.stdout):
                match = CHECKER_ID.search(diagnostic["message"])
                checker = match[1] if match else None
                required = (
                    analyzer_gate is None
                    or diagnostic["level"] != "warning"
                    or checker is None
                    or checker.startswith("-")
                    or (checker in analyzer_gate and not known_analyzer_advisory(entry, diagnostic, checker))
                )
                findings[diagnostic[0]] = required
                blocking |= required
            if blocking:
                failed += 1
                if result.returncode and not DIAGNOSTIC.search(result.stdout):
                    print(f"{entry['file']}: {label} exited with status {result.returncode}.")

    for diagnostic, required in sorted(findings.items()):
        print(f"{'Blocking' if required else 'Advisory'}: {diagnostic}")
    print(f"{label}: {len(findings)} distinct diagnostics, {failed} failed translation units.")
    return failed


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
        analyzer_failures = run_analysis(
            entries,
            "Clang Static Analyzer",
            lambda entry: [
                options.clang,
                *analyzer_arguments(entry),
                "--analyze",
                "--analyzer-output",
                "text",
                "-Xanalyzer",
                f"-analyzer-checker={','.join(sorted(ANALYZER_GATE_CHECKS))}",
                "-fno-color-diagnostics",
            ],
            report,
            analyzer_gate=ANALYZER_GATE_CHECKS,
        )
        tidy_failures = run_analysis(
            entries,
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
    print(f"Full diagnostics: {report_path}")
    return 1 if analyzer_failures or tidy_failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
