#!/usr/bin/env python3
"""Build and package Distill for macOS on a macOS build host."""

import argparse
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import zipfile

import release

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, default=ROOT / "build/releases")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 1)
    args = parser.parse_args()
    if platform.system() != "Darwin":
        parser.error("the macOS release build must run on a macOS host")
    if args.jobs < 1:
        parser.error("--jobs must be positive")

    for command in ("cmake", "ninja", "pkg-config", "curl", "npm"):
        release.executable(command)

    args.output_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="distill-macos-release-") as temporary:
        work = Path(temporary)
        vendor = release.prepare_vendor(work, ROOT / "build/release-cache")
        flags = [
            f"-DCMAKE_C_COMPILER={release.executable('clang')}",
            f"-DCMAKE_CXX_COMPILER={release.executable('clang++')}",
        ]
        build = release.configure_distill(
            vendor, work / "build", flags, None, str(args.jobs),
            ["-DDISTILL_PLATFORM=macos"],
        )
        release.run("cmake", "--build", build, "--parallel", str(args.jobs),
                    "--target", "distill", "distill-tui", "distill-gtk", "distill-arm-b")

        version = release.project_version(build)
        architecture = platform.machine().lower().replace("aarch64", "arm64")
        package_name = f"distill-{version}-macos-{architecture}.zip"
        staging = work / "Distill"
        release.run("cmake", "--install", build, "--prefix", staging)
        app_contents = staging / "Distill.app/Contents"
        shutil.copytree(staging / "bin", app_contents / "MacOS")
        shutil.copytree(staging / "share", app_contents / "MacOS/share")
        (app_contents / "Info.plist").write_text(
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
            "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\"><dict>\n"
            "<key>CFBundleExecutable</key><string>distill-gtk</string>\n"
            "<key>CFBundleIdentifier</key><string>org.distill.Reader</string>\n"
            "<key>CFBundleName</key><string>Distill</string>\n"
            "<key>CFBundlePackageType</key><string>APPL</string>\n"
            "<key>CFBundleVersion</key><string>" + version + "</string>\n"
            "<key>NSHighResolutionCapable</key><true/>\n"
            "</dict></plist>\n",
            encoding="utf-8",
        )
        (staging / "README.txt").write_text(
            "Distill macOS build\n\n"
            "Open Distill.app for the graphical reader. The command-line and\n"
            "terminal readers are in bin/.\n\n"
            "Run bin/distill-tui for the terminal reader, or bin/distill for the\n"
            "command-line interface.\n\n"
            "This build uses Homebrew libraries at runtime. Install them with:\n"
            "  brew install libunibreak libpng jpeg-turbo webp freetype harfbuzz gtk+3\n",
            encoding="utf-8",
        )
        archive = args.output_dir / package_name
        with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as output:
            for path in staging.rglob("*"):
                if path.is_file():
                    output.write(path, path.relative_to(work))
        digest = release.sha256(archive)
        archive.with_name(archive.name + ".sha256").write_text(
            f"{digest}  {archive.name}\n", encoding="ascii"
        )
        print(archive, flush=True)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"macOS build: {error}", file=sys.stderr)
        raise SystemExit(1)
