# CS4390 P2P file sharing - build and run targets
#
#   make                 build ./tracker and the peer program into peer1/ .. peer3/
#   make test            quick self-check (1 seed, 2 downloaders, bad chunk size)
#   make demo            final demo, exact spec timeline (see README)
#   make demo-complete   final demo with a 5 MB large file, so every download finishes
#   make demo-seeds TRACKER_IP=<this machine's IP>         two machines: machine A
#   make demo-downloaders TRACKER_IP=<machine A's IP>      two machines: machine B
#   make demo-complete-seeds / demo-complete-downloaders   same, 4.5 MB large file
#   (in-class demo, four machines: bash run_live_demo.sh, see README)
#   make configs TRACKER_IP=<ip> [TRACKER_PORT=3490]       point every peer at a tracker
#   make clean           remove binaries, logs, caches, tracker files, demo files
#   make submission NAME=Last1_Last2_Last3_Last4           zip sources for Canvas

CC     = gcc
CFLAGS = -std=gnu11 -O2 -Wall -Wextra -pthread
LIBS   = -lcrypto -pthread

PEER_COUNT := 3
# peer4/ .. peer13/ exist only while the scripted 13-peer timeline is used:
# run_final_demo.sh creates them and "make clean" removes them
EXTRA_DIRS := $(addprefix peer,$(shell seq 4 13))
PEER_DIRS  := $(addprefix peer,$(shell seq 1 $(PEER_COUNT)))
PEER_BINS  := $(addsuffix /peer,$(PEER_DIRS))

TRACKER_IP   ?= 127.0.0.1
TRACKER_PORT ?= 3490
DEMO_FILES   := notes_small.txt video_large.bin photo_medium.bin

.PHONY: all test demo demo-complete demo-seeds demo-downloaders \
	demo-complete-seeds demo-complete-downloaders configs clean submission

all: tracker $(PEER_BINS)

# Tracker server (spec: "make -f makefile" generates ./tracker)
tracker: engine/relay_directory.c engine/network_protocol.h
	$(CC) $(CFLAGS) -o $@ engine/relay_directory.c $(LIBS)

# The peer is compiled once into peer1/ and copied into every other peer folder
peer1/peer: engine/peer_node.c engine/network_protocol.h
	@mkdir -p peer1/shared
	$(CC) $(CFLAGS) -o $@ engine/peer_node.c $(LIBS)

peer%/peer: peer1/peer
	@mkdir -p peer$*/shared
	cp peer1/peer $@

test: all
	bash run_quick_test.sh

demo: all
	bash run_final_demo.sh demo.cfg

demo-complete: all
	bash run_final_demo.sh demo.cfg demo_complete.cfg

demo-seeds: all
	ROLE=seeds TRACKER_IP=$(TRACKER_IP) bash run_final_demo.sh demo.cfg

demo-downloaders: all
	ROLE=downloaders TRACKER_IP=$(TRACKER_IP) bash run_final_demo.sh demo.cfg

demo-complete-seeds: all
	ROLE=seeds TRACKER_IP=$(TRACKER_IP) bash run_final_demo.sh demo.cfg demo_complete.cfg

demo-complete-downloaders: all
	ROLE=downloaders TRACKER_IP=$(TRACKER_IP) bash run_final_demo.sh demo.cfg demo_complete.cfg

# Rewrite every peer's clientThreadConfig.cfg (tracker port, IP, refresh)
configs:
	@for d in $(PEER_DIRS); do \
		printf '%s\n%s\n900\n' "$(TRACKER_PORT)" "$(TRACKER_IP)" > $$d/clientThreadConfig.cfg; \
	done
	@echo "All $(PEER_COUNT) peers now use tracker $(TRACKER_IP):$(TRACKER_PORT)"

clean:
	rm -f tracker $(PEER_BINS)
	rm -rf demo_logs $(EXTRA_DIRS) $(addsuffix /cache,$(PEER_DIRS))
	rm -f torrents/*.track
	rm -f $(foreach d,$(PEER_DIRS),$(addprefix $(d)/shared/,$(DEMO_FILES)))

# Folder named after the group's last names with sources, makefile, scripts,
# configs and docs (no binaries), zipped for Canvas
submission: clean
	@test -n "$(NAME)" || { echo "usage: make submission NAME=Last1_Last2_Last3_Last4"; exit 1; }
	rm -rf $(NAME) $(NAME).zip
	mkdir -p $(NAME)/torrents
	cp -r engine makefile sconfig demo.cfg demo_complete.cfg demo_live.cfg \
		run_final_demo.sh run_live_demo.sh run_quick_test.sh \
		README.md FourMachineDemoGuide.pdf $(PEER_DIRS) $(NAME)/
	-cp docs/*.pdf $(NAME)/ 2>/dev/null
	zip -qr $(NAME).zip $(NAME)
	rm -rf $(NAME)
	@echo "Created $(NAME).zip"
