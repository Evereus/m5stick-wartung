#!/bin/bash
# Installiert den Terminal-Teil des Wartungs-Sticks.
#
# Aufruf:   sudo ./installieren.sh [Optionen]
#
#   --seriennummer NR       Seriennummer des Sticks (ohne Angabe: der angesteckte
#                           M5StickC Plus2 wird erkannt)
#   --ports LISTE           Freigegebene Ports "Stick:hier,…" (Standard: 22:22,80:8000)
#   --sudo-gruppe-erlauben  Freigabe auch mit dem Passwort eines sudo-Benutzers
#                           (nur nötig, wenn root kein eigenes Passwort hat)
#   --pruefen               Nur prüfen, nichts verändern
#
# Was installiert wird, steht in LIESMICH.md. Entfernen: sudo ./deinstallieren.sh
set -euo pipefail

QUELLE="$(dirname "$(readlink -f "$0")")"
SERIENNUMMER=
PORTS=22:22,80:8000
NUR_ROOT=1
NUR_PRUEFEN=0

ZIEL_LIB=/usr/local/lib/stick-wartung
UDEV_REGEL=/etc/udev/rules.d/90-stick-wartung.rules
SYS_DIENST=/etc/systemd/system/stick-wartung-bruecke.service
USER_DIENST=/etc/systemd/user/stick-wartung-freigabe.service
POLKIT_AKTION=/usr/share/polkit-1/actions/io.github.evereus.stickwartung.policy
POLKIT_REGEL=/etc/polkit-1/rules.d/10-stick-wartung.rules
BENUTZER=stick-wartung

fehler() { echo "FEHLER: $*" >&2; exit 1; }
hinweis() { echo "HINWEIS: $*"; }
ok() { echo "  ok  $*"; }

while [ $# -gt 0 ]; do
    case "$1" in
        --seriennummer) SERIENNUMMER="${2:-}"; shift 2 ;;
        --ports) PORTS="${2:-}"; shift 2 ;;
        --sudo-gruppe-erlauben) NUR_ROOT=0; shift ;;
        --pruefen) NUR_PRUEFEN=1; shift ;;
        -h|--help) sed -n '2,14p' "$0"; exit 0 ;;
        *) fehler "Unbekannte Option: $1 (siehe --help)" ;;
    esac
done

