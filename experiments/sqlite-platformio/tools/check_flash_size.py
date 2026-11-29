#!/usr/bin/env python3
"""Fail when the generated ESP-IDF image header flash-size choice is wrong."""

from __future__ import annotations

import argparse
from pathlib import Path


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sdkconfig", type=Path)
    parser.add_argument("expected_mb", type=int, choices=(4, 8))
    args = parser.parse_args()

    if not args.sdkconfig.is_file():
        parser.error(f"generated sdkconfig not found: {args.sdkconfig}")

    text = args.sdkconfig.read_text(encoding="utf-8")
    enabled = [
        line[len("CONFIG_ESPTOOLPY_FLASHSIZE_"):-2]
        for line in text.splitlines()
        if line.startswith("CONFIG_ESPTOOLPY_FLASHSIZE_") and line.endswith("=y")
    ]
    expected = f"{args.expected_mb}MB"
    if "CONFIG_VFS_SUPPORT_DIR=y" not in text.splitlines():
        parser.error(
            f"{args.sdkconfig}: CONFIG_VFS_SUPPORT_DIR=y is required; "
            "SQLite's LittleFS VFS relies on POSIX ftruncate"
        )

    if enabled != [expected]:
        parser.error(
            f"{args.sdkconfig}: expected only CONFIG_ESPTOOLPY_FLASHSIZE_{expected}=y, "
            f"found {enabled or 'no enabled flash-size choice'}"
        )

    print(
        f"OK: {args.sdkconfig} selects {expected} for the ESP image header "
        "and enables VFS directory/ftruncate support"
    )


if __name__ == "__main__":
    main()
