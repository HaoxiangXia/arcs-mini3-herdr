#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SDK_DIR="${ARCS_BASE:-$SCRIPT_DIR/../reference/arcs_mini/arcs-sdk}"
if [[ ! -f "$SDK_DIR/env.sh" ]]; then
  echo "Error: ARCS SDK not found at '$SDK_DIR' (missing env.sh)." >&2
  echo "Please clone the official ListenAI ARCS-Mini3 SDK:" >&2
  echo "  git clone https://cloud.listenai.com/CSKG836746/arcs-sdk/public/arcs_mini.git" >&2
  echo "Then run: ARCS_BASE=/path/to/arcs_mini/arcs-sdk bash build.sh" >&2
  exit 1
fi
SDK_DIR="$(cd "$SDK_DIR" && pwd)"
source "$SDK_DIR/env.sh" >/dev/null
cd "$SCRIPT_DIR"
cmake -B build -G Ninja -DBOARD=arcs_mini3 "$@"
cmake --build build
ls -lh build/arcs-mini3-herdr.bin
