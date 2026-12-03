# Wartungs-WLAN – Terminal-Teil

Den Wartungs-Stick (M5StickC Plus2) ans Terminal stecken → Passwortfenster →
**Root-Passwort** → der Stick öffnet das WLAN „Wartung-XXXX“ und zeigt
Passwort und QR-Code. Damit verbundene Geräte erreichen **nur** die freigegebenen
Dienste dieses Terminals (Standard: SSH auf Port 22, Webserver über Port 80).

Beenden: Taste B am Stick oder Stick abziehen.

## Installation

    sudo ./installieren.sh --pruefen   # erst nur prüfen
    sudo ./installieren.sh

Optionen: `--seriennummer NR` (ohne Angabe wird der angesteckte Stick erkannt), `--ports 22:22,80:8000`, `--sudo-gruppe-erlauben`
(siehe `./installieren.sh --help`). Entfernen: `sudo ./deinstallieren.sh`.

## Ablauf

1. **udev** (`/etc/udev/rules.d/90-stick-wartung.rules`) erkennt nur den Stick mit der
   eingetragenen Seriennummer, legt `/dev/stick-wartung` an (nur für Benutzer
   `stick-wartung` lesbar), hält ModemManager fern und startet in der grafischen
   Sitzung den Benutzer-Dienst `stick-wartung-freigabe`.
2. Der ruft `pkexec …/wartung-starten` auf. Die polkit-Regel
   (`/etc/polkit-1/rules.d/10-stick-wartung.rules`) verlangt dafür das Passwort von
   **root** – nicht das eines sudo-Benutzers.
3. `wartung-starten` startet den System-Dienst `stick-wartung-bruecke`. Die Brücke
   läuft als rechteloser Benutzer `stick-wartung`; systemd erlaubt ihr nur
   Verbindungen zu 127.0.0.1/::1 (`IPAddressAllow=localhost`). Ein Weg ins übrige
   Netz entsteht nicht.
4. Stick abgezogen → Dienst endet sofort. Brücke beendet → Stick schaltet das WLAN
   nach 5 s ab.

## Dateien

| Ort | Zweck |
|---|---|
| `/usr/local/lib/stick-wartung/` | Brücke, `wartung-anfragen`, `wartung-starten`, diese Datei |
| `/etc/udev/rules.d/90-stick-wartung.rules` | Stick erkennen |
| `/etc/systemd/system/stick-wartung-bruecke.service` | Brücke (System-Dienst) |
| `/etc/systemd/user/stick-wartung-freigabe.service` | Freigabe anfragen (in der Sitzung) |
| `/usr/share/polkit-1/actions/io.github.evereus.stickwartung.policy` | Text des Passwortfensters |
| `/etc/polkit-1/rules.d/10-stick-wartung.rules` | nur Root-Passwort zählt |

## Fehlersuche

    systemctl status stick-wartung-bruecke
    journalctl -u stick-wartung-bruecke -t stick-wartung
    systemctl --user status stick-wartung-freigabe     # als angemeldeter Benutzer
    udevadm info /dev/stick-wartung

Kein Passwortfenster? Prüfen, ob `/dev/stick-wartung` existiert (Seriennummer
richtig?) und ob die Sitzung einen polkit-Agenten hat (GNOME, KDE, XFCE haben einen).
Für einen neuen Versuch nach Abbruch den Stick neu einstecken.
