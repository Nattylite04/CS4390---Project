#!/usr/bin/env bash
# In-class demo: one tracker and three peers on FOUR DIFFERENT machines.
# Run one of these on each machine, tracker first:
#
#   bash run_live_demo.sh tracker               machine 1
#   bash run_live_demo.sh peer 1 <TRACKER_IP>   machine 2 (shares the small file)
#   bash run_live_demo.sh peer 2 <TRACKER_IP>   machine 3 (shares the large file)
#   bash run_live_demo.sh peer 3 <TRACKER_IP>   machine 4 (shares the medium file)
#
# Then, in a second terminal on every peer machine:
#
#   bash run_live_demo.sh check <TRACKER_IP>    can this machine reach the others?
#
# "tracker" and "peer" start from a clean slate: old tracker files, old
# downloads of the demo files and old settings are removed first. To restart
# WITHOUT resetting, use ./tracker or (cd peerN && ./peer).
#
# Settings: demo.cfg, then demo_live.cfg. If a peer advertises the wrong
# address, put ADVERTISE_IP=<this machine's IP> in front of the command.

set -uo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")" || exit 1

ENV_ADVERTISE_IP="${ADVERTISE_IP:-}"
source ./demo.cfg
source ./demo_live.cfg
ADVERTISE_IP="${ENV_ADVERTISE_IP:-$ADVERTISE_IP}"

die() { echo "ERROR: $*" >&2; exit 1; }
usage() { sed -n '4,13s/^# \{0,1\}//p' "${BASH_SOURCE[0]}"; exit 1; }

can_connect() { timeout 3 bash -c 'exec 3<>"/dev/tcp/$0/$1"' "$1" "$2" 2>/dev/null; }

# Send one command to the tracker and print its reply
ask_tracker() { # tracker_ip command
    timeout 5 bash -c 'exec 3<>"/dev/tcp/$0/$1"; printf "<%s>\n" "$2" >&3; cat <&3' \
        "$1" "$TRACKER_PORT" "$2" 2>/dev/null
}

# From a tracker file on stdin, the address registered with the given port
addr_of() { awk -F: -v p="$1" 'NF == 5 && $2 == p { a = $1 } END { print a }'; }

need_tracker_ip() {
    [[ "$1" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]] || usage
    [[ "$1" != 127.* ]] || die "use the tracker machine's network IP, not $1"
}

need_free_port() {
    ! can_connect 127.0.0.1 "$1" ||
        die "port $1 is in use; stop the old run first: pkill -x tracker; pkill -x peer"
}

