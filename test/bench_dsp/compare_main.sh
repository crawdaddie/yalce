#!/usr/bin/env bash
# Linux. Build main in isolation so each binary uses matching Node and Ctx layouts.
set -euo pipefail
cd "$(dirname "$0")/../.."
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
git archive main libs/engine libs/persistence lang | tar -x -C "$d"
cp .env "$d/"
make -C "$d/libs/engine" -j4
make engine
for name in main current; do
    root=$PWD
    if [[ $name == main ]]; then root=$d; fi
    lib=$root/libs/engine/build
    cc -O3 -I"$root" test/bench_dsp/fork_join.c -L"$lib" -Wl,-rpath,"$lib" \
        -lyalce_synth -Wl,--allow-shlib-undefined -lm -o "$d/$name"
done

export YLC_AUDIO_CPUS=all
for n in main 0 8 14 14 8 0 main 8 14 main 0; do
    echo "$n" >&2
    if [[ $n == main ]]; then
        "$d/main" >"$d/base"
    else
        YLC_AUDIO_WORKERS=$n "$d/current" >"$d/out"
    fi
    if [[ -f $d/out ]]; then cmp "$d/base" "$d/out"; fi
done
