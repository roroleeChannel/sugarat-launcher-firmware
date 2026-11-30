#!/usr/bin/env python3
"""Check the launcher's community HTTP flow against ESP-IDF's cJSON without a device."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    """Compile production community code with a scripted HTTP transport and the supplied SDK."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--legacy-image", type=Path, help="Optional captured appdata partition to replay")
    parser.add_argument("--stock-wl-position", type=int, help="Expected stock 13 MiB wear-levelling position in the capture")
    args = parser.parse_args()
    if args.stock_wl_position is not None and (not args.legacy_image or not 0 <= args.stock_wl_position <= 3298):
        parser.error("--stock-wl-position requires --legacy-image and a position from 0 to 3298")
    cjson = args.sdk.resolve() / "components/json/cJSON"
    http_parser = args.sdk.resolve() / "components/http_parser"
    if not (cjson / "cJSON.c").is_file():
        parser.error("--sdk must contain components/json/cJSON/cJSON.c (ESP-IDF 5.5.4)")
    compiler = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if not compiler:
        parser.error("A native C compiler is required")
    with tempfile.TemporaryDirectory(prefix="sugarat-launcher-check-") as directory:
        executable = Path(directory) / "community-test"
        subprocess.run([compiler, "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-Wall", "-Wextra", "-Werror",
                        "-I" + str(ROOT / "tests/host"), "-I" + str(ROOT / "main"), "-I" + str(cjson), "-I" + str(http_parser),
                        str(ROOT / "tests/host/community_test.c"), str(ROOT / "main/community.c"),
                        str(cjson / "cJSON.c"), str(http_parser / "http_parser.c"), "-lm", "-o", str(executable)], check=True)
        completed = subprocess.run([str(executable)], check=True, text=True, capture_output=True)
        late = subprocess.run([str(executable), "--late-preconnection"], check=True, text=True, capture_output=True)
        worker = Path(directory) / "worker-test"
        subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-I" + str(ROOT / "tests/host"), "-I" + str(ROOT / "main"),
                        "-D_POSIX_C_SOURCE=200809L", str(ROOT / "tests/host/launcher_job_test.c"),
                        "-o", str(worker)], check=True)
        worker_completed = subprocess.run([str(worker)], check=True, text=True, capture_output=True)
        storage = Path(directory) / "storage-test"
        platform = ROOT / "components/sdgoods_launcher/src"
        subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-I" + str(ROOT / "tests/host/storage"), "-I" + str(ROOT / "tests/host"),
                        "-I" + str(platform), str(ROOT / "tests/host/storage_test.c"),
                        str(platform / "appdata_legacy.c"), "-o", str(storage)], check=True)
        subprocess.run([str(storage)], check=True)
        if args.legacy_image:
            replay = [str(storage), str(args.legacy_image)]
            if args.stock_wl_position is not None:
                replay.append(str(args.stock_wl_position))
            subprocess.run(replay, check=True)
        output = completed.stdout + late.stdout + worker_completed.stdout
        expected = (ROOT / "tests/expected/community-flow.txt").read_text()
        if output != expected:
            raise SystemExit("Community flow output differs from tests/expected/community-flow.txt:\n" + output)
        print(output, end="")


if __name__ == "__main__":
    main()
