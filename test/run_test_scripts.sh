#!/bin/bash

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
cd "$SCRIPT_DIR" || exit 1

# Build the project
make -C "$ROOT"

# Set the path to the executable
EXE="$ROOT/build/ylc"

if [ ! -x "$EXE" ]; then
    echo "Error: $EXE does not exist"
    exit 1
fi

# Check if the test_scripts directory exists
if [ ! -d "./test_scripts" ]; then
    echo "Error: test_scripts directory not found"
    exit 1
fi

# Find all .ylc files in the test_scripts directory
YLC_FILES=$(find ./test_scripts -name "*.ylc" | sort)
YLC_STDLIB_FILES=$(find ../std -name "*.ylc" | sort)

# Check if any .ylc files were found
if [ -z "$YLC_FILES" ]; then
    echo "No .ylc files found in ./test_scripts"
    exit 1
fi

# Finish the suite, then propagate any segmentation fault to make.
readonly segfault_status=$((128 + $(kill -l SEGV)))
status=0
echo "Testing YLC lib"
for file in $YLC_STDLIB_FILES $YLC_FILES; do
    "$EXE" --test "$file"
    if [ "$?" -eq "$segfault_status" ]; then
        echo "❌ - segfault running $file"
        status=$segfault_status
    fi
done
exit "$status"
