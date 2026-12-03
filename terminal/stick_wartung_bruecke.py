#!/usr/bin/env python3
"""Brücke zwischen Wartungs-Stick (M5StickC Plus2) und diesem Rechner.

Der Stick öffnet ein WLAN und reicht jede TCP-Verbindung auf einem freigegebenen
Port über USB hierher durch. Dieses Programm verbindet sie ausschließlich mit
127.0.0.1 und nur mit den unten freigegebenen Zielports. Ein Weg ins übrige Netz
entsteht dabei nicht.

Aufruf (Beispiel):
    stick_wartung_bruecke.py --geraet /dev/ttyACM0 --ports 22:22,80:8000

--ports: Liste "Port am Stick:Port hier". 22:22 = SSH, 80:8000 = Webserver.
Beenden: Strg+C, Taste B am Stick oder Stick abziehen.
Nur Python-Standardbibliothek.
"""
import argparse
import fcntl
import os
import select
import socket
import struct
import sys
import termios
import time

T_HELLO, T_INFO, T_PING, T_STATUS = 0x01, 0x02, 0x03, 0x04
T_OPEN, T_OPEN_OK, T_OPEN_FAIL = 0x10, 0x11, 0x12
T_DATA, T_CREDIT, T_CLOSE, T_BYE = 0x20, 0x21, 0x30, 0x40

FENSTER = 4096        # muss zur Firmware passen
MAX_NUTZDATEN = 1024
PING_ALLE_S = 1.0
STICK_TIMEOUT_S = 6.0


def log(*teile):
    print(time.strftime("%H:%M:%S"), *teile, flush=True)


def crc16(daten, crc=0xFFFF):
    for b in daten:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def rahmen(typ, kanal, daten=b""):
    kopf = struct.pack("<BBH", typ, kanal, len(daten))
    return b"\xA5" + kopf + daten + struct.pack("<H", crc16(kopf + daten))


class Seriell:
    def __init__(self, pfad, baud):
        self.fd = os.open(pfad, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)  # nur eine Brücke gleichzeitig
        attr = termios.tcgetattr(self.fd)
        attr[0] = 0                                    # iflag
        attr[1] = 0                                    # oflag
        attr[2] = termios.CS8 | termios.CREAD | termios.CLOCAL  # cflag (ohne HUPCL)
        attr[3] = 0                                    # lflag
        geschw = getattr(termios, f"B{baud}")
        attr[4] = attr[5] = geschw
        attr[6][termios.VMIN] = 0
        attr[6][termios.VTIME] = 0
        termios.tcsetattr(self.fd, termios.TCSANOW, attr)
        # DTR und RTS gemeinsam setzen: so löst die Auto-Reset-Schaltung keinen Neustart aus
        fcntl.ioctl(self.fd, termios.TIOCMBIS, struct.pack("I", termios.TIOCM_DTR | termios.TIOCM_RTS))
        termios.tcflush(self.fd, termios.TCIOFLUSH)
        self.puffer = bytearray()

    def schreiben(self, daten):
        mv = memoryview(daten)
        while mv:
            try:
                n = os.write(self.fd, mv)
                mv = mv[n:]
            except BlockingIOError:
                select.select([], [self.fd], [], 1.0)

    def senden(self, typ, kanal=0, daten=b""):
        self.schreiben(rahmen(typ, kanal, daten))

    def lesen(self):
        """Liest verfügbare Bytes und liefert vollständige, geprüfte Rahmen."""
        try:
            neu = os.read(self.fd, 65536)
        except BlockingIOError:
            neu = b""
        if neu == b"" and not select.select([self.fd], [], [], 0)[0]:
            pass
        elif neu == b"":
            raise OSError("Stick getrennt")
        self.puffer += neu
        ergebnis = []
        p = self.puffer
        while True:
            start = p.find(b"\xA5")
            if start < 0:
                p.clear()
                break
            if start:
                del p[:start]
            if len(p) < 5:
                break
            typ, kanal, n = struct.unpack_from("<BBH", p, 1)
            if n > MAX_NUTZDATEN:
                del p[:1]
                continue
            if len(p) < 5 + n + 2:
                break
            daten = bytes(p[5:5 + n])
            (soll,) = struct.unpack_from("<H", p, 5 + n)
            if crc16(p[1:5 + n]) == soll:
                ergebnis.append((typ, kanal, daten))
                del p[:5 + n + 2]
            else:
                del p[:1]  # Störung: ab dem nächsten 0xA5 neu suchen
        return ergebnis


