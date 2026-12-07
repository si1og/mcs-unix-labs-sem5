CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Wpedantic

daemon: daemon.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 $(LDFLAGS) -o $@ $< $(LDLIBS)

.PHONY: clean
clean:
	$(RM) daemon
