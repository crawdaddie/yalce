#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

make -s -C "$ROOT_DIR" lsp_server

YLC_REPO_ROOT="$ROOT_DIR" nvim --headless -u NONE -n \
  -l "$ROOT_DIR/test/ylc_nvim_marker_notebook.lua" >/dev/null

YLC_REPO_ROOT="$ROOT_DIR" nvim --headless -u NONE -i NONE -n \
  -l "$ROOT_DIR/test/ylc_nvim_lsp.lua" >/dev/null

YLC_REPO_ROOT="$ROOT_DIR" nvim --headless -u NONE -i NONE -n \
  -l "$ROOT_DIR/test/ylc_nvim_semantic.lua" >/dev/null
