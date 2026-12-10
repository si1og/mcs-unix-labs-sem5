CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Wpedantic

.PHONY: all demo clean
all: build/web-server demo

build/web-server: server.c
	mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 $(LDFLAGS) -o $@ $< $(LDLIBS)

demo:
	install -d build/www/images build/www/files
	install -m 0644 www/index.html build/www/index.html
	install -m 0644 www/images/jupiter.jpg build/www/images/jupiter.jpg
	install -m 0644 www/images/saturn.jpg build/www/images/saturn.jpg
	install -m 0644 www/files/public.txt build/www/files/public.txt
	install -m 0400 www/files/owner.txt build/www/files/owner.txt
	install -m 0000 www/files/denied.txt build/www/files/denied.txt

clean:
	$(RM) -r build