if [ -z "$SERIENNUMMER" ]; then
    # Angesteckten Stick suchen (USB-Seriell-Chip CH9102: 1a86:55d4)
    GEFUNDEN=""
    for tty in /dev/ttyACM* /dev/ttyUSB*; do
        [ -e "$tty" ] || continue
        eig="$(udevadm info --query=property --name="$tty" 2>/dev/null)" || continue
        grep -qx 'ID_VENDOR_ID=1a86' <<<"$eig" && grep -qx 'ID_MODEL_ID=55d4' <<<"$eig" || continue
        GEFUNDEN="$GEFUNDEN $(sed -n 's/^ID_SERIAL_SHORT=//p' <<<"$eig")"
    done
    set -- $GEFUNDEN
    [ $# -eq 1 ] || fehler "Stick nicht eindeutig erkannt ($# gefunden). Genau einen Stick anstecken
       oder --seriennummer NR angeben (udevadm info /dev/ttyACM0 | grep SERIAL_SHORT)."
    SERIENNUMMER="$1"
    echo "Erkannter Stick: Seriennummer $SERIENNUMMER"
fi

[[ "$SERIENNUMMER" =~ ^[A-Za-z0-9]{4,32}$ ]] || fehler "Seriennummer ungültig: $SERIENNUMMER"
[[ "$PORTS" =~ ^[0-9]{1,5}:[0-9]{1,5}(,[0-9]{1,5}:[0-9]{1,5}){0,3}$ ]] \
    || fehler "Ports ungültig: $PORTS (Form 22:22,80:8000, höchstens 4 Paare)"
[ "$(id -u)" -eq 0 ] || fehler "Bitte mit sudo aufrufen: sudo $0"

echo "== Prüfung"
for f in stick_wartung_bruecke.py LIESMICH.md dateien/90-stick-wartung.rules dateien/stick-wartung-bruecke.service \
         dateien/stick-wartung-freigabe.service dateien/wartung-anfragen dateien/wartung-starten \
         dateien/io.github.evereus.stickwartung.policy dateien/10-stick-wartung.rules; do
    [ -f "$QUELLE/$f" ] || fehler "Datei fehlt im Paket: $f"
done
ok "Paket vollständig"

command -v python3 >/dev/null || fehler "python3 fehlt"
python3 -c 'import sys; sys.exit(sys.version_info < (3, 8))' || fehler "python3 ab 3.8 nötig"
python3 -I -c 'import sys; compile(open(sys.argv[1]).read(), sys.argv[1], "exec")' "$QUELLE/stick_wartung_bruecke.py" || fehler "Brücke hat Syntaxfehler"
ok "$(python3 --version)"

command -v pkexec >/dev/null || fehler "pkexec fehlt (Debian: sudo apt install pkexec)"
[ -d /usr/share/polkit-1/actions ] || fehler "polkit fehlt (Debian: sudo apt install polkitd)"
ok "pkexec und polkit vorhanden"

command -v systemctl >/dev/null && command -v udevadm >/dev/null || fehler "systemd/udev fehlt"
ok "$(systemctl --version | head -1)"

ROOT_STATUS="$(passwd -S root 2>/dev/null | awk '{print $2}')"
if [ "$ROOT_STATUS" = "P" ]; then
    ok "root hat ein Passwort"
elif [ "$NUR_ROOT" = 1 ]; then
    fehler "root hat kein (gültiges) Passwort (Status: ${ROOT_STATUS:-unbekannt}).
       Dann ließe sich das WLAN nie freigeben. Entweder zuerst 'sudo passwd root'
       setzen oder mit --sudo-gruppe-erlauben installieren."
else
    hinweis "root hat kein Passwort – Freigabe erfolgt mit dem Passwort eines sudo-Benutzers."
fi

if [ -n "$(ls /dev/serial/by-id/*"$SERIENNUMMER"* 2>/dev/null)" ] || [ -e /dev/stick-wartung ]; then
    ok "Stick mit Seriennummer $SERIENNUMMER ist angesteckt"
else
    hinweis "Stick $SERIENNUMMER ist gerade nicht angesteckt (für die Installation nicht nötig)."
fi

if [ "$NUR_PRUEFEN" = 1 ]; then
    echo "Nur geprüft, nichts verändert."
    exit 0
fi

echo "== Installation"
if id "$BENUTZER" >/dev/null 2>&1; then
    ok "Benutzer $BENUTZER existiert schon"
else
    useradd --system --no-create-home --home-dir /nonexistent --shell /usr/sbin/nologin \
        --comment "Wartungs-WLAN" "$BENUTZER"
    ok "Systembenutzer $BENUTZER angelegt"
fi

install -d -m 755 "$ZIEL_LIB"
install -m 644 "$QUELLE/stick_wartung_bruecke.py" "$ZIEL_LIB/"
install -m 644 "$QUELLE/LIESMICH.md" "$ZIEL_LIB/"
install -m 755 "$QUELLE/dateien/wartung-anfragen" "$QUELLE/dateien/wartung-starten" "$ZIEL_LIB/"
ok "Programme nach $ZIEL_LIB"

sed "s/@SERIENNUMMER@/$SERIENNUMMER/" "$QUELLE/dateien/90-stick-wartung.rules" > "$UDEV_REGEL"
chmod 644 "$UDEV_REGEL"
ok "udev-Regel $UDEV_REGEL (Seriennummer $SERIENNUMMER)"

sed "s/@PORTS@/$PORTS/" "$QUELLE/dateien/stick-wartung-bruecke.service" > "$SYS_DIENST"
chmod 644 "$SYS_DIENST"
install -d -m 755 /etc/systemd/user
install -m 644 "$QUELLE/dateien/stick-wartung-freigabe.service" "$USER_DIENST"
ok "Dienste (Ports $PORTS)"

install -m 644 "$QUELLE/dateien/io.github.evereus.stickwartung.policy" "$POLKIT_AKTION"
if [ "$NUR_ROOT" = 1 ]; then
    install -d -m 755 /etc/polkit-1/rules.d
    install -m 644 "$QUELLE/dateien/10-stick-wartung.rules" "$POLKIT_REGEL"
    ok "polkit: Freigabe nur mit Root-Passwort"
else
    rm -f "$POLKIT_REGEL"
    ok "polkit: Freigabe mit Passwort eines sudo-Benutzers"
fi

echo "== Neu laden"
systemctl daemon-reload
for uid in $(loginctl list-users --no-legend 2>/dev/null | awk '{print $1}'); do
    name="$(id -nu "$uid" 2>/dev/null)" || continue
    systemctl --user -M "$name@" daemon-reload 2>/dev/null \
        && ok "Benutzer-Dienste von $name neu geladen" \
        || hinweis "Benutzer-Dienste von $name nicht neu geladen – einmal ab- und wieder anmelden."
done
udevadm control --reload-rules
udevadm trigger --subsystem-match=tty --action=change
ok "udev neu geladen"

echo
echo "Fertig. Zum Testen den Stick abziehen und wieder einstecken:"
echo "  → Passwortfenster erscheint → Root-Passwort → WLAN-Daten und QR-Code auf dem Stick."
echo "Protokoll:  journalctl -u stick-wartung-bruecke -t stick-wartung"
