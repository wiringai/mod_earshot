#!/usr/bin/env bash
# load.sh — what mod_earshot costs per call, on this machine.
#
#   test/live/load.sh              50, 100 and 200 calls at once (about 8 minutes)
#   test/live/load.sh 300 400      other levels
#
# Brings the rig up (see run.sh) and runs load.py in it. The table it prints compares the
# same calls with and without a stream; see the top of load.py for what is measured.
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
NAME="${NAME:-es-live-load}"
trap 'docker rm -f "$NAME" >/dev/null 2>&1' EXIT
NAME="$NAME" "$HERE/run.sh" --up || exit 2
docker exec -e LD_PRELOAD= "$NAME" bash -c 'cp /src/test/live/load.py /w/ && cd /w && python3 -W ignore load.py "$@"' _ "$@"
