"""Check uninterrupted SMW audio from reset. Uses only temporary private files."""

import argparse
from array import array
import csv
from hashlib import sha256
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory


def capture(probe, rom, run):
    with TemporaryDirectory() as tmp:
        path = Path(tmp) / "game.smc"
        path.write_bytes(rom)
        output = Path(tmp) / "audio.raw"
        result = subprocess.run([probe, path, run, output], cwd=tmp, stderr=subprocess.PIPE,
                                stdout=subprocess.DEVNULL, text=True)
        if result.returncode:
            raise RuntimeError(f"{run} probe failed ({result.returncode})\n{result.stderr}")
        event = int(re.search(r"^event (\d+)$", result.stderr, re.M)[1])
        motion = int(re.search(r"^motion (-?\d+)$", result.stderr, re.M)[1])
        return output.read_bytes(), event, motion


def compare(probe, rom, rate, case):
    print(probe.name, rate, "Hz", flush=True)
    runs = {}
    for run in ("boot", "idle", "jump"):
        result = capture(probe, rom, run)
        if capture(probe, rom, run) != result:
            raise ValueError(f"{run} changed between cold boots")
        pcm, event, motion = runs[run] = result
        print(run, len(pcm) // 4, sha256(pcm).hexdigest(), "first upward step", motion, flush=True)
        if len(pcm) % 4 or not rate <= event <= len(pcm) // 4 - rate // 2:
            raise ValueError("incomplete capture")
    boot, idle, jump = (runs[name][0] for name in ("boot", "idle", "jump"))
    if rate == 32000 and sha256(boot[:int(case["seconds"]) * rate * 4]).hexdigest() != case["pcm_sha256"]:
        raise ValueError("no-input prefix differs from cases.csv")
    if len(idle) != len(jump) or runs["idle"][1] != event or idle[:4*event] != jump[:4*event]:
        raise ValueError("unmatched gameplay controls")
    if boot == idle:
        raise ValueError("menu inputs had no effect")
    start = 4 * event
    end = start + 4 * (rate // 2)
    music = array("h", idle[start:end])
    effect = array("h", jump[start:end])
    changed = [i for i in range(0, len(music), 2) if music[i:i+2] != effect[i:i+2]]
    if not changed or not any(music) or not any(idle[start - rate:start]):
        raise ValueError("missing effect or silent backing")
    offset = changed[0] // 2
    peak = max(abs(x - y) for x, y in zip(music, effect))
    print(f"event {event}, first difference {event + offset} (+{1000 * offset / rate:.3f} ms), "
          f"{len(changed)} changed stereo frames, idle peak {max(map(abs, music))}, delta peak {peak}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("probe", type=Path)
    parser.add_argument("root", type=Path)
    parser.add_argument("--reference", type=Path)
    args = parser.parse_args()
    if sys.byteorder != "little":
        parser.error("the raw PCM baseline requires little-endian samples")
    with Path(__file__).with_name("cases.csv").open(newline="") as f:
        case = next(row for row in csv.DictReader(f) if row["file"].startswith("Super Mario World"))
    rom = (args.root / case["file"]).read_bytes()
    if sha256(rom).hexdigest() != case["input_sha256"]:
        parser.error("ROM SHA-256 mismatch")
    compare(args.probe.resolve(), rom, 32000, case)
    if args.reference:
        compare(args.reference.resolve(), rom, 32040, case)


if __name__ == "__main__":
    main()
