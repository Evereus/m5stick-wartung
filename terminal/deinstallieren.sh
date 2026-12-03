#!/bin/bash
# Entfernt den Terminal-Teil des Wartungs-Sticks wieder vollständig.
# Aufruf: sudo ./deinstallieren.sh
set -uo pipefail
[ "$(id -u)" -eq 0 ] || { echo "Bitte mit sudo aufrufen: sudo $0" >&2; exit 1; }

systemctl stop stick-wartung-bruecke.service 2>/dev/null
rm -fv /etc/udev/rules.d/90-stick-wartung.rules \
       /etc/systemd/system/stick-wartung-bruecke.service \
       /etc/systemd/user/stick-wartung-freigabe.service \
       /usr/share/polkit-1/actions/io.github.evereus.stickwartung.policy \
       /etc/polkit-1/rules.d/10-stick-wartung.rules
rm -rfv /usr/local/lib/stick-wartung

systemctl daemon-reload
for uid in $(loginctl list-users --no-legend 2>/dev/null | awk '{print $1}'); do
    name="$(id -nu "$uid" 2>/dev/null)" || continue
    systemctl --user -M "$name@" daemon-reload 2>/dev/null
done
udevadm control --reload-rules
udevadm trigger --subsystem-match=tty --action=change

if id stick-wartung >/dev/null 2>&1; then
    userdel stick-wartung && echo "Systembenutzer stick-wartung entfernt"
fi
echo "Entfernt."
