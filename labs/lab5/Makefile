CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Wpedantic

.PHONY: all clean
all: build/chat-server build/chat-client

build/chat-%: %.c
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 $(LDFLAGS) -o $@ $< $(LDLIBS)

clean:
	$(RM) -r build