# ------------------------------------------------------------- machine 1
run_tracker() {
    make -s tracker || exit 1
    need_free_port "$TRACKER_PORT"
    mkdir -p torrents
    rm -f torrents/*.track
    printf '%s torrents %s\n' "$TRACKER_PORT" "$TRACKER_DEAD_PEER_TIMEOUT" > sconfig

    clear 2>/dev/null
    echo "TRACKER   this machine's IP: $(hostname -I)"
    echo "On the other machines: bash run_live_demo.sh peer <1|2|3> <this IP>"
    echo
    exec ./tracker
}

# --------------------------------------------------------- machines 2 - 4
run_peer() {
    local n="$1" ip="$2" file size port me f known reply
    case "$n" in
        1) file="$SMALL_FILE" size="$SMALL_SIZE" ;;
        2) file="$LARGE_FILE" size="$LARGE_SIZE" ;;
        3) file="$MEDIUM_FILE" size="$MEDIUM_SIZE" ;;
        *) usage ;;
    esac
    need_tracker_ip "$ip"
    port=$((FIRST_PEER_PORT + n - 1))

    make -s "peer$n/peer" || exit 1
    need_free_port "$port"
    can_connect "$ip" "$TRACKER_PORT" ||
        die "cannot reach the tracker at $ip:$TRACKER_PORT (is it running? same network? firewall?)"

    cd "peer$n" || exit 1
    mkdir -p shared
    printf '%s\n%s\n%s\n' "$TRACKER_PORT" "$ip" "$REFRESH_SECONDS" > clientThreadConfig.cfg
    printf '%s\nshared\n' "$port" > serverThreadConfig.cfg
    printf 'segment_size %s\nthreads %s\nretry_seconds %s\nupload_delay_ms %s\n' \
        "$SEGMENT_SIZE" "$THREADS" "$RETRY_SECONDS" "$UPLOAD_DELAY_MS" > transferConfig.cfg

    # Forget earlier downloads, so GET really downloads; keep our own file
    rm -rf cache
    for f in "$SMALL_FILE" "$LARGE_FILE" "$MEDIUM_FILE"; do
        [[ "$f" == "$file" ]] || rm -f "shared/$f"
    done
    if [[ "$(stat -c %s "shared/$file" 2>/dev/null)" != "$size" ]]; then
        if [[ "$file" == *.txt ]]; then
            base64 -w 76 /dev/urandom | head -c "$size" > "shared/$file"
        else
            head -c "$size" /dev/urandom > "shared/$file"
        fi
    fi

    # Another machine already registered a different copy of this file (two
    # people started the same peer number, or a laptop was swapped)
    known="$(ask_tracker "$ip" "REQ LIST" | awk -v f="$file" '$2 == f { sub(/>.*/, "", $4); print $4 }')"
    [[ -z "$known" || "$known" == "$(md5sum < "shared/$file" | cut -c1-32)" ]] ||
        die "the tracker has a different $file. Is another machine running peer $n? If not, restart the tracker, then all peers."

    export PEER_ADVERTISE_IP="$ADVERTISE_IP"
    clear 2>/dev/null
    reply="$(./peer share "$file" "Shared_by_Peer$n" 2>&1)" ||
        die "could not register $file with the tracker: $reply"
    echo "$reply"

    # The address the peer just registered, for the ready-to-type example
    me="$(awk '$2 == "createtracker" && NF == 8 { print $7 }' <<< "$reply")"
    echo
    echo "PEER $n at $me:$port   tracker $ip:$TRACKER_PORT   ready to type:"
    echo "  REQ LIST"
    for f in "$SMALL_FILE" "$LARGE_FILE" "$MEDIUM_FILE"; do
        [[ "$f" == "$file" ]] || echo "  GET $f.track"
    done
    echo "  UPDATE $file"
    echo "  updatetracker $file 0 $size $me $port"
    echo
    exec ./peer
}

# ------------------------------------------------------------------ check
# Ask the tracker who shares each demo file, then connect to every one
run_check() {
    local ip="$1" f addr port bad=0 n
    local -A seen=()
    need_tracker_ip "$ip"

    can_connect "$ip" "$TRACKER_PORT" || die "cannot reach the tracker at $ip:$TRACKER_PORT"
    echo "ok    tracker  $ip:$TRACKER_PORT"

    for n in 1 2 3; do
        case "$n" in 1) f="$SMALL_FILE" ;; 2) f="$LARGE_FILE" ;; 3) f="$MEDIUM_FILE" ;; esac
        port=$((FIRST_PEER_PORT + n - 1))
        addr="$(ask_tracker "$ip" "GET $f.track" | addr_of "$port")"
        if [[ -z "$addr" ]]; then
            echo "FAIL  Peer$n    not registered with the tracker yet"
            bad=1
        elif ! can_connect "$addr" "$port"; then
            echo "FAIL  Peer$n    $addr:$port cannot be reached (firewall on that machine, or wrong address)"
            bad=1
        else
            echo "ok    Peer$n    $addr:$port"
        fi
        if [[ -n "$addr" ]]; then
            if [[ "$addr" == "$ip" || -n "${seen[$addr]:-}" ]]; then
                echo "FAIL  Peer$n    shares address $addr with another role; the demo needs four machines"
                bad=1
            fi
            seen[$addr]=1
        fi
    done

    ((bad == 0)) || { echo "NOT READY"; exit 1; }
    echo "READY: this machine reaches the tracker and all three peers"
}

case "${1:-}" in
    tracker) [[ $# -eq 1 ]] || usage; run_tracker ;;
    peer) [[ $# -eq 3 ]] || usage; run_peer "$2" "$3" ;;
    check) [[ $# -eq 2 ]] || usage; run_check "$2" ;;
    *) usage ;;
esac
