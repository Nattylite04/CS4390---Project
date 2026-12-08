# CS4390 P2P File Sharing (BitTorrent-style)

A multithreaded tracker server and peer program in C. Peers register files
with the tracker, list and fetch tracker files, and download files in
segments from several peers at once, while sharing what they already have.

## Build

Requirements (Ubuntu / WSL): `sudo apt install -y build-essential libssl-dev`

```bash
make            # builds ./tracker and copies the peer program into peer1/ .. peer3/
make clean      # removes binaries, logs, caches, tracker files and demo files
```

## Quick checks

| Command | What it shows | Time |
| --- | --- | --- |
| `make test` | 1 seed, 2 downloaders with 4 threads each, MD5 match, `<GET invalid>` for a 2048-byte chunk | ~5 s |
| `make demo` | Scripted spec timeline, 13 peers (see below) | 3 min |
| `make demo-complete` | Same timeline with a 4.5 MB large file, so every peer finishes | ~2.5 min |

## In-class demo: four machines

One tracker and three peers, each on its own machine, with commands typed live.
`FourMachineDemoGuide.pdf` has the full setup (WSL networking, firewall, practice
run, 5-minute script). Run one line per machine, tracker first:

```bash
bash run_live_demo.sh tracker               # machine 1
bash run_live_demo.sh peer 1 <TRACKER_IP>   # machine 2, shares notes_small.txt (50 KB)
bash run_live_demo.sh peer 2 <TRACKER_IP>   # machine 3, shares video_large.bin (4.5 MB)
bash run_live_demo.sh peer 3 <TRACKER_IP>   # machine 4, shares photo_medium.bin (1 MB)
bash run_live_demo.sh check <TRACKER_IP>    # second terminal on each peer machine: must say READY
```

Every peer uploads as well as downloads, so **all four machines need their ports open**
(step 3 under "Two machines"). Each start removes old tracker files and old downloads of
the demo files, registers the peer's own file, and prints commands ready to type with the
right addresses. To restart without that reset, use `./tracker` or `cd peerN && ./peer`.
Settings are in `demo_live.cfg`.

## Scripted spec timeline (`make demo`)

This runs up to 13 peers on one or two machines. It creates `peer4/` to `peer13/` when it
starts, and `make clean` removes them. It is for testing; it does not meet the
in-class requirement of four machines.


`run_final_demo.sh` reads `demo.cfg` (one config file for every value, as the
spec allows), writes each peer's config files, then runs the spec timeline:

| Time | Action |
| --- | --- |
| 0 s | Tracker starts with an empty `torrents/`. Peer1 shares `notes_small.txt` (50 KB) and Peer2 shares `video_large.bin` (9 MB) with `createtracker`. |
| 30 s | Peers 3-8 start. Each sends `REQ LIST`, then `GET` for both files. |
| 1:30 | Peers 9-13 start the same way. Then Peer1 and Peer2 stop (`Peer1 terminated`). |
| end | A table shows every downloader's state for both files, then everything stops. |

Every line on screen is tagged with the elapsed time and the peer, e.g.
`[ 41.3s] Peer5: downloading 131072 to 262144 bytes of video_large.bin from 127.0.0.1 5002 (2/72)`,
where `(2/72)` is the segment number.
Logs: `demo_logs/all.log`, `demo_logs/peerN.log`, `demo_logs/tracker.log`.

**Spec timing conflict.** The spec asks for a large file that takes at least
1:20 to download, but also stops Peer2 (its only full copy) at 1:30. Peers
3-8 start at 0:30, so they can't finish before 1:50. With `make demo` they
download about 60 s worth (~65%), keep sharing it with peers 9-13, and report
that the rest has no live source. `make demo-complete` uses a 4.5 MB large
file (about 50 s) so peers 3-8 finish before 1:30 and peers 9-13 then
download it entirely from them. Pick the one your TA expects; both show
multi-peer downloads and dead-peer handling.

## Running peers by hand

```bash
./tracker                 # reads sconfig: <port> <torrents dir> [dead-peer timeout s]
cd peer1 && ./peer        # one long-running peer; type commands at the prompt
```

| Command | What it does |
| --- | --- |
| `REQ LIST` | List the tracker's files |
| `GET file.track` | Fetch and MD5-check the tracker file, then download `file` in the background |
| `UPDATE [file]` | `updatetracker` with the byte range, IP and port filled in, for one file or everything this peer has |
| `createtracker file size desc md5 ip port` | Sent to the tracker exactly as typed |
| `updatetracker file start end ip port` | Sent to the tracker exactly as typed |
| `share file [description]` | `createtracker` for a file in `shared/` (computes size and MD5) |
| `help`, `clear`, `quit` | `clear` empties the window |

Angle brackets are optional (`<REQ LIST>` works too). Ctrl-C prints `PeerN terminated`.

In the tracker window, type `peers` to list every peer that has contacted the tracker since
it started, with its address, first connection and last request. New peers are also announced
as they arrive (`>>> Peer2 CONNECTED from ...`). Every request is one line: time, peer, command,
result, and the number of the thread that handled it. `clear` empties the window.
Peers connect only for the length of a request, so the tracker cannot see one quit; its
"last request" time just stops changing. `PeerN` is worked out from the port (5001 = Peer1).

