// Wartungs-WLAN für den M5StickC Plus2
//
// Ablauf:
//   1. Stick hängt per USB am Terminal und wartet (WLAN aus).
//   2. Das Brückenprogramm auf dem Terminal startet erst nach Root-Freigabe und
//      sendet HELLO mit der Liste der freigegebenen Ports.
//   3. Der Stick öffnet ein WPA2-WLAN mit neuem Zufallspasswort, zeigt Name,
//      Passwort und QR-Code an und nimmt auf den freigegebenen Ports Verbindungen an.
//   4. Jede TCP-Verbindung wird als Kanal über USB zum Terminal durchgereicht; das
//      Terminal verbindet sie nur mit sich selbst (127.0.0.1).
//   5. Kommt 5 s lang nichts vom Terminal (Stick abgezogen, Programm beendet) oder
//      wird Taste B gedrückt, schaltet der Stick das WLAN sofort ab.
//
// Rahmenformat über USB (beide Richtungen):
//   0xA5 | Typ | Kanal | Länge (2 Byte, LE) | Daten | CRC16-CCITT (2 Byte, LE)
//   Die CRC läuft über Typ, Kanal, Länge und Daten.

#include <Arduino.h>
#include <M5Unified.h>
#include <WiFi.h>
#include <esp_random.h>
#include <esp_wifi.h>

static const char *VERSION = "1.0";
static const uint32_t BAUD = 2000000;
static const uint32_t TERMINAL_TIMEOUT_MS = 5000;

// Rahmentypen
enum : uint8_t {
  T_HELLO = 0x01,     // Terminal -> Stick: "name\nport:ziel,port:ziel"
  T_INFO = 0x02,      // Stick -> Terminal: Text mit Version, SSID, IP
  T_PING = 0x03,      // Terminal -> Stick: Lebenszeichen
  T_STATUS = 0x04,    // Stick -> Terminal: Text (Clients usw.)
  T_OPEN = 0x10,      // Stick -> Terminal: neue Verbindung, Daten = Port (2 Byte)
  T_OPEN_OK = 0x11,   // Terminal -> Stick
  T_OPEN_FAIL = 0x12, // Terminal -> Stick
  T_DATA = 0x20,      // beide Richtungen
  T_CREDIT = 0x21,    // Stick -> Terminal: so viele Bytes wieder frei (2 Byte)
  T_CLOSE = 0x30,     // beide Richtungen
  T_BYE = 0x40,       // Stick -> Terminal: Sitzung am Stick beendet
};

static const int MAX_PORTS = 4;
static const int MAX_KANAELE = 4;
static const size_t FENSTER = 4096;   // Puffer je Kanal = Kreditfenster des Terminals
static const size_t MAX_NUTZDATEN = 1024;

// ---------- Zustand ----------
enum Zustand { WARTEN, AKTIV, BEENDET };
static Zustand zustand = WARTEN;
static uint32_t letzterKontakt = 0;
static String terminalName;
static String ssid, passwort;
static uint16_t ports[MAX_PORTS];
static int portAnzahl = 0;
static WiFiServer *server[MAX_PORTS] = {nullptr};

struct Kanal {
  bool belegt = false;
  bool wartetAufOk = false;
  bool schliessen = false;     // Terminal hat CLOSE geschickt, Rest noch ausgeben
  uint8_t id = 0;
  WiFiClient client;
  uint8_t puf[FENSTER];
  size_t kopf = 0, laenge = 0; // Ringpuffer
};
static Kanal kanal[MAX_KANAELE];
static uint8_t naechsteId = 1;

static bool anzeigeNeu = true;

// ---------- CRC + Senden ----------
static uint16_t crc16(uint16_t crc, const uint8_t *d, size_t n) {
  while (n--) {
    crc ^= (uint16_t)(*d++) << 8;
    for (int i = 0; i < 8; i++) crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
  }
  return crc;
}

static void sende(uint8_t typ, uint8_t ch, const uint8_t *daten, uint16_t n) {
  uint8_t kopf[5] = {0xA5, typ, ch, (uint8_t)(n & 0xFF), (uint8_t)(n >> 8)};
  uint16_t crc = crc16(0xFFFF, kopf + 1, 4);
  crc = crc16(crc, daten, n);
  uint8_t ende[2] = {(uint8_t)(crc & 0xFF), (uint8_t)(crc >> 8)};
  Serial.write(kopf, 5);
  if (n) Serial.write(daten, n);
  Serial.write(ende, 2);
}

static void sendeText(uint8_t typ, const String &s) {
  sende(typ, 0, (const uint8_t *)s.c_str(), s.length());
}

