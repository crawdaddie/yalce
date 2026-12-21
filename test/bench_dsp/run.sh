#!/usr/bin/env bash
# Run after make all runtime-lto. LIVE=12 enables silent PulseAudio playback.
set -euo pipefail
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
src=test/bench_dsp
cp "$src/voices.ylc" "$tmp/run.ylc"
for i in {1..64}; do
    synth=voice
    if ((i % 4 == 0)); then synth=moving; fi
    echo "add_voice ($synth $((110+i*4)). $((1200+i*16)).);" >> "$tmp/run.ylc"
done
echo 'run (); ()' >> "$tmp/run.ylc"
cc -O3 -I. -c "$src/timing.c" -o "$tmp/timing.o"
CC="$(llvm-config-21 --bindir)/clang" build/ylc --base "$PWD" --exe -O3 --lto \
    --verify-ir -o "$tmp/dsp" "$tmp/run.ylc" --link "$tmp/timing.o" \
    -fuse-ld=lld -L"$PWD/libs/engine/build" -lyalce_synth -lsoundio \
    -Wl,-rpath,"$PWD/libs/engine/build"
"$tmp/dsp"
