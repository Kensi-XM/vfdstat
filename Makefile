CFLAGS ?= -O2 -Wall -Wextra -std=gnu11
PREFIX ?= /usr/local

vfdstat: vfdstat.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

install: vfdstat
	install -m 755 vfdstat $(PREFIX)/bin/vfdstat
	install -m 755 vfdstat-update $(PREFIX)/sbin/vfdstat-update
	test -f /etc/vfdstat.conf || install -m 644 vfdstat.conf /etc/vfdstat.conf
	install -m 644 vfdstat.service /etc/systemd/system/vfdstat.service
	systemctl daemon-reload

clean:
	rm -f vfdstat
.PHONY: install clean
