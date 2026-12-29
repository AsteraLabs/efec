# Build the C reference model.  Any C99 compiler works:  make CC=clang
CC     ?= cc
CFLAGS ?= -std=c99 -O2 -Wall -Wextra -pedantic

efec_ref: efec_ref.c
	$(CC) $(CFLAGS) -o $@ $<

test: efec_ref
	./efec_ref -m 0 -c 0 --selftest 2000
	./efec_ref -m 0 -c 1 --selftest 2000
	./efec_ref -m 1 -c 0 --selftest 2000
	./efec_ref -m 1 -c 1 --selftest 2000
	./efec_ref -m 2 -c 0 --selftest 2000
	./efec_ref -m 2 -c 1 --selftest 2000

PREFIX ?= $(HOME)/.local
install: efec_ref
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 efec_ref $(DESTDIR)$(PREFIX)/bin/efec_ref_c

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/efec_ref_c

clean:
	rm -f efec_ref efec_ref.exe

.PHONY: test install uninstall clean
