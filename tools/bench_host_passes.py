"""Run the renderer's alternating host-pass benchmark from a warmed-up save."""

import argparse
import csv
from datetime import datetime
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import time


ROOT = Path(__file__).resolve().parents[1]
PERF = re.compile(
    r"Perf: ([\d.]+) fps over ([\d.]+) s, worst frame ([\d.]+) ms, (\d+) frames over "
    r".*?host GPU busy ([\d.]+) ms a frame"
)
PHASE = re.compile(r"A/B: the window above ran with host_passes (on|off), (\d+) host pass runs")
FIELDS = ("phase", "fps", "seconds", "worst_ms", "hitches", "gpu_ms", "host_pass_runs")


def capture(log, game):
    rows = []
    pending = None
    skip = 2  # Discard the partial window and the first window after refocusing.
    deadline = time.monotonic() + 90
    with log.open(encoding="utf-8", errors="replace") as stream:
        stream.seek(0, os.SEEK_END)
        fragment = ""
        while len(rows) < 6:
            line = stream.readline()
            if not line:
                if game.poll() is not None or time.monotonic() > deadline:
                    raise SystemExit("Capture stopped before six windows. Check the game log and Info logging.")
                time.sleep(0.1)
                continue
            fragment += line
            if not fragment.endswith("\n"):
                continue
            line, fragment = fragment, ""
            match = PERF.search(line)
            if match:
                pending = match.groups()
            phase = PHASE.search(line)
            if phase and pending:
                label = phase[1]
                if skip:
                    skip -= 1
                else:
                    if rows and rows[-1][0] == label:
                        raise SystemExit("A performance window was missed. Repeat the capture.")
                    rows.append((label, *pending, phase[2]))
                    print(f"{len(rows)}/6  host passes {label}: {pending[0]} fps", flush=True)
                deadline = time.monotonic() + 90
                pending = None
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=ROOT / "Build/native-local/InfamousSecondSon.exe")
    parser.add_argument("--passes", default="post_blur,bloom_blur")
    args = parser.parse_args()
    exe = args.exe.resolve(strict=True)
    user = exe.parent / "user"
    if not user.is_dir():
        user = Path(os.environ["LOCALAPPDATA"]) / "InfamousSecondSon"
    env = dict(os.environ, INFAMOUS_HOST_PASSES=args.passes, INFAMOUS_AB="host_passes")
    started = time.time()
    game = subprocess.Popen([exe], cwd=exe.parent, env=env)
    print("Choose a fixed quality preset and resolution, turn frame generation off, "
          "then load the same save and warm up at the same camera position for 30 seconds.")
    input("Press Enter here when ready, then switch straight back to the game and stand still. ")
    logs = [p for p in (user / "Logs").glob("*.log")
            if (p.name == "InfamousSecondSon.log" or re.fullmatch(r"CUSA\d+\.log", p.name))
            and p.stat().st_mtime >= started - 1]
    if game.poll() is not None or len(logs) != 1:
        raise SystemExit("Could not identify one active game log. Close other instances and retry.")
    rows = capture(logs[0], game)
    folder = ROOT / "Build/benchmarks" / datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    folder.mkdir(parents=True)
    if (user / "settings.ini").is_file():
        shutil.copyfile(user / "settings.ini", folder / "settings.ini")
    with (folder / "windows.csv").open("w", newline="") as out:
        writer = csv.writer(out)
        writer.writerow(FIELDS)
        writer.writerows(rows)
    (folder / "run.txt").write_text(
        f"exe={exe}\nsha256={hashlib.sha256(exe.read_bytes()).hexdigest()}\n"
        f"passes={args.passes}\nlog={logs[0]}\n", encoding="utf-8")
    for label in ("on", "off"):
        samples = [row for row in rows if row[0] == label]
        if label == "on" and any(int(row[-1]) == 0 for row in samples):
            print("Some enabled windows ran zero host passes. Use the CSV to check scene coverage.")
        seconds = sum(float(row[2]) for row in samples)
        fps = sum(float(row[1]) * float(row[2]) for row in samples) / seconds
        print(f"Host passes {label}: {fps:.1f} fps ({1000 / fps:.2f} ms/frame)" if fps else
              f"Host passes {label}: 0 fps")
    print(f"Capture complete: {folder}")


if __name__ == "__main__":
    main()
