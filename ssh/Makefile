CC      ?= gcc
CFLAGS  ?= -Wall -Wextra -std=c11 -O2 -D_GNU_SOURCE
VERSION ?= 0.4.1

all: yssh

yssh: yssh.c
	$(CC) $(CFLAGS) -DYAITSO_VERSION='"$(VERSION)"' -o $@ $< -lcrypto

clean:
	rm -f yssh

.PHONY: all clean