// ---------- Kanäle ----------
static Kanal *findeKanal(uint8_t id) {
  for (auto &k : kanal)
    if (k.belegt && k.id == id) return &k;
  return nullptr;
}

static void kanalFrei(Kanal &k, bool meldeTerminal) {
  if (meldeTerminal) sende(T_CLOSE, k.id, nullptr, 0);
  k.client.stop();
  k.belegt = k.wartetAufOk = k.schliessen = false;
  k.kopf = k.laenge = 0;
  anzeigeNeu = true;
}

static int anzahlVerbindungen() {
  int n = 0;
  for (auto &k : kanal) n += k.belegt;
  return n;
}

// ---------- WLAN ----------
static String zufallsPasswort() {
  // ohne leicht verwechselbare Zeichen (0/O, 1/l/I)
  static const char z[] = "abcdefghijkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789";
  String s;
  for (int i = 0; i < 12; i++) s += z[esp_random() % (sizeof(z) - 1)];
  return s;
}

static void sitzungStarten() {
  uint8_t mac[6];
  WiFi.mode(WIFI_AP);  // erst Funk an, damit esp_random echte Zufallszahlen liefert
  WiFi.softAPmacAddress(mac);
  char name[32];
  snprintf(name, sizeof(name), "Wartung-%02X%02X", mac[4], mac[5]);
  ssid = name;
  passwort = zufallsPasswort();
  WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1), IPAddress(255, 255, 255, 0));
  WiFi.softAP(ssid.c_str(), passwort.c_str(), 6, 0, 4);  // Kanal 6, sichtbar, max. 4 Geräte
  for (int i = 0; i < portAnzahl; i++) {
    server[i] = new WiFiServer(ports[i], MAX_KANAELE);
    server[i]->begin();
    server[i]->setNoDelay(true);
  }
  zustand = AKTIV;
  anzeigeNeu = true;
}

static void sitzungBeenden(Zustand neu) {
  for (auto &k : kanal)
    if (k.belegt) kanalFrei(k, false);
  for (int i = 0; i < MAX_PORTS; i++) {
    if (server[i]) {
      server[i]->end();
      delete server[i];
      server[i] = nullptr;
    }
  }
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  passwort = "";
  zustand = neu;
  anzeigeNeu = true;
}

static void infoSenden() {
  String s = String("STICK-WARTUNG ") + VERSION + "\nSSID " + ssid + "\nIP 192.168.4.1";
  sendeText(T_INFO, s);
}

// HELLO: "terminalname\n22,80,8000" – Ports, auf denen der Stick lauschen soll
static void helloVerarbeiten(const uint8_t *d, uint16_t n) {
  String s;
  for (uint16_t i = 0; i < n; i++) s += (char)d[i];
  int nl = s.indexOf('\n');
  String name = nl >= 0 ? s.substring(0, nl) : s;
  String liste = nl >= 0 ? s.substring(nl + 1) : "";

  uint16_t neu[MAX_PORTS];
  int anzahl = 0;
  while (liste.length() && anzahl < MAX_PORTS) {
    int k = liste.indexOf(',');
    String teil = k >= 0 ? liste.substring(0, k) : liste;
    liste = k >= 0 ? liste.substring(k + 1) : "";
    long p = teil.toInt();
    if (p > 0 && p < 65536) neu[anzahl++] = (uint16_t)p;
  }

  bool gleich = (zustand == AKTIV) && anzahl == portAnzahl;
  for (int i = 0; gleich && i < anzahl; i++) gleich = neu[i] == ports[i];

  terminalName = name;
  if (!gleich || zustand != AKTIV) {
    // Terminal-Programm (neu) gestartet: alte Verbindungen gehören nicht mehr dazu
    if (zustand == AKTIV) sitzungBeenden(WARTEN);
    memcpy(ports, neu, sizeof(uint16_t) * anzahl);
    portAnzahl = anzahl;
    sitzungStarten();
  } else {
    for (auto &k : kanal)
      if (k.belegt) kanalFrei(k, false);
  }
  infoSenden();
}

// ---------- Empfang vom Terminal ----------
static uint8_t rx[5 + MAX_NUTZDATEN + 2 + 16];
static size_t rxLen = 0;

