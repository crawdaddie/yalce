#!/usr/bin/env bash
# Run after make all runtime-lto. LIVE=12 enables silent PulseAudio playback.
set -euo pipefail
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
src=test/bench_dsp
cp "$src/voices.ylc" "$tmp/run.ylc"
voices=${VOICES:-64}
[[ $voices =~ ^[1-9][0-9]{0,2}$ && $voices -le 128 ]] || { echo "VOICES must be 1..128" >&2; exit 1; }
for ((i=1; i<=voices; i++)); do
    synth=voice
    if ((i % 4 == 0)); then synth=moving; fi
    echo "add_voice ($synth $((110+i*4)). $((1200+i*16)).) (stage 0.);" >> "$tmp/run.ylc"
done
echo 'run (); ()' >> "$tmp/run.ylc"
profile_flags=()
if [[ ${YLC_AUDIO_PROFILE:-0} == 1 ]]; then
    [[ -f libs/engine/build/.audio-profile-1 ]] || { echo "Run make engine AUDIO_PROFILE=1 first" >&2; exit 1; }
    profile_flags+=(-DYLC_AUDIO_PROFILE_BUILD)
fi
cc -O3 "${profile_flags[@]}" -I. -c "$src/timing.c" -o "$tmp/timing.o"
CC="$(llvm-config-21 --bindir)/clang" build/ylc --base "$PWD" --exe -O3 --lto \
    --verify-ir -o "$tmp/dsp" "$tmp/run.ylc" --link "$tmp/timing.o" \
    -fuse-ld=lld -L"$PWD/libs/engine/build" -lyalce_synth -lsoundio \
    -Wl,-rpath,"$PWD/libs/engine/build"
if [[ -z ${WORKERS:-} ]]; then
    exec "$tmp/dsp"
fi
for workers in $WORKERS; do
    [[ $workers =~ ^([0-9]|[12][0-9]|3[0-2])$ ]] || exit 1
    result=$(YLC_AUDIO_WORKERS=$workers "$tmp/dsp")
    echo "workers=$workers $result"
    hash=${result##*hash=}
    [[ $hash == "${expected:-$hash}" ]] || { echo "Output mismatch" >&2; exit 1; }
    expected=$hash
done
