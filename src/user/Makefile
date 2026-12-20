CC ?= gcc
CFLAGS ?= -std=c23 -Wall -Wextra -Wpedantic -Werror -O2 -D_GNU_SOURCE -I/usr/include/postgresql
BINS := gnuai-neuron-daemon gnuai-orch-daemon gnuai-db-daemon gnuaictl

all: $(BINS)

gnuai-neuron-daemon: gnuai-neuron-daemon.c common.h
	$(CC) $(CFLAGS) -o $@ $<
gnuai-orch-daemon: gnuai-orch-daemon.c common.h
	$(CC) $(CFLAGS) -o $@ $<
gnuai-db-daemon: gnuai-db-daemon.c common.h
	$(CC) $(CFLAGS) -o $@ $< -lpq
gnuaictl: gnuaictl.c common.h
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(BINS)
.PHONY: all clean
