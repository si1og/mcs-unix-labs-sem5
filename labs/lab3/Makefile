CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Wpedantic

daemon: daemon.c snapshot.c snapshot.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 $(LDFLAGS) -o $@ daemon.c snapshot.c $(LDLIBS)

.PHONY: clean
clean:
	$(RM) daemon