static void rahmenVerarbeiten(uint8_t typ, uint8_t ch, const uint8_t *d, uint16_t n) {
  letzterKontakt = millis();
  if (zustand == BEENDET) {
    // Nach Taste B bleibt das WLAN aus, bis das Terminal-Programm neu startet
    if (typ == T_HELLO) zustand = WARTEN; else { if (typ == T_PING) sende(T_BYE, 0, nullptr, 0); return; }
  }
  switch (typ) {
    case T_HELLO: helloVerarbeiten(d, n); break;
    case T_PING: break;
    case T_OPEN_OK: {
      Kanal *k = findeKanal(ch);
      if (k) k->wartetAufOk = false;
      break;
    }
    case T_OPEN_FAIL: {
      Kanal *k = findeKanal(ch);
      if (k) kanalFrei(*k, false);
      break;
    }
    case T_CLOSE: {
      Kanal *k = findeKanal(ch);
      if (k) k->schliessen = true;
      break;
    }
    case T_DATA: {
      Kanal *k = findeKanal(ch);
      if (!k) break;  // veralteter Kanal
      if (k->laenge + n > FENSTER) {  // Terminal hat das Kreditfenster überschritten
        kanalFrei(*k, true);
        break;
      }
      for (uint16_t i = 0; i < n; i++) k->puf[(k->kopf + k->laenge + i) % FENSTER] = d[i];
      k->laenge += n;
      break;
    }
  }
}

static void empfangen() {
  while (Serial.available()) {
    int c = Serial.read();
    if (c < 0) break;
    if (rxLen == 0 && c != 0xA5) continue;  // auf Rahmenanfang synchronisieren
    rx[rxLen++] = (uint8_t)c;
    if (rxLen < 5) continue;
    uint16_t n = rx[3] | (rx[4] << 8);
    if (n > MAX_NUTZDATEN) {  // unmöglich: falscher Anfang
      rxLen = 0;
      continue;
    }
    if (rxLen < (size_t)(5 + n + 2)) continue;
    uint16_t crc = crc16(0xFFFF, rx + 1, 4 + n);
    uint16_t soll = rx[5 + n] | (rx[6 + n] << 8);
    if (crc == soll) rahmenVerarbeiten(rx[1], rx[2], rx + 5, n);
    rxLen = 0;
  }
}

// ---------- WLAN-Seite ----------
static void neueVerbindungen() {
  for (int i = 0; i < portAnzahl; i++) {
    if (!server[i]) continue;
    WiFiClient c = server[i]->available();
    if (!c) continue;
    Kanal *frei = nullptr;
    for (auto &k : kanal)
      if (!k.belegt) { frei = &k; break; }
    if (!frei) { c.stop(); continue; }
    frei->belegt = true;
    frei->wartetAufOk = true;
    frei->schliessen = false;
    frei->kopf = frei->laenge = 0;
    frei->id = naechsteId;
    naechsteId = naechsteId == 255 ? 1 : naechsteId + 1;
    frei->client = c;
    frei->client.setNoDelay(true);
    uint8_t p[2] = {(uint8_t)(ports[i] & 0xFF), (uint8_t)(ports[i] >> 8)};
    sende(T_OPEN, frei->id, p, 2);
    anzeigeNeu = true;
  }
}

static void kanaeleBedienen() {
  static uint8_t tmp[MAX_NUTZDATEN];
  for (auto &k : kanal) {
    if (!k.belegt) continue;

    // Terminal -> WLAN-Gerät
    size_t geschrieben = 0;
    while (k.laenge) {
      size_t stueck = min(k.laenge, FENSTER - k.kopf);
      size_t w = k.client.write(k.puf + k.kopf, stueck);
      if (w == 0) break;
      k.kopf = (k.kopf + w) % FENSTER;
      k.laenge -= w;
      geschrieben += w;
      if (w < stueck) break;
    }
    if (geschrieben) {
      uint8_t c[2] = {(uint8_t)(geschrieben & 0xFF), (uint8_t)(geschrieben >> 8)};
      sende(T_CREDIT, k.id, c, 2);
    }
    if (k.schliessen && k.laenge == 0) {
      kanalFrei(k, false);
      continue;
    }

    // WLAN-Gerät -> Terminal (erst nach OPEN_OK)
    if (!k.wartetAufOk && !k.schliessen) {
      int verfuegbar = k.client.available();
      if (verfuegbar > 0) {
        int n = k.client.read(tmp, min((int)sizeof(tmp), verfuegbar));
        if (n > 0) sende(T_DATA, k.id, tmp, n);
      } else if (!k.client.connected()) {
        kanalFrei(k, true);
      }
    }
  }
}

