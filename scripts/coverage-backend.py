#!/usr/bin/env python3
"""Summarize GCC coverage for all backend production sources, including unexecuted files."""

import argparse
import json
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path)
    parser.add_argument("--gcov", default="gcov", help="gcov matching the GCC used for the coverage build")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    source = root / "backend" / "src"
    build = args.build_dir.resolve()
    objects = sorted((build / "CMakeFiles" / "vsp_core.dir").rglob("*.gcno"))
    if not objects:
        parser.error("no instrumented vsp_core objects found; configure with -DVSP_ENABLE_COVERAGE=ON and build first")
    lines = {}
    for obj in objects:
        result = subprocess.run([args.gcov, "--json-format", "--stdout", str(obj)],
                                check=True, text=True, capture_output=True)
        if result.stderr:
            print(result.stderr, end="")
        report = json.loads(result.stdout)
        cwd = Path(report["current_working_directory"])
        for file in report["files"]:
            path = Path(file["file"])
            path = (cwd / path).resolve() if not path.is_absolute() else path.resolve()
            if not path.is_relative_to(source) or not file["lines"]:
                continue
            counts = lines.setdefault(str(path.relative_to(root)), {})
            for line in file["lines"]:
                number = line["line_number"]
                counts[number] = counts.get(number, 0) + line["count"]
    summary = {}
    total = covered = 0
    for path, counts in sorted(lines.items()):
        hit = sum(count > 0 for count in counts.values())
        summary[path] = {"covered": hit, "lines": len(counts)}
        total += len(counts)
        covered += hit
        print(f"{100 * hit / len(counts):6.1f}% {hit:5}/{len(counts):5}  {path}")
    if not total:
        parser.error("gcov returned no production-source line data")
    print(f"\nTotal line coverage: {covered}/{total} ({100 * covered / total:.1f}%)")
    output = build / "coverage-summary.json"
    output.write_text(json.dumps({"covered": covered, "lines": total, "files": summary}, indent=2) + "\n")
    print(f"Saved {output}")


if __name__ == "__main__":
    main()
