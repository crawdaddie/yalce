#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
ylc="$root/build/ylc"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export XDG_CACHE_HOME="$tmp/cache"
cp "$root"/examples/jit_cache/*.ylc "$tmp"
cd "$tmp"

run() {
  local expected=$1
  shift
  "$ylc" --verify-ir "$@" >out 2>log
  diff -u <(echo "$expected") out
}

run 'Last argument = (none) (0 bytes)' main.ylc
test ! -e "$XDG_CACHE_HOME/ylc"
run 'Last argument = one (3 bytes)' --cache-debug -O3 main.ylc -- one
grep -q 'cache miss' log
run 'Last argument = two words (9 bytes)' --cache-debug main.ylc -- one 'two words'
grep -q 'cache hit' log
run 'Last argument = (none) (0 bytes)' --cache main.ylc
test ! -s log

# A damaged object should be replaced before ORC sees it.
objects=("$XDG_CACHE_HOME"/ylc/jit/*.o)
test "${#objects[@]}" -eq 1
printf bad >"${objects[0]}"
run 'Last argument = (none) (0 bytes)' --cache-debug main.ylc
grep -q 'cache miss' log
run 'Last argument = (none) (0 bytes)' --cache-debug main.ylc
grep -q 'cache hit' log

run 'Last argument = (none) (0 bytes)' --cache-debug -O2 main.ylc
grep -q 'cache miss' log
sed 's/values\[n - 1\]/values[0]/' Series.ylc >changed
mv changed Series.ylc
run 'Last argument = first (5 bytes)' --cache-debug main.ylc -- first last
grep -q 'cache miss' log
run 'Last argument = new (3 bytes)' --cache-debug main.ylc -- new last
grep -q 'cache hit' log

# Plugins can embed process addresses through constant pointer casts.
echo 'let pointer = Ptr 12345; print "ok\n";' >pointer.ylc
run ok --cache-debug pointer.ylc
grep -q 'cache bypass' log

mkdir public
chmod 777 public
XDG_CACHE_HOME="$tmp/public" run 'Last argument = (none) (0 bytes)' --cache-debug main.ylc
grep -q 'cache bypass' log
test ! -e public/ylc
echo 'JIT cache tests passed'
