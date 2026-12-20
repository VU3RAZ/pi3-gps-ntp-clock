CFLAGS ?= -O2 -Wall -Wextra

ppspoll: ppspoll.c
	$(CC) $(CFLAGS) -o $@ $< -lm

install: ppspoll
	install -m 0755 ppspoll /usr/local/sbin/ppspoll
	install -m 0644 ../systemd/ppspoll.service /etc/systemd/system/ppspoll.service
	systemctl daemon-reload

clean:
	rm -f ppspoll

.PHONY: install clean