// ---------- Anzeige ----------
static void zeichnen() {
  auto &d = M5.Display;
  d.startWrite();
  d.fillScreen(TFT_BLACK);
  d.setTextDatum(top_center);
  d.setFont(&fonts::Font2);
  int b = d.width();

  if (zustand == AKTIV) {
    d.fillRect(0, 0, b, 20, 0x0320);  // grün
    d.setTextColor(TFT_WHITE, 0x0320);
    d.drawString("WARTUNG AKTIV", b / 2, 2);
    String qr = "WIFI:T:WPA;S:" + ssid + ";P:" + passwort + ";;";
    d.qrcode(qr.c_str(), 9, 26, 117, 3);
    d.setTextColor(TFT_WHITE, TFT_BLACK);
    d.setFont(&fonts::Font0);
    d.drawString(ssid, b / 2, 148);
    d.setFont(&fonts::Font2);
    d.setTextColor(TFT_YELLOW, TFT_BLACK);
    d.drawString(passwort, b / 2, 160);
    d.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    d.setFont(&fonts::Font0);
    d.drawString("Adresse 192.168.4.1", b / 2, 182);
    String pl = "Ports";
    for (int i = 0; i < portAnzahl; i++) pl += (i ? "," : " ") + String(ports[i]);
    d.drawString(pl, b / 2, 194);
    int geraete = WiFi.softAPgetStationNum();
    d.setTextColor(TFT_WHITE, TFT_BLACK);
    d.drawString(String(geraete) + " Geraet(e), " + String(anzahlVerbindungen()) + " Verb.", b / 2, 208);
    d.setTextColor(TFT_DARKGREY, TFT_BLACK);
    d.drawString("Taste B = beenden", b / 2, 226);
  } else {
    d.setTextColor(TFT_WHITE, TFT_BLACK);
    d.drawString("Wartung", b / 2, 30);
    d.setFont(&fonts::Font0);
    d.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    d.drawString(String("Version ") + VERSION, b / 2, 50);
    d.setFont(&fonts::Font2);
    if (zustand == BEENDET) {
      d.setTextColor(TFT_ORANGE, TFT_BLACK);
      d.drawString("Sitzung beendet", b / 2, 100);
      d.setFont(&fonts::Font0);
      d.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
      d.drawString("WLAN ist aus.", b / 2, 125);
      d.drawString("Neu: Stick abziehen", b / 2, 140);
      d.drawString("und wieder einstecken", b / 2, 152);
    } else {
      d.setTextColor(TFT_CYAN, TFT_BLACK);
      d.drawString("WLAN aus", b / 2, 95);
      d.setFont(&fonts::Font0);
      d.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
      d.drawString("Am Terminal einstecken", b / 2, 125);
      d.drawString("und dort mit dem", b / 2, 137);
      d.drawString("Root-Passwort freigeben", b / 2, 149);
    }
    int akku = M5.Power.getBatteryLevel();
    if (akku >= 0) d.drawString("Akku " + String(akku) + " %", b / 2, 222);
  }
  d.endWrite();
}

// ---------- Arduino ----------
void setup() {
  Serial.setRxBufferSize(16384);
  Serial.setTxBufferSize(4096);
  Serial.begin(BAUD);

  auto cfg = M5.config();
  cfg.serial_baudrate = 0;  // M5Unified soll die Schnittstelle nicht anfassen
  M5.begin(cfg);
  M5.Display.setRotation(0);
  M5.Display.setBrightness(90);

  WiFi.persistent(false);  // nichts im Flash speichern
  WiFi.mode(WIFI_OFF);
  letzterKontakt = millis();
}

void loop() {
  M5.update();
  empfangen();

  if (zustand == AKTIV) {
    neueVerbindungen();
    kanaeleBedienen();
    if (millis() - letzterKontakt > TERMINAL_TIMEOUT_MS) sitzungBeenden(WARTEN);
    if (M5.BtnB.wasPressed()) {
      sitzungBeenden(BEENDET);
      sende(T_BYE, 0, nullptr, 0);
    }
  }

  // Anzeige: bei Änderungen sofort, sonst alle 2 s (Geräteanzahl, Akku)
  static uint32_t letzteAnzeige = 0;
  static int letzteGeraete = -1;
  int geraete = zustand == AKTIV ? WiFi.softAPgetStationNum() : -1;
  if (geraete != letzteGeraete) {
    letzteGeraete = geraete;
    anzeigeNeu = true;
  }
  if (anzeigeNeu || millis() - letzteAnzeige > 2000) {
    anzeigeNeu = false;
    letzteAnzeige = millis();
    zeichnen();
  }

  // Status ans Terminal (für das Protokoll dort)
  static uint32_t letzterStatus = 0;
  if (zustand == AKTIV && millis() - letzterStatus > 3000) {
    letzterStatus = millis();
    sendeText(T_STATUS, "geraete=" + String(geraete) + " verbindungen=" + String(anzahlVerbindungen()));
  }

  delay(1);
}
