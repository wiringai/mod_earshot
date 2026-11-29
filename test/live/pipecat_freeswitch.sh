#!/usr/bin/env bash
# pipecat_freeswitch.sh — the real pipecat-freeswitch package against mod_earshot.
#
#   test/live/pipecat_freeswitch.sh
#
# pipecat-freeswitch (github.com/marujofln/pipecat-freeswitch) is the community FreeSWITCH
# serializer for Pipecat, written for mod_audio_stream. This runs that package's own test
# bot (bench/tone_bot.py: a real Pipecat pipeline, no AI services) in a second container on
# the rig's network, with mod_earshot answering `uuid_audio_stream` in the rig, and checks
# what the caller hears.
#
# Not part of run.sh: it downloads third-party code (the package at the commit below, and
# Pipecat from PyPI) and runs it, in a container. PCFS_REPO points at a checkout you already
# have; PCFS_REF picks another commit.
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
NAME="${NAME:-es-live-pcfs}"
BOT="$NAME-bot"
PCFS_REF="${PCFS_REF:-a6dc249}"
WORK="$(mktemp -d)"
cleanup() { [[ -n "${KEEP:-}" ]] || { docker rm -f "$BOT" "$NAME" >/dev/null 2>&1; rm -rf "$WORK"; }; }
trap cleanup EXIT

REPO="${PCFS_REPO:-}"
if [[ -z "$REPO" ]]; then
  REPO="$WORK/pipecat-freeswitch"
  git clone -q https://github.com/marujofln/pipecat-freeswitch "$REPO" && git -C "$REPO" checkout -q "$PCFS_REF" \
    || { echo "FATAL: could not fetch pipecat-freeswitch at $PCFS_REF"; exit 2; }
fi
echo "pipecat-freeswitch at $(git -C "$REPO" rev-parse --short HEAD)"

docker build -q -t es-pcfs -f - "$REPO" >/dev/null <<'DOCKER' || { echo "FATAL: could not build the bot image"; exit 2; }
FROM python:3.12-slim
COPY . /pkg
RUN pip install --no-cache-dir /pkg "pipecat-ai[websocket]>=1.14.0" "fastapi>=0.115" "uvicorn[standard]>=0.30"
ENV CAPTURE_DIR=/captures PYTHONUNBUFFERED=1
CMD ["python", "/pkg/bench/tone_bot.py"]
DOCKER

docker rm -f "$BOT" "$NAME" >/dev/null 2>&1
mkdir -p "$WORK/captures" && chmod 777 "$WORK/captures"
NAME="$NAME" RIG_DOCKER_ARGS="-v $WORK/captures:/captures" "$HERE/run.sh" --up || exit 2

# The package's bot uses FreeSWITCH's stock event socket password, as its own bench does.
docker exec "$NAME" bash -c '
  sed -i "s|name=\"password\" value=\"[^\"]*\"|name=\"password\" value=\"ClueCon\"|" /usr/local/freeswitch/conf/autoload_configs/event_socket.conf.xml
  fs_cli -p "JambonzR0ck\$" -x "reload mod_event_socket" >/dev/null
  for _ in $(seq 1 30); do sleep 1; fs_cli -p ClueCon -x status >/dev/null 2>&1 && exit 0; done; exit 1' || { echo "FATAL: could not set the event socket password"; exit 2; }

docker run -d --name "$BOT" --network "container:$NAME" -v "$WORK/captures":/captures es-pcfs >/dev/null \
  || { echo "FATAL: could not start the bot"; exit 2; }
docker exec "$BOT" pip list 2>/dev/null | grep -iE "^(pipecat-ai|pipecat-freeswitch) "

docker exec -e FS_PASSWORD=ClueCon "$NAME" bash -c 'cp /src/test/live/pipecat_freeswitch.py /w/ && cd /w && python3 -W ignore pipecat_freeswitch.py'
rc=$?
if [[ "$rc" -ne 0 || -n "${VERBOSE:-}" ]]; then
  echo "--- the bot's last log lines ---";    docker logs "$BOT" 2>&1 | tail -30
  echo "--- the module's last log lines ---"; docker exec "$NAME" bash -c 'grep -i earshot /usr/local/freeswitch/log/freeswitch.log | grep -v DEBUG | tail -25'
fi
exit "$rc"