class Verbindung:
    def __init__(self, kanal, sock, port):
        self.kanal = kanal
        self.sock = sock
        self.port = port
        self.kredit = FENSTER
        self.hin = 0
        self.her = 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--geraet", default="/dev/ttyACM0")
    ap.add_argument("--baud", type=int, default=2000000)
    ap.add_argument("--ports", default="22:22,80:8000")
    ap.add_argument("--name", default=socket.gethostname())
    args = ap.parse_args()

    freigabe = {}
    for teil in args.ports.split(","):
        aussen, _, innen = teil.partition(":")
        freigabe[int(aussen)] = int(innen or aussen)

    s = Seriell(args.geraet, args.baud)
    hello = (args.name + "\n" + ",".join(str(p) for p in freigabe)).encode()
    log(f"Verbinde mit Stick an {args.geraet} …")

    verbunden = False
    letzter_hello = letzter_ping = 0.0
    letzter_kontakt = time.monotonic()
    verb = {}  # kanal -> Verbindung

    def schliessen(k, melden):
        v = verb.pop(k, None)
        if v:
            if melden:
                s.senden(T_CLOSE, k)
            try:
                v.sock.close()
            except OSError:
                pass
            log(f"Kanal {k} (Port {v.port}) zu – {v.hin} B hin, {v.her} B her")

    try:
        while True:
            jetzt = time.monotonic()
            if not verbunden and jetzt - letzter_hello > 0.5:
                s.senden(T_HELLO, 0, hello)
                letzter_hello = jetzt
            if verbunden and jetzt - letzter_ping > PING_ALLE_S:
                s.senden(T_PING)
                letzter_ping = jetzt
            if verbunden and jetzt - letzter_kontakt > STICK_TIMEOUT_S:
                log("Stick antwortet nicht mehr.")
                return 2
            if not verbunden and jetzt - letzter_kontakt > 15:
                log("Kein Wartungs-Stick gefunden (falsche Firmware?).")
                return 2

            lesbar = [s.fd] + [v.sock for v in verb.values() if v.kredit > 0]
            bereit, _, _ = select.select(lesbar, [], [], 0.2)

            if s.fd in bereit:
                for typ, k, d in s.lesen():
                    letzter_kontakt = time.monotonic()
                    if typ == T_INFO:
                        if not verbunden:
                            for zeile in d.decode(errors="replace").splitlines():
                                log("Stick:", zeile)
                            log("WLAN ist offen. Freigegeben:",
                                ", ".join(f"{a} → 127.0.0.1:{i}" for a, i in freigabe.items()))
                        verbunden = True
                    elif typ == T_STATUS:
                        pass
                    elif typ == T_BYE:
                        log("Sitzung am Stick mit Taste B beendet.")
                        return 0
                    elif typ == T_OPEN:
                        (port,) = struct.unpack("<H", d)
                        ziel = freigabe.get(port)
                        try:
                            if ziel is None:
                                raise OSError("Port nicht freigegeben")
                            sock = socket.create_connection(("127.0.0.1", ziel), timeout=3)
                            sock.setblocking(False)
                            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                            verb[k] = Verbindung(k, sock, port)
                            s.senden(T_OPEN_OK, k)
                            log(f"Kanal {k}: Port {port} → 127.0.0.1:{ziel}")
                        except OSError as e:
                            s.senden(T_OPEN_FAIL, k)
                            log(f"Kanal {k}: Port {port} abgelehnt ({e})")
                    elif typ == T_DATA:
                        v = verb.get(k)
                        if v:
                            try:
                                v.sock.setblocking(True)
                                v.sock.sendall(d)
                                v.sock.setblocking(False)
                                v.hin += len(d)
                            except OSError:
                                schliessen(k, True)
                    elif typ == T_CREDIT:
                        v = verb.get(k)
                        if v:
                            v.kredit += struct.unpack("<H", d)[0]
                    elif typ == T_CLOSE:
                        schliessen(k, False)

            for v in list(verb.values()):
                if v.sock in bereit and v.kanal in verb:
                    try:
                        d = v.sock.recv(min(MAX_NUTZDATEN, v.kredit))
                    except BlockingIOError:
                        continue
                    except OSError:
                        d = b""
                    if not d:
                        schliessen(v.kanal, True)
                        continue
                    v.kredit -= len(d)
                    v.her += len(d)
                    s.senden(T_DATA, v.kanal, d)
    except KeyboardInterrupt:
        log("Beendet.")
        return 0
    except OSError as e:
        log("Verbindung zum Stick verloren:", e)
        return 2
    finally:
        for k in list(verb):
            schliessen(k, False)


if __name__ == "__main__":
    sys.exit(main())
