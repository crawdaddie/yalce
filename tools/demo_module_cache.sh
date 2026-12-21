#!/usr/bin/env bash
set -euo pipefail

repo_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
ylc_bin="$repo_dir/build/ylc"
if [[ ! -x "$ylc_bin" ]]; then
  printf 'Build first: make -C "%s" -j4 all\n' "$repo_dir" >&2
  exit 1
fi

# Edit temporary copies; preserve the repository and the normal cache.
demo_dir=$(mktemp -d "${TMPDIR:-/tmp}/ylc-cache-demo.XXXXXX")
cache_dir="$demo_dir/cache"
helper="$demo_dir/Helpers.ylc"
math="$demo_dir/std/Math.ylc"
mkdir -p "$demo_dir/std"
cp "$repo_dir/examples/module_cache/"*.ylc "$demo_dir/"
cp "$repo_dir/std/Math.ylc" "$math"
export XDG_CACHE_HOME="$cache_dir"
unset YLC_MODULE_CACHE

run_case() {
  local title=$1
  local caller=$2
  printf '\n%s\n' "$title"
  "$ylc_bin" --debug-cache --base "$demo_dir" "$demo_dir/$caller" 2>&1
}

printf 'Demo files and cache: %s\n' "$demo_dir"
run_case '1. Cold Int caller: compile and store Math + Helpers.' integers.ylc
run_case '2. Different Double caller: hit both; specialize choose for Double.' doubles.ylc

touch "$math"
run_case '3. Touch Math only: unchanged contents still hit both.' integers.ylc

printf '\nprint "caller: edited\\n";\n()\n' >> "$demo_dir/integers.ylc"
run_case '4. Edit caller: imported artifacts still hit.' integers.ylc

sed -i 's/Math.clamp 0\. 1\. value/Math.clamp 0. 0.5 value/' "$helper"
run_case '5. Edit Helpers: Math hits, Helpers recompiles; unit becomes 0.5.' integers.ylc

# Change a generic body while retaining its mtime; content hashing catches it.
timestamp="$demo_dir/math.timestamp"
touch -r "$math" "$timestamp"
sed -i 's/let clamp = fn mn mx v -> v |> min mx |> max mn ;;/let clamp = fn mn mx v -> mn ;;/' "$math"
touch -r "$timestamp" "$math"
run_case '6. Edit Math, preserve mtime: both recompile; unit becomes 0.' integers.ylc

# Select the newest Helpers artifact; older revisions remain available.
latest_mir=''
for typed in "$cache_dir"/ylc/modules/*/module.mir; do
  if rg -a -q -F "$helper" "$typed"; then
    if [[ -z "$latest_mir" || "$typed" -nt "$latest_mir" ]]; then
      latest_mir=$typed
    fi
  fi
done
if [[ -z "$latest_mir" ]]; then
  printf 'No Helpers bundle was produced.\n' >&2
  exit 1
fi
bundle=${latest_mir%/module.mir}
printf '\n7. Inspect Helpers without running its initializer.\n'
"$ylc_bin" "$repo_dir/tools/inspect_module.ylc" -- "$bundle"
printf '\nBundle retained at: %s\n' "$bundle"
printf 'For MIR bodies and relocations:\n  %q %q -- %q --verbose\n' \
  "$ylc_bin" "$repo_dir/tools/inspect_module.ylc" "$bundle"
