# M5StickC Plus2 – Wartungs-WLAN

Macht einen **M5StickC Plus2** zu einem sicheren „Wartungszugang zum Einstecken“: Der Stick hängt per USB an
einem Linux-Rechner (z. B. einem Kiosk- oder Kassen-Terminal ohne WLAN) und öffnet erst nach Eingabe des
**Root-Passworts** ein eigenes WLAN. Mit Handy oder Laptop erreicht man darüber gezielt einzelne Dienste
genau dieses Rechners, etwa SSH oder eine Weboberfläche, um zu warten, Daten auszutauschen oder
Sicherungen zu ziehen.

> Diese Funktion ist auch im Startmenü [m5stick-menue](https://github.com/Evereus/m5stick-menue) enthalten.
> Dieses Repo enthält die eigenständige Einzelversion.

## Ablauf

1. Stick an den Rechner stecken. Dort erscheint ein Passwortfenster, das **nur das Root-Passwort**
   akzeptiert (nicht das eines sudo-Benutzers).
2. Der Stick öffnet das WPA2-WLAN **„Wartung-XXXX“** mit einem bei jedem Start neu erzeugten
   Passwort (12 Zeichen) und zeigt Name, Passwort und **QR-Code** auf dem Display. Höchstens 4 Geräte.
3. Verbundene Geräte erreichen unter `192.168.4.1` die freigegebenen Ports.
   Standard: `22 → 22` (SSH) und `80 → 8000` (Webserver auf dem Rechner).
4. Beenden: **Taste B**, Stick abziehen oder Brückenprogramm beenden. Hört der Stick 5 Sekunden lang
   nichts vom Rechner, schaltet er das WLAN von selbst ab.

## Sicherheit

- **Kein Router:** Die verwendete ESP32-Arduino-Version kann ohnehin nicht routen. Der Stick nimmt nur
  TCP-Verbindungen auf den freigegebenen Ports an.
- Jede Verbindung wird als Kanal über die serielle USB-Verbindung zum Brückenprogramm gereicht. Das
  verbindet **ausschließlich zu `127.0.0.1`**. Ein Weg ins restliche Netz des Rechners entsteht nicht.
- Die Brücke läuft als rechteloser Systembenutzer `stick-wartung` mit starker systemd-Härtung
  (`IPAddressAllow=localhost`).
- Nur der Stick mit der eingetragenen **Seriennummer** löst die Freigabe aus. Ohne Root-Passwort bleibt
  das WLAN aus.

## Technik

USB-Protokoll (beide Richtungen, 2 Mbaud):

```
0xA5 | Typ | Kanal | Länge (2 Byte, LE) | Daten | CRC16-CCITT (2 Byte, LE)
```

Rahmentypen: `HELLO` (Rechner → Stick, mit Portliste), `INFO`, `PING`, `STATUS`, `OPEN`/`OPEN_OK`/`OPEN_FAIL`,
`DATA`, `CREDIT`, `CLOSE`, `BYE`. Pro Kanal gibt es ein Kreditfenster von 4 KB (Flusskontrolle), höchstens
4 Kanäle gleichzeitig.

Auf dem Rechner sorgt eine Kette aus Systemdiensten für die Freigabe:
**udev** erkennt den Stick → **systemd-Benutzerdienst** in der grafischen Sitzung → **pkexec** mit eigener
**polkit**-Regel (nur root) → **systemd-Systemdienst** mit dem Brückenprogramm. Abziehen des Sticks beendet
den Dienst sofort.

## Dateien

| Datei | Inhalt |
|---|---|
| `src/main.cpp` | Firmware für den Stick (M5Unified) |
| `terminal/stick_wartung_bruecke.py` | Brückenprogramm für den Rechner, nur Python-Standardbibliothek |
| `terminal/installieren.sh`, `deinstallieren.sh` | Einrichtung und Entfernung auf dem Rechner |
| `terminal/dateien/` | udev-Regel, polkit-Aktion und -Regel, systemd-Dienste, Startskripte |
| `terminal/LIESMICH.md` | ausführliche Anleitung für den Rechner-Teil mit Fehlersuche |

## Einrichten

**Stick** (benötigt [PlatformIO](https://platformio.org/)):

```bash
pio run -t upload
```

**Rechner** (Linux mit systemd, polkit und grafischer Sitzung; getestet unter Debian 13 mit GNOME):

```bash
cd terminal
sudo ./installieren.sh --pruefen            # erst nur prüfen
sudo ./installieren.sh                      # Stick dabei angesteckt lassen
```

Der Installer erkennt den angesteckten Stick und bindet die Freigabe an dessen Seriennummer. Alternativ
`--seriennummer NR` angeben (zu finden mit `udevadm info /dev/ttyACM0 | grep SERIAL_SHORT`). Weitere Optionen:
`--ports 22:22,80:8000`, `--sudo-gruppe-erlauben` (siehe `./installieren.sh --help`).
Entfernen: `sudo ./deinstallieren.sh`.

Voraussetzung: root hat ein Passwort. Andernfalls bricht der Installer ab.

## Lizenz

MIT-Lizenz, siehe [`LICENSE`](LICENSE).
