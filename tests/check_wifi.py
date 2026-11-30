#!/usr/bin/env python3
"""Check launcher Wi-Fi selection with a native compiler and a scripted radio, without a device."""
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    """Compile and execute the launcher adapter against the host radio fixture."""
    compiler = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if not compiler:
        raise SystemExit("A native C compiler is required")
    with tempfile.TemporaryDirectory(prefix="sugarat-wifi-check-") as directory:
        executable = Path(directory) / "wifi-test"
        subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-I" + str(ROOT / "tests/host/wifi"), "-I" + str(ROOT / "tests/host"),
                        "-I" + str(ROOT / "components/sugarat_wifi/include"),
                        str(ROOT / "tests/host/launcher_wifi_test.c"), "-o", str(executable)], check=True)
        subprocess.run([str(executable)], check=True)


if __name__ == "__main__":
    main()
