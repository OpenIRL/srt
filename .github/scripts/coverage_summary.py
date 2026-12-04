#!/usr/bin/env python3
"""Markdown line-coverage summary from a gcovr --json-summary file."""
import json
import sys

FOCUS = ("srtcore/srtla_rec.cpp", "srtcore/list.cpp", "srtcore/core.cpp",
         "srtcore/queue.cpp", "srtcore/channel.cpp", "srtcore/api.cpp")


def pct(covered, total):
    return 100.0 * covered / total if total else 100.0


def main(path):
    data = json.load(open(path))
    files = {f["filename"]: f for f in data["files"]}
    print("## Line coverage\n")
    print("| File | Lines | Covered | % |")
    print("|---|---:|---:|---:|")
    for name in FOCUS:
        f = files.get(name)
        if f:
            print("| `%s` | %d | %d | %.1f |" % (name, f["line_total"], f["line_covered"],
                                                 pct(f["line_covered"], f["line_total"])))
    print("| **all of srtcore/ and haicrypt/** | %d | %d | **%.1f** |\n" % (
        data["line_total"], data["line_covered"], pct(data["line_covered"], data["line_total"])))
    print("Full per-file report: artifact `coverage-html`.")


if __name__ == "__main__":
    main(sys.argv[1])
