"""Check private game files against the native audio capture baseline."""

import argparse
import csv
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile
import wave


def check(case, args, output):
    source = args.root / case["file"]
    if hashlib.sha256(source.read_bytes()).hexdigest() != case["input_sha256"]:
        raise ValueError("input SHA-256 mismatch")
    seconds = int(case["seconds"])
    spc = source.suffix == ".spc"
    subprocess.run(
        [args.audio, "--spc" if spc else "--rom", source, "--seconds", str(seconds),
         "--dsp", "third-party", "--quality", "gaussian", "--output", output],
        check=True, stdout=subprocess.DEVNULL,
    )
    frames = seconds * 32000
    with wave.open(str(output), "rb") as wav:
        if wav.getparams()[:5] != (2, 2, 32000, frames, "NONE"):
            raise ValueError(f"unexpected WAV format {wav.getparams()}")
        pcm = wav.readframes(frames)
    if len(pcm) != frames * 4:
        raise ValueError("truncated PCM")
    if spc and args.reference:
        expected = subprocess.check_output([args.reference, source, str(seconds)])
        if len(expected) != len(pcm):
            raise ValueError(f"reference returned {len(expected)} bytes")
        if expected != pcm:
            byte = next(i for i, (a, b) in enumerate(zip(pcm, expected)) if a != b)
            raise ValueError(f"first reference difference at stereo frame {byte // 4}")
    digest = hashlib.sha256(pcm).hexdigest()
    if digest != case["pcm_sha256"]:
        raise ValueError(f"PCM changed, SHA-256 {digest}")
    first = None
    peak = unequal = 0
    for i, (left, right) in enumerate(struct.iter_unpack("<hh", pcm)):
        if first is None and (left or right):
            first = i
        peak = max(peak, abs(left), abs(right))
        unequal += left != right
    if [str(first), str(peak), str(unequal)] != [
        case["first_frame"], case["peak"], case["unequal_frames"]
    ]:
        raise ValueError(f"unexpected first frame {first}, peak {peak}, unequal frames {unequal}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("audio", type=Path, help="path to pupsnes-audio")
    parser.add_argument("root", type=Path, help="local ROM and SPC directory")
    parser.add_argument("--reference", type=Path, help="optional snes_spc driver for SPC files")
    parser.add_argument("--match", default="", help="case-insensitive filename substring")
    args = parser.parse_args()
    with Path(__file__).with_name("cases.csv").open(newline="") as table:
        cases = [c for c in csv.DictReader(table) if args.match.lower() in c["file"].lower()]
    if not cases:
        parser.error("no matching cases")
    failures = 0
    for case in cases:
        try:
            with tempfile.TemporaryDirectory() as temp:
                check(case, args, Path(temp) / "capture.wav")
        except (OSError, ValueError, subprocess.CalledProcessError, wave.Error, EOFError) as error:
            print("FAIL", case["file"], error)
            failures += 1
        else:
            print("PASS", case["file"], flush=True)
    return int(failures != 0)


if __name__ == "__main__":
    raise SystemExit(main())
