#!/usr/bin/env -S uv run --script
# /// script
# dependencies = [
#   "mido>=1.3.0",
# ]
# ///

from __future__ import annotations

import argparse
from collections import Counter, defaultdict
from pathlib import Path

import mido


PIANO_PROGRAMS = set(range(0, 8))  # General MIDI: Acoustic/Electric Piano family
DRUM_CHANNEL = 9  # GM percussion channel (0-based)


def detect_piano_channels(mid: mido.MidiFile) -> list[int]:
    programs_by_channel: dict[int, set[int]] = defaultdict(set)
    notes_by_channel: Counter[int] = Counter()
    name_hint_channels: set[int] = set()

    for track in mid.tracks:
        name = (track.name or "").lower()
        has_piano_hint = "piano" in name
        track_channels: set[int] = set()

        for msg in track:
            if msg.type == "program_change":
                programs_by_channel[msg.channel].add(msg.program)
                track_channels.add(msg.channel)
            elif msg.type == "note_on" and msg.velocity > 0:
                notes_by_channel[msg.channel] += 1
                track_channels.add(msg.channel)

        if has_piano_hint:
            name_hint_channels |= track_channels

    # 1) Prefer channels explicitly using piano programs.
    piano_program_channels = sorted(
        ch
        for ch, progs in programs_by_channel.items()
        if ch != DRUM_CHANNEL and (progs & PIANO_PROGRAMS)
    )
    if piano_program_channels:
        return piano_program_channels

    # 2) Fall back to channels hinted by track names.
    if name_hint_channels:
        return sorted(ch for ch in name_hint_channels if ch != DRUM_CHANNEL)

    # 3) Fall back to the most active melodic channel (excluding drums ch 9).
    melodic_counts = {ch: n for ch, n in notes_by_channel.items() if ch != DRUM_CHANNEL}
    if melodic_counts:
        best = max(melodic_counts, key=melodic_counts.get)
        return [best]

    return []


def filtered_track(track: mido.MidiTrack, keep_channels: set[int]) -> mido.MidiTrack:
    out = mido.MidiTrack()
    pending_time = 0

    for msg in track:
        pending_time += msg.time
        keep = False

        if msg.is_meta:
            keep = True
        elif hasattr(msg, "channel"):
            keep = msg.channel in keep_channels and msg.channel != DRUM_CHANNEL
        else:
            # Sysex or other non-channel messages: keep as global timing/control data.
            keep = True

        if keep:
            out.append(msg.copy(time=pending_time))
            pending_time = 0

    return out


def extract_channels(input_path: Path, output_path: Path, channels: list[int]) -> None:
    mid = mido.MidiFile(str(input_path))
    keep_channels = {ch for ch in channels if ch != DRUM_CHANNEL}

    out = mido.MidiFile(type=mid.type, ticks_per_beat=mid.ticks_per_beat)
    for track in mid.tracks:
        out_track = filtered_track(track, keep_channels)
        out.tracks.append(out_track)

    out.save(str(output_path))


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Extract the piano channel(s) from a MIDI file."
    )
    parser.add_argument("input", type=Path, help="Input MIDI file path")
    parser.add_argument(
        "-o",
        "--output",
        type=Path,
        help="Output MIDI path (default: <input>.piano.mid)",
    )
    parser.add_argument(
        "-c",
        "--channel",
        action="append",
        type=int,
        help="Explicit channel to keep (0-15). Can be repeated.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Only print detected channels, do not write output.",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    input_path: Path = args.input
    output_path: Path = args.output or input_path.with_suffix(".piano.mid")

    if not input_path.exists():
        raise FileNotFoundError(f"Input file not found: {input_path}")

    mid = mido.MidiFile(str(input_path))

    if args.channel:
        channels = sorted(set(args.channel))
    else:
        channels = detect_piano_channels(mid)

    if not channels:
        print("Could not detect piano channel automatically. Use --channel.")
        return 2

    for ch in channels:
        if ch < 0 or ch > 15:
            raise ValueError(f"Invalid channel {ch}. Expected 0-15.")

    if DRUM_CHANNEL in channels:
        print(f"Ignoring drum channel {DRUM_CHANNEL}.")
        channels = [ch for ch in channels if ch != DRUM_CHANNEL]

    if not channels:
        print("No non-drum channels selected.")
        return 2

    print(f"Keeping channel(s): {channels} (drums excluded)")
    if args.dry_run:
        return 0

    extract_channels(input_path, output_path, channels)
    print(f"Wrote: {output_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
