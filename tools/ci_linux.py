#!/usr/bin/env python3
"""Build Distill on Linux CI and run the automated gates.

The CI checkout does not contain the vendored QuickJS/Lexbor build tree or the
linkedom npm dependencies. Prepare those into build/ci-linux, configure Distill
in build/ so check.py can find every binary and paint tool, then run ctest and
the corpus gates: engine, extraction, TUI, framebuffer, paint and desktop-shell
self-test.
"""

import argparse
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import release

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 1)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    jobs = str(args.jobs)

    for command in ("cmake", "ninja", "pkg-config", "curl", "npm"):
        release.executable(command)

    work = ROOT / "build/ci-linux"
    work.mkdir(parents=True, exist_ok=True)
    vendor = release.prepare_vendor(work, ROOT / "build/release-cache")
    prefix = release.build_dependencies(vendor, work, [], None, jobs)
    build = ROOT / "build"
    release.configure(ROOT, build, [
        f"-DEXTERNAL_PREFIX={prefix}",
        f"-DDISTILL_VENDOR_DIR={vendor}",
        "-DDISTILL_STATIC_LEXBOR=ON",
    ], None)
    release.run("cmake", "--build", build, "--parallel", jobs)
    release.run("ctest", "--test-dir", build, "--output-on-failure")

    environment = dict(os.environ)
    environment["DISTILL_ENGINE"] = str(build / "distill")
    environment["DISTILL_TUI"] = str(build / "distill-tui")
    environment["DISTILL_FB"] = str(build / "distill-fb")
    environment["DISTILL_APP"] = str(build / "distill-gtk")
    gates = [
        [],
        ["--extract"],
        ["--tui"],
        ["--fb"],
        ["--paint"],
        ["--app"],
    ]
    for extra in gates:
        release.run(sys.executable, ROOT / "corpus/check.py", *extra, env=environment)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
