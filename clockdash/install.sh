#!/bin/sh
# Run on the Pi from this directory as root: installs collector, page, service and lighttpd alias.
set -e
install -m 755 clockdash.py /usr/local/sbin/clockdash.py
install -d /usr/local/share/clockdash
install -m 644 index.html /usr/local/share/clockdash/index.html
install -m 644 clockdash.service /etc/systemd/system/clockdash.service
install -m 644 96-clockdash.conf /etc/lighttpd/conf-available/96-clockdash.conf
ln -sf ../conf-available/96-clockdash.conf /etc/lighttpd/conf-enabled/96-clockdash.conf
lighttpd -tt -f /etc/lighttpd/lighttpd.conf
systemctl daemon-reload
systemctl enable --now clockdash
systemctl restart clockdash
systemctl reload lighttpd || systemctl restart lighttpd
