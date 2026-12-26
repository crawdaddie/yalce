#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cc -shared -fPIC -I. -x c -o "$tmp/probe.so" - <<'C'
#include "libs/engine/node.h"
#include <assert.h>

double scale_sample(double x) {
  return x * 0.5;
}

void check_worker(Node *node) {
  assert(node && node->worker_safe);
}
C

cat >"$tmp/check.ylc" <<YLC
open test/fixtures/audio_jit/DSP_noinit;
import std/Math;
let _ = dlopen "$tmp/probe.so";
let scale_sample = extern fn Double -> Double;
let check_worker = extern fn Ptr -> ();
let sin = fn x -> scale_sample x;;
let direct = @Audio fn x -> scale_sample x;;
let shadow = @Audio fn x -> sin x;;
let nested = @Audio fn x -> shadow x;;
let indirect = @Audio fn x -> let f = scale_sample; f x;;
let callback = @Audio fn x -> feedback_net 0.1 [|0.01|] [|0.5|] scale_sample x;;
let math = @Audio fn x -> Math.sin x;;
let bounded = @Audio fn x -> Math.clamp 0. 1. x;;
let oscillator = @Audio fn x -> sin_osc x;;
check_worker (direct 1.);
check_worker (shadow 1.);
check_worker (nested 1.);
check_worker (indirect 1.);
check_worker (callback 1.);
check_worker (math 1.);
check_worker (bounded 1.);
check_worker (oscillator 1.);
print "eligibility passed"
YLC
./build/ylc --verify-ir --base "$PWD" "$tmp/check.ylc" | grep 'eligibility passed'
./build/ylc --no-cache --verify-ir --base . "$tmp/check.ylc" | grep 'eligibility passed'
