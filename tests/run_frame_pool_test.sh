#!/usr/bin/env bash
# Builds and runs tests/frame_pool_test.cpp with zero Godot or FFmpeg dependencies.
set -euo pipefail

here="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT

g++ -std=c++17 -O2 -Wall -Wextra -Werror -o "$out/frame_pool_test" \
	"$here/frame_pool_test.cpp"
"$out/frame_pool_test"