## Two machines (scripted timeline)

Machine A runs the tracker and the two seeds; machine B runs peers 3-13.

1. **Same network.** Campus Wi-Fi often blocks device-to-device traffic; a phone hotspot works.
2. **Find A's IP** (`hostname -I`). On Windows + WSL2, first enable mirrored networking so
   other machines can reach WSL: put this in `C:\Users\<you>\.wslconfig`, then run `wsl --shutdown`
   in PowerShell and reopen Ubuntu.
   ```ini
   [wsl2]
   networkingMode=mirrored
   ```
3. **Open A's ports** (PowerShell as Administrator on A; B needs no inbound ports):
   ```powershell
   New-NetFirewallRule -DisplayName "CS4390 P2P" -Direction Inbound -Protocol TCP -LocalPort 3490,5001-5013 -Action Allow
   Set-NetFirewallHyperVVMSetting -Name '{40E0AC32-46A5-438A-A0B2-2B479E8F2E90}' -DefaultInboundAction Allow
   ```
4. **Check from B:** `nc -vz <A_IP> 3490` should say "succeeded" (once A is running).
5. **Start both within a few seconds of each other** (the `complete` pair uses the 4.5 MB large
   file so every download finishes; `make demo-seeds` / `make demo-downloaders` use the exact
   spec timing instead):
   ```bash
   # machine A                                         # machine B
   make demo-complete-seeds TRACKER_IP=<A_IP>          make demo-complete-downloaders TRACKER_IP=<A_IP>
   ```
   Machine B prints the summary table; machine A keeps the tracker up until 4:00.
   Use A's real IP on A too, never 127.0.0.1: peers put their own address in the tracker
   file, and it must be one that B can reach. If a peer advertises the wrong address
   (several network cards), add `ADVERTISE_IP=<that machine's IP>` to the make command.

For a manual two-machine test instead: `make configs TRACKER_IP=<A_IP>` on both machines,
run `./tracker` and `cd peer1 && ./peer` (then `share somefile`) on A, and
`cd peer3 && ./peer` (then `REQ LIST`, `GET somefile.track`) on B.

## Configuration files

| File | Contents |
| --- | --- |
| `sconfig` | tracker port, tracker folder (`torrents`), dead-peer timeout in seconds |
| `peerN/clientThreadConfig.cfg` | tracker port, tracker IP, updatetracker interval in seconds (900) |
| `peerN/serverThreadConfig.cfg` | this peer's listening port, shared folder |
| `peerN/transferConfig.cfg` | optional: `segment_size`, `threads`, `retry_seconds`, `upload_delay_ms` |
| `demo.cfg`, `demo_complete.cfg`, `demo_live.cfg` | demo settings (the demo scripts write the files above from them) |

## Design

**Tracker** (`engine/relay_directory.c`). The main thread accepts connections and
hands each one to a new detached worker thread, which answers one command
(`REQ LIST`, `GET x.track`, `createtracker`, `updatetracker`) and closes the
connection. Tracker files live in `torrents/<file>.track` in the spec's format; one
mutex protects them. `updatetracker` adds or refreshes the sender's line with the
current time and drops peers whose timestamp is older than the dead-peer timeout.

**Peer** (`engine/peer_node.c`), one process with these threads:

- **Server thread:** accepts other peers; one thread per connection. A connection may
  carry several `<GET file offset length>` requests; each gets `DATA n` + n bytes.
  Requests over 1024 bytes get `<GET invalid>`. A file still being downloaded only
  serves segments already on disk.
- **Command thread:** the prompt (or the demo script's commands on stdin).
- **One thread per download**, running N worker threads (4 by default):
  1. The file is split into segments (`segment_size`, 64 KB by default, 128 KB in the demo).
  2. Workers take the lowest missing segment (sequential selection), so each thread
     works on a different segment.
  3. For each segment the worker picks, among listed peers that hold it, the one with
     the newest timestamp, and downloads it as 1024-byte chunks over one connection.
     A peer that refuses or drops the connection is skipped until the tracker shows
     a newer timestamp for it.
  4. After a whole segment is written, it is recorded in `cache/<file>.progress` and
     sent to the tracker as `updatetracker file 0 <bytes held>`, so other peers can
     download it from us right away.
  5. When no live peer has the next segments, the peer asks the tracker for the
     latest tracker file every `retry_seconds` until they appear.
  6. At the end the whole file's MD5 is compared with the tracker file's. The
     cached `.track` and `.progress` files are then deleted.
- **Heartbeat thread:** every refresh period, sends `updatetracker` for every shared
  file (and the downloaded part of unfinished ones) and restarts unfinished downloads.

**Crash recovery.** On start-up the peer looks for `cache/*.track` files. For each
one it reloads `cache/<file>.progress` and downloads only the missing segments.
Progress files are written to a temp file and renamed, so stopping the peer at any
moment is safe.

## External code and libraries

- **OpenSSL libcrypto** (EVP MD5 functions) for checksums: https://www.openssl.org/docs/man3.0/man3/EVP_DigestInit.html
- **POSIX threads and BSD sockets** (glibc).
- Socket patterns follow *Beej's Guide to Network Programming*: https://beej.us/guide/bgnet/
