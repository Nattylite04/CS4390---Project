#!/usr/bin/env bash
# Final demo starter script (spec: "Project Final Demo Guidelines").
#
#   t = 0      start the tracker (empty torrents/) and peers 1 and 2;
#              Peer1 shares a small file, Peer2 a large file (createtracker)
#   t = 30 s   start peers 3-8: each runs REQ LIST, then GET for both files
#   t = 1:30   start peers 9-13 (same commands), then stop peers 1 and 2
#   end        print a per-peer summary and stop everything
#
# Usage: bash run_final_demo.sh [config ...]     (default: demo.cfg)
# Later config files override earlier ones. Environment overrides:
#   ROLE=all|seeds|downloaders   (two machines: seeds on A, downloaders on B)
#   TRACKER_IP=<ip>  ADVERTISE_IP=<ip>
#
# Everything each process prints goes to the terminal with the elapsed time,
# and to demo_logs/<name>.log. The tracker's own log is demo_logs/tracker.log.

set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT"

# Environment values win over the config files
ENV_ROLE="${ROLE:-}"
ENV_TRACKER_IP="${TRACKER_IP:-}"
ENV_ADVERTISE_IP="${ADVERTISE_IP:-}"

CONFIGS=("$@")
[[ ${#CONFIGS[@]} -eq 0 ]] && CONFIGS=(demo.cfg)
for cfg in "${CONFIGS[@]}"; do
    [[ -f "$cfg" ]] || { echo "config file not found: $cfg"; exit 1; }
    # shellcheck disable=SC1090
    source "$cfg"
done

ROLE="${ENV_ROLE:-all}"
TRACKER_IP="${ENV_TRACKER_IP:-$TRACKER_IP}"
ADVERTISE_IP="${ENV_ADVERTISE_IP:-$ADVERTISE_IP}"

case "$ROLE" in
    all | seeds | downloaders) ;;
    *) echo "ROLE must be all, seeds or downloaders"; exit 1 ;;
esac

ALL_DOWNLOADERS="$WAVE1_PEERS $WAVE2_PEERS"
LOGS="$ROOT/demo_logs"
T0="$(date +%s.%N)" # start time; T0_US below is the same moment in microseconds
PIDS=()       # every process we start, for cleanup
TRACKER_PID=""
declare -A PEER_PID

elapsed() { awk -v t0="$T0" -v now="$(date +%s.%N)" 'BEGIN { printf "%.1f", now - t0 }'; }

# Script's own event lines
event() { printf '[%6ss] ===== %s\n' "$(elapsed)" "$*" | tee -a "$LOGS/all.log"; }

# Prefix each line of a process's output with the elapsed time, show it,
# and keep a copy in its own log file and in all.log
# (pure bash, so it also runs on machines without Perl modules installed)
now_us() { # current time in microseconds, stored in NOW_US
    if [[ -n "${EPOCHREALTIME:-}" ]]; then
        NOW_US="${EPOCHREALTIME/[.,]/}"
    else
        NOW_US="$(date +%s%6N)" # bash older than 5.0
    fi
}
now_us
T0_US="$NOW_US"
T0="${T0_US:0:${#T0_US}-6}.${T0_US:${#T0_US}-6}" # same start time, in seconds
stamp() {
    local line tenths
    while IFS= read -r line || [[ -n "$line" ]]; do
        now_us
        tenths=$(((NOW_US - T0_US) / 100000))
        printf '[%4d.%ds] %s\n' $((tenths / 10)) $((tenths % 10)) "$line"
    done | tee -a "$LOGS/$1.log" "$LOGS/all.log"
}

sleep_until() {
    local wait
    wait="$(awk -v t0="$T0" -v now="$(date +%s.%N)" -v at="$1" 'BEGIN { d = at - (now - t0); print (d > 0 ? d : 0) }')"
    sleep "$wait"
}

port_of() { echo $((FIRST_PEER_PORT + $1 - 1)); }

cleanup() {
    for pid in "${PIDS[@]}"; do kill "$pid" 2>/dev/null; done
    sleep 0.3
}
trap 'cleanup; exit 130' INT TERM

# ---------------------------------------------------------------- setup
make -s all PEER_COUNT=13 || exit 1 # also creates peer4/ .. peer13/
rm -rf "$LOGS"
mkdir -p "$LOGS" torrents

# Tracker config: port, shared directory, dead-peer timeout
if [[ "$ROLE" != downloaders ]]; then
    printf '%s torrents %s\n' "$TRACKER_PORT" "$TRACKER_DEAD_PEER_TIMEOUT" > sconfig
    rm -f torrents/*.track # spec: no tracker files before the server starts
fi

# Peer configs (spec formats) + transfer settings, and a clean slate
for i in 1 2 $ALL_DOWNLOADERS; do
    d="peer$i"
    mkdir -p "$d/shared"
    printf '%s\n%s\n%s\n' "$TRACKER_PORT" "$TRACKER_IP" "$REFRESH_SECONDS" > "$d/clientThreadConfig.cfg"
    printf '%s\nshared\n' "$(port_of "$i")" > "$d/serverThreadConfig.cfg"
    printf 'segment_size %s\nthreads %s\nretry_seconds %s\nupload_delay_ms %s\n' \
        "$SEGMENT_SIZE" "$THREADS" "$RETRY_SECONDS" "$UPLOAD_DELAY_MS" > "$d/transferConfig.cfg"
    rm -rf "$d/cache"
done
for i in $ALL_DOWNLOADERS; do
    rm -f "peer$i/shared/$SMALL_FILE" "peer$i/shared/$LARGE_FILE"
done

# The two shared files (kept between runs if the size is right)
make_file() { # path size kind
    if [[ ! -f "$1" || "$(stat -c %s "$1")" != "$2" ]]; then
        if [[ "$3" == text ]]; then
            base64 -w 76 /dev/urandom | head -c "$2" > "$1"
        else
            head -c "$2" /dev/urandom > "$1"
        fi
    fi
}
SMALL_MD5="" LARGE_MD5=""
if [[ "$ROLE" != downloaders ]]; then
    make_file "peer1/shared/$SMALL_FILE" "$SMALL_SIZE" text
    make_file "peer2/shared/$LARGE_FILE" "$LARGE_SIZE" binary
    SMALL_MD5="$(md5sum < "peer1/shared/$SMALL_FILE" | cut -c1-32)"
    LARGE_MD5="$(md5sum < "peer2/shared/$LARGE_FILE" | cut -c1-32)"
fi

# Start peer N with the given commands on stdin. After the commands the
# peer keeps running (serving its files) until it is stopped.
start_peer() { # number commands
    local i="$1" cmds="$2"
    (
        cd "peer$i" &&
            exec env PEER_ADVERTISE_IP="$ADVERTISE_IP" ./peer \
                < <(printf '%b' "$cmds") > >(stamp "peer$i") 2>&1
    ) &
    PEER_PID[$i]=$!
    PIDS+=("$!")
}

DOWNLOAD_CMDS="REQ LIST\nGET $SMALL_FILE.track\nGET $LARGE_FILE.track\n"

echo
echo "CS4390 P2P final demo   role: $ROLE   tracker: $TRACKER_IP:$TRACKER_PORT"
echo "small file: $SMALL_FILE ($SMALL_SIZE bytes)   large file: $LARGE_FILE ($LARGE_SIZE bytes)"
echo "segments: $SEGMENT_SIZE bytes, $THREADS threads per download, ${UPLOAD_DELAY_MS} ms per 1024-byte chunk"
echo "timeline: peers 1-2 at 0s, peers ${WAVE1_PEERS// /,} at ${WAVE1_AT}s, peers ${WAVE2_PEERS// /,} at ${WAVE2_AT}s, stop peers 1-2 at ${STOP_SEEDS_AT}s"
echo "logs: $LOGS/"
echo

# ---------------------------------------------------------------- t = 0
if [[ "$ROLE" != downloaders ]]; then
    event "t=0: starting tracker on port $TRACKER_PORT (log: demo_logs/tracker.log)"
    ./tracker > "$LOGS/tracker.log" 2>&1 &
    TRACKER_PID=$!
    PIDS+=("$TRACKER_PID")
    sleep 0.5
    if ! kill -0 "$TRACKER_PID" 2>/dev/null; then
        cat "$LOGS/tracker.log"
        echo "Tracker did not start (port $TRACKER_PORT in use?)"
        exit 1
    fi

    event "t=0: starting Peer1 (shares $SMALL_FILE) and Peer2 (shares $LARGE_FILE)"
    start_peer 1 "share $SMALL_FILE Small_text_file\n"
    start_peer 2 "share $LARGE_FILE Large_video_file\n"
fi

# ---------------------------------------------------------------- waves
if [[ "$ROLE" != seeds ]]; then
    sleep_until "$WAVE1_AT"
    event "t=${WAVE1_AT}s: starting peers $WAVE1_PEERS (LIST, then GET both files)"
    for i in $WAVE1_PEERS; do start_peer "$i" "$DOWNLOAD_CMDS"; done

    sleep_until "$WAVE2_AT"
    event "t=${WAVE2_AT}s: starting peers $WAVE2_PEERS (LIST, then GET both files)"
    for i in $WAVE2_PEERS; do start_peer "$i" "$DOWNLOAD_CMDS"; done
fi

if [[ "$ROLE" != downloaders ]]; then
    sleep_until "$STOP_SEEDS_AT"
    event "t=${STOP_SEEDS_AT}s: stopping Peer1 and Peer2"
    kill -TERM "${PEER_PID[1]}" "${PEER_PID[2]}" 2>/dev/null
    sleep 0.5
fi

# ---------------------------------------------------------------- wait
# A download is finished when the file is in shared/ and its cached
# tracker file is gone (the peer deletes it after the MD5 check passes)
complete() { # peer file
    [[ -f "peer$1/shared/$2" && ! -f "peer$1/cache/$2.track" ]]
}

all_complete() {
    local i
    for i in $ALL_DOWNLOADERS; do
        complete "$i" "$SMALL_FILE" && complete "$i" "$LARGE_FILE" || return 1
    done
}

if [[ "$ROLE" != seeds ]]; then
    while ! all_complete; do
        awk -v t0="$T0" -v now="$(date +%s.%N)" -v end="$END_AT" \
            'BEGIN { exit !(now - t0 < end) }' || break
        sleep 2
    done
else
    sleep_until "$END_AT"
fi

# ---------------------------------------------------------------- summary
status() { # peer file size md5
    local i="$1" f="$2" size="$3" want="$4" path="peer$1/shared/$2"
    if complete "$i" "$f"; then
        if [[ -n "$want" ]]; then
            [[ "$(md5sum < "$path" | cut -c1-32)" == "$want" ]] && echo "complete, MD5 ok" || echo "MD5 MISMATCH"
        else
            echo "complete, MD5 checked by peer"
        fi
    elif [[ -f "peer$i/cache/$f.progress" ]]; then
        local seg bits have
        seg="$(head -1 "peer$i/cache/$f.progress" | cut -d' ' -f2)"
        bits="$(sed -n 2p "peer$i/cache/$f.progress" | tr -cd 1 | wc -c)"
        have=$((bits * seg)); ((have > size)) && have=$size
        echo "partial: $have of $size bytes ($((have * 100 / size))%)"
    else
        echo "not started"
    fi
}

if [[ "$ROLE" != seeds ]]; then
    event "summary at t=$(elapsed)s"
    printf '%-7s | %-32s | %-32s\n' "Peer" "$SMALL_FILE" "$LARGE_FILE" | tee -a "$LOGS/all.log"
    printf -- '--------+----------------------------------+---------------------------------\n' | tee -a "$LOGS/all.log"
    for i in $ALL_DOWNLOADERS; do
        printf '%-7s | %-32s | %-32s\n' "Peer$i" \
            "$(status "$i" "$SMALL_FILE" "$SMALL_SIZE" "$SMALL_MD5")" \
            "$(status "$i" "$LARGE_FILE" "$LARGE_SIZE" "$LARGE_MD5")" | tee -a "$LOGS/all.log"
    done
fi

event "stopping all peers and the tracker"
for i in "${!PEER_PID[@]}"; do kill -TERM "${PEER_PID[$i]}" 2>/dev/null; done
sleep 0.5
[[ -n "$TRACKER_PID" ]] && kill "$TRACKER_PID" 2>/dev/null
sleep 0.3
event "done; full logs in demo_logs/ (all.log, peerN.log, tracker.log)"
