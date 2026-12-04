#!/usr/bin/env -S uv run --script
# /// script
# dependencies = [
#   "mido>=1.3.0",
# ]
# ///

from __future__ import annotations

import argparse
from pathlib import Path

import mido


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=(
            "Convert MIDI to tuples: "
            "(dur, type, midi_note, velocity), where dur is seconds to next note event."
        )
    )
    parser.add_argument("input", type=Path, help="Input MIDI file")
    parser.add_argument(
        "--min-dur",
        type=float,
        default=0.001,
        help="Minimum duration used for simultaneous events (default: 0.001)",
    )
    return parser.parse_args()


def collect_note_events(mid: mido.MidiFile) -> list[tuple[float, str, int, int]]:
    merged = mido.merge_tracks(mid.tracks)
    ticks_per_beat = mid.ticks_per_beat
    tempo = 500000  # default 120 BPM

    abs_seconds = 0.0
    notes: list[tuple[float, str, int, int]] = []

    for msg in merged:
        if msg.time:
            abs_seconds += mido.tick2second(msg.time, ticks_per_beat, tempo)

        if msg.type == "set_tempo":
            tempo = msg.tempo
            continue

        if msg.type == "note_on":
            if msg.velocity == 0:
                notes.append((abs_seconds, "noteoff", msg.note, 0))
            else:
                notes.append((abs_seconds, "noteon", msg.note, msg.velocity))
            continue

        if msg.type == "note_off":
            notes.append((abs_seconds, "noteoff", msg.note, msg.velocity))

    return notes


def with_durations(
    note_events: list[tuple[float, str, int, int]], min_dur: float
) -> list[tuple[float, str, int, int]]:
    if not note_events:
        return []

    out: list[tuple[float, str, int, int]] = []
    n = len(note_events)

    for i, (t, ev_type, note, vel) in enumerate(note_events):
        if i + 1 < n:
            next_t = note_events[i + 1][0]
            dur = next_t - t
            if dur <= 0:
                dur = min_dur
        else:
            dur = min_dur

        out.append((float(dur), ev_type, int(note), int(vel)))

    return out


def main() -> int:
    args = parse_args()
    if not args.input.exists():
        raise FileNotFoundError(f"Input not found: {args.input}")

    if args.min_dur <= 0:
        raise ValueError("--min-dur must be > 0")

    mid = mido.MidiFile(str(args.input))
    note_events = collect_note_events(mid)
    tuples = with_durations(note_events, args.min_dur)

    print("[")
    for i, (dur, ev_type, midi_note, velocity) in enumerate(tuples):
        comma = "," if i + 1 < len(tuples) else ""
        print(f"  ({dur:.6f}, '{ev_type}', {midi_note}, {velocity}){comma}")
    print("]")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
