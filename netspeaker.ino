// NetSpeaker: Texte per VoiceRSS ansagen und MP3 abspielen (ESP32-S3 + MAX98357A I2S-Verstaerker).
// NetSpeaker: speak texts via VoiceRSS and play MP3 (ESP32-S3 + MAX98357A I2S amplifier).
//
// Board: ESP32-S3 mit 4 MB Flash und 2 MB PSRAM. Flash 4MB, Partitionsschema "No OTA (2MB APP/2MB SPIFFS)",
// PSRAM (QSPI) und USB CDC On Boot aktivieren. Es gibt keine OTA-Partition, Updates nur per USB.
// Board: ESP32-S3 with 4 MB flash and 2 MB PSRAM. Flash 4MB, partition scheme "No OTA (2MB APP/2MB SPIFFS)",
// enable PSRAM (QSPI) and USB CDC On Boot. There is no OTA partition, updates only via USB.
//
// Bibliotheken: "ESP32-audioI2S" von schreibfaul1 (Version 4.0.0; audio->loop() muss regelmaessig aus loop() laufen)
// und "PubSubClient" von Nick O'Leary.
// Libraries: "ESP32-audioI2S" by schreibfaul1 (version 4.0.0; audio->loop() must run regularly from loop())
// and "PubSubClient" by Nick O'Leary.
//
// Verdrahtung / wiring: BCLK -> GPIO3, LRC -> GPIO4, DIN -> GPIO2 (aenderbar / changeable), VIN -> 5 V, GND -> GND.

#include <WiFi.h>
#include <WiFiUdp.h>
#include <WiFiClientSecure.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <nvs_flash.h>
#include <LittleFS.h>
#include <SPI.h>
#include <SD.h>
#include "ff.h"
#include <algorithm>
#include <vector>
#include <HTTPClient.h>
#include <PubSubClient.h>
#include <Audio.h>
#include <atomic>
#include "mp3_decoder/mp3_decoder.h"
#include <esp_task_wdt.h>
#include <psa/crypto.h>
#include <driver/i2s_std.h>
#include <time.h>
#include <sys/time.h>

#include "config.h"
#include "effects.h"

// ---------------------------------------------------------------------------
// Einstellungen / settings

struct Settings {
    String host;
    String ssid[3];
    String pass[3];
    String ntp[5];
    String tz;
    String vkey;
    String vlang;
    String vvoice;
    String vfmt;
    String mqttServer;
    String mqttUser;
    String mqttPass;
    String mqttBase;
    String mqttGroup[5];
    bool haDisc;
    int vrate;
    int vol;
    int bclk;
    int lrc;
    int din;
    int mqttPort;
    bool logEnabled;
    int logAutoMin;
    String radioName[RADIO_SLOTS];
    String radioUrl[RADIO_SLOTS];
    int radioVol[RADIO_SLOTS];
    int fadeMs;
    int fileOutMs;
    int switchFadeMs;
    bool autoStart;
    bool bootTone;
    bool mixAnn;
    bool loudNorm;
    bool radioAgc;
    int agcDb;
    int prebufSec;
    bool ttsCache;
    int fxMode;
    int fxWet;
    int eqBass;
    int eqTreble;
    int panMode;
    int panDs;
    int duckPct;
    int volRampMs;
    bool resumeLast;
    String lastUrl;
    int lastVol;
    bool sdOn;
    int sdCs;
    int sdSck;
    int sdMosi;
    int sdMiso;
    String titleMatch;
    int titleVol;
    int titleMaxS;
};

Settings cfg;

// Laengste Zeit (Millisekunden) von audio->loop() und von einem ganzen Durchlauf der Hauptschleife in den letzten 5 s; steht in /api/status.
// Longest time (milliseconds) of audio->loop() and of a whole pass of the main loop in the last 5 s; shown in /api/status.

volatile uint32_t diagAudioMs = 0;
volatile uint32_t diagLoopMs = 0;
volatile uint32_t diagBufMinKb = 0;
volatile uint32_t diagBufKb = 0;
volatile uint32_t diagDecErr = 0;
Preferences prefs;

// ---------------------------------------------------------------------------
// Laufzeitzustand / runtime state

enum PlayState { PS_IDLE, PS_LOADING, PS_PLAYING };
// Eine Mischspur: Ringpuffer, Zeiger und Zustand (siehe Mischer weiter unten); Spur 0 = Datei der SD-Karte ueber dem Radio, Spur 1 = Ansage.
// One mix track: ring buffer, pointers and state (see mixer further down); track 0 = file of the SD card over the radio, track 1 = announcement.

#define MIX_LAYER 0
#define MIX_ANN 1

static inline void audioPump();

struct MixTrack {
    int16_t* ring = nullptr;
    std::atomic<uint32_t> wr{0};
    std::atomic<uint32_t> rd{0};
    volatile bool active = false;
    volatile bool inUse = false;
    volatile bool producerDone = false;
    volatile bool abortFlag = false;
    volatile bool taskRunning = false;
    volatile bool drained = false;
    volatile bool inHook = false;
    volatile uint32_t srcRate = 0;
    volatile uint32_t outRate = 44100;
    volatile uint32_t phase = 0;
    volatile int32_t gainQ15 = 0;
    int32_t baseGainQ15 = 0;
    String path;
    bool onSd = false;
    int vol = 0;
    volatile bool muteIt = false;
    volatile uint32_t underFrames = 0;   // Frames ohne Daten (Aussetzer) / frames without data (dropouts)
    volatile uint32_t maxDecUs = 0;      // laengste Dekodierzeit eines Frames / longest decode time of a frame
    volatile uint32_t maxRdUs = 0;       // laengstes Lesen aus der Datei (mit Warten auf die Sperre) / longest read from the file (including waiting for the lock)
    volatile uint32_t firstUnderAt = 0;  // Zeitpunkt des ersten Aussetzers / time of the first dropout
    bool pending = false;
    unsigned long activateAt = 0;
    uint32_t lastRd = 0;
    unsigned long lastProgress = 0;
};

enum PendingType { PEND_NONE, PEND_SAY, PEND_URL, PEND_FILE, PEND_STOP };

struct Pending {
    PendingType type = PEND_NONE;
    String text;
    String lang;
    String voice;
    int rate = 99;
    int vol = -1;
    bool resume = false;
    bool force = false;
    bool save = false;
    bool noFx = false;   // Ansage ohne Klangeffekt / announcement without sound effect
    int pan = -1;        // Stereo-Position einer Datei: -1 allgemeine Einstellung, 0 aus, 1 lr, 2 rl, 3 pp, 4 links, 5 rechts / stereo position of a file: -1 general setting, 0 off, 1 lr, 2 rl, 3 pp, 4 left, 5 right
    int panDs = -1;      // Dauer eines Durchgangs in 0,1 s, -1 allgemeine Einstellung / duration of one pass in 0.1 s, -1 general setting
    uint64_t atMs = 0;   // fruehester Start der Ansage (Unixzeit in ms), 0 sofort / earliest start of the announcement (unix time in ms), 0 right away
};

// Fundort einer Sprachdatei (steht hier oben, damit die automatischen Funktionsdeklarationen den Typ kennen).
// Location of a speech file (placed up here so the automatic function declarations know the type).

struct TtsLoc {
    int kind;
    String path;
    String suffix;   // Effektangaben im Dateinamen hinter der Pruefsumme, zum Beispiel _halle40_b3_t-2 / effect part of the file name behind the checksum
};

// Effektwerte einer Ansage (Hall/Echo/Klangregler) und die eigene Effekt-Instanz fuer gespeicherte Texte.
// Effect values of an announcement (reverb/echo/tone control) and the own effect instance for saved texts.

struct FxParams {
    int mode;
    int wet;
    int bass;
    int treble;
    int pan = 0;      // Wandern: 0 aus, 1 links->rechts, 2 rechts->links, 3 hin und her / sweep
    int panDs = 30;   // Dauer eines Durchgangs in 0,1 s / duration of one pass in 0.1 s
};

FxEngine annFx;
FxEngine layerFx;   // Hintergrundspur: nur Wandern (pan) und Klangregler, kein Hall / background track: only sweep (pan) and tone control, no reverb

// Herkunft der zuletzt gesprochenen Ansage (voicerss, sd, flash, cache) und Zaehler, der bei jeder Ansage steigt; die Statusanzeige nutzt beides.
// Source of the announcement spoken last (voicerss, sd, flash, cache) and a counter that rises with every announcement; the status display uses both.

String speechFrom;
volatile uint32_t speechSeq = 0;

// Meldung, wenn ein Text nicht gespeichert werden konnte; die Seite zeigt sie als roten Hinweis (Zaehler zaehlt jede neue Meldung).
// Message when a text could not be saved; the page shows it as a red banner (the counter counts every new message).

String ttsSaveErr;
uint32_t ttsSaveErrN = 0;

Pending pending;

// Eintrag einer Ordnerliste der SD-Karte und aufgeloester Dateiname; die Typen stehen oben, weil die Arduino-IDE Funktionsprototypen vor die Funktionen setzt.
// Entry of a folder list of the SD card and a resolved file name; the types are up here because the Arduino IDE puts function prototypes before the functions.

struct SdEntry {
    String name;
    bool dir;
    uint32_t size;
};

struct FileRef {
    bool ok = false;
    bool sd = false;
    String path;
    String shown;
};

// Warteschlange fuer Ansagen und MP3-Dateien: sie werden nacheinander abgespielt, Stopp leert sie.
// Queue for announcements and MP3 files: they are played one after another, stop empties it.

Pending annQueue[ANN_QUEUE_LEN];
int annCount = 0;

bool annPush(const Pending& p) {
    if (annCount >= ANN_QUEUE_LEN) return false;
    annQueue[annCount++] = p;
    return true;
}

bool annTake(int idx, Pending& out) {
    if (idx < 0 || idx >= annCount) return false;
    out = annQueue[idx];
    for (int i = idx + 1; i < annCount; i++) annQueue[i - 1] = annQueue[i];
    annCount--;
    annQueue[annCount] = Pending();
    return true;
}

bool annPop(Pending& out) {
    if (annCount == 0) return false;
    out = annQueue[0];
    for (int i = 1; i < annCount; i++) annQueue[i - 1] = annQueue[i];
    annCount--;
    annQueue[annCount] = Pending();
    return true;
}

// Ordner-Sitzung: die MP3-Dateien eines Ordners der SD-Karte werden nacheinander in die Warteschlange gegeben, sobald sie leer ist. Mit shuffle
// ist die Reihenfolge je Sitzung zufaellig und jede Datei kommt einmal vor; mit loop beginnt danach eine neue Runde.
// Folder session: the MP3 files of a folder on the SD card are put into the queue one after another as soon as it is empty. With shuffle the
// order is random per session and every file appears once; with loop a new round starts afterwards.

struct DirSession {
    bool active = false;
    bool shuffle = false;
    int loop = 1;    // Anzahl der Durchlaeufe, kleiner 0 = endlos / number of rounds, below 0 = endless
    int round = 1;   // laufender Durchlauf / current round
    int vol = -1;
    int pan = -1;
    int panDs = -1;
    String dir;
    std::vector<String> names;
    size_t pos = 0;
    String lastPlayed;
    unsigned long lastFeed = 0;
};

DirSession dirSess;

void annClear() {
    for (int i = 0; i < ANN_QUEUE_LEN; i++) annQueue[i] = Pending();
    annCount = 0;
    dirSess.active = false;
    dirSess.names.clear();
}
volatile PlayState playState = PS_IDLE;
volatile bool silenceCarrier = false;   // Ausgabe laeuft mit Stille weiter, solange die zweite Datei allein spielt / output keeps running with silence while the second file plays alone

// Nachhall nach einer Ansage: Die Ausgabe laeuft noch mit Stille weiter, damit Hall und Echo ausklingen.
// Reverb tail after an announcement: the output keeps running with silence so reverb and echo can fade out.

volatile bool speechTail = false;
volatile uint32_t speechTailEnd = 0;
volatile uint32_t mixTailEnd = 0;

static uint32_t fxTailMs(int mode, int wet) {
    if (wet <= 0) return 0;
    switch (mode) {
        case FX_ROOM: return 900;
        case FX_HALL: return 2200;
        case FX_CHURCH: return 3800;
        case FX_ECHO: return 1800;
    }
    return 0;
}
String lastError;
unsigned long playStartMillis = 0;
bool voiceBusy = false;
bool voiceEver = false;
bool voiceLastOk = false;

bool fsReady = false;
bool apActive = false;
unsigned long lastMqttTry = 0;

// Verbindungsueberwachung: Zaehler und Zeitpunkte fuer WLAN und MQTT.
// Connection supervision: counters and timestamps for WiFi and MQTT.

volatile bool gotIpFlag = false;
volatile uint8_t lastDisconnectReason = 0;
unsigned long wifiLostAt = 0;
unsigned long wifiNextTry = 0;
unsigned long wifiBackoff = WIFI_BACKOFF_START_MS;
unsigned long wifiTryStart = 0;
unsigned long wifiReconnects = 0;
int wifiTryIdx = -1;
unsigned long mqttBackoff = MQTT_BACKOFF_START_MS;
unsigned long mqttReconnects = 0;
bool mqttWasConnected = false;
IPAddress mqttIp;
bool mqttIpValid = false;
String mqttIpFor;
unsigned long loadStartMillis = 0;

// Webradio, das laufen soll: wird nach einem Abriss automatisch neu verbunden (nur Live-Streams, nicht nach Stopp).
// Web radio that should be running: reconnected automatically after a drop (live streams only, not after a stop).

String wantRadioUrl;
String lastRadioUrl;
int wantRadioVol = -1;
bool wantRadioLive = true;
bool streamWaitingReady = false;
unsigned long streamWaitSince = 0;
uint32_t streamLastFill = 0;
int streamStalls = 0;
unsigned long radioRetryAt = 0;
unsigned long radioRetryDelay = RADIO_RETRY_START_MS;

// Selbstschutz.
// Self protection.

bool safeMode = false;
int bootCrashes = 0;
bool bootMarkedStable = false;
unsigned long heapLowSince = 0;
bool mqttEverConnected = false;
String lastPublishedState;

SemaphoreHandle_t logMutex = nullptr;
WebServer webserver(80);
Audio* audio = nullptr;
WiFiClient mqttNet;
PubSubClient mqttClient(mqttNet);

// ---------------------------------------------------------------------------
// Log / log

// Die serielle Ausgabe laeuft immer; in die Logdatei wird nur geschrieben, wenn das Log eingeschaltet ist (Standard: aus).
// The serial output always runs; the log file is written only when logging is switched on (default: off).

void logLine(const String& msg) {
    char stamp[40];
    time_t now = time(nullptr);

    // Ohne gueltige Zeit (vor dem ersten NTP-Abgleich) zaehlt die Zeit seit dem Start.
    // Without a valid time (before the first NTP sync) the time since boot is used.

    if (now > 1700000000L) {
        struct tm timeinfo;
        localtime_r(&now, &timeinfo);
        strftime(stamp, sizeof(stamp), "[%Y-%m-%d %H:%M:%S", &timeinfo);
        snprintf(stamp + strlen(stamp), sizeof(stamp) - strlen(stamp), ".%03lu] ", millis() % 1000);
    } else {
        snprintf(stamp, sizeof(stamp), "[%lu ms] ", millis());
    }
    String line = String(stamp) + msg;
    Serial.println(line);
    if (!cfg.logEnabled || !fsReady || !logMutex) return;
    if (xSemaphoreTake(logMutex, pdMS_TO_TICKS(200)) != pdTRUE) return;
    File f = LittleFS.open(LOG_FILE, FILE_APPEND);
    if (f) {
        if (f.size() > LOG_MAX_BYTES) {
            f.close();
            LittleFS.remove(LOG_OLD_FILE);
            LittleFS.rename(LOG_FILE, LOG_OLD_FILE);
            f = LittleFS.open(LOG_FILE, FILE_WRITE);
        }
        if (f) {
            f.println(line);
            f.close();
        }
    }
    xSemaphoreGive(logMutex);
}

void clearLogFiles() {
    if (!fsReady || !logMutex) return;
    if (xSemaphoreTake(logMutex, pdMS_TO_TICKS(500)) != pdTRUE) return;
    LittleFS.remove(LOG_FILE);
    LittleFS.remove(LOG_OLD_FILE);
    xSemaphoreGive(logMutex);
}
// ---------------------------------------------------------------------------
// Hilfsfunktionen / helpers

String defaultHost() {
    uint64_t mac = ESP.getEfuseMac();
    char buf[8];
    snprintf(buf, sizeof(buf), "%02x%02x%02x", (unsigned)((mac >> 24) & 0xff), (unsigned)((mac >> 32) & 0xff), (unsigned)((mac >> 40) & 0xff));
    return String(PROJECT_NAME) + "-" + buf;
}

// Hostname bereinigen: Kleinbuchstaben, nur a-z 0-9 und Bindestrich, hoechstens 31 Zeichen, leer = Standardname.
// Clean the hostname: lower case, only a-z 0-9 and hyphen, at most 31 characters, empty = default name.

String cleanHost(String s) {
    s.toLowerCase();
    String out;
    for (size_t i = 0; i < s.length() && out.length() < 31; i++) {
        char c = s[i];
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') out += c;
    }
    while (out.startsWith("-")) out.remove(0, 1);
    while (out.endsWith("-")) out.remove(out.length() - 1);
    if (out.isEmpty()) return defaultHost();
    return out;
}

String urlEncode(const String& s) {
    String out;
    char buf[4];
    for (size_t i = 0; i < s.length(); i++) {
        uint8_t c = (uint8_t)s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out += (char)c;
        } else {
            snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

String jsonEscape(const String& s) {
    String out;
    for (size_t i = 0; i < s.length(); i++) {
        char c = s[i];
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (c == '\n') {
            out += "\\n";
        } else if ((uint8_t)c >= 0x20) {
            out += c;
        }
    }
    return out;
}

bool timeIsValid() {
    return time(nullptr) > 1700000000L;
}

// Minimaler JSON-Leser fuer flache Objekte: liefert den Wert zu key (Text oder Zahl), leer wenn der Schluessel fehlt.
// Minimal JSON reader for flat objects: returns the value for key (text or number), empty if the key is missing.

String jsonGet(const String& body, const String& key) {
    int k = body.indexOf("\"" + key + "\"");
    if (k < 0) return "";
    int colon = body.indexOf(':', k + key.length() + 2);
    if (colon < 0) return "";
    int p = colon + 1;
    while (p < (int)body.length() && (body[p] == ' ' || body[p] == '\t' || body[p] == '\n' || body[p] == '\r')) p++;
    String out;
    if (p < (int)body.length() && body[p] == '"') {
        for (p++; p < (int)body.length() && body[p] != '"'; p++) {
            if (body[p] == '\\' && p + 1 < (int)body.length()) {
                p++;
                out += body[p] == 'n' ? '\n' : body[p];
            } else {
                out += body[p];
            }
        }
    } else {
        for (; p < (int)body.length() && body[p] != ',' && body[p] != '}'; p++) out += body[p];
        out.trim();
    }
    return out;
}
// GPIO 33-37 sind nur frei, wenn kein Octal-PSRAM verbaut ist (der ESP32-S3FH4R2 hat Quad-PSRAM); 26-32 gehoeren dem Flash und PSRAM.
// GPIO 33-37 are only free if no octal PSRAM is fitted (the ESP32-S3FH4R2 has quad PSRAM); 26-32 belong to flash and PSRAM.

bool pinAllowed(int pin) {
#if !defined(CONFIG_SPIRAM_MODE_OCT)
    if (pin >= 33 && pin <= 37) return true;
#endif
    return (pin >= 1 && pin <= 18) || pin == 21 || (pin >= 38 && pin <= 42) || pin == 47 || pin == 48;
}

// Alle zugelassenen Pins, die nicht eingestellt sind (Verstaerker, SD-Karte), keine Strapping-Pins sind und nicht die Status-LED tragen,
// bekommen einen Pull-up (High), damit offene Pins nicht schweben.
// All allowed pins that are not configured (amplifier, SD card), are no strapping pins and do not carry the status LED get a pull-up (high)
// so that open pins do not float.

bool pinIdle(int pin) {
    if (!pinAllowed(pin) || pin == 0 || pin == 3 || pin == 45 || pin == 46) return false;
    int used[] = {cfg.din, cfg.bclk, cfg.lrc, cfg.sdCs, cfg.sdSck, cfg.sdMosi, cfg.sdMiso, -1, -1};
    int n = 7;
#if defined(RGB_BUILTIN)
    int led = RGB_BUILTIN;
    if (led >= SOC_GPIO_PIN_COUNT) led -= SOC_GPIO_PIN_COUNT;
    used[n++] = led;
#endif
#if defined(LED_BUILTIN)
    used[n++] = LED_BUILTIN;
#endif
    for (int i = 0; i < n; i++) {
        if (used[i] == pin) return false;
    }
    return true;
}

void idlePins() {
    for (int pin = 1; pin <= 48; pin++) {
        if (pinIdle(pin)) pinMode(pin, INPUT_PULLUP);
    }
}

// Eingaenge: Ein freier Pin (Pull-up) loest eine Aktion aus, sobald er Kontakt nach GND bekommt (zum Beispiel durch eine Taste).
// Die Aktion ist eine Ansage (VoiceRSS) oder eine MP3-Datei bzw. URL; sie kommt wie ein Aufruf per REST in die Warteschlange.
// Inputs: A free pin (pull-up) triggers an action as soon as it gets contact to GND (for example through a button).
// The action is an announcement (VoiceRSS) or an MP3 file or URL; it enters the queue like a call via REST.

String pinType[49];
String pinText[49];
int pinVol[49];

void loadPinActions() {
    for (int pin = 1; pin <= 48; pin++) {
        if (!pinAllowed(pin)) continue;
        pinType[pin] = prefs.getString(("pt" + String(pin)).c_str(), "");
        pinText[pin] = prefs.getString(("px" + String(pin)).c_str(), "");
        pinVol[pin] = prefs.getInt(("pv" + String(pin)).c_str(), -1);
    }
}

String commandSay(const String& textIn, const String& lang, const String& voice, int rate, int vol, bool save = false, bool useFx = true, uint64_t atMs = 0);
String commandPlayFile(const String& nameIn, int vol, bool shuffle, int loop);
String commandPlayUrl(const String& urlIn, int vol);
String commandPlayStation(const String& selIn, int vol);
String commandPlayFavorite(const String& sel, int vol);
bool pinTypeIsControl(const String& t);
String commandPinControl(const String& type, const String& x, int vol);

void pinWatch() {
    static unsigned long lastScan = 0, lowSince[49], lastFire = 0;
    static bool armed[49];
    if (millis() - lastScan < 10) return;
    lastScan = millis();
    for (int pin = 1; pin <= 48; pin++) {
        if (pinType[pin].isEmpty() || !pinIdle(pin)) continue;
        if (digitalRead(pin) != LOW) {
            lowSince[pin] = 0;
            armed[pin] = true;
            continue;
        }
        if (!armed[pin]) continue;
        if (lowSince[pin] == 0) {
            lowSince[pin] = millis();
            continue;
        }
        if (millis() - lowSince[pin] < 40) continue;
        armed[pin] = false;
        if (millis() - lastFire < 300) continue;
        lastFire = millis();
        String err;
        const String& x = pinText[pin];
        if (pinTypeIsControl(pinType[pin])) err = commandPinControl(pinType[pin], x, pinVol[pin]);
        else if (pinType[pin] == "say") err = commandSay(x, "", "", 99, pinVol[pin]);
        else if (pinType[pin] == "station") err = commandPlayStation(x, pinVol[pin]);
        else if (x.startsWith("http://") || x.startsWith("https://")) err = commandPlayUrl(x, pinVol[pin]);
        else err = commandPlayFile(x, pinVol[pin], false, 1);
        logLine("[PIN] GPIO " + String(pin) + " to GND -> " + pinType[pin] + " \"" + x + "\"" + (err.length() > 0 ? ": " + err : String()));
    }
}

String mqttBaseTopic() {
    if (cfg.mqttBase.length() > 0) return cfg.mqttBase;
    return String(PROJECT_NAME) + "/" + cfg.host;
}

// Gruppen-Topic i (0-4) ohne abschliessendes "/" oder "#"; leer, wenn nicht gesetzt, ungueltig (+, #) oder gleich dem Basis-Topic.
// Group topic i (0-4) without a trailing "/" or "#"; empty if unset, invalid (+, #) or equal to the base topic.

String mqttGroupTopic(int i) {
    String g = cfg.mqttGroup[i];
    g.trim();
    while (g.endsWith("#") || g.endsWith("/")) g.remove(g.length() - 1);
    if (g.indexOf('+') >= 0 || g.indexOf('#') >= 0 || g == mqttBaseTopic()) return String();
    return g;
}

// ---------------------------------------------------------------------------
// Einstellungen laden und speichern / load and save settings

void loadSettings() {
    prefs.begin(PROJECT_NVS, false);

    // Frueher lag die Lautstaerke auf der Skala 0 bis 21; gespeicherte Werte einmalig auf 0 bis VOLUME_MAX umrechnen.
    // The volume used to be on the scale 0 to 21; convert stored values once to 0 to VOLUME_MAX.

    int storedScale = prefs.getInt("vscale", 21);
    if (storedScale != VOLUME_MAX && storedScale > 0) {
        const char* volKeys[] = {"vol", "tvol"};
        for (int k = 0; k < 2; k++) {
            if (prefs.isKey(volKeys[k])) prefs.putInt(volKeys[k], (prefs.getInt(volKeys[k], 0) * VOLUME_MAX + storedScale / 2) / storedScale);
        }
        for (int i = 1; i <= RADIO_SLOTS; i++) {
            String key = "rv" + String(i);
            int old = prefs.getInt(key.c_str(), -1);
            if (old >= 0) prefs.putInt(key.c_str(), (old * VOLUME_MAX + storedScale / 2) / storedScale);
        }
        prefs.putInt("vscale", VOLUME_MAX);
    }

    // Gespeicherten Hostnamen mit ungueltigen Zeichen einmalig korrigieren und zurueckschreiben.
    // Correct a stored hostname with invalid characters once and write it back.

    String stored = prefs.getString("host", "");
    if (stored.length() > 0) {
        String cleaned = cleanHost(stored);
        if (cleaned != stored) {
            prefs.putString("host", cleaned);
            logLine("[Hostname] invalid characters corrected: \"" + stored + "\" -> \"" + cleaned + "\"");
            stored = cleaned;
        }
    }
    cfg.host = stored.length() > 0 ? stored : defaultHost();
    for (int i = 0; i < 3; i++) {
        cfg.ssid[i] = prefs.getString(("ssid" + String(i + 1)).c_str(), "");
        cfg.pass[i] = prefs.getString(("pass" + String(i + 1)).c_str(), "");
    }
    cfg.ntp[0] = prefs.getString("ntp1", "pool.ntp.org");
    cfg.ntp[1] = prefs.getString("ntp2", "time.google.com");
    for (int i = 2; i < 5; i++) cfg.ntp[i] = prefs.getString(("ntp" + String(i + 1)).c_str(), "");
    cfg.tz = prefs.getString("tz", "CET-1CEST,M3.5.0,M10.5.0/3");
    cfg.vkey = prefs.getString("vkey", "");
    cfg.vlang = prefs.getString("vlang", "de-de");
    cfg.vvoice = prefs.getString("vvoice", "");
    cfg.vfmt = prefs.getString("vfmt", "22khz_16bit_mono");
    cfg.vrate = prefs.getInt("vrate", 0);
    cfg.vol = constrain(prefs.getInt("vol", 57), 0, VOLUME_MAX);
    cfg.bclk = prefs.getInt("bclk", DEFAULT_PIN_BCLK);
    cfg.lrc = prefs.getInt("lrc", DEFAULT_PIN_LRC);
    cfg.din = prefs.getInt("din", DEFAULT_PIN_DIN);
    cfg.mqttServer = prefs.getString("mq_srv", "");
    cfg.mqttUser = prefs.getString("mq_usr", "");
    cfg.mqttPass = prefs.getString("mq_pw", "");
    cfg.mqttPort = prefs.getInt("mq_port", 1883);
    cfg.mqttBase = prefs.getString("mq_base", "");
    cfg.mqttGroup[0] = prefs.getString("mq_g1", String(PROJECT_NAME) + "/all");
    for (int i = 1; i < 5; i++) cfg.mqttGroup[i] = prefs.getString(("mq_g" + String(i + 1)).c_str(), "");
    cfg.haDisc = prefs.getBool("mq_ha", false);
    cfg.logEnabled = prefs.getBool("log", false);
    cfg.logAutoMin = constrain(prefs.getInt("logmin", 60), 0, 1440);
    cfg.fadeMs = constrain(prefs.getInt("fade", FADE_DEFAULT_MS), 0, FADE_MAX_MS);
    cfg.fileOutMs = constrain(prefs.getInt("fout", FILE_OUT_DEFAULT_MS), 0, FADE_MAX_MS);
    cfg.switchFadeMs = constrain(prefs.getInt("swfade", SWITCH_FADE_DEFAULT_MS), 0, FADE_MAX_MS);
    cfg.autoStart = prefs.getBool("autostart", false);
    cfg.bootTone = prefs.getBool("btone", true);
    cfg.ttsCache = prefs.getBool("ttsc", false);
    cfg.fxMode = constrain(prefs.getInt("fxmode", 0), 0, 4);
    cfg.fxWet = constrain(prefs.getInt("fxwet", 30), 0, 100);
    cfg.eqBass = constrain(prefs.getInt("eqb", 0), -12, 12);
    cfg.eqTreble = constrain(prefs.getInt("eqt", 0), -12, 12);
    cfg.panMode = constrain(prefs.getInt("panm", 0), 0, 3);
    cfg.panDs = constrain(prefs.getInt("pand", 30), 5, 200);
    cfg.mixAnn = prefs.getBool("mix", true);
    cfg.loudNorm = prefs.getBool("loud", true);
    cfg.radioAgc = prefs.getBool("agc", false);
    cfg.agcDb = constrain(prefs.getInt("agcdb", -18), -30, -10);
    cfg.prebufSec = constrain(prefs.getInt("prebuf", 5), 0, 30);
    cfg.duckPct = constrain(prefs.getInt("duck", 35), 0, 100);
    cfg.volRampMs = constrain(prefs.getInt("vramp", VOLUME_RAMP_DEFAULT_MS), 0, VOLUME_RAMP_MAX_MS);
    cfg.resumeLast = prefs.getBool("rlast", false);
    cfg.lastUrl = prefs.getString("rsurl", "");
    cfg.lastVol = prefs.getInt("rsvol", -1);
    cfg.sdOn = prefs.getBool("sdon", true);
    cfg.sdCs = prefs.getInt("sdcs", DEFAULT_SD_CS);
    cfg.sdSck = prefs.getInt("sdsck", DEFAULT_SD_SCK);
    cfg.sdMosi = prefs.getInt("sdmosi", DEFAULT_SD_MOSI);
    cfg.sdMiso = prefs.getInt("sdmiso", DEFAULT_SD_MISO);
    cfg.titleMatch = prefs.getString("tmatch", "Cambodia");
    cfg.titleVol = constrain(prefs.getInt("tvol", 86), 0, VOLUME_MAX);
    cfg.titleMaxS = constrain(prefs.getInt("tmax", 0), 0, 3600);
    for (int i = 0; i < RADIO_SLOTS; i++) {
        cfg.radioName[i] = prefs.getString(("rn" + String(i + 1)).c_str(), "");
        cfg.radioUrl[i] = prefs.getString(("ru" + String(i + 1)).c_str(), "");
        cfg.radioVol[i] = prefs.getInt(("rv" + String(i + 1)).c_str(), -1);
    }

    // Ist die Senderliste leer (Platz 1 leer), wird sie mit dem Standardsender vorbelegt.
    // If the station list is empty (slot 1 empty), it is preset with the default station.

    prefs.remove("rsadel");
    if (cfg.radioUrl[0].isEmpty()) {
        cfg.radioName[0] = DEFAULT_STATION_NAME;
        cfg.radioUrl[0] = DEFAULT_STATION_URL;
    }
}

// ---------------------------------------------------------------------------
// Wiedergabe / playback

void publishStatus(bool force = false);
void publishFavorites(bool force = false);
void onAudioEvent(Audio::msg_t m);
void mixStopAll();

// Die Audio-Bibliothek ruft den Rueckruf aus ihrem eigenen Task auf. Dort wird nur in eine Warteschlange geschrieben,
// die Hauptschleife arbeitet die Ereignisse ab; so greifen nie zwei Tasks auf Strings, MQTT oder den Zustand zu.
// The audio library calls the callback from its own task. There it only writes to a queue, the main loop handles the
// events; this way two tasks never touch strings, MQTT or the state at the same time.

#define AUDIO_EVT_QUEUE_LEN 40

struct AudioEvt {
    uint8_t type;
    char text[168];
};

QueueHandle_t audioEvtQueue = nullptr;

// Das Audio-Objekt belegt viel internen RAM und wird nur zum Abspielen angelegt; sonst fehlt der Platz fuer die TLS-Verbindung.
// The audio object uses a lot of internal RAM and exists only while playing; otherwise there is no room for the TLS connection.

int currentVolume = 57;
unsigned long volChangedAt = 0;
int lastPublishedVol = -1;
int lastPublishedGeneral = -1;

// MQTT-Neustart: Zeitpunkt des angeforderten Neustarts (0 = keiner) und Zeitpunkt des letzten Abonnierens.
// MQTT restart: time of the requested restart (0 = none) and time of the last subscribe.

unsigned long restartAt = 0;
unsigned long mqttSubscribedAt = 0;
const unsigned long MQTT_RESTART_IGNORE_MS = 3000;

// Laeuft ein Webradio und kommt eine Ansage oder Datei, merken wir uns Stream und Lautstaerke und setzen den Stream danach fort.
// If a web radio is playing and an announcement or file arrives, we remember stream and volume and resume the stream afterwards.

String streamUrl;
bool streamActive = false;

// Was gerade laeuft: nowKind ist "radio", "file", "speech" oder leer; nowName/nowTitle kommen aus den Stream-Metadaten.
// What is playing right now: nowKind is "radio", "file", "speech" or empty; nowName/nowTitle come from the stream metadata.

String nowKind;
String nowFile;
String nowName;
String nowTitle;
String nowGenre;
String nowDesc;
String nowWeb;
String nowLogo;
String nowHost;
uint32_t nowBitrate = 0;

// Titel des Senders kommen mit dem Datenstrom, die Musik dazu spielt erst, wenn der Eingangspuffer abgespielt ist. Darum wird ein neuer Titel
// um die Dauer des gepufferten Tons verzoegert angezeigt (und fuer die Titelregel gemeldet).
// Titles of the station come with the data stream, the music for them plays only when the input buffer has been played. So a new title is shown
// (and passed on to the title rule) delayed by the duration of the buffered sound.

#define TITLE_Q_LEN 4
struct TitlePend {
    String text;
    unsigned long due;
};
TitlePend titleQ[TITLE_Q_LEN];
int titleQn = 0;
String lastPublishedNow;
String resumeUrl;
int resumeVolume = 57;

// Einblenden nach der Fortsetzung: wartet auf "stream ready", steigt dann in fadeMs von 0 auf fadeInTarget.
// Fade-in after the resume: waits for "stream ready", then rises from 0 to fadeInTarget within fadeMs.

bool fadeInWaiting = false;
bool fadeInActive = false;
unsigned long fadeInStart = 0;
int fadeInTarget = 0;
int fadeInMs = 700;
// Sanftes Aendern der Radio-Lautstaerke (Ducking): Start, Ziel und Dauer; die Schritte macht rampStep() in der Hauptschleife.
// Gentle change of the radio volume (ducking): start, target and duration; rampStep() makes the steps in the main loop.

struct VolRamp {
    bool on = false;
    int from = 0;
    int to = 0;
    int now = 0;
    unsigned long t0 = 0;
    int ms = 0;
};
VolRamp volRamp;

// Der Radio-Pegel ist wegen einer laufenden Ansage abgesenkt.
// The radio level is lowered because of a running announcement.

bool mixDucked = false;
unsigned long mixDuckAt = 0;

void ensureAudio() {
    if (audio) return;
    audio = new Audio();
    Audio::audio_info_callback = onAudioEvent;
    audio->setPinout(pinAllowed(cfg.bclk) ? cfg.bclk : DEFAULT_PIN_BCLK, pinAllowed(cfg.lrc) ? cfg.lrc : DEFAULT_PIN_LRC, pinAllowed(cfg.din) ? cfg.din : DEFAULT_PIN_DIN);
    audio->setVolumeSteps(VOLUME_MAX * VOL_FINE);
    audio->setVolume(currentVolume * VOL_FINE);
    audio->setPrebufferSec(cfg.prebufSec);
    volRamp.on = false;
    volRamp.now = currentVolume * VOL_FINE;
    logLine("[AUDIO] created, free heap " + String(ESP.getFreeHeap()));
}

void releaseAudio() {
    mixStopAll();
    if (!audio) return;
    audio->stopSong();
    delete audio;
    audio = nullptr;
    if (audioEvtQueue) xQueueReset(audioEvtQueue);
    logLine("[AUDIO] released, free heap " + String(ESP.getFreeHeap()));
}

bool titleBoost = false;
unsigned long titleBoostSince = 0;
int titleSavedVol = 0;
int titleBoostVol = 0;

void applyVolume(int v);

// Beendet eine Lautstaerke-Anhebung durch die Titelregel.
// Ends a volume raise made by the title rule.

void titleBoostEnd() {
    if (!titleBoost) return;
    titleBoost = false;
    applyVolume(titleSavedVol);
}

void applyVolume(int v) {
    if (v < 0) v = 0;
    if (v > VOLUME_MAX) v = VOLUME_MAX;
    currentVolume = v;
    volChangedAt = millis();
    if (streamActive && nowKind == "radio" && !mixDucked) wantRadioVol = v;
    volRamp.on = false;
    volRamp.now = v * VOL_FINE;
    if (audio) audio->setVolume(v * VOL_FINE);
}

// Ziel in feinen Einheiten (Lautstaerke mal VOL_FINE).
// Target in fine units (volume times VOL_FINE).

void volRampTo(int to, int ms) {
    if (!audio) return;
    volRamp.from = volRamp.now;
    volRamp.now = volRamp.from;
    volRamp.to = to;
    volRamp.ms = ms;
    volRamp.t0 = millis();
    volRamp.on = true;
}

void volRampStep() {
    if (!volRamp.on) return;
    if (!audio) {
        volRamp.on = false;
        return;
    }
    unsigned long dt = millis() - volRamp.t0;
    int v = volRamp.to;
    if (volRamp.ms > 0 && dt < (unsigned long)volRamp.ms) v = volRamp.from + (int)((long)(volRamp.to - volRamp.from) * (long)dt / volRamp.ms);
    if (v != volRamp.now) {
        volRamp.now = v;
        audio->setVolume(v);
    }
    if (dt >= (unsigned long)volRamp.ms) volRamp.on = false;
}

// Aendert die Lautstaerke sanft: bei laufendem Ton wandert sie in ms (Standard cfg.volRampMs) zum neuen Wert, sonst gilt der Wert sofort.
// Waehrend einer Ansage bleibt das Radio entsprechend abgesenkt, beim Einblenden wird nur das Ziel geaendert.
// Changes the volume gently: while sound is playing it moves to the new value within ms (default cfg.volRampMs), otherwise the value applies at once.
// During an announcement the radio stays lowered accordingly, during a fade-in only the target changes.

void applyVolumeSmooth(int v, int ms = -1) {
    if (v < 0) v = 0;
    if (v > VOLUME_MAX) v = VOLUME_MAX;
    if (ms < 0) ms = cfg.volRampMs;
    if (ms > VOLUME_RAMP_MAX_MS) ms = VOLUME_RAMP_MAX_MS;
    if (fadeInWaiting || fadeInActive) {
        fadeInTarget = v;
        return;
    }
    if (!audio || playState != PS_PLAYING) {
        applyVolume(v);
        return;
    }
    currentVolume = v;
    volChangedAt = millis();
    if (streamActive && nowKind == "radio" && !mixDucked) wantRadioVol = v;
    volRampTo(mixDucked ? v * VOL_FINE * cfg.duckPct / 100 : v * VOL_FINE, ms);
}

// Anzeigename des Streams: gespeicherter Name des Platzes, sonst der Sendername aus den Metadaten, sonst der Host der URL.
// Display name of the stream: stored name of the slot, otherwise the station name from the metadata, otherwise the host of the URL.

String stationDisplayName() {
    for (int i = 0; i < RADIO_SLOTS; i++) {
        if (cfg.radioUrl[i].length() > 0 && cfg.radioUrl[i] == streamUrl && cfg.radioName[i].length() > 0) return cfg.radioName[i];
    }
    if (nowName.length() > 0) return nowName;
    String host = streamUrl;
    int p = host.indexOf("://");
    if (p >= 0) host = host.substring(p + 3);
    int slash = host.indexOf('/');
    if (slash >= 0) host = host.substring(0, slash);
    return host;
}

String nowText() {
    if (playState == PS_IDLE || nowKind.isEmpty()) return "";
    if (nowKind == "radio") return stationDisplayName() + (nowTitle.length() > 0 ? " - " + nowTitle : "");
    if (nowKind == "file") return nowFile;
    return "Ansage";
}

void queueResumeIfNeeded() {
    if (resumeUrl.isEmpty() || pending.type != PEND_NONE || annCount > 0) return;
    pending.type = PEND_URL;
    pending.text = resumeUrl;
    pending.vol = -1;
    pending.resume = true;
    pending.force = false;
    logLine("[PLAY] resuming stream " + resumeUrl);
}

// Im Leerlauf gilt wieder die allgemeine Lautstaerke, ausser eine Fortsetzung oder ein neuer Befehl wartet schon.
// When idle the general volume applies again, unless a resume or a new command is already waiting.

void settleVolume() {
    if (pending.type == PEND_NONE && resumeUrl.isEmpty() && annCount == 0 && currentVolume != cfg.vol) applyVolume(cfg.vol);
}

void setIdle() {
    silenceCarrier = false;
    speechTail = false;
    mixStopAll();
    titleBoostEnd();
    streamWaitingReady = false;
    playState = PS_IDLE;
    nowKind = "";
    publishStatus();
    queueResumeIfNeeded();
    settleVolume();
}

void stopPlayback() {
    silenceCarrier = false;
    speechTail = false;
    mixStopAll();
    titleBoostEnd();
    if (audio) audio->stopSong();
    if (audioEvtQueue) xQueueReset(audioEvtQueue);
    streamActive = false;
    streamWaitingReady = false;
    nowKind = "";
    playState = PS_IDLE;
}

void failPlayback(const String& msg) {
    lastError = msg;
    logLine("[PLAY] " + msg);
    nowKind = "";
    playState = PS_IDLE;
    publishStatus(true);
    queueResumeIfNeeded();
    settleVolume();
}

// SD-Karte (SPI): Dateien der Karte werden mit "sd:/Ordner/Datei.mp3" angesprochen, ein Name mit "/" am Ende bedeutet den ganzen Ordner.
// SD card (SPI): files of the card are addressed as "sd:/folder/file.mp3", a name ending in "/" means the whole folder.

SPIClass sdSpi(FSPI);
SemaphoreHandle_t sdMutex = nullptr;
bool sdReady = false;
String sdState = "off";

// Bindet die Karte (neu) ein; ohne Karte oder bei ausgeschaltetem SD bleibt sdReady falsch, alles andere laeuft weiter.
// Mounts the card (again); without a card or with SD switched off sdReady stays false, everything else keeps running.

void sdStopAll();

bool sdMount() {
    sdStopAll();
    if (sdMutex) xSemaphoreTake(sdMutex, pdMS_TO_TICKS(3000));
    if (sdReady) SD.end();
    sdReady = false;
    sdSpi.end();
    if (!cfg.sdOn) {
        sdState = "off";
    } else {
        sdSpi.begin(cfg.sdSck, cfg.sdMiso, cfg.sdMosi, cfg.sdCs);
        if (SD.begin(cfg.sdCs, sdSpi, 16000000) && SD.cardType() != CARD_NONE) {
            sdReady = true;
            const char* t = SD.cardType() == CARD_SD ? "SD" : (SD.cardType() == CARD_SDHC ? "SDHC" : "card");
            sdState = String(t);
            logLine("[SD] " + sdState + " mounted, " + String((unsigned long)(SD.cardSize() / 1048576ULL)) + " MB");
        } else {
            SD.end();
            sdSpi.end();
            sdState = "no card";
            logLine("[SD] no card or mount failed (CS " + String(cfg.sdCs) + ", SCK " + String(cfg.sdSck) + ", MOSI " + String(cfg.sdMosi) + ", MISO " + String(cfg.sdMiso) + ")");
        }
    }
    if (sdMutex) xSemaphoreGive(sdMutex);
    idlePins();
    return sdReady;
}

// Formatiert die Karte als FAT32, alles auf der Karte geht verloren. Eine Karte ohne lesbares Dateisystem (neu oder unbekannt) wird ebenso angelegt. Liefert einen Fehlertext, leer bei Erfolg.
// Formats the card as FAT32, everything on the card is lost. A card without a readable file system (new or unknown) is set up the same way. Returns an error text, empty on success.

String sdFormat() {
    if (!cfg.sdOn) return "SD ist ausgeschaltet";
    sdStopAll();
    if (sdMutex) xSemaphoreTake(sdMutex, pdMS_TO_TICKS(3000));
    if (sdReady) SD.end();
    sdReady = false;
    sdSpi.end();
    sdSpi.begin(cfg.sdSck, cfg.sdMiso, cfg.sdMosi, cfg.sdCs);
    String err;
    if (SD.begin(cfg.sdCs, sdSpi, 16000000, "/sd", 5, false) && SD.cardType() != CARD_NONE) {
        BYTE* work = (BYTE*)malloc(FF_MAX_SS);
        if (!work) {
            err = "Speicher knapp";
        } else {
            const MKFS_PARM opt = {(BYTE)FM_FAT32, 0, 0, 0, 0};
            FRESULT r = f_mkfs("0:", &opt, work, FF_MAX_SS);
            free(work);
            if (r != FR_OK) err = "Formatieren fehlgeschlagen (Fehler " + String((int)r) + ")";
        }
        SD.end();
    } else {
        SD.end();
        if (!(SD.begin(cfg.sdCs, sdSpi, 16000000, "/sd", 5, true) && SD.cardType() != CARD_NONE)) err = "Keine Karte gefunden oder sie l\xC3\xA4sst sich nicht formatieren";
        SD.end();
    }
    sdSpi.end();
    if (sdMutex) xSemaphoreGive(sdMutex);
    logLine(err.isEmpty() ? String("[SD] formatted as FAT32") : "[SD] format failed: " + err);
    sdMount();
    return err;
}

// Listet einen Ordner der Karte (nur Ordner und MP3-Dateien), Ordner zuerst, dann nach Name.
// Lists a folder of the card (only folders and MP3 files), folders first, then by name.

bool sdListDir(String dir, std::vector<SdEntry>& out) {
    if (!sdReady) return false;
    if (!dir.startsWith("/")) dir = "/" + dir;
    if (dir.length() > 1 && dir.endsWith("/")) dir.remove(dir.length() - 1);
    if (dir.indexOf("..") >= 0 || dir.length() > 160) return false;
    if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(2000)) != pdTRUE) return false;
    File d = SD.open(dir.c_str());
    bool ok = d && d.isDirectory();
    if (ok) {
        File e = d.openNextFile();
        while (e && (int)out.size() < SD_LIST_MAX) {
            String n = String(e.name());
            n = n.substring(n.lastIndexOf('/') + 1);
            bool isDir = e.isDirectory();
            bool show = !n.startsWith(".") && n != "System Volume Information";
            if (show && !isDir) {
                String l = n;
                l.toLowerCase();
                show = l.endsWith(".mp3");
            }
            if (show) out.push_back(SdEntry{n, isDir, (uint32_t)e.size()});
            e.close();
            esp_task_wdt_reset();
            e = d.openNextFile();
        }
        if (e) e.close();
    }
    if (d) d.close();
    xSemaphoreGive(sdMutex);
    std::sort(out.begin(), out.end(), [](const SdEntry& a, const SdEntry& b) {
        if (a.dir != b.dir) return a.dir;
        String x = a.name, y = b.name;
        x.toLowerCase();
        y.toLowerCase();
        return x < y;
    });
    return ok;
}

// Namen auf der Karte: Umlaute werden umschrieben, Leerzeichen werden zu Unterstrichen, sonst nur Buchstaben, Ziffern und . - _ ( ).
// Dateien muessen auf .mp3 enden (zu lange Namen behalten die Endung); leer = nicht erlaubt.
// Names on the card: umlauts are transliterated, spaces become underscores, otherwise only letters, digits and . - _ ( ).
// Files must end in .mp3 (names that are too long keep the extension); empty = not allowed.

String sdCleanName(const String& name, bool isFile) {
    String out;
    for (size_t i = 0; i < name.length() && out.length() < 120; i++) {
        uint8_t c = (uint8_t)name[i];
        if (c == 0xC3 && i + 1 < name.length()) {
            uint8_t d = (uint8_t)name[++i];
            if (d == 0xA4) out += "ae";
            else if (d == 0xB6) out += "oe";
            else if (d == 0xBC) out += "ue";
            else if (d == 0x84) out += "Ae";
            else if (d == 0x96) out += "Oe";
            else if (d == 0x9C) out += "Ue";
            else if (d == 0x9F) out += "ss";
            continue;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' || c == '(' || c == ')') out += (char)c;
        else if (c == ' ') out += '_';
    }
    while (out.startsWith(".")) out.remove(0, 1);
    if (isFile) {
        String l = out;
        l.toLowerCase();
        if (!l.endsWith(".mp3")) return "";
        if (out.length() > 100) out = out.substring(0, 96) + ".mp3";
    } else if (out.length() > 60) {
        out = out.substring(0, 60);
    }
    return out;
}

bool sdPathOk(const String& p) {
    return p.startsWith("/") && p.length() <= 160 && p.indexOf("..") < 0 && p.indexOf("//") < 0 && p.indexOf('\\') < 0;
}

// Ordner samt Inhalt loeschen; der Aufrufer haelt die Sperre.
// Delete a folder together with its content; the caller holds the lock.

bool sdRemoveTree(const String& path, int depth) {
    if (depth > 8) return false;
    File d = SD.open(path.c_str());
    if (!d) return false;
    if (!d.isDirectory()) {
        d.close();
        return SD.remove(path.c_str());
    }
    std::vector<String> names;
    File e = d.openNextFile();
    while (e) {
        String n = String(e.name());
        names.push_back(n.substring(n.lastIndexOf('/') + 1));
        e.close();
        esp_task_wdt_reset();
        e = d.openNextFile();
    }
    d.close();
    bool ok = true;
    for (size_t i = 0; i < names.size(); i++) {
        ok = sdRemoveTree(path + "/" + names[i], depth + 1) && ok;
        esp_task_wdt_reset();
    }
    return SD.rmdir(path.c_str()) && ok;
}

// Loest einen Dateinamen aus einem Befehl auf: "sd:/Pfad.mp3" liegt auf der Karte, alles andere im Ordner /mp3 des Geraets.
// Resolves a file name from a command: "sd:/path.mp3" is on the card, everything else in the /mp3 folder of the device.

FileRef resolveFile(String name) {
    FileRef r;
    name.trim();
    if (name.startsWith("sd:")) {
        r.sd = true;
        name.remove(0, 3);
        if (!name.startsWith("/")) name = "/" + name;
        r.path = name;
        r.shown = "sd:" + name;
        String l = name;
        l.toLowerCase();
        if (!sdReady || name.indexOf("..") >= 0 || name.length() > 160 || !l.endsWith(".mp3")) return r;
        if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
            r.ok = SD.exists(name.c_str());
            xSemaphoreGive(sdMutex);
        }
        return r;
    }
    String plain = name;
    if (plain.startsWith("/")) plain.remove(0, 1);
    if (name.startsWith("/")) name.remove(0, 1);
    if (name.startsWith("mp3/")) name.remove(0, 4);
    r.path = String(MP3_DIR) + "/" + name;
    r.shown = name;
    r.ok = fsReady && !name.isEmpty() && name.indexOf("..") < 0 && LittleFS.exists(r.path);

    // Ein Name ohne "sd:" wird zuerst im Flash gesucht, dann auf der SD-Karte (Pfad ab Wurzel).
    // A name without "sd:" is looked up in the flash first, then on the SD card (path from the root).

    if (!r.ok && sdReady && !plain.isEmpty()) {
        FileRef s = resolveFile("sd:/" + plain);
        if (s.ok) return s;
    }
    return r;
}

// Lautstaerke-Angleichung der MP3-Dateien (nicht der Ansagen): Beim ersten Abspielen misst ein Hintergrund-Task die Lautheit der ganzen
// Datei (Bloecke zu 400 ms, Gate wie bei EBU R128, aber ohne K-Filter) und merkt sich den Ausgleich in /loudness.bin; er wirkt als Faktor
// vor der Ausgabe. Das Ziel ist ein Pegel von LOUD_TARGET_DB, der Spitzenwert bleibt unter -1 dBFS.
// Loudness matching of the MP3 files (not of announcements): on the first play a background task measures the loudness of the whole file
// (blocks of 400 ms, gate as in EBU R128 but without the K filter) and stores the correction in /loudness.bin; it acts as a factor before
// the output. The goal is a level of LOUD_TARGET_DB, the peak stays below -1 dBFS.

#define LOUD_TARGET_DB -16.0f
#define LOUD_MAX_ENTRIES 400
#define LOUD_FILE "/loudness.bin"

struct LoudRec {
    uint32_t key;
    int32_t db10;
};

std::vector<LoudRec> loudCache;
bool loudCacheLoaded = false;
volatile bool fileGainOn = false;
volatile bool agcActive = false;
volatile bool muted = false;
volatile int32_t muteGainQ15 = 32768;
volatile bool agcResetReq = false;
volatile float agcGainShown = 0.0f;
volatile int32_t fileGainQ15 = 32768;
float fileGainCurDb = 0.0f;
float fileGainTargetDb = 0.0f;
bool fileGainKnown = false;
uint32_t loudCurKey = 0;
volatile bool loudBusy = false;
volatile bool loudDone = false;
String loudJobPath;
bool loudJobSd = false;
uint32_t loudJobKey = 0;
bool loudResultOk = false;
int loudResultDb10 = 0;
float loudResultRms = 0;
float loudResultPeak = 0;
bool loudPend = false;
String loudPendPath;
bool loudPendSd = false;
uint32_t loudPendKey = 0;

uint32_t loudKey(const String& path, bool sd, size_t size) {
    uint32_t h = 2166136261UL;
    for (size_t i = 0; i < path.length(); i++) h = (h ^ (uint8_t)path[i]) * 16777619UL;
    return (h ^ (uint32_t)size) * 16777619UL + (sd ? 1 : 0);
}

int32_t loudQ15(float db) {
    return (int32_t)(powf(10.0f, db / 20.0f) * 32768.0f);
}

void loudLoad() {
    if (loudCacheLoaded || !fsReady) return;
    loudCacheLoaded = true;
    File f = LittleFS.open(LOUD_FILE, FILE_READ);
    if (!f) return;
    LoudRec r;
    while (f.read((uint8_t*)&r, sizeof(r)) == sizeof(r)) loudCache.push_back(r);
    f.close();
}

bool loudFind(uint32_t key, int& db10) {
    loudLoad();
    for (size_t i = 0; i < loudCache.size(); i++) {
        if (loudCache[i].key == key) {
            db10 = loudCache[i].db10;
            return true;
        }
    }
    return false;
}

void loudAdd(uint32_t key, int db10) {
    loudLoad();
    bool found = false;
    for (size_t i = 0; i < loudCache.size(); i++) {
        if (loudCache[i].key == key) {
            loudCache[i].db10 = db10;
            found = true;
        }
    }
    if (!found) {
        if (loudCache.size() >= LOUD_MAX_ENTRIES) loudCache.erase(loudCache.begin());
        LoudRec r;
        r.key = key;
        r.db10 = db10;
        loudCache.push_back(r);
    }
    if (!fsReady) return;
    File f = LittleFS.open(LOUD_FILE, FILE_WRITE);
    if (!f) return;
    for (size_t i = 0; i < loudCache.size(); i++) f.write((const uint8_t*)&loudCache[i], sizeof(LoudRec));
    f.close();
}

int loudRead(File& f, bool sd, uint8_t* buf, size_t len) {
    if (sd) xSemaphoreTake(sdMutex, portMAX_DELAY);
    int n = f.read(buf, len);
    if (sd) xSemaphoreGive(sdMutex);
    return n;
}

void loudSeek(File& f, bool sd, uint32_t pos) {
    if (sd) xSemaphoreTake(sdMutex, portMAX_DELAY);
    f.seek(pos);
    if (sd) xSemaphoreGive(sdMutex);
}

void loudTask(void*) {
    String path = loudJobPath;
    bool sd = loudJobSd;
    File f = sd ? SD.open(path.c_str(), FILE_READ) : LittleFS.open(path, FILE_READ);
    uint8_t* in = (uint8_t*)malloc(MIX_IN_BYTES);
    int32_t* out = (int32_t*)malloc(1152 * 2 * sizeof(int32_t));
    MP3Decoder* dec = nullptr;
    std::vector<float> blocks;
    float peak = 0;
    if (f && in && out && audio) {
        dec = new MP3Decoder(*audio);
        if (!dec->init()) {
            delete dec;
            dec = nullptr;
        }
    }
    if (dec) {
        uint8_t hdr[10];
        if (loudRead(f, sd, hdr, 10) == 10 && memcmp(hdr, "ID3", 3) == 0) {
            uint32_t sz = ((uint32_t)(hdr[6] & 0x7f) << 21) | ((uint32_t)(hdr[7] & 0x7f) << 14) | ((uint32_t)(hdr[8] & 0x7f) << 7) | (uint32_t)(hdr[9] & 0x7f);
            loudSeek(f, sd, 10 + sz);
        } else {
            loudSeek(f, sd, 0);
        }
        int have = 0;
        bool eof = false;
        int errors = 0;
        uint32_t blockLen = 0;
        uint32_t inBlock = 0;
        double acc = 0;
        int frameCount = 0;
        while (audio) {
            if (have < MIX_REFILL_BELOW && !eof) {
                int n = loudRead(f, sd, in + have, MIX_IN_BYTES - have);
                if (n <= 0) eof = true;
                else have += n;
            }
            if (have < 4) break;
            int32_t sync = dec->findSyncWord(in, have);
            if (sync < 0) {
                have = 0;
                if (eof) break;
                continue;
            }
            if (sync > 0) {
                memmove(in, in + sync, have - sync);
                have -= sync;
            }
            int32_t left = have;
            int32_t res = dec->decode(in, &left, out);
            int used = have - left;
            if (res == 0) {
                uint32_t frames = dec->getOutputSamples();
                if (frames > 1152) frames = 1152;
                if (blockLen == 0 && frames > 0) blockLen = dec->getSampleRate() * 4 / 10;
                for (uint32_t i = 0; i < frames && blockLen > 0; i++) {
                    float l = (float)(out[2 * i] >> 16) / 32768.0f;
                    float r = (float)(out[2 * i + 1] >> 16) / 32768.0f;
                    float a = fabsf(l) > fabsf(r) ? fabsf(l) : fabsf(r);
                    if (a > peak) peak = a;
                    acc += 0.5 * ((double)l * l + (double)r * r);
                    if (++inBlock >= blockLen) {
                        blocks.push_back((float)(acc / blockLen));
                        acc = 0;
                        inBlock = 0;
                    }
                }
                errors = 0;
            } else if (++errors > 100) {
                break;
            }
            if (used <= 0) used = 1;
            if (used > have) used = have;
            have -= used;
            if (have > 0) memmove(in, in + used, have);
            if ((++frameCount & 3) == 0) vTaskDelay(1);
        }
    }
    if (dec) delete dec;
    if (f) f.close();
    free(in);
    free(out);

    // Gate: absolut -60 dBFS, relativ 10 dB unter dem Mittel der Bloecke ueber dem absoluten Gate.
    // Gate: absolute -60 dBFS, relative 10 dB below the mean of the blocks above the absolute gate.

    loudResultOk = false;
    if (blocks.size() >= 3 && peak > 0.0001f) {
        double sum = 0;
        int n = 0;
        for (size_t i = 0; i < blocks.size(); i++) {
            if (blocks[i] > 1e-6f) {
                sum += blocks[i];
                n++;
            }
        }
        if (n > 0) {
            double mean1 = sum / n, sum2 = 0;
            int n2 = 0;
            for (size_t i = 0; i < blocks.size(); i++) {
                if (blocks[i] > 1e-6f && blocks[i] > mean1 * 0.1) {
                    sum2 += blocks[i];
                    n2++;
                }
            }
            double mean = n2 > 0 ? sum2 / n2 : mean1;
            float rmsDb = 10.0f * log10f((float)mean);
            float peakDb = 20.0f * log10f(peak);
            float gain = LOUD_TARGET_DB - rmsDb;
            if (gain > -peakDb - 1.0f) gain = -peakDb - 1.0f;
            if (gain > 12.0f) gain = 12.0f;
            if (gain < -18.0f) gain = -18.0f;
            loudResultDb10 = (int)lroundf(gain * 10.0f);
            loudResultRms = rmsDb;
            loudResultPeak = peakDb;
            loudResultOk = true;
        }
    }
    loudDone = true;
    loudBusy = false;
    vTaskDelete(nullptr);
}

void loudStartJob(const String& path, bool sd, uint32_t key) {
    loudJobPath = path;
    loudJobSd = sd;
    loudJobKey = key;
    loudDone = false;
    loudBusy = true;
    if (xTaskCreatePinnedToCore(loudTask, "loudness", 12288, nullptr, 1, nullptr, 0) != pdPASS) loudBusy = false;
}

void loudRequest(const String& path, bool sd, uint32_t key) {
    if (loudBusy || loudDone) {
        loudPend = true;
        loudPendPath = path;
        loudPendSd = sd;
        loudPendKey = key;
        return;
    }
    loudStartJob(path, sd, key);
}

// Beim Start einer Datei: bekannten Ausgleich sofort setzen, sonst im Hintergrund messen; Ansagen und Radio bleiben ohne Ausgleich.
// At the start of a file: set a known correction at once, otherwise measure in the background; announcements and radio stay uncorrected.

void loudBegin(const String& path, bool sd) {
    fileGainOn = false;
    fileGainQ15 = 32768;
    fileGainCurDb = 0.0f;
    fileGainTargetDb = 0.0f;
    fileGainKnown = false;
    loudCurKey = 0;
    if (!cfg.loudNorm) return;
    File f = sd ? SD.open(path.c_str(), FILE_READ) : LittleFS.open(path, FILE_READ);
    size_t size = f ? f.size() : 0;
    if (f) f.close();
    if (size == 0) return;
    loudCurKey = loudKey(path, sd, size);
    int db10 = 0;
    if (loudFind(loudCurKey, db10)) {
        fileGainTargetDb = db10 / 10.0f;
        fileGainCurDb = fileGainTargetDb;
        fileGainQ15 = loudQ15(fileGainCurDb);
        fileGainOn = true;
        fileGainKnown = true;
        logLine("[LOUD] " + path + ": gain " + String(fileGainCurDb, 1) + " dB (stored)");
    } else {
        loudRequest(path, sd, loudCurKey);
    }
}

// Laeuft in der Hauptschleife: Ergebnis des Messens uebernehmen, den Ausgleich sanft nachfuehren, ausserhalb einer Datei abschalten.
// Runs in the main loop: take over the result of the measurement, follow the correction gently, switch off outside of a file.

void loudWatch() {
    if (loudDone && !loudBusy) {
        loudDone = false;
        if (loudResultOk) {
            loudAdd(loudJobKey, loudResultDb10);
            logLine("[LOUD] " + loudJobPath + ": level " + String(loudResultRms, 1) + " dBFS, peak " + String(loudResultPeak, 1) + " dBFS, gain " + String(loudResultDb10 / 10.0f, 1) + " dB");
            if (loudJobKey == loudCurKey && cfg.loudNorm) {
                fileGainTargetDb = loudResultDb10 / 10.0f;
                fileGainKnown = true;
                fileGainOn = true;
            }
        } else {
            logLine("[LOUD] " + loudJobPath + ": not measurable");
        }
    }
    if (!loudBusy && !loudDone && loudPend) {
        loudPend = false;
        loudStartJob(loudPendPath, loudPendSd, loudPendKey);
    }
    bool fileNow = nowKind == "file" && playState == PS_PLAYING;
    if (!fileNow || !cfg.loudNorm) {
        if (fileGainOn) {
            fileGainOn = false;
            fileGainQ15 = 32768;
            fileGainCurDb = 0.0f;
        }
        return;
    }
    static unsigned long last = 0;
    if (millis() - last < 40) return;
    last = millis();
    float d = fileGainTargetDb - fileGainCurDb;
    if (fabsf(d) < 0.01f) return;
    if (d > 0.25f) d = 0.25f;
    if (d < -0.25f) d = -0.25f;
    fileGainCurDb += d;
    fileGainQ15 = loudQ15(fileGainCurDb);
}

// Ein- und Ausblenden einer MP3-Datei (nicht einer Ansage), die ohne Radio ueber den Audio-Weg laeuft. Die Dauer ist die Einstellung
// "Radio aus-/einblenden", bei kurzen Dateien hoechstens ein Viertel der geschaetzten Laenge.
// Fade-in and fade-out of an MP3 file (not of an announcement) that plays through the audio path without radio. The duration is the
// setting "Radio aus-/einblenden", for short files at most a quarter of the estimated length.

int fileFadeMs = 0;
int fileOutMs = 0;
bool fileFadeOutDone = false;

void fileFadePrepare(const String& path, bool sd) {
    fileFadeOutDone = false;
    fileFadeMs = 0;
    fileOutMs = 0;
    if ((cfg.fadeMs <= 0 && cfg.fileOutMs <= 0) || !audio) return;
    File f = sd ? SD.open(path.c_str(), FILE_READ) : LittleFS.open(path, FILE_READ);
    size_t size = f ? f.size() : 0;
    if (f) f.close();
    int ms = cfg.fadeMs, outMs = cfg.fileOutMs;
    if (size > 0) {
        int cap = (int)(size / 16) / 4;
        if (cap < 80) cap = 80;
        if (ms > cap) ms = cap;
        if (outMs > cap) outMs = cap;
    }
    fileFadeMs = ms;
    fileOutMs = outMs;
    if (fileFadeMs > 0) {
        audio->setVolume(0);
        volRamp.on = false;
        volRamp.now = 0;
    }
}

void fileFadeStart() {
    if (fileFadeMs > 0 && audio) volRampTo(currentVolume * VOL_FINE, fileFadeMs);
}

void fileFadeWatch() {
    if (fileOutMs <= 0 || fileFadeOutDone || !audio || playState != PS_PLAYING || nowKind != "file") return;
    if (millis() - playStartMillis < 300) return;
    uint32_t size = audio->getFileSize();
    uint32_t pos = audio->getAudioFilePosition();
    uint32_t bitrate = audio->getBitRate();
    if (size == 0 || bitrate < 8000) return;
    if (pos < size / 2) return;
    uint32_t bytesLeft = size > pos ? size - pos : 0;
    uint32_t remainMs = (uint32_t)((uint64_t)bytesLeft * 8000ULL / bitrate);
    if (remainMs <= (uint32_t)fileOutMs) {
        fileFadeOutDone = true;
        volRampTo(0, remainMs > 60 ? (int)remainMs : 60);
    }
}

static void startFileImpl(String name, bool keepMix) {
    FileRef r = resolveFile(name);
    if (!r.ok) {
        failPlayback(String(r.sd && !sdReady ? "SD card not available: " : "File not found: ") + r.path);
        return;
    }
    String path = r.path;
    if (keepMix) {   // laufende Mischspur und Ausgabe bleiben / the running mix track and the output stay
        silenceCarrier = false;
        titleBoostEnd();
    } else {
        stopPlayback();
    }
    lastError = "";
    ensureAudio();
    fileFadePrepare(path, r.sd);
    fs::FS& useFs = r.sd ? (fs::FS&)SD : (fs::FS&)LittleFS;
    if (keepMix ? audio->connecttoFSkeep(useFs, path.c_str()) : audio->connecttoFS(useFs, path.c_str())) {
        fileFadeStart();
        loudBegin(path, r.sd);
        playStartMillis = millis();
        playState = PS_PLAYING;
        nowKind = "file";
        nowFile = r.shown;
        logLine("[PLAY] file " + (r.sd ? "sd:" : String()) + path);
        publishStatus(true);
    } else {
        failPlayback("Cannot play file " + path);
    }
}

void startFile(String name) {
    startFileImpl(name, false);
}

void startUrl(const String& url) {
    resumeUrl = "";
    if (!url.startsWith("http://") && !url.startsWith("https://")) {
        failPlayback("URL must start with http:// or https://");
        return;
    }
    if (WiFi.status() != WL_CONNECTED) {
        failPlayback("No WiFi connection");
        return;
    }
    stopPlayback();
    lastError = "";
    playState = PS_LOADING;
    loadStartMillis = millis();
    publishStatus(true);
    ensureAudio();
    if (audio->connecttohost(url.c_str())) {
        playStartMillis = millis();
        playState = PS_PLAYING;
        streamUrl = url;
        streamActive = true;
        streamWaitingReady = true;
        streamWaitSince = millis();
        streamLastFill = 0;
        nowKind = "radio";
        agcResetReq = true;
        nowName = "";
        nowTitle = "";
        nowGenre = "";
        nowDesc = "";
        nowWeb = "";
        nowLogo = "";
        nowHost = "";
        nowBitrate = 0;
        titleQn = 0;
        titleBoost = false;
        logLine("[PLAY] url " + url);
        publishStatus(true);
    } else {
        failPlayback("Cannot open URL");
    }
}

// Laedt den Sprachtext von VoiceRSS als MP3 nach TTS_FILE. VoiceRSS meldet Fehler (falscher Schluessel, Limit) als Text
// "ERROR: ..." mit HTTP 200, deshalb wird der Dateianfang geprueft.

// Downloads the speech from VoiceRSS as MP3 to TTS_FILE. VoiceRSS reports errors (wrong key, limit) as text
// "ERROR: ..." with HTTP 200, so the start of the file is checked.

bool downloadSpeech(const String& url, String& errorOut) {
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;

    // HTTP/1.0 vermeidet "chunked"-Antworten; so laesst sich die Datei selbst lesen, mit Zeitlimit und Watchdog.
    // HTTP/1.0 avoids "chunked" responses; this way the file can be read by hand, with a deadline and the watchdog.

    http.useHTTP10(true);
    http.setTimeout(TTS_HTTP_TIMEOUT_MS);
    http.setConnectTimeout(TTS_HTTP_TIMEOUT_MS);
    if (!http.begin(client, url)) {
        errorOut = "HTTP begin failed";
        return false;
    }
    esp_task_wdt_reset();
    int code = http.GET();
    esp_task_wdt_reset();
    if (code != HTTP_CODE_OK) {
        errorOut = "VoiceRSS HTTP " + String(code) + (code < 0 ? " (" + http.errorToString(code) + ")" : "");
        http.end();
        return false;
    }
    LittleFS.remove(TTS_FILE);
    File f = LittleFS.open(TTS_FILE, FILE_WRITE);
    if (!f) {
        errorOut = "Cannot write " TTS_FILE;
        http.end();
        return false;
    }
    int total = http.getSize();
    NetworkClient* stream = http.getStreamPtr();
    // Der Puffer liegt auf dem Heap: der Stapel der Hauptschleife wird beim TLS-Verbindungsaufbau schon stark gebraucht.
    // The buffer lives on the heap: the stack of the main loop is already heavily used during the TLS handshake.

    uint8_t* buf = (uint8_t*)malloc(1024);
    if (!buf) {
        errorOut = "Out of memory";
        f.close();
        http.end();
        return false;
    }
    size_t written = 0;
    unsigned long start = millis();
    unsigned long lastData = millis();
    bool ok = true;
    while (http.connected() || stream->available() > 0) {
        esp_task_wdt_reset();
        int avail = stream->available();
        if (avail > 0) {
            int n = stream->readBytes(buf, avail > 1024 ? 1024 : avail);
            if (n <= 0) continue;
            if (f.write(buf, n) != (size_t)n) {
                errorOut = "Flash full or write error";
                ok = false;
                break;
            }
            written += n;
            lastData = millis();
            if (written > TTS_MAX_BYTES) {
                errorOut = "Response too large";
                ok = false;
                break;
            }
            if (total >= 0 && written >= (size_t)total) break;
        } else {
            if (total >= 0 && written >= (size_t)total) break;
            if (millis() - lastData > TTS_HTTP_TIMEOUT_MS) {
                errorOut = "Download stalled";
                ok = false;
                break;
            }
            delay(5);
        }
        if (millis() - start > TTS_DEADLINE_MS) {
            errorOut = "Download too slow";
            ok = false;
            break;
        }
    }
    free(buf);
    f.close();
    http.end();
    esp_task_wdt_reset();

    // Geladene und angekuendigte Groesse ins Log: zeigt, ob eine Ansage unvollstaendig ankam (-1 = ohne Angabe).
    // Downloaded and announced size to the log: shows whether an announcement arrived incomplete (-1 = not stated).

    logLine("[VOICERSS] downloaded " + String((unsigned)written) + " of " + String(total) + " bytes" + (total >= 0 && written < (size_t)total ? " - INCOMPLETE" : ""));
    if (!ok) return false;
    if (written == 0) {
        errorOut = "Empty response";
        return false;
    }
    File r = LittleFS.open(TTS_FILE, FILE_READ);
    char head[96];
    size_t n = r ? r.readBytes(head, sizeof(head) - 1) : 0;
    if (r) r.close();
    head[n] = 0;
    if (n >= 5 && strncmp(head, "ERROR", 5) == 0) {
        errorOut = String(head);
        errorOut.trim();
        return false;
    }
    return true;
}

// Baut die Anfrage-URL fuer VoiceRSS aus Text, Sprache, Stimme und Geschwindigkeit.
// Builds the request URL for VoiceRSS from text, language, voice and rate.

String buildSpeechUrl(const Pending& p) {
    String lang = p.lang.length() > 0 ? p.lang : cfg.vlang;
    String voice = p.voice.length() > 0 ? p.voice : cfg.vvoice;
    int rate = p.rate != 99 ? p.rate : cfg.vrate;
    if (rate < -10) rate = -10;
    if (rate > 10) rate = 10;
    String url = "https://api.voicerss.org/?key=" + urlEncode(cfg.vkey) + "&hl=" + urlEncode(lang) + "&r=" + String(rate) +
                 "&c=MP3&f=" + urlEncode(cfg.vfmt) + "&src=" + urlEncode(p.text);
    if (voice.length() > 0) url += "&v=" + urlEncode(voice);
    logLine("[VOICERSS] free heap " + String(ESP.getFreeHeap()) + ", request lang=" + lang + " voice=" + voice + " chars=" + String(p.text.length()));
    return url;
}

// Gespeicherte Ansagen und Zwischenspeicher: Eine einmal von VoiceRSS geholte Sprachdatei kann lokal liegen und wird dann ohne VoiceRSS-Anfrage gespielt.
// Der Dateiname besteht aus einem Hinweis auf den Text und einer Pruefsumme ueber Text, Sprache, Stimme, Tempo und Format
// (zum Beispiel Achtung_auf_Gleis_3_3fa9c2e1.mp3). Gesucht wird in dieser Reihenfolge: gespeicherte Texte auf der SD-Karte (/ansagen),
// gespeicherte Texte im Flash (im Ordner der MP3-Dateien) und, wenn eingeschaltet, der Zwischenspeicher der SD-Karte (/tts).
// Saved announcements and cache: a speech file fetched once from VoiceRSS can be kept locally and is then played without a VoiceRSS request.
// The file name consists of a hint about the text and a checksum over text, language, voice, rate and format
// (for example Achtung_auf_Gleis_3_3fa9c2e1.mp3). The search order is: saved texts on the SD card (/ansagen), saved texts in flash
// (in the folder of the MP3 files) and, if switched on, the cache of the SD card (/tts).

#define TTS_CACHE_DIR "/tts"
#define TTS_CACHE_MAX 500
#define TTS_SAVE_DIR "/ansagen"
#define TTS_FLASH_SUB "ansagen"   // Unterordner im Flash: /mp3/ansagen / subfolder in flash: /mp3/ansagen
#define TTS_FLASH_RESERVE 65536UL

static String ttsBase(const Pending& p) {
    String lang = p.lang.length() > 0 ? p.lang : cfg.vlang;
    String voice = p.voice.length() > 0 ? p.voice : cfg.vvoice;
    int rate = p.rate != 99 ? p.rate : cfg.vrate;
    if (rate < -10) rate = -10;
    if (rate > 10) rate = 10;
    String key = lang + "|" + voice + "|" + String(rate) + "|" + cfg.vfmt + "|" + p.text;
    uint32_t h = 2166136261UL;
    for (size_t i = 0; i < key.length(); i++) {
        h ^= (uint8_t)key[i];
        h *= 16777619UL;
    }
    char hex[9];
    snprintf(hex, sizeof(hex), "%08x", (unsigned)h);
    String hint = sdCleanName(p.text.substring(0, 60), false);
    hint.replace(".", "");
    if (hint.length() > 40) hint = hint.substring(0, 40);
    while (hint.endsWith("_") || hint.endsWith("-")) hint.remove(hint.length() - 1);
    while (hint.startsWith("_") || hint.startsWith("-")) hint.remove(0, 1);
    if (hint.isEmpty()) hint = "speech";
    return hint + "_" + String(hex);
}

static String ttsName(const Pending& p) {
    return ttsBase(p) + ".mp3";
}

// Effektwerte im Dateinamen: _halle40_b3_t-2 (Effekt mit Anteil, Bass, Hoehen); ohne Effekt und ohne Klangregler bleibt der Name ohne Zusatz.
// Effect values in the file name: _halle40_b3_t-2 (effect with amount, bass, treble); without effect and tone control the name has no addition.

static const char* const FX_NAMES[] = {"aus", "zimmer", "halle", "kirche", "echo"};

static String ttsFxSuffix(const FxParams& f) {
    if (f.mode == 0 && f.bass == 0 && f.treble == 0 && f.pan == 0) return "";
    String s = String("_") + FX_NAMES[f.mode];
    if (f.mode != 0) s += String(f.wet);
    if (f.bass != 0) s += "_b" + String(f.bass);
    if (f.treble != 0) s += "_t" + String(f.treble);
    if (f.pan >= 1 && f.pan <= 3) s += String("_w") + String("lrp"[f.pan - 1]) + String(f.panDs);
    return s;
}

static FxParams ttsFxParse(const String& suf) {
    FxParams f{0, 0, 0, 0};
    int i = 0;
    while (i < (int)suf.length()) {
        int e = suf.indexOf('_', i + 1);
        if (e < 0) e = suf.length();
        String tok = suf.substring(i + 1, e);
        i = e;
        if (tok.length() >= 2 && tok[0] == 'b' && (isdigit(tok[1]) || tok[1] == '-')) {
            f.bass = constrain(tok.substring(1).toInt(), -12, 12);
        } else if (tok.length() >= 2 && tok[0] == 't' && (isdigit(tok[1]) || tok[1] == '-')) {
            f.treble = constrain(tok.substring(1).toInt(), -12, 12);
        } else if (tok.length() >= 3 && tok[0] == 'w' && (tok[1] == 'l' || tok[1] == 'r' || tok[1] == 'p') && isdigit(tok[2])) {
            f.pan = tok[1] == 'l' ? 1 : (tok[1] == 'r' ? 2 : 3);
            f.panDs = constrain(tok.substring(2).toInt(), 5, 200);
        } else {
            for (int m = 0; m < 5; m++) {
                String n = FX_NAMES[m];
                if (tok.startsWith(n)) {
                    f.mode = m;
                    f.wet = constrain(tok.substring(n.length()).toInt(), 0, 100);
                    break;
                }
            }
        }
    }
    return f;
}

static void ttsSaveFail(const String& de, const String& logEn) {
    ttsSaveErr = de;
    ttsSaveErrN++;
    logLine("[VOICERSS] " + logEn);
}

// Die Effektwerte, die ein jetzt gespeicherter Text bekommt: die aktuellen Einstellungen, ohne Effekt bei fx=0.
// The effect values a text saved now gets: the current settings, without effect for fx=0.

static FxParams fxGlobalParams() {
    return FxParams{cfg.fxMode, cfg.fxWet, cfg.eqBass, cfg.eqTreble, cfg.panMode, cfg.panDs};
}

// Effektwerte fuer Dateien: wie die allgemeinen, aber ohne Hall und Echo (zu rechenintensiv, vor allem mit zwei Spuren); Klangregler und Wandern gelten.
// Effect values for files: like the general ones, but without reverb and echo (too computing-intensive, especially with two tracks); tone control and sweep apply.

static FxParams fxFileParams() {
    FxParams f = fxGlobalParams();
    f.mode = 0;
    f.wet = 0;
    return f;
}

// Effektwerte einer Datei mit den Werten des Aufrufs (pan, pansec) statt der allgemeinen Stereo-Einstellung.
// Effect values of a file with the values of the call (pan, pansec) instead of the general stereo setting.

// Effektwerte aus dem Namen einer gespeicherten Ansage (Name_<8 Zeichen Pruefsumme>_halle40_b3.mp3); false, wenn der Name keine Effektangaben hat.
// Effect values from the name of a saved announcement (Name_<8 characters checksum>_halle40_b3.mp3); false if the name has no effect values.

static bool fileNameFx(const String& name, FxParams& out) {
    String n = name.substring(name.lastIndexOf('/') + 1);
    String l = n;
    l.toLowerCase();
    if (!l.endsWith(".mp3")) return false;
    n = n.substring(0, n.length() - 4);
    for (int i = (int)n.length() - 9; i >= 0; i--) {
        if (n[i] != '_') continue;
        bool hex = true;
        for (int k = 1; k <= 8; k++) {
            if (!isxdigit((unsigned char)n[i + k])) hex = false;
        }
        if (!hex || (i + 9 < (int)n.length() && n[i + 9] != '_')) continue;
        String suf = n.substring(i + 9);
        if (suf.isEmpty()) return false;
        out = ttsFxParse(suf);
        return true;
    }
    return false;
}

static FxParams fxFileParamsFor(const Pending& p) {
    FxParams f = fxFileParams();
    FxParams nm{0, 0, 0, 0};
    if (fileNameFx(p.text, nm)) f = nm;
    if (p.pan >= 0) f.pan = p.pan;
    if (p.panDs >= 0) f.panDs = p.panDs;
    return f;
}

static FxParams ttsFxCurrent(const Pending& p) {
    return p.noFx ? FxParams{0, 0, 0, 0} : fxGlobalParams();
}

// Stellt die Effekt-Instanz der Ansagen auf die Werte der naechsten Ansage ein.
// Sets the effect instance of the announcements to the values of the next announcement.

static void annSetParams(const FxParams& f) {
    annFx.mode = f.mode;
    annFx.wet = f.wet;
    annFx.bass = f.bass;
    annFx.treble = f.treble;
    annFx.pan = f.pan;
    annFx.panDs = f.panDs;
    annFx.flush();
}

// Stellt die Effekt-Instanz der Hintergrundspur ein: Hall und Echo bleiben aus (zu rechenintensiv), Wandern und Klangregler gelten.
// Sets the effect instance of the background track: reverb and echo stay off (too computing-intensive), sweep and tone control apply.

static void layerSetParams(const FxParams& f) {
    layerFx.mode = 0;
    layerFx.wet = 0;
    layerFx.bass = f.bass;
    layerFx.treble = f.treble;
    layerFx.pan = f.pan;
    layerFx.panDs = f.panDs;
    layerFx.flush();
}

static bool ttsCacheOn() {
    return cfg.ttsCache && sdReady;
}

static bool ttsSdHas(const String& path) {
    if (!sdReady) return false;
    if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(2000)) != pdTRUE) return false;
    bool ok = SD.exists(path.c_str());
    xSemaphoreGive(sdMutex);
    return ok;
}

// Fundort einer Sprachdatei: 0 = nirgends, 1 = gespeichert auf der Karte, 2 = gespeichert im Flash, 3 = Zwischenspeicher der Karte.
// Location of a speech file: 0 = nowhere, 1 = saved on the card, 2 = saved in flash, 3 = cache of the card.

// Sucht eine gespeicherte Datei mit dem Namensanfang base: base.mp3 oder base_<Effektangaben>.mp3; liefert den ganzen Namen oder leer.
// Looks for a saved file starting with the name base: base.mp3 or base_<effect values>.mp3; returns the whole name or empty.

// Mit want (Effektzusatz, zum Beispiel "_halle40") zaehlt nur genau diese Datei; ohne want die erste passende.
// With want (effect part, for example "_halle40") only exactly this file counts; without want the first matching one.

static String ttsFindSaved(bool sd, const String& dir, const String& base, const String* want = nullptr) {
    String found;
    if (sd) {
        if (!sdReady) return "";
        if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(2000)) != pdTRUE) return "";
    } else if (!fsReady) {
        return "";
    }
    File d = sd ? SD.open(dir.c_str()) : LittleFS.open(dir);
    if (d && d.isDirectory()) {
        File e = d.openNextFile();
        while (e) {
            String n = String(e.name());
            n = n.substring(n.lastIndexOf('/') + 1);
            e.close();
            String l = n;
            l.toLowerCase();
            if (n.startsWith(base) && l.endsWith(".mp3") && n.length() > base.length() && (n[base.length()] == '.' || n[base.length()] == '_')) {
                String w = base;
                if (want) w += *want;
                w += ".mp3";
                if (!want || l == w || n == w) {
                    found = n;
                    break;
                }
            }
            esp_task_wdt_reset();
            e = d.openNextFile();
        }
    }
    if (d) d.close();
    if (sd) xSemaphoreGive(sdMutex);
    return found;
}

// Kleiner Zwischenspeicher im PSRAM fuer Geraete ohne SD-Zwischenspeicher: die zuletzt gespielten Ansagen (MP3 ohne Effekt), die laengst nicht gespielte faellt zuerst heraus.
// Er geht beim Neustart verloren und beschreibt den Flash nicht.
// Small cache in PSRAM for devices without an SD cache: the most recently played announcements (MP3 without effect); the one not played for longest is dropped first.
// It is lost on restart and does not write to flash.

#define RAM_TTS_N 8
#define RAM_TTS_BYTES 300000
#define RAM_TTS_ONE 80000
#define RAM_TTS_KEEP_FREE 256000

struct RamTts {
    String name;
    uint8_t* data = nullptr;
    size_t len = 0;
    uint32_t used = 0;
};
static RamTts ramTts[RAM_TTS_N];
static uint32_t ramTtsTick = 0;

static SemaphoreHandle_t ramTtsLock() {
    static SemaphoreHandle_t m = xSemaphoreCreateMutex();
    return m;
}

static bool ramTtsHas(const String& name) {
    bool r = false;
    if (xSemaphoreTake(ramTtsLock(), pdMS_TO_TICKS(500)) != pdTRUE) return false;
    for (int i = 0; i < RAM_TTS_N; i++) {
        if (ramTts[i].data && ramTts[i].name == name) r = true;
    }
    xSemaphoreGive(ramTtsLock());
    return r;
}

// Legt die geladene Sprachdatei (TTS_FILE im Flash) in den PSRAM.
// Puts the loaded speech file (TTS_FILE in flash) into PSRAM.

static void ramTtsStore(const String& name) {
    if (!fsReady) return;
    File src = LittleFS.open(TTS_FILE, FILE_READ);
    if (!src) return;
    size_t len = src.size();
    if (len == 0 || len > RAM_TTS_ONE || heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < len + RAM_TTS_KEEP_FREE) {
        src.close();
        return;
    }
    uint8_t* buf = (uint8_t*)heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        src.close();
        return;
    }
    size_t got = src.read(buf, len);
    src.close();
    if (got != len || xSemaphoreTake(ramTtsLock(), pdMS_TO_TICKS(500)) != pdTRUE) {
        free(buf);
        return;
    }
    for (int i = 0; i < RAM_TTS_N; i++) {
        if (ramTts[i].data && ramTts[i].name == name) {   // schon da / already there
            xSemaphoreGive(ramTtsLock());
            free(buf);
            return;
        }
    }

    // Platz schaffen: Eintrag oder Gesamtgroesse zu viel, dann den am laengsten unbenutzten entfernen.
    // Make room: too many entries or too much in total, then remove the one unused for longest.

    for (;;) {
        int free_i = -1, old_i = -1;
        size_t total = 0;
        for (int i = 0; i < RAM_TTS_N; i++) {
            if (!ramTts[i].data) {
                if (free_i < 0) free_i = i;
                continue;
            }
            total += ramTts[i].len;
            if (old_i < 0 || ramTts[i].used < ramTts[old_i].used) old_i = i;
        }
        if (free_i >= 0 && total + len <= RAM_TTS_BYTES) {
            ramTts[free_i].name = name;
            ramTts[free_i].data = buf;
            ramTts[free_i].len = len;
            ramTts[free_i].used = ++ramTtsTick;
            break;
        }
        if (old_i < 0) {
            free(buf);
            break;
        }
        free(ramTts[old_i].data);
        ramTts[old_i].data = nullptr;
        ramTts[old_i].len = 0;
        ramTts[old_i].name = "";
    }
    xSemaphoreGive(ramTtsLock());
    logLine("[VOICERSS] stored in RAM cache " + name);
}

// Schreibt die Ansage aus dem PSRAM als TTS_FILE in den Flash.
// Writes the announcement from PSRAM as TTS_FILE to flash.

static bool ramTtsRestore(const String& name) {
    if (!fsReady || xSemaphoreTake(ramTtsLock(), pdMS_TO_TICKS(500)) != pdTRUE) return false;
    bool ok = false;
    for (int i = 0; i < RAM_TTS_N && !ok; i++) {
        if (!ramTts[i].data || ramTts[i].name != name) continue;
        LittleFS.remove(TTS_FILE);
        File dst = LittleFS.open(TTS_FILE, FILE_WRITE);
        if (dst) {
            size_t off = 0;
            ok = true;
            while (off < ramTts[i].len) {
                size_t n = ramTts[i].len - off > 1024 ? 1024 : ramTts[i].len - off;
                if (dst.write(ramTts[i].data + off, n) != n) {
                    ok = false;
                    break;
                }
                off += n;
            }
            dst.close();
        }
        if (ok) ramTts[i].used = ++ramTtsTick;
        else LittleFS.remove(TTS_FILE);
    }
    xSemaphoreGive(ramTtsLock());
    return ok;
}

static TtsLoc ttsLocate(const Pending& p) {
    TtsLoc r{0, "", ""};
    String base = ttsBase(p);
    String fdir = String(MP3_DIR) + "/" + TTS_FLASH_SUB;
    String want = ttsFxSuffix(ttsFxCurrent(p));

    // Erst die Datei mit den aktuellen Effektwerten, sonst eine mit anderen Werten (aelter gespeichert).
    // First the file with the current effect values, otherwise one with other values (saved earlier).

    for (int pass = 0; pass < 2; pass++) {
        const String* w = pass == 0 ? &want : nullptr;
        String n = ttsFindSaved(true, TTS_SAVE_DIR, base, w);
        if (!n.isEmpty()) return TtsLoc{1, String(TTS_SAVE_DIR) + "/" + n, n.substring(base.length(), n.length() - 4)};
        n = ttsFindSaved(false, fdir, base, w);
        if (!n.isEmpty()) return TtsLoc{2, fdir + "/" + n, n.substring(base.length(), n.length() - 4)};

        // Aeltere Texte liegen noch im Ordner der MP3-Dateien selbst.
        // Older texts still lie in the folder of the MP3 files itself.

        n = ttsFindSaved(false, MP3_DIR, base, w);
        if (!n.isEmpty()) return TtsLoc{2, String(MP3_DIR) + "/" + n, n.substring(base.length(), n.length() - 4)};
    }
    if (cfg.ttsCache) {
        String c = String(TTS_CACHE_DIR) + "/" + ttsName(p);
        if (ttsSdHas(c)) return TtsLoc{3, c, ""};
    }
    if (!ttsCacheOn() && ramTtsHas(ttsName(p))) return TtsLoc{4, ttsName(p), ""};
    return r;
}

// Kopiert eine Datei zwischen Flash und Karte; bei der Karte haelt der Aufrufer die Sperre.
// Copies a file between flash and card; for the card the caller holds the lock.

static size_t ttsCopy(File& src, File& dst) {
    uint8_t* buf = (uint8_t*)malloc(1024);
    if (!buf) return 0;
    size_t total = 0;
    while (src.available()) {
        int n = src.read(buf, 1024);
        if (n <= 0) break;
        if (dst.write(buf, n) != (size_t)n) {
            total = 0;
            break;
        }
        total += n;
        esp_task_wdt_reset();
    }
    free(buf);
    return total;
}

static bool ttsRestore(const TtsLoc& loc) {
    if (loc.kind == 4) {
        if (!ramTtsRestore(loc.path)) return false;
        logLine("[VOICERSS] from RAM cache " + loc.path);
        return true;
    }
    bool sd = loc.kind == 1 || loc.kind == 3;
    if (sd && xSemaphoreTake(sdMutex, pdMS_TO_TICKS(3000)) != pdTRUE) return false;
    size_t n = 0;
    File src = sd ? SD.open(loc.path.c_str(), FILE_READ) : LittleFS.open(loc.path, FILE_READ);
    if (src) {
        LittleFS.remove(TTS_FILE);
        File dst = LittleFS.open(TTS_FILE, FILE_WRITE);
        if (dst) {
            n = ttsCopy(src, dst);
            dst.close();
        }
        src.close();
    }
    if (sd) xSemaphoreGive(sdMutex);
    if (n == 0) {
        LittleFS.remove(TTS_FILE);
        return false;
    }
    const char* from = loc.kind == 1 ? "saved text on SD card" : (loc.kind == 2 ? "saved text in flash" : "cache");
    logLine("[VOICERSS] from " + String(from) + " " + loc.path.substring(loc.path.lastIndexOf('/') + 1));
    return true;
}

// Haelt hoechstens TTS_CACHE_MAX Dateien: die aeltesten (nach Schreibzeit) werden geloescht; der Aufrufer haelt die Sperre.
// Keeps at most TTS_CACHE_MAX files: the oldest ones (by write time) are deleted; the caller holds the lock.

static void ttsCachePrune() {
    struct Ent {
        String name;
        time_t t;
    };
    std::vector<Ent> list;
    File d = SD.open(TTS_CACHE_DIR);
    if (!d || !d.isDirectory()) {
        if (d) d.close();
        return;
    }
    File e = d.openNextFile();
    while (e && list.size() < 2000) {
        if (!e.isDirectory()) {
            String n = String(e.name());
            list.push_back(Ent{n.substring(n.lastIndexOf('/') + 1), e.getLastWrite()});
        }
        e.close();
        esp_task_wdt_reset();
        e = d.openNextFile();
    }
    if (e) e.close();
    d.close();
    if ((int)list.size() <= TTS_CACHE_MAX) return;
    std::sort(list.begin(), list.end(), [](const Ent& a, const Ent& b) { return a.t < b.t; });
    int drop = (int)list.size() - TTS_CACHE_MAX;
    for (int i = 0; i < drop; i++) {
        SD.remove((String(TTS_CACHE_DIR) + "/" + list[i].name).c_str());
        esp_task_wdt_reset();
    }
    logLine("[VOICERSS] cache pruned, " + String(drop) + " old files removed");
}

// Legt TTS_FILE auf der Karte ab: im Zwischenspeicher (dir = /tts) oder als gespeicherten Text (dir = /ansagen).
// Stores TTS_FILE on the card: in the cache (dir = /tts) or as a saved text (dir = /ansagen).

static bool ttsStoreSd(const String& dir, const String& name, bool prune) {
    if (!sdReady) return false;
    String path = dir + "/" + name;
    if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(3000)) != pdTRUE) return false;
    bool ok = false;
    File src = LittleFS.open(TTS_FILE, FILE_READ);
    if (src) {
        if (!SD.exists(dir.c_str())) SD.mkdir(dir.c_str());
        SD.remove(path.c_str());
        File dst = SD.open(path.c_str(), FILE_WRITE);
        size_t n = 0;
        if (dst) {
            n = ttsCopy(src, dst);
            dst.close();
        }
        if (n == 0) {
            SD.remove(path.c_str());
        } else {
            ok = true;
            if (prune) ttsCachePrune();
        }
        src.close();
    }
    xSemaphoreGive(sdMutex);
    return ok;
}

static void ttsCacheStore(const Pending& p) {
    if (!ttsCacheOn()) return;
    String name = ttsName(p);
    if (ttsStoreSd(TTS_CACHE_DIR, name, true)) logLine("[VOICERSS] stored in cache " + name);
    else logLine("[VOICERSS] could not store in cache");
}

// Speichert den Text dauerhaft: bevorzugt auf der SD-Karte, sonst im Flash (Unterordner ansagen der MP3-Dateien, sichtbar im Tab MP3 (Flash)).
// Saves the text permanently: preferably on the SD card, otherwise in flash (subfolder ansagen of the MP3 files, visible in the MP3 (Flash) tab).

static void ttsSaveText(const Pending& p, const FxParams& fxp) {
    String name = ttsBase(p) + ttsFxSuffix(fxp) + ".mp3";
    if (sdReady) {
        if (ttsStoreSd(TTS_SAVE_DIR, name, false)) logLine("[VOICERSS] text saved on SD card " + name);
        else ttsSaveFail("Text konnte nicht auf der SD-Karte gespeichert werden", "text could not be saved on SD card");
        return;
    }
    if (!fsReady) {
        ttsSaveFail("Text nicht gespeichert: kein Speicher verf\xC3\xBCgbar", "text not saved: no storage");
        return;
    }
    File src = LittleFS.open(TTS_FILE, FILE_READ);
    if (!src) return;
    size_t size = src.size();
    size_t freeB = LittleFS.totalBytes() - LittleFS.usedBytes();
    if (freeB < size + TTS_FLASH_RESERVE) {
        src.close();
        ttsSaveFail("Text nicht gespeichert: Flash voll (mindestens 64 KB m\xC3\xBCssen frei bleiben)", "text not saved: flash is full (at least 64 KB must stay free)");
        return;
    }
    String fdir = String(MP3_DIR) + "/" + TTS_FLASH_SUB;
    if (!LittleFS.exists(fdir)) LittleFS.mkdir(fdir);
    String path = fdir + "/" + name;
    LittleFS.remove(path);
    File dst = LittleFS.open(path, FILE_WRITE);
    size_t n = 0;
    if (dst) {
        n = ttsCopy(src, dst);
        dst.close();
    }
    src.close();
    if (n == 0) {
        LittleFS.remove(path);
        ttsSaveFail("Text konnte nicht im Flash gespeichert werden", "text could not be saved in flash");
    } else {
        logLine("[VOICERSS] text saved in flash " + name);
    }
}

// Anzahl und Groesse der Dateien im Zwischenspeicher; mit clear werden sie geloescht (Rueckgabe: Anzahl vorher).
// Number and size of the files in the cache; with clear they are deleted (returns the number before).

int ttsCacheInfo(uint32_t& bytes, bool clear) {
    bytes = 0;
    if (!sdReady) return 0;
    if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(3000)) != pdTRUE) return 0;
    int count = 0;
    std::vector<String> names;
    File d = SD.open(TTS_CACHE_DIR);
    if (d && d.isDirectory()) {
        File e = d.openNextFile();
        while (e) {
            if (!e.isDirectory()) {
                String n = String(e.name());
                names.push_back(n.substring(n.lastIndexOf('/') + 1));
                bytes += (uint32_t)e.size();
                count++;
            }
            e.close();
            esp_task_wdt_reset();
            e = d.openNextFile();
        }
    }
    if (d) d.close();
    if (clear) {
        for (size_t i = 0; i < names.size(); i++) {
            SD.remove((String(TTS_CACHE_DIR) + "/" + names[i]).c_str());
            esp_task_wdt_reset();
        }
    }
    xSemaphoreGive(sdMutex);
    return count;
}

// Wartet bis zum gewuenschten Startzeitpunkt, damit mehrere Geraete gleichzeitig beginnen; ohne NTP-Zeit oder
// bei mehr als AT_MAX_MS Abstand wird sofort gespielt.
// Waits until the requested start time so that several devices begin together; without NTP time or if it is
// more than AT_MAX_MS away the announcement plays right away.

static void waitForStart(uint64_t atMs) {
    const int64_t AT_MAX_MS = 8000;
    if (atMs == 0 || !timeIsValid()) return;
    for (;;) {
        struct timeval tv;
        gettimeofday(&tv, nullptr);
        int64_t left = (int64_t)atMs - ((int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000);
        if (left <= 0 || left > AT_MAX_MS) return;
        esp_task_wdt_reset();
        delay(left > 5 ? 5 : (uint32_t)left);
    }
}

// Holt die Sprachdatei nach TTS_FILE: von lokal gespeicherten Texten oder dem Zwischenspeicher, sonst von VoiceRSS.
// Mit p.save wird der Text danach dauerhaft gespeichert, sonst (Zwischenspeicher an) im Zwischenspeicher abgelegt.
// Fetches the speech file into TTS_FILE: from locally saved texts or the cache, otherwise from VoiceRSS.
// With p.save the text is then saved permanently, otherwise (cache on) stored in the cache.

static bool fetchSpeech(const Pending& p, String& err) {
    TtsLoc loc = ttsLocate(p);
    bool got = loc.kind != 0 && ttsRestore(loc);
    // Die Ansage spielt immer mit den aktuellen Effektwerten, auch wenn die gefundene Datei mit anderen gespeichert wurde.
    // The announcement always plays with the current effect values, even if the file found was saved with other ones.
    FxParams use = fxGlobalParams();
    if (!got) {
        if (cfg.vkey.isEmpty()) {
            err = "VoiceRSS API key is not set";
            return false;
        }
        if (WiFi.status() != WL_CONNECTED) {
            err = "No WiFi connection";
            return false;
        }
        if (cfg.ttsCache || p.save) logLine("[VOICERSS] not stored locally, fetching from VoiceRSS");
        if (!downloadSpeech(buildSpeechUrl(p), err)) return false;
    }
    if (p.save) {
        // Neu speichern, wenn der Text noch nicht gespeichert ist oder nur mit anderen Effektwerten; die alte Datei bleibt, es entsteht eine neue.
        // Save again if the text is not saved yet or only with other effect values; the old file stays, a new one is created.

        FxParams cur = ttsFxCurrent(p);
        String curSuffix = ttsFxSuffix(cur);
        bool inPlace = loc.kind != 2 || loc.path.startsWith(String(MP3_DIR) + "/" + TTS_FLASH_SUB + "/");   // Texte im alten Ordner wandern in den Unterordner / texts in the old folder move to the subfolder
        if (!(got && loc.kind <= 2 && loc.suffix == curSuffix && inPlace)) {
            ttsSaveText(p, cur);
        }
        use = cur;
    } else if (!got) {
        ttsCacheStore(p);
        if (!ttsCacheOn()) ramTtsStore(ttsName(p));
    }

    // fx=0: die Ansage laeuft ohne Effekt, auch wenn der Text mit Effekt gespeichert ist.
    // fx=0: the announcement plays without effect, even if the text is saved with an effect.

    if (p.noFx) use = FxParams{0, 0, 0, 0};
    speechFrom = got ? (loc.kind == 1 ? "sd" : (loc.kind == 2 ? "flash" : (loc.kind == 4 ? "ram" : "cache"))) : "voicerss";
    speechSeq++;
    logLine("[VOICERSS] announcement effect: " + String(use.mode ? FX_NAMES[use.mode] : "off") + (use.mode ? " " + String(use.wet) + " %" : "") + (use.bass || use.treble ? ", bass " + String(use.bass) + ", treble " + String(use.treble) : "") + (use.pan ? ", sweep " + String(use.pan) + " " + String(use.panDs / 10.0, 1) + " s" : "") + (p.noFx ? " (fx=0)" : ""));
    annSetParams(use);
    waitForStart(p.atMs);
    return true;
}

// Mischer: Eine Ansage oder MP3-Datei wird in einem eigenen Task dekodiert und im Audio-Task zum laufenden Webradio addiert.
// Das Radio laeuft ohne Unterbrechung weiter und ist waehrenddessen leiser (Ducking).
// Es gibt zwei Mischspuren: Spur 0 traegt eine Datei der SD-Karte ueber dem Radio, Spur 1 eine Ansage (Flash-MP3 oder Sprechen).
// Kommt eine Ansage, senkt sich Spur 0 ab und spielt danach weiter.
// Mixer: an announcement or MP3 file is decoded in its own task and added to the running web radio in the audio task.
// The radio keeps playing without interruption and is quieter meanwhile (ducking).
// There are two mix tracks: track 0 carries a file of the SD card over the radio, track 1 an announcement (flash MP3 or speech).
// When an announcement comes, track 0 is lowered and continues afterwards.

#define MIX_RING_FRAMES 16384
#define MIX_RING_MASK (MIX_RING_FRAMES - 1)

MixTrack mixT[2];

bool mixAny() {
    return mixT[0].inUse || mixT[1].inUse;
}

// Lautstaerkekurve der Audio-Bibliothek (VOLUME_MAX Stufen, -60 bis 0 dB), damit Ansage und Radio gleich laut klingen.
// Volume curve of the audio library (VOLUME_MAX steps, -60 to 0 dB), so announcement and radio sound equally loud.

int32_t mixGainFor(int vol) {
    if (vol <= 0) return 0;
    float t = (float)vol / (float)VOLUME_MAX;
    if (t > 1.0f) t = 1.0f;
    float dB = -112.0f * t * t * t + 172.0f * t * t - 60.0f;
    if (dB < -60.0f) dB = -60.0f;
    if (dB > 0.0f) dB = 0.0f;
    return (int32_t)(powf(10.0f, dB / 20.0f) * 32768.0f);
}

// Addiert eine Mischspur (umgerechnet auf die Rate des Radios) zu den Samples des Audio-Tasks.
// Adds one mix track (converted to the rate of the radio) to the samples of the audio task.

static void mixAddTrack(MixTrack& m, int32_t* buf, int16_t words) {
    if (!m.active) return;
    m.inHook = true;
    int16_t* ring = m.ring;
    uint32_t srcRate = m.srcRate;
    uint32_t outRate = m.outRate;
    if (!m.active || !ring || srcRate == 0 || outRate == 0) {
        m.inHook = false;
        return;
    }
    uint32_t step = (uint32_t)(((uint64_t)srcRate << 16) / outRate);
    uint32_t rd = m.rd.load(std::memory_order_relaxed);
    uint32_t wr = m.wr.load(std::memory_order_acquire);
    uint32_t phase = m.phase;
    int32_t g = m.gainQ15;

    // Spur 0 liegt vor der Stumm-Verstaerkung im Hauptstrom; die Ansage-Spur bekommt sie hier, wenn sie stumm geschaltet werden darf.
    // Track 0 lies before the mute gain in the main stream; the announcement track gets it here if it may be muted.

    if (&m != &mixT[MIX_LAYER] && m.muteIt) g = (int32_t)(((int64_t)g * muteGainQ15) >> 15);
    int frames = words / 2;
    for (int i = 0; i < frames; i++) {
        if (wr - rd < 2) {
            wr = m.wr.load(std::memory_order_acquire);
            if (wr - rd < 2) {
                if (m.producerDone) m.drained = true;
                else {
                    if (m.underFrames == 0) m.firstUnderAt = millis();
                    m.underFrames = m.underFrames + (uint32_t)(frames - i);
                }
                break;
            }
        }
        const int16_t* a = ring + (rd & MIX_RING_MASK) * 2;
        const int16_t* b = ring + ((rd + 1) & MIX_RING_MASK) * 2;
        int32_t frac = (int32_t)((phase & 0xFFFF) >> 2);
        int32_t l = a[0] + (((int32_t)b[0] - a[0]) * frac >> 14);
        int32_t r = a[1] + (((int32_t)b[1] - a[1]) * frac >> 14);
        int64_t sl = (int64_t)buf[2 * i] + (int64_t)((l * g) << 1);
        int64_t sr = (int64_t)buf[2 * i + 1] + (int64_t)((r * g) << 1);
        if (sl > INT32_MAX) sl = INT32_MAX;
        if (sl < INT32_MIN) sl = INT32_MIN;
        if (sr > INT32_MAX) sr = INT32_MAX;
        if (sr < INT32_MIN) sr = INT32_MIN;
        buf[2 * i] = (int32_t)sl;
        buf[2 * i + 1] = (int32_t)sr;
        phase += step;
        rd += phase >> 16;
        phase &= 0xFFFF;
    }
    m.phase = phase;
    m.rd.store(rd, std::memory_order_release);
    m.inHook = false;
}

// Lautstaerke der Webradios angleichen (AGC): misst den Pegel des Radiotons vor der Lautstaerke, fuehrt die Verstaerkung langsam auf den
// Zielpegel nach (hoch in etwa 5 s, runter in etwa 1 s) und haelt die Spitzen unter -1 dBFS. Nur fuer Webradio; Ansagen und Dateien bleiben unveraendert.
// Level matching of the web radios (AGC): measures the level of the radio sound before the volume, follows the gain slowly to the target
// level (up in about 5 s, down in about 1 s) and keeps the peaks below -1 dBFS. Only for web radio; announcements and files stay unchanged.

#define AGC_MAX_GAIN_DB 12.0f
#define AGC_MIN_GAIN_DB -12.0f

void audio_process_raw_samples(int32_t* buf, int16_t words) {
    static float levelMs = 0.0f, peak = 0.0f, gainDb = 0.0f;
    static uint32_t lastUs = 0;
    if (!agcActive) {
        gainDb = 0.0f;
        return;
    }
    if (agcResetReq) {
        agcResetReq = false;
        levelMs = 0.0f;
        peak = 0.0f;
        gainDb = 0.0f;
        lastUs = 0;
    }
    uint32_t now = micros();
    float dt = lastUs ? (now - lastUs) / 1000000.0f : 0.0f;
    lastUs = now;
    if (dt > 0.25f) dt = 0.25f;
    int n = words / 2;
    if (n <= 0) return;
    int64_t sum = 0;
    int32_t pk = 0;
    for (int i = 0; i < words; i++) {
        int32_t s = buf[i] >> 16;
        sum += (int64_t)s * s;
        int32_t a = s < 0 ? -s : s;
        if (a > pk) pk = a;
    }
    float ms = (float)sum / (float)words / 1073741824.0f;
    float pkf = pk / 32768.0f;
    if (ms > 1.0e-6f) {
        if (levelMs <= 0.0f) levelMs = ms;
        else levelMs += (ms - levelMs) * (dt > 0.0f ? (dt / 3.0f > 1.0f ? 1.0f : dt / 3.0f) : 0.0f);
    }
    peak = pkf > peak ? pkf : peak * (1.0f - (dt / 4.0f > 1.0f ? 1.0f : dt / 4.0f));
    if (levelMs > 0.0f) {
        float target = (float)cfg.agcDb - 10.0f * log10f(levelMs);
        if (target > AGC_MAX_GAIN_DB) target = AGC_MAX_GAIN_DB;
        if (target < AGC_MIN_GAIN_DB) target = AGC_MIN_GAIN_DB;
        if (peak > 0.01f) {
            float lim = -1.0f - 20.0f * log10f(peak);
            if (target > lim) target = lim;
        }
        float tau = target < gainDb ? 1.0f : 5.0f;
        float k = dt / tau;
        if (k > 1.0f) k = 1.0f;
        gainDb += (target - gainDb) * k;
    }
    agcGainShown = gainDb;
    if (fabsf(gainDb) < 0.05f) return;
    int32_t g = (int32_t)(powf(10.0f, gainDb / 20.0f) * 65536.0f);
    for (int i = 0; i < words; i++) {
        int64_t v = ((int64_t)buf[i] * g) >> 16;
        if (v > INT32_MAX) v = INT32_MAX;
        if (v < INT32_MIN) v = INT32_MIN;
        buf[i] = (int32_t)v;
    }
}

// Laeuft in der Hauptschleife: schaltet den Ausgleich nur waehrend eines Webradios ein.
// Runs in the main loop: switches the matching on only while a web radio plays.

void agcWatch() {
    bool on = cfg.radioAgc && nowKind == "radio" && playState == PS_PLAYING;
    if (on != agcActive) {
        agcResetReq = true;
        agcActive = on;
        if (!on) agcGainShown = 0.0f;
    }
}

// Belegung des NVS-Speichers (Eintraege); steht in /api/status, damit ein volles NVS auffaellt.
// Usage of the NVS memory (entries); shown in /api/status so a full NVS gets noticed.

uint32_t nvsUsedEntries() {
    nvs_stats_t st;
    return nvs_get_stats(NULL, &st) == ESP_OK ? st.used_entries : 0;
}

uint32_t nvsFreeEntries() {
    nvs_stats_t st;
    return nvs_get_stats(NULL, &st) == ESP_OK ? st.free_entries : 0;
}

// Stumm schalten: eine Verstaerkung, die sanft auf 0 faellt und wieder auf 1 steigt; die eingestellte Lautstaerke bleibt unveraendert.
// Sie wirkt auf Webradio, Text-Ansagen (Uhrzeit, Mail ...) und Dateien der SD-Karte; MP3 aus dem Flash bleiben hoerbar. Dauer: Lautstaerke-Rampe (mind. 300 ms).
// Mute: a gain that falls gently to 0 and rises to 1 again; the set volume stays unchanged. It acts on web radio, text announcements
// (time, mail ...) and files of the SD card; MP3 from the flash stay audible. Duration: the volume ramp (at least 300 ms).

// Gilt der Hauptstrom gerade als stumm schaltbar? Nur nicht bei MP3 aus dem Flash (nowFile ohne "sd:"); Sprache und Radio schon.
// Does the mute apply to the main stream right now? Only not for MP3 from the flash (nowFile without "sd:"); speech and radio do.

volatile bool muteMain = true;

// Klangeffekte (Hall, Echo, Klangregler): Webradio bleibt immer ohne Effekt. Der Effekt wirkt auf Ansagen (eigene Instanz annFx, mit den Werten der
// Ansage) und auf Dateien, die im Hauptstrom laufen (Instanz fx, allgemeine Werte).
// Sound effects (reverb, echo, tone control): web radio always stays without effect. The effect acts on announcements (own instance annFx, with the values
// of the announcement) and on files playing in the main stream (instance fx, general values).

FxEngine fx;
volatile bool fxFileMain = false;
volatile bool fxSpeechMain = false;
int32_t* fxTmp = nullptr;
#define FX_TMP_WORDS 8192

void fxApplyCfg() {
    fx.mode = FX_OFF;   // Hall und Echo wirken nicht auf Dateien im Hauptstrom / reverb and echo do not act on files in the main stream
    fx.wet = cfg.fxWet;
    fx.bass = cfg.eqBass;
    fx.treble = cfg.eqTreble;
    fx.pan = cfg.panMode;
    fx.panDs = cfg.panDs;
    fx.resetLoad();
}

void muteWatch() {
    bool flash = nowKind == "file" && !nowFile.startsWith("sd:");
    muteMain = !flash;
    fxSpeechMain = nowKind == "speech";
    fxFileMain = nowKind == "file";

    // Solange eine Flash-MP3 laeuft, wird die Verstaerkung nicht mitgefuehrt: sie springt auf den Zielwert, damit es danach nicht erst ein- oder ausblendet.
    // While a flash MP3 plays the gain is not followed: it jumps to the target so nothing fades in or out afterwards.

    if (flash) muteGainQ15 = muted ? 0 : 32768;
}

void muteApply(int32_t* buf, int16_t words) {
    static uint32_t lastUs = 0;
    int32_t cur = muteGainQ15;
    int32_t target = muted ? 0 : 32768;
    if (cur == target) {
        lastUs = 0;
        if (cur == 32768) return;
        for (int i = 0; i < words; i++) buf[i] = 0;
        return;
    }
    uint32_t now = micros();
    float dt = lastUs ? (now - lastUs) / 1000000.0f : 0.02f;
    lastUs = now;
    if (dt > 0.2f) dt = 0.2f;
    float rampS = (cfg.volRampMs < 300 ? 300 : cfg.volRampMs) / 1000.0f;
    int32_t step = (int32_t)(32768.0f * dt / rampS);
    if (step < 1) step = 1;
    int32_t next = cur < target ? (cur + step > target ? target : cur + step) : (cur - step < target ? target : cur - step);
    int frames = words / 2;
    for (int i = 0; i < frames; i++) {
        int32_t g = cur + (int32_t)((int64_t)(next - cur) * i / (frames > 0 ? frames : 1));
        buf[2 * i] = (int32_t)(((int64_t)buf[2 * i] * g) >> 15);
        buf[2 * i + 1] = (int32_t)(((int64_t)buf[2 * i + 1] * g) >> 15);
    }
    muteGainQ15 = next;
}

// Wird im Audio-Task vor jeder I2S-Ausgabe aufgerufen: addiert beide Mischspuren zu den Radio-Samples.
// Called in the audio task before every I2S output: adds both mix tracks to the radio samples.

// Abstaende zwischen den Aufrufen des Audio-Hooks: Luecken ueber 60 ms zeigen, dass die Hauptschleife die Ausgabe nicht rechtzeitig fuellt.
// Intervals between calls of the audio hook: gaps over 60 ms show that the main loop does not fill the output in time.

volatile uint32_t hookGaps = 0;
volatile uint32_t hookGapMax = 0;
volatile uint32_t hookGapAt[8];
volatile uint16_t hookGapLen[8];

void audio_process_i2s(int32_t* buf, int16_t words, bool* continueI2S) {
    static int64_t lastHook = 0;
    int64_t nowHook = esp_timer_get_time();
    if (lastHook != 0) {
        int64_t gap = nowHook - lastHook;
        if (gap > 60000 && gap < 1500000) {
            if (hookGaps < 8) {
                hookGapAt[hookGaps] = millis();
                hookGapLen[hookGaps] = (uint16_t)(gap / 1000);
            }
            hookGaps = hookGaps + 1;
            if ((uint32_t)(gap / 1000) > hookGapMax) hookGapMax = (uint32_t)(gap / 1000);
        }
    }
    lastHook = nowHook;
    int32_t fg = fileGainQ15;
    if (fileGainOn && fg != 32768) {
        for (int i = 0; i < words; i++) {
            int64_t v = ((int64_t)buf[i] * fg) >> 15;
            if (v > INT32_MAX) v = INT32_MAX;
            if (v < INT32_MIN) v = INT32_MIN;
            buf[i] = (int32_t)v;
        }
    }
    uint32_t sr = audio ? audio->getSampleRate() : 0;
    if (sr) {   // wechselt die Hauptdatei die Abtastrate, folgen die Mischspuren / if the main file changes the sample rate the mix tracks follow
        if (mixT[MIX_LAYER].outRate != sr) mixT[MIX_LAYER].outRate = sr;
        if (mixT[MIX_ANN].outRate != sr) mixT[MIX_ANN].outRate = sr;
    }
    if (layerFx.active() && mixT[MIX_LAYER].active) {
        if (!fxTmp) fxTmp = (int32_t*)heap_caps_malloc(FX_TMP_WORDS * sizeof(int32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (fxTmp && words <= FX_TMP_WORDS) {
            memset(fxTmp, 0, words * sizeof(int32_t));
            mixAddTrack(mixT[MIX_LAYER], fxTmp, words);
            layerFx.process(fxTmp, words, sr);
            for (int i = 0; i < words; i++) {
                int64_t v = (int64_t)buf[i] + fxTmp[i];
                buf[i] = v > INT32_MAX ? INT32_MAX : (v < INT32_MIN ? INT32_MIN : (int32_t)v);
            }
        } else {
            mixAddTrack(mixT[MIX_LAYER], buf, words);
        }
    } else {
        mixAddTrack(mixT[MIX_LAYER], buf, words);
    }
    if (muteMain) muteApply(buf, words);

    // Sprache im Hauptstrom bekommt die Ansage-Effekte, eine Datei im Hauptstrom die allgemeinen; Webradio bleibt immer unbearbeitet.
    // Speech in the main stream gets the announcement effects, a file in the main stream the general ones; web radio is never processed.

    if (fxSpeechMain) {
        annFx.process(buf, words, sr);
        return;
    }
    if (fxFileMain) fx.process(buf, words, sr);

    // Gemischte Ansage: eigene Spur, mit den Ansage-Effekten bearbeitet und dann zum Hauptstrom addiert.
    // Mixed announcement: own track, processed with the announcement effects and then added to the main stream.

    static bool annWas = false;
    bool annNow = mixT[MIX_ANN].active;
    if (annWas && !annNow) mixTailEnd = millis() + fxTailMs(annFx.mode, annFx.wet);
    annWas = annNow;
    if (annFx.active() && (annNow || (int32_t)(millis() - mixTailEnd) < 0)) {
        if (!fxTmp) fxTmp = (int32_t*)heap_caps_malloc(FX_TMP_WORDS * sizeof(int32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (fxTmp && words <= FX_TMP_WORDS) {
            memset(fxTmp, 0, words * sizeof(int32_t));
            mixAddTrack(mixT[MIX_ANN], fxTmp, words);
            annFx.process(fxTmp, words, sr);
            for (int i = 0; i < words; i++) {
                int64_t v = (int64_t)buf[i] + fxTmp[i];
                buf[i] = v > INT32_MAX ? INT32_MAX : (v < INT32_MIN ? INT32_MIN : (int32_t)v);
            }
            return;
        }
    }
    mixAddTrack(mixT[MIX_ANN], buf, words);
}

// Lese-Task: MP3 aus dem Dateisystem lesen, mit dem Dekoder der Bibliothek in PCM wandeln und in den Ringpuffer schreiben.
// Reader task: read the MP3 from the file system, convert it to PCM with the decoder of the library and write it to the ring buffer.

// Lesen aus der Datei des Mischers; auf der SD-Karte unter dem Sperrzeichen, weil die Weboberflaeche sie zugleich auflisten kann.
// Reading from the file of the mixer; on the SD card under the lock because the web interface may list it at the same time.

int mixRead(bool onSd, File& f, uint8_t* buf, size_t len) {
    if (onSd) xSemaphoreTake(sdMutex, portMAX_DELAY);
    int n = f.read(buf, len);
    if (onSd) xSemaphoreGive(sdMutex);
    return n;
}

void mixSeek(bool onSd, File& f, uint32_t pos) {
    if (onSd) xSemaphoreTake(sdMutex, portMAX_DELAY);
    f.seek(pos);
    if (onSd) xSemaphoreGive(sdMutex);
}

void mixTask(void* arg) {
    MixTrack& m = *(MixTrack*)arg;
    File f = m.onSd ? SD.open(m.path.c_str(), FILE_READ) : LittleFS.open(m.path, FILE_READ);
    uint8_t* in = (uint8_t*)malloc(MIX_IN_BYTES);
    int32_t* out = (int32_t*)malloc(1152 * 2 * sizeof(int32_t));
    MP3Decoder* dec = nullptr;
    if (f && in && out && audio) {
        dec = new MP3Decoder(*audio);
        if (!dec->init()) {
            delete dec;
            dec = nullptr;
        }
    }
    if (dec) {
        uint8_t hdr[10];
        if (mixRead(m.onSd, f, hdr, 10) == 10 && memcmp(hdr, "ID3", 3) == 0) {
            uint32_t sz = ((uint32_t)(hdr[6] & 0x7f) << 21) | ((uint32_t)(hdr[7] & 0x7f) << 14) | ((uint32_t)(hdr[8] & 0x7f) << 7) | (uint32_t)(hdr[9] & 0x7f);
            mixSeek(m.onSd, f, 10 + sz);
        } else {
            mixSeek(m.onSd, f, 0);
        }
        int have = 0;
        bool eof = false;
        bool first = true;
        int errors = 0;
        while (!m.abortFlag) {
            if (have < MIX_REFILL_BELOW && !eof) {
                int64_t rt0 = esp_timer_get_time();
                int n = mixRead(m.onSd, f, in + have, MIX_IN_BYTES - have);
                uint32_t rtu = (uint32_t)(esp_timer_get_time() - rt0);
                if (rtu > m.maxRdUs) m.maxRdUs = rtu;
                if (n <= 0) eof = true;
                else have += n;
            }
            if (have < 4) break;
            int32_t sync = dec->findSyncWord(in, have);
            if (sync < 0) {
                have = 0;
                if (eof) break;
                continue;
            }
            if (sync > 0) {
                memmove(in, in + sync, have - sync);
                have -= sync;
            }
            int32_t left = have;
            int64_t dt0 = esp_timer_get_time();
            int32_t res = dec->decode(in, &left, out);
            uint32_t dtu = (uint32_t)(esp_timer_get_time() - dt0);
            if (dtu > m.maxDecUs) m.maxDecUs = dtu;
            int used = have - left;
            if (res == 0) {
                uint32_t frames = dec->getOutputSamples();
                if (frames > 1152) frames = 1152;
                if (frames > 0) {
                    if (first) {
                        m.srcRate = dec->getSampleRate();
                        first = false;
                    }
                    while (!m.abortFlag && MIX_RING_FRAMES - (m.wr.load(std::memory_order_relaxed) - m.rd.load(std::memory_order_acquire)) < frames + 1) vTaskDelay(3);
                    if (m.abortFlag) break;
                    uint32_t w = m.wr.load(std::memory_order_relaxed);
                    for (uint32_t i = 0; i < frames; i++) {
                        int16_t* d = m.ring + ((w + i) & MIX_RING_MASK) * 2;
                        d[0] = (int16_t)(out[2 * i] >> 16);
                        d[1] = (int16_t)(out[2 * i + 1] >> 16);
                    }
                    m.wr.store(w + frames, std::memory_order_release);
                }
                errors = 0;
            } else if (++errors > 100) {
                break;
            }
            if (used <= 0) used = 1;
            if (used > have) used = have;
            have -= used;
            if (have > 0) memmove(in, in + used, have);
            vTaskDelay(1);
        }
    }
    if (dec) delete dec;
    if (f) f.close();
    free(in);
    free(out);
    m.producerDone = true;
    m.taskRunning = false;
    vTaskDelete(nullptr);
}

// Absenken der Spur 0 (Datei der SD-Karte), solange eine Ansage laeuft: weicher Verlauf ueber die Dauer des Ab- und Aufblendens.
// Lowering of track 0 (file of the SD card) while an announcement runs: smooth ramp over the duration of fading down and up.

struct LayerRamp {
    bool on = false;
    int32_t from = 0;
    int32_t to = 0;
    unsigned long t0 = 0;
    int ms = 0;
};
LayerRamp layRamp;

void layerDuck(bool down) {
    MixTrack& m = mixT[MIX_LAYER];
    if (!m.inUse) return;
    layRamp.from = m.gainQ15;
    layRamp.to = down ? (int32_t)((int64_t)m.baseGainQ15 * cfg.duckPct / 100) : m.baseGainQ15;
    layRamp.t0 = millis();
    layRamp.ms = cfg.fadeMs;
    layRamp.on = true;
}

void layerRampStep() {
    if (!layRamp.on) return;
    MixTrack& m = mixT[MIX_LAYER];
    if (!m.inUse) {
        layRamp.on = false;
        return;
    }
    unsigned long dt = millis() - layRamp.t0;
    int32_t v = layRamp.to;
    if (layRamp.ms > 0 && dt < (unsigned long)layRamp.ms) v = layRamp.from + (int32_t)((int64_t)(layRamp.to - layRamp.from) * (int64_t)dt / layRamp.ms);
    m.gainQ15 = v;
    if (dt >= (unsigned long)layRamp.ms) layRamp.on = false;
}

// Haelt eine Mischspur an: Task beenden, Speicher freigeben; die Radio-Lautstaerke bleibt unveraendert.
// Halts a mix track: end the task, free the memory; the radio volume stays unchanged.

void mixHalt(int t) {
    MixTrack& m = mixT[t];
    if (!m.inUse) return;
    m.active = false;
    m.pending = false;
    m.abortFlag = true;
    for (int i = 0; i < 100 && m.taskRunning; i++) {
        delay(10);
        audioPump();
    }
    m.abortFlag = false;
    for (int i = 0; i < 50 && m.inHook; i++) delay(2);
    delay(5);
    if (m.ring) {
        heap_caps_free(m.ring);
        m.ring = nullptr;
    }
    m.inUse = false;
    if (t == MIX_LAYER) layRamp.on = false;
}

// Beendet eine Mischspur; sind beide frei und wartet nichts, blendet das Radio wieder auf die vorherige Lautstaerke auf.
// Ends a mix track; if both are free and nothing is waiting, the radio fades back up to its previous volume.

void mixStop(int t) {
    bool was = mixT[t].inUse;
    mixHalt(t);
    if (t == MIX_ANN && annCount == 0) layerDuck(false);
    bool radioBack = false;
    if (mixDucked && annCount == 0 && !mixAny()) {
        volRampTo(currentVolume * VOL_FINE, cfg.fadeMs);
        mixDucked = false;
        radioBack = true;
    }
    if (!was) return;
    {
        MixTrack& mm = mixT[t];
        uint32_t ur = mm.outRate ? (uint32_t)((uint64_t)mm.underFrames * 1000 / mm.outRate) : 0;
        logLine("[MIX] track " + String(t) + " ended: dropouts " + String(ur) + " ms, longest decode " + String(mm.maxDecUs / 1000.0, 1) + " ms, longest read " + String(mm.maxRdUs / 1000.0, 1) + " ms" + (mm.firstUnderAt ? ", first dropout " + String((millis() - mm.firstUnderAt) / 1000.0, 1) + " s before the end" : String()) + ", output gaps " + String(hookGaps) + " (longest " + String(hookGapMax) + " ms)");
        {
            String gl;
            for (uint32_t i = 0; i < hookGaps && i < 8; i++) gl += " " + String(hookGapLen[i]) + "ms@-" + String((millis() - hookGapAt[i]) / 1000.0, 1) + "s";
            if (!gl.isEmpty()) logLine("[MIX] gaps (length, time before the end):" + gl);
        }
        hookGaps = 0;
        hookGapMax = 0;
    }
    if (t == MIX_LAYER) logLine(radioBack ? "[MIX] card file over the radio finished, radio back to volume " + String(currentVolume) : String("[MIX] card file over the radio finished"));
    else logLine(annCount > 0 ? String("[MIX] announcement finished, next one waiting, radio stays lowered") : "[MIX] announcement finished, radio back to volume " + String(currentVolume));
}

void mixStopAll() {
    mixStop(MIX_ANN);
    mixStop(MIX_LAYER);
}

// Blendet die laufende Ansage kurz aus (100 ms), bevor eine neue sie ersetzt.
// Fades the running announcement out briefly (100 ms) before a new one replaces it.

void mixQuickFade() {
    MixTrack& m = mixT[MIX_ANN];
    if (!m.inUse || !m.active) return;
    int32_t g0 = m.gainQ15;
    for (int i = 9; i >= 0; i--) {
        m.gainQ15 = (int32_t)((int64_t)g0 * i / 10);
        delay(10);
        audioPump();
        esp_task_wdt_reset();
    }
}

// Startet eine Mischspur fuer eine MP3-Datei; false, wenn Speicher oder Dekoder fehlen (dann gilt der normale Weg ueber Unterbrechen).
// Starts a mix track for an MP3 file; false if memory or decoder is missing (the normal way via interrupting then applies).

bool mixStart(int t, const String& path, int vol, bool sd = false, bool duckLayer = true, bool duckBase = true) {
    MixTrack& m = mixT[t];
    if (t == MIX_ANN) mixQuickFade();
    mixHalt(t);
    if (!audio) return false;
    m.ring = (int16_t*)heap_caps_malloc(MIX_RING_FRAMES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!m.ring) return false;
    m.inUse = true;
    m.path = path;
    m.onSd = sd;
    m.vol = vol;

    // Stumm gilt fuer Text-Ansagen und SD-Dateien, nicht fuer MP3 aus dem Flash.
    // Mute applies to text announcements and SD files, not to MP3 from the flash.

    m.muteIt = sd || path == TTS_FILE;
    m.wr = 0;
    m.rd = 0;
    m.phase = 0;
    m.srcRate = 0;
    m.drained = false;
    m.producerDone = false;
    m.abortFlag = false;
    m.underFrames = 0;
    m.maxDecUs = 0;
    m.maxRdUs = 0;
    m.firstUnderAt = 0;
    hookGaps = 0;
    hookGapMax = 0;
    m.outRate = audio->getSampleRate();
    m.baseGainQ15 = mixGainFor(vol);
    m.gainQ15 = m.baseGainQ15;
    m.taskRunning = true;
    // Die Dekodier-Tasks laufen auf Kern 1: auf Kern 0 (WLAN) war die Dekodierzeit bis 207 ms und es gab Aussetzer von zusammen ueber 10 s.
    // The decoder tasks run on core 1: on core 0 (WiFi) the decode time was up to 207 ms and there were dropouts of over 10 s in total.

    if (m.outRate == 0 || xTaskCreatePinnedToCore(mixTask, t == MIX_LAYER ? "mixlay" : "mixann", 12288, &m, 2, nullptr, 1) != pdPASS) {
        m.taskRunning = false;
        mixStop(t);
        return false;
    }
    unsigned long t0 = millis();
    while (millis() - t0 < 1500 && m.taskRunning && (m.wr.load() - m.rd.load()) < MIX_PREFILL_FRAMES) {
        delay(2);
        audioPump();
        esp_task_wdt_reset();
    }
    if (m.wr.load() < 2) {
        mixStop(t);
        return false;
    }
    m.lastRd = 0;
    m.lastProgress = millis();
    int duck = currentVolume * VOL_FINE * cfg.duckPct / 100;

    // War das Radio oder die Datei schon beim Aufruf abgesenkt (Ansage), startet die Ansage ohne weitere Wartezeit.
    // If the radio or file was already lowered when the call came in (announcement), the announcement starts without further delay.

    // Eine zweite Datei ueber einer laufenden Datei (kein Webradio) senkt die erste nicht ab: beide spielen mit ihrer eigenen Lautstaerke weiter.
    // A second file over a running file (no web radio) does not lower the first one: both keep playing at their own volume.

    unsigned long lead = (unsigned long)cfg.fadeMs * 6 / 10;
    unsigned long since = mixDucked ? millis() - mixDuckAt : 0;
    if (duckBase) {
        if (!mixDucked) {
            volRampTo(duck, cfg.fadeMs);
            mixDuckAt = millis();
        }
        mixDucked = true;
    } else {
        lead = 0;
    }
    if (t == MIX_ANN && duckLayer) layerDuck(true);
    m.pending = true;
    m.activateAt = millis() + (since >= lead ? 0 : lead - since);
    logLine("[MIX] " + path + " mixed over the running audio, " + String(t == MIX_LAYER ? "file" : "announcement") + " volume " + String(vol) + ", radio " + String(currentVolume) + " -> " + String(duck / VOL_FINE) + ", source " + String(m.srcRate) + " Hz, output " + String(m.outRate) + " Hz");
    return true;
}

// Kann eine Ansage oder Datei jetzt ueber das laufende Radio oder eine laufende MP3-Datei gemischt werden?
// Can an announcement or file be mixed over the running radio or a running MP3 file now?

bool mixPossible() {
    if (!cfg.mixAnn || !audio || playState != PS_PLAYING || !audio->isRunning()) return false;
    if (streamActive) return nowKind == "radio" && !streamWaitingReady && !fadeInWaiting && !fadeInActive;
    return nowKind == "file";
}

// Darf eine MP3-Datei jetzt zusaetzlich zu einem laufenden Klang gespielt werden? Hoechstens zwei Klaenge (Datei im Hauptstrom, Mischspuren) zugleich;
// das Webradio zaehlt nicht mit. Texte laufen weiter nacheinander.
// May an MP3 file be played now in addition to a running sound? At most two sounds (file in the main stream, mix tracks) at the same time;
// the web radio does not count. Texts still run one after another.

bool fileConcurrentOk(const Pending& p) {
    if (p.type != PEND_FILE || !cfg.mixAnn || voiceBusy || !mixPossible()) return false;
    String l = p.text;
    l.toLowerCase();
    if (!l.endsWith(".mp3")) return false;
    int n = (nowKind == "file" ? 1 : 0) + (mixT[MIX_LAYER].inUse ? 1 : 0) + (mixT[MIX_ANN].inUse ? 1 : 0);
    if (n < 1 || n >= 2) return false;
    return !mixT[MIX_LAYER].inUse || !mixT[MIX_ANN].inUse;
}

// Meldet einen Fehler, ohne das laufende Radio anzutasten.
// Reports an error without touching the running radio.

void announceFail(const String& msg) {
    lastError = msg;
    logLine("[PLAY] " + msg);
    if (annCount == 0) layerDuck(false);
    if (mixDucked && annCount == 0 && !mixAny()) {
        volRampTo(currentVolume * VOL_FINE, cfg.fadeMs);
        mixDucked = false;
    }
    publishStatus(true);
}

// Prueft laufend, ob eine Mischspur zu Ende ist oder haengt.
// Continuously checks whether a mix track has ended or is stuck.

void mixWatch() {
    volRampStep();
    layerRampStep();
    for (int t = 0; t < 2; t++) {
        MixTrack& m = mixT[t];
        if (!m.inUse) continue;
        if (m.pending && millis() >= m.activateAt) {
            m.pending = false;
            m.active = true;
            m.lastProgress = millis();
        }
        uint32_t rd = m.rd.load();
        if (rd != m.lastRd) {
            m.lastRd = rd;
            m.lastProgress = millis();
        }
        bool empty = m.producerDone && (m.wr.load() - rd) < 2;
        bool stuck = m.active && (m.wr.load() - rd) > 0 && millis() - m.lastProgress > 4000;
        if (empty || m.drained || stuck || !audio || playState != PS_PLAYING || !(streamActive || nowKind == "file")) mixStop(t);
    }
}

// Waehrend der Text geladen wird, blockiert die Hauptschleife; ein kleiner Task fuehrt das Absenken in dieser Zeit weiter, damit es sanft bleibt.
// While the text is being loaded the main loop is blocked; a small task keeps the lowering going meanwhile so it stays smooth.

volatile bool duckWorkerRun = false;
volatile bool duckWorkerDone = true;

void duckWorker(void*) {
    while (duckWorkerRun) {
        volRampStep();
        layerRampStep();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    duckWorkerDone = true;
    vTaskDelete(nullptr);
}

void duckWorkerStart() {
    duckWorkerDone = false;
    duckWorkerRun = true;
    if (xTaskCreate(duckWorker, "duck", 4096, nullptr, 1, nullptr) != pdPASS) {
        duckWorkerRun = false;
        duckWorkerDone = true;
    }
}

void duckWorkerStop() {
    duckWorkerRun = false;
    for (int i = 0; i < 50 && !duckWorkerDone; i++) delay(2);
}

// Ansage ueber das Radio mischen: Text laden, dann mit dem Mischer ueber das laufende Radio legen. false = normaler Weg.
// Mix an announcement over the radio: download the text, then lay it over the running radio with the mixer. false = normal way.

bool speakMixed(const Pending& p) {
    bool cached = ttsLocate(p).kind != 0;
    if (!cached && cfg.vkey.isEmpty()) {
        announceFail("VoiceRSS API key is not set");
        return true;
    }
    if (!cached && WiFi.status() != WL_CONNECTED) {
        announceFail("No WiFi connection");
        return true;
    }
    mixQuickFade();
    mixHalt(MIX_ANN);
    lastError = "";

    // Radio oder Datei sofort absenken, damit die Ansage nach dem Laden gleich zu hoeren ist.
    // Lower the radio or file right away so the announcement is audible as soon as it is loaded.

    if (!mixDucked) {
        volRampTo(currentVolume * VOL_FINE * cfg.duckPct / 100, cfg.fadeMs);
        mixDucked = true;
        mixDuckAt = millis();
    }
    layerDuck(true);
    voiceBusy = true;
    voiceEver = true;
    publishStatus(true);
    String err;
    duckWorkerStart();
    bool ok = fetchSpeech(p, err);
    duckWorkerStop();
    voiceBusy = false;
    voiceLastOk = ok;
    if (!ok) {
        announceFail("VoiceRSS: " + err);
        return true;
    }
    if (!mixPossible()) {
        announceFail("Radio stopped while the announcement was loading");
        return true;
    }
    if (!mixStart(MIX_ANN, TTS_FILE, p.vol >= 0 ? p.vol : cfg.vol)) {
        announceFail("Mixer not available");
        return true;
    }
    publishStatus(true);
    return true;
}

// Datei ueber das Radio mischen; false, wenn die Datei kein Fall fuer den Mischer ist (dann der normale Weg).
// Mix a file over the radio; false if the file is not a case for the mixer (then the normal way).

bool fileMixed(const Pending& p) {
    FileRef r = resolveFile(p.text);
    if (!r.ok) {
        announceFail(String(r.sd && !sdReady ? "SD card not available: " : "File not found: ") + r.path);
        return true;
    }
    lastError = "";

    // Eine Datei der Karte ueber dem Radio liegt auf Spur 0 und wird von einer Ansage abgesenkt; alles andere ist eine Ansage (Spur 1).
    // A file of the card over the radio goes on track 0 and is lowered by an announcement; everything else is an announcement (track 1).

    // Eine Datei mit Effektwerten im Namen (gespeicherte Ansage) ist eine Ansage und bekommt ihren Effekt.
    // A file with effect values in its name (saved announcement) is an announcement and gets its effect.

    FxParams nameFx{0, 0, 0, 0};
    bool layer = r.sd && streamActive && !fileNameFx(p.text, nameFx);

    // Laeuft schon ein Klang, bekommt die Datei die freie Spur und beide spielen zugleich (die laufende Datei wird nicht abgesenkt).
    // If a sound is already running, the file gets the free track and both play at the same time (the running file is not lowered).

    bool together = nowKind == "file" || mixT[MIX_LAYER].inUse || mixT[MIX_ANN].inUse;
    if (together) {
        int want = layer ? MIX_LAYER : MIX_ANN;
        if (mixT[want].inUse) layer = want == MIX_ANN;   // die andere Spur nehmen / take the other track
    }

    // Die Effektwerte gehoeren zur Spur der Datei: Ansagenspur mit Hall und Klangregler, Hintergrundspur nur mit Wandern und Klangregler; die andere Spur behaelt ihre Werte.
    // The effect values belong to the track of the file: announcement track with reverb and tone control, background track only with sweep and tone control; the other track keeps its values.

    if (layer) layerSetParams(fxFileParamsFor(p));
    else annSetParams(fxFileParamsFor(p));
    if (!mixStart(layer ? MIX_LAYER : MIX_ANN, r.path, p.vol >= 0 ? p.vol : cfg.vol, r.sd, !together, !(nowKind == "file" && !streamActive))) return false;

    // Laeuft schon eine Datei, bleibt sie die angezeigte; nur ueber einem Radio steht die gemischte Datei in nowFile.
    // If a file is already playing it stays the one shown; only over a radio the mixed file goes into nowFile.

    if (nowKind != "file") nowFile = r.shown;
    publishStatus(true);
    return true;
}

// Beendet Wiedergabe und Mischer, die gerade von der Karte lesen (vor dem Neu-Einbinden).
// Ends playback and mixer that are reading from the card right now (before mounting again).

void sdStopAll() {
    for (int t = 0; t < 2; t++) {
        if (mixT[t].inUse && mixT[t].onSd) mixStop(t);
    }
    if (nowKind == "file" && playState != PS_IDLE && nowFile.startsWith("sd:")) stopPlayback();
}

// Beendet die Wiedergabe oder den Mischer, wenn die Datei oder eine Datei im Ordner der Karte gerade benutzt wird.
// Ends playback or the mixer if the file, or a file in the folder, on the card is being used right now.

void sdStopIfUsing(const String& path) {
    String shown = "sd:" + path;
    for (int t = 0; t < 2; t++) {
        if (mixT[t].inUse && mixT[t].onSd && (mixT[t].path == path || mixT[t].path.startsWith(path + "/"))) mixStop(t);
    }
    if (nowKind == "file" && playState != PS_IDLE && (nowFile == shown || nowFile.startsWith(shown + "/"))) stopPlayback();
}

// Beendet nur dann die Wiedergabe, wenn genau diese Datei gerade gespielt oder gemischt wird.
// Stops playback only if exactly this file is being played or mixed right now.

void stopIfUsing(const String& name) {
    String path = String(MP3_DIR) + "/" + name;
    for (int t = 0; t < 2; t++) {
        if (mixT[t].inUse && mixT[t].path == path) mixStop(t);
    }
    if (nowKind == "file" && nowFile == name && playState != PS_IDLE) stopPlayback();
}

// Eine Datei wird beim Beenden kurz ausgeblendet, damit der Ton nicht abreisst oder beim Zuruecksetzen der Lautstaerke kurz lauter wird.
// A file is faded out briefly when it is stopped so the sound does not cut off or get louder for a moment when the volume is reset.

// Beendet die Datei, wenn genau sie gerade gespielt oder gemischt wird (zweiter Klick auf Abspielen). Liefert wahr, wenn etwas beendet wurde.
// Stops the file if exactly it is being played or mixed right now (second click on play). Returns true if something was stopped.

void fadeOutStream(int ms);

bool stopFileIfPlaying(const String& name) {
    if (name.endsWith("/")) return false;
    FileRef r = resolveFile(name);
    if (!r.ok) return false;
    bool hit = false;
    for (int t = 0; t < 2; t++) {
        if (mixT[t].inUse && mixT[t].onSd == r.sd && mixT[t].path == r.path) {
            mixStop(t);
            hit = true;
        }
    }
    if (nowKind == "file" && playState != PS_IDLE && nowFile == r.shown) {
        if (playState == PS_PLAYING) fadeOutStream(FILE_STOP_FADE_MS);
        stopPlayback();
        hit = true;
    }
    if (hit) {
        if (dirSess.active && dirSess.dir.startsWith("loop:")) dirSess.active = false;   // Endlosschleife dieser Datei beenden / end the endless loop of this file
        publishStatus(true);
        settleVolume();
    }
    return hit;
}

void speakText(const Pending& p) {
    bool cached = ttsLocate(p).kind != 0;
    if (!cached && cfg.vkey.isEmpty()) {
        failPlayback("VoiceRSS API key is not set");
        return;
    }
    if (!cached && WiFi.status() != WL_CONNECTED) {
        failPlayback("No WiFi connection");
        return;
    }
    stopPlayback();
    lastError = "";
    voiceBusy = true;
    voiceEver = true;
    playState = PS_LOADING;
    loadStartMillis = millis();
    publishStatus(true);
    String err;
    bool ok = fetchSpeech(p, err);
    voiceBusy = false;
    voiceLastOk = ok;
    if (!ok) {
        failPlayback("VoiceRSS: " + err);
        return;
    }
    applyVolume(p.vol >= 0 ? p.vol : cfg.vol);
    ensureAudio();
    if (audio->connecttoFS(LittleFS, TTS_FILE)) {
        playStartMillis = millis();
        playState = PS_PLAYING;
        nowKind = "speech";
        logLine("[VOICERSS] playing");
        publishStatus(true);
    } else {
        failPlayback("Cannot play " TTS_FILE);
    }
}

void fadeInStep() {
    if (!fadeInWaiting && !fadeInActive) return;
    if (!audio) {
        fadeInWaiting = false;
        fadeInActive = false;
        return;
    }
    if (fadeInWaiting && millis() - fadeInStart > 10000UL) {
        fadeInWaiting = false;
        applyVolume(fadeInTarget);
        return;
    }
    if (!fadeInActive) return;
    unsigned long dt = millis() - fadeInStart;
    if (fadeInMs <= 0 || dt >= (unsigned long)fadeInMs) {
        fadeInActive = false;
        applyVolume(fadeInTarget);
        return;
    }
    int fine = (int)((long)fadeInTarget * VOL_FINE * (long)dt / fadeInMs);
    if (fine != volRamp.now) {
        volRamp.now = fine;
        audio->setVolume(fine);
        currentVolume = (fine + VOL_FINE / 2) / VOL_FINE;
        volChangedAt = millis();
    }
}

// Blendet den laufenden Stream in ms Millisekunden auf Lautstaerke 0 aus. currentVolume bleibt unveraendert, damit die Fortsetzung die alte Lautstaerke kennt.
// Fades the running stream to volume 0 over ms milliseconds. currentVolume stays unchanged so the resume knows the old volume.

void fadeOutStream(int ms) {
    if (!audio || ms <= 0 || currentVolume <= 0 || playState != PS_PLAYING) return;
    volRamp.on = false;
    int start = volRamp.now;
    unsigned long t0 = millis();
    while (millis() - t0 < (unsigned long)ms) {
        int v = start - (int)((long)start * (long)(millis() - t0) / ms);
        audio->setVolume(v < 0 ? 0 : v);
        audio->loop();
        esp_task_wdt_reset();
        delay(10);
    }
    audio->setVolume(0);
    volRamp.now = 0;
}

// Laeuft gerade keine Ansage oder Datei (und wird keine geladen oder gemischt)?
// Is no announcement or file running right now (and none being loaded or mixed)?

bool announceBusy() {
    return voiceBusy || mixAny() || ((nowKind == "speech" || nowKind == "file") && playState != PS_IDLE);
}

// Ist p eine MP3-Datei aus dem Flash, waehrend gerade eine MP3-Datei von der SD-Karte spielt? Dann wird sie sofort ueber die Karte gemischt.
// Is p an MP3 file from the flash while an MP3 file from the SD card is playing? Then it is mixed over the card file right away.

bool flashMp3(const Pending& p) {
    if (p.type != PEND_FILE || p.text.startsWith("sd:")) return false;
    String lower = p.text;
    lower.toLowerCase();
    if (!lower.endsWith(".mp3")) return false;
    String n = p.text;
    n.trim();
    if (n.startsWith("/")) n.remove(0, 1);
    if (n.startsWith("mp3/")) n.remove(0, 4);
    return fsReady && !n.isEmpty() && n.indexOf("..") < 0 && LittleFS.exists(String(MP3_DIR) + "/" + n);
}

// Rangfolge von hoch nach niedrig: 1. MP3 aus dem Flash, 2. Sprechen, 3. MP3 von der SD-Karte, 4. Webradio.
// 1 und 2 spielen nacheinander und senken 3 und 4 ab. Laeuft eine SD-Datei als Mischspur ueber dem Radio, kommt eine Flash-MP3 oder ein Text
// sofort auf die freie Ansage-Spur; SD-Datei und Radio werden abgesenkt und spielen danach weiter.
// Priority from high to low: 1. MP3 from the flash, 2. speech, 3. MP3 from the SD card, 4. web radio.
// 1 and 2 play one after the other and lower 3 and 4. If an SD file runs as a mix track over the radio, a flash MP3 or a text goes
// onto the free announcement track right away; SD file and radio are lowered and continue afterwards.

bool preempts(const Pending& p) {
    if (!mixT[MIX_LAYER].inUse || mixT[MIX_ANN].inUse || voiceBusy || playState != PS_PLAYING || !mixPossible()) return false;
    return p.type == PEND_SAY || flashMp3(p);
}

// Laeuft die erste Datei nicht mehr (Ausgabe mit Stille) und spielt nur noch die zweite, wird eine neue MP3-Datei die neue Hauptdatei, ohne die zweite zu unterbrechen.
// If the first file is no longer running (output with silence) and only the second one plays, a new MP3 file becomes the new main file without interrupting the second one.

bool holdTakeover(const Pending& p) {
    if (!silenceCarrier || !mixT[MIX_ANN].inUse || p.type != PEND_FILE || playState != PS_PLAYING) return false;
    String l = p.text;
    l.toLowerCase();
    if (!l.endsWith(".mp3") || l.endsWith("/")) return false;
    return resolveFile(p.text).ok;
}

bool flashOverSd(const Pending& p) {
    return nowKind == "file" && nowFile.startsWith("sd:") && mixPossible() && flashMp3(p);
}

// Holt den naechsten Eintrag aus der Warteschlange, sobald die vorige Ansage oder Datei zu Ende ist.
// Takes the next entry from the queue as soon as the previous announcement or file has ended.

void processQueue() {
    if (annCount == 0 || pending.type != PEND_NONE || playState == PS_LOADING) return;
    Pending next;
    if (!announceBusy()) {
        if (annPop(next)) pending = next;
        return;
    }

    // Spielt nur eine MP3-Datei (keine Ansage, kein Mischer), kommt die erste Ansage der Warteschlange vor und wird leise darueber gemischt;
    // ebenso eine Flash-MP3-Datei vor einer laufenden Datei der SD-Karte.
    // If only an MP3 file is playing (no announcement, no mixer), the first announcement of the queue jumps ahead and is mixed quietly over it;
    // so does a flash MP3 file ahead of a running file of the SD card.

    for (int i = 0; i < annCount; i++) {
        if (preempts(annQueue[i]) && annTake(i, next)) {
            pending = next;
            return;
        }
    }

    for (int i = 0; i < annCount; i++) {
        if ((holdTakeover(annQueue[i]) || fileConcurrentOk(annQueue[i])) && annTake(i, next)) {
            pending = next;
            return;
        }
    }

    if (!voiceBusy && !mixAny() && nowKind == "file" && mixPossible()) {
        for (int i = 0; i < annCount; i++) {
            if (((annQueue[i].type == PEND_SAY && nowFile.startsWith("sd:")) || flashOverSd(annQueue[i])) && annTake(i, next)) {
                pending = next;
                return;
            }
        }
    }
}

void processPending() {
    if (pending.type == PEND_NONE) return;
    Pending p = pending;
    pending.type = PEND_NONE;
    pending.resume = false;
    pending.force = false;

    // Wird der Sender gewaehlt, der schon laeuft, spielt er einfach weiter: kein Ausblenden, kein Neustart. Ein ausdruecklicher Wert (vol) gilt trotzdem.
    // If the station that is already running is chosen, it simply keeps playing: no fade, no restart. An explicit value (vol) still applies.

    if (p.type == PEND_URL && !p.resume && !p.force && streamActive && playState == PS_PLAYING && p.text == streamUrl) {
        if (p.vol >= 0) {
            applyVolumeSmooth(p.vol);
        }
        wantRadioUrl = p.text;
        logLine("[PLAY] same station selected, keeps playing");
        return;
    }
    if (!p.resume) {
        fadeInWaiting = false;
        fadeInActive = false;
    }

    if (holdTakeover(p)) {
        FxParams fp = fxFileParamsFor(p);
        fxApplyCfg();
        fx.mode = fp.mode;
        fx.wet = fp.wet;
        fx.bass = fp.bass;
        fx.treble = fp.treble;
        fx.pan = fp.pan;
        fx.panDs = fp.panDs;
        logLine("[MIX] new file while the second one plays on: " + p.text);
        startFileImpl(p.text, true);
        return;
    }

    // Laeuft ein Webradio, wird eine Ansage oder MP3-Datei leise darueber gemischt; das Radio laeuft ohne Unterbrechung weiter.
    // If a web radio is running, an announcement or MP3 file is mixed over it quietly; the radio keeps playing without interruption.

    bool mixable = p.type == PEND_SAY;
    if (p.type == PEND_FILE && streamActive) {
        String lowerName = p.text;
        lowerName.toLowerCase();
        mixable = lowerName.endsWith(".mp3");
    }
    if (flashOverSd(p) || fileConcurrentOk(p)) mixable = true;

    if (mixAny() && !(mixable && mixPossible())) {
        mixHalt(MIX_LAYER);
        mixHalt(MIX_ANN);
        mixDucked = false;
        volRamp.on = false;
    }
    if (mixable && mixPossible()) {
        bool handled = p.type == PEND_SAY ? speakMixed(p) : fileMixed(p);
        if (handled) return;
    }

    if (mixDucked) {
        mixDucked = false;
        volRamp.on = false;
    }

    // Stream merken, bevor Ansage oder Datei ihn stoppen; die Lautstaerke der Ansage ersetzt nur zeitweise die des Streams.
    // Remember the stream before an announcement or file stops it; the announcement volume only temporarily replaces the stream volume.

    if ((p.type == PEND_SAY || p.type == PEND_FILE) && streamActive && playState != PS_IDLE) {
        resumeUrl = streamUrl;
        resumeVolume = (fadeInWaiting || fadeInActive) ? fadeInTarget : currentVolume;
        logLine("[PLAY] stream paused for announcement");
        fadeOutStream(cfg.fadeMs);
    }
    bool switching = false;
    if (p.type == PEND_URL && !p.resume && !p.force && streamActive && playState == PS_PLAYING && cfg.switchFadeMs > 0) {
        fadeOutStream(cfg.switchFadeMs);
        switching = true;
        logLine("[PLAY] station change, faded out");
    }
    if (p.resume) {
        if (cfg.fadeMs > 0 && resumeVolume > 0) {
            fadeInMs = cfg.fadeMs;
            fadeInTarget = resumeVolume;
            applyVolume(0);
            fadeInWaiting = true;
            fadeInActive = false;
            fadeInStart = millis();
        } else {
            applyVolume(resumeVolume);
        }
    } else if (p.type == PEND_URL || p.type == PEND_FILE) {

        // Reihenfolge der Lautstaerke: ausdruecklicher Wert, sonst Wert des Senders (steckt schon in p.vol), sonst die allgemeine.
        // Order of the volume: explicit value, otherwise the value of the station (already in p.vol), otherwise the general one.

        int target = p.vol >= 0 ? p.vol : cfg.vol;

        // Jeder Start einer URL (aus dem Leerlauf oder als Senderwechsel nach dem Ausblenden) beginnt leise und blendet ein.
        // Every start of a URL (from idle or as a station change after the fade-out) begins silent and fades in.

        if (p.type == PEND_URL && cfg.switchFadeMs > 0 && target > 0) {
            fadeInMs = cfg.switchFadeMs;
            fadeInTarget = target;
            applyVolume(0);
            fadeInWaiting = true;
            fadeInActive = false;
            fadeInStart = millis();
        } else {
            applyVolume(target);
        }
    }
    switch (p.type) {
        case PEND_SAY: speakText(p); break;
        case PEND_URL:
            wantRadioUrl = p.text;
            lastRadioUrl = p.text;
            wantRadioVol = p.vol;
            wantRadioLive = true;
            startUrl(p.text);
            break;
        case PEND_FILE:
            {
                FxParams fp = fxFileParamsFor(p);
                fxApplyCfg();
                fx.mode = fp.mode;
                fx.wet = fp.wet;
                fx.bass = fp.bass;
                fx.treble = fp.treble;
                fx.pan = fp.pan;
                fx.panDs = fp.panDs;
            }
            startFile(p.text);
            break;
        case PEND_STOP:
            saveRadioState("", -1);
            annClear();
            resumeUrl = "";
            wantRadioUrl = "";
            lastError = "";

            // Ein laufendes Webradio wird vor dem Stopp langsam ausgeblendet; Ansagen und Dateien stoppen sofort.
            // A running web radio is faded out slowly before the stop; announcements and files stop immediately.

            if (streamActive && playState == PS_PLAYING) fadeOutStream(cfg.switchFadeMs);
            else if (nowKind == "file" && playState == PS_PLAYING) fadeOutStream(FILE_STOP_FADE_MS);
            stopPlayback();
            logLine("[PLAY] stopped");
            publishStatus(true);
            settleVolume();
            break;
        default: break;
    }
}

// Meldet das Ende einer Wiedergabe, auch wenn die Audio-Bibliothek keinen Rueckruf liefert.
// Detects the end of a playback even if the audio library gives no callback.

// Ist die zweite Datei fertig, wird die offen gehaltene Ausgabe beendet; holdName/holdAnnounce siehe audio_hold_after_eof().
// When the second file is finished, the output kept open is ended; see audio_hold_after_eof() for holdName/holdAnnounce.

extern String holdName;
extern volatile bool holdAnnounce;

void playbackWatch() {
    if (speechTail && (int32_t)(millis() - speechTailEnd) >= 0) {
        speechTail = false;
        if (audio) audio->stopSong();
        setIdle();
        return;
    }
    if (holdAnnounce) {
        holdAnnounce = false;
        nowFile = holdName;
        logLine("[MIX] first file ended, second file continues alone: " + holdName);
        publishStatus(true);
    }
    if (silenceCarrier && !mixAny()) {
        silenceCarrier = false;
        logLine("[MIX] second file finished");
        if (audio) audio->stopSong();
        setIdle();
        return;
    }
    if (playState == PS_PLAYING && millis() - playStartMillis > 1500 && audio && !audio->isRunning()) {
        logLine("[PLAY] finished");
        setIdle();
    }

    // Kein Ton (Dekoder nicht bereit) nach Start oder "Stream lost": Der Server liefert nichts, die Bibliothek wartet ohne Zeitlimit.
    // Dann den Stream selbst neu verbinden (ausdruecklich erzwungen, auch wenn es dieselbe URL ist).
    // No sound (decoder not ready) after the start or "Stream lost": the server delivers nothing and the library waits without a limit.
    // Then reconnect the stream ourselves (explicitly forced, even if it is the same URL).

    if (streamWaitingReady && streamActive && playState == PS_PLAYING && audio) {

        // Kommen noch Daten an (der Eingangspuffer aendert sich), ist der Server nur langsam: weiter warten.
        // If data is still arriving (the input buffer changes), the server is just slow: keep waiting.

        uint32_t fill = audio->inBufferFilled();
        if (fill != streamLastFill) {
            streamLastFill = fill;
            streamWaitSince = millis();
        }
    }
    unsigned long stallLimit = STREAM_READY_TIMEOUT_MS << (streamStalls > 3 ? 3 : streamStalls);
    if (stallLimit > STREAM_READY_TIMEOUT_MAX_MS) stallLimit = STREAM_READY_TIMEOUT_MAX_MS;
    if (streamWaitingReady && streamActive && playState == PS_PLAYING && pending.type == PEND_NONE && millis() - streamWaitSince > stallLimit) {
        logLine("[PLAY] no sound or data for " + String(stallLimit / 1000) + " s, reconnecting " + streamUrl);
        streamStalls++;
        streamWaitingReady = false;
        pending.type = PEND_URL;
        pending.text = streamUrl;
        pending.vol = wantRadioVol;
        pending.resume = false;
        pending.force = true;
    }

    // Haengt das Laden (Verbindung, Download) laenger als LOAD_TIMEOUT_MS, wird abgebrochen und das Audio-Objekt neu aufgebaut.
    // If loading (connection, download) hangs longer than LOAD_TIMEOUT_MS, it is aborted and the audio object is rebuilt.

    if (playState == PS_LOADING && millis() - loadStartMillis > LOAD_TIMEOUT_MS) {
        releaseAudio();
        failPlayback("Timeout while loading");
    }
}

// Reisst ein Live-Webradio ab (WLAN weg, Server weg), wird es mit wachsendem Abstand neu verbunden, bis jemand stoppt.
// If a live web radio drops (WiFi gone, server gone), it is reconnected with growing delays until someone stops it.

void radioKeepAlive() {
    if (safeMode || wantRadioUrl.isEmpty() || !wantRadioLive) return;
    if (playState == PS_PLAYING && millis() - playStartMillis > RADIO_STABLE_MS) radioRetryDelay = RADIO_RETRY_START_MS;
    if (playState != PS_IDLE || !resumeUrl.isEmpty() || pending.type != PEND_NONE || WiFi.status() != WL_CONNECTED) {
        radioRetryAt = 0;
        return;
    }
    unsigned long now = millis();
    if (radioRetryAt == 0) {
        radioRetryAt = now + radioRetryDelay;
        return;
    }
    if (now < radioRetryAt) return;
    radioRetryAt = 0;
    radioRetryDelay = radioRetryDelay * 2 > RADIO_RETRY_MAX_MS ? RADIO_RETRY_MAX_MS : radioRetryDelay * 2;
    logLine("[PLAY] radio reconnect " + wantRadioUrl);
    pending.type = PEND_URL;
    pending.text = wantRadioUrl;
    pending.vol = wantRadioVol;
    pending.resume = false;
    pending.force = false;
}
// Ereignisse der Audio-Bibliothek (kommen aus audio->loop()): ins Log schreiben, Ende der Wiedergabe melden.
// Events of the audio library (they come from audio->loop()): write them to the log, report the end of playback.

// Titelregel: enthaelt der Titel des Webradios eines der eingestellten Stichworte, wird die Lautstaerke angehoben; beim naechsten Titel
// oder beim Ende des Senders gilt wieder die vorherige Lautstaerke. Stichworte stehen durch Komma oder Semikolon getrennt, jedes
// kann mit "=Wert" seine eigene Lautstaerke haben (zum Beispiel "Cambodia=90, Thunder"), sonst gilt die Lautstaerke der Regel.
// Title rule: if the title of the web radio contains one of the configured keywords, the volume is raised; with the next title or
// at the end of the station the previous volume applies again. Keywords are separated by comma or semicolon, each can have its
// own volume with "=value" (for example "Cambodia=90, Thunder"), otherwise the volume of the rule applies.

bool titleRuleMatch(const String& title, String& keywordOut, int& volOut) {
    String t = title;
    t.toLowerCase();
    String rest = cfg.titleMatch;
    while (rest.length() > 0) {
        int cut = -1;
        for (size_t i = 0; i < rest.length(); i++) {
            if (rest[i] == ',' || rest[i] == ';') {
                cut = (int)i;
                break;
            }
        }
        String token = cut >= 0 ? rest.substring(0, cut) : rest;
        rest = cut >= 0 ? rest.substring(cut + 1) : String();
        token.trim();
        int vol = cfg.titleVol;
        int eq = token.lastIndexOf('=');
        if (eq > 0 && eq < (int)token.length() - 1) {
            String num = token.substring(eq + 1);
            num.trim();
            bool digits = num.length() > 0;
            for (size_t i = 0; i < num.length(); i++) {
                if (num[i] < '0' || num[i] > '9') digits = false;
            }
            if (digits) {
                vol = constrain((int)num.toInt(), 0, VOLUME_MAX);
                token = token.substring(0, eq);
                token.trim();
            }
        }
        if (token.isEmpty()) continue;
        String k = token;
        k.toLowerCase();
        if (t.indexOf(k) >= 0) {
            keywordOut = token;
            volOut = vol;
            return true;
        }
    }
    return false;
}

void titleRule(const String& title) {
    if (mixAny()) return;
    String keyword;
    int vol = cfg.titleVol;
    bool hit = nowKind == "radio" && cfg.titleMatch.length() > 0 && title.length() > 0 && titleRuleMatch(title, keyword, vol);
    if (hit && !titleBoost) {
        titleBoost = true;
        titleBoostSince = millis();

        // Kommt der Titel schon beim Einblenden, ist currentVolume noch niedrig: dann gilt das Ziel des Einblendens als vorherige Lautstaerke.
        // If the title arrives during the fade-in, currentVolume is still low: then the target of the fade-in counts as the previous volume.

        titleSavedVol = (fadeInWaiting || fadeInActive) ? fadeInTarget : currentVolume;
        titleBoostVol = vol;
        applyVolumeSmooth(vol);
        logLine("[TITLE] \"" + keyword + "\" matched, volume " + String(titleSavedVol) + " -> " + String(vol));
        publishStatus(true);
    } else if (hit && titleBoost && vol != titleBoostVol) {
        titleBoostVol = vol;
        applyVolumeSmooth(vol);
        logLine("[TITLE] \"" + keyword + "\" matched, volume -> " + String(vol));
        publishStatus(true);
    } else if (!hit && titleBoost) {
        titleBoost = false;
        applyVolumeSmooth(titleSavedVol);
        logLine("[TITLE] title changed, volume back to " + String(titleSavedVol));
        publishStatus(true);
    }
}

void onAudioEvent(Audio::msg_t m) {
    if (!audioEvtQueue) return;
    AudioEvt e;
    e.type = (uint8_t)m.e;
    strlcpy(e.text, m.msg ? m.msg : "", sizeof(e.text));
    xQueueSend(audioEvtQueue, &e, 0);
}

// Wird von der Audio-Bibliothek am Ende der Hauptdatei gefragt: laeuft noch eine zweite Datei, bleibt die Ausgabe mit Stille offen und der Mischer spielt sie zu Ende.
// Asked by the audio library at the end of the main file: if a second file is still playing, the output stays open with silence and the mixer plays it to its end.

String holdName;
volatile bool holdAnnounce = false;

bool audio_hold_after_eof() {
    MixTrack& m = mixT[MIX_ANN];
    // Am Dateiende liegt noch Ton im Ausgabepuffer; die Ausgabe bleibt offen, bis er (und ein Nachhall) gespielt ist.
    // At the end of the file sound is still in the output buffer; the output stays open until it (and a reverb tail) is played.

    if (nowKind == "speech" && !streamActive && !speechTail) {
        uint32_t tl = fxTailMs(annFx.mode, annFx.wet);
        if (tl < OUTPUT_DRAIN_MS) tl = OUTPUT_DRAIN_MS;
        speechTailEnd = millis() + tl;
        speechTail = true;
        return true;
    }
    if (speechTail) return true;
    if (nowKind == "file" && !streamActive && !silenceCarrier && m.inUse && m.active && !m.producerDone && m.path != TTS_FILE) {
        holdName = (m.onSd ? "sd:" : "") + m.path;
        holdAnnounce = true;
        silenceCarrier = true;
        return true;
    }
    return false;
}

void handleAudioEvent(uint8_t type, const String& text) {
    if (type == (uint8_t)Audio::evt_eof) {
        logLine("[AUDIO] end: " + text);
        silenceCarrier = false;
        setIdle();
    } else if (type == (uint8_t)Audio::evt_name) {
        nowName = text;
        publishStatus();
    } else if (type == (uint8_t)Audio::evt_streamtitle) {
        if (nowKind == "radio" && audio && titleQn < TITLE_Q_LEN) {
            uint32_t br = audio->getBitRate();
            if (br < 8000) br = 128000;
            unsigned long delayMs = (unsigned long)((uint64_t)audio->inBufferFilled() * 8000ULL / br) + 150;
            if (delayMs > 20000) delayMs = 20000;
            unsigned long due = millis() + delayMs;
            if (titleQn > 0 && (long)(due - titleQ[titleQn - 1].due) < 0) due = titleQ[titleQn - 1].due;
            titleQ[titleQn].text = text;
            titleQ[titleQn].due = due;
            titleQn++;
            logLine("[TITLE] \"" + text + "\" shown in " + String(delayMs) + " ms (buffered sound)");
        } else {
            nowTitle = text;
            titleRule(text);
            publishStatus();
        }
    } else if (type == (uint8_t)Audio::evt_genre) {
        if (nowKind == "radio") nowGenre = text;
    } else if (type == (uint8_t)Audio::evt_icydescription) {
        if (nowKind == "radio") nowDesc = text;
    } else if (type == (uint8_t)Audio::evt_icyurl) {
        if (nowKind == "radio") nowWeb = text;
    } else if (type == (uint8_t)Audio::evt_icylogo) {
        if (nowKind == "radio") nowLogo = text;
    } else if (type == (uint8_t)Audio::evt_lasthost) {
        if (nowKind == "radio") nowHost = text;
    } else if (type == (uint8_t)Audio::evt_bitrate) {
        if (nowKind == "radio") nowBitrate = (uint32_t)text.toInt();
    } else if (type == (uint8_t)Audio::evt_info || type == (uint8_t)Audio::evt_log) {
        if (text.indexOf("Stream lost") >= 0 && streamActive) {
            streamWaitingReady = true;
            streamWaitSince = millis();
        }
        if (text.indexOf("stream ready") >= 0 || text.indexOf("MP3Decoder has been initialized") >= 0) {
            streamWaitingReady = false;
            streamStalls = 0;
        }
        int lenAt = text.indexOf("Audio-Length:");
        if (lenAt >= 0 && nowKind == "radio") wantRadioLive = (text.substring(lenAt + 13).toInt() == 0);
        if (fadeInWaiting && text.indexOf("stream ready") >= 0) {
            fadeInWaiting = false;
            fadeInActive = true;
            fadeInStart = millis();
        }
        logLine("[AUDIO] " + text);
    }
}

// Arbeitet die Ereignisse der Audio-Bibliothek in der Hauptschleife ab (hoechstens 16 pro Durchlauf).
// Handles the events of the audio library in the main loop (at most 16 per pass).

void titleWatch() {

    // Ein Sender meldet das Ende eines Titels nicht; darum kann die Titelregel nach einer festen Zeit enden (Werbung nach dem Titel bleibt sonst laut).
    // A station does not report the end of a title; so the title rule can end after a fixed time (otherwise ads after the title stay loud).

    if (titleBoost && cfg.titleMaxS > 0 && millis() - titleBoostSince > (unsigned long)cfg.titleMaxS * 1000UL) {
        titleBoost = false;
        applyVolumeSmooth(titleSavedVol);
        logLine("[TITLE] time limit of " + String(cfg.titleMaxS) + " s reached, volume back to " + String(titleSavedVol));
        publishStatus(true);
    }
    if (titleQn == 0 || (long)(millis() - titleQ[0].due) < 0) return;
    String text = titleQ[0].text;
    for (int i = 1; i < titleQn; i++) titleQ[i - 1] = titleQ[i];
    titleQn--;
    titleQ[titleQn].text = "";
    if (nowKind != "radio") return;
    nowTitle = text;
    titleRule(text);
    publishStatus();
}

void audioEventPump() {
    if (!audioEvtQueue) return;
    AudioEvt e;
    for (int n = 0; n < 16 && xQueueReceive(audioEvtQueue, &e, 0) == pdTRUE; n++) handleAudioEvent(e.type, String(e.text));
}

// ---------------------------------------------------------------------------
// WLAN / WiFi

bool wifiHasCredentials() {
    for (int i = 0; i < 3; i++) {
        if (cfg.ssid[i].length() > 0) return true;
    }
    return false;
}

void startMdns() {
    MDNS.end();
    if (MDNS.begin(cfg.host.c_str())) {
        MDNS.addService("http", "tcp", 80);
        logLine("[mDNS] http://" + cfg.host + ".local/");
    }
}

bool connectWifi() {
    for (int i = 0; i < 3; i++) {
        if (cfg.ssid[i].isEmpty()) continue;
        logLine("[WiFi] Connect to: " + cfg.ssid[i]);
        WiFi.begin(cfg.ssid[i].c_str(), cfg.pass[i].c_str());
        unsigned long start = millis();
        while (millis() - start < WIFI_CONNECT_TIMEOUT_MS && WiFi.status() != WL_CONNECTED) {
            esp_task_wdt_reset();
            delay(250);
        }
        if (WiFi.status() == WL_CONNECTED) {
            WiFi.setSleep(false);
            logLine("[WiFi] Connected to: " + cfg.ssid[i]);
            logLine("[WiFi] IP address: " + WiFi.localIP().toString());
            startMdns();
            return true;
        }
        logLine("[WiFi] Connection failed or timed out");
        WiFi.disconnect();
    }
    return false;
}

void startAccessPoint() {
    String name = String(PROJECT_NAME) + "-setup-" + cfg.host.substring(cfg.host.length() > 6 ? cfg.host.length() - 6 : 0);
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP(name.c_str());
    apActive = true;
    logLine("[WiFi] Access point " + name + " started, http://192.168.4.1/");
}

// Ereignisse des WLAN-Treibers: hier nur Merker setzen, die Arbeit macht wifiWatch() in der Hauptschleife.
// Events of the WiFi driver: only set flags here, wifiWatch() does the work in the main loop.

void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) gotIpFlag = true;
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) lastDisconnectReason = info.wifi_sta_disconnected.reason;
}

int firstWifiSlot(int from) {
    for (int k = from; k < 3; k++) {
        if (cfg.ssid[k].length() > 0) return k;
    }
    return -1;
}

void startWifiAttempt(int idx) {
    wifiTryIdx = idx;
    wifiTryStart = millis();
    logLine("[WiFi] Connect to: " + cfg.ssid[idx]);
    WiFi.disconnect(false);
    WiFi.begin(cfg.ssid[idx].c_str(), cfg.pass[idx].c_str());
}

// Sofort neu versuchen, zum Beispiel nach geaenderten Zugangsdaten.
// Retry immediately, for example after changed credentials.

void wifiRetryNow() {
    wifiNextTry = 0;
    wifiTryIdx = -1;
    wifiBackoff = WIFI_BACKOFF_START_MS;
}

// Haelt das WLAN: der Treiber verbindet selbst neu; bleibt die Verbindung weg, probiert dies der Reihe nach alle gespeicherten
// Netze ohne die Hauptschleife zu blockieren, mit wachsendem Abstand. Nach WIFI_RESTART_AFTER_MS ohne WLAN: Neustart.
// Keeps the WiFi: the driver reconnects by itself; if the connection stays away, this tries all stored networks in turn
// without blocking the main loop, with growing delays. After WIFI_RESTART_AFTER_MS without WiFi: restart.

void wifiWatch() {
    unsigned long now = millis();
    if (WiFi.status() == WL_CONNECTED) {
        if (gotIpFlag || wifiLostAt != 0) {
            gotIpFlag = false;
            if (wifiLostAt != 0) {
                wifiReconnects++;
                logLine("[WiFi] reconnected after " + String((now - wifiLostAt) / 1000) + " s, IP " + WiFi.localIP().toString());
            }
            wifiLostAt = 0;
            wifiTryIdx = -1;
            wifiBackoff = WIFI_BACKOFF_START_MS;
            WiFi.setSleep(false);
            startMdns();

            // Nach dem Wiederkommen sofort MQTT neu verbinden.
            // Reconnect MQTT right away once the WiFi is back.

            lastMqttTry = 0;
            mqttBackoff = MQTT_BACKOFF_START_MS;
        }
        if (apActive) {
            WiFi.softAPdisconnect(true);
            WiFi.mode(WIFI_STA);
            apActive = false;
            logLine("[WiFi] Access point stopped");
        }
        return;
    }
    if (!wifiHasCredentials()) return;
    if (wifiLostAt == 0) {
        wifiLostAt = now;
        wifiNextTry = now + WIFI_FIRST_RETRY_MS;
        logLine("[WiFi] connection lost, reason " + String((int)lastDisconnectReason));
    }
    if (!apActive && now - wifiLostAt > WIFI_RESTART_AFTER_MS) {
        logLine("[WiFi] no connection for " + String((now - wifiLostAt) / 1000) + " s, restarting");
        delay(200);
        prefs.putBool("quiet", true);
        ESP.restart();
    }
    if (wifiTryIdx >= 0) {
        if (now - wifiTryStart < WIFI_ATTEMPT_TIMEOUT_MS) return;
        logLine("[WiFi] attempt to " + cfg.ssid[wifiTryIdx] + " timed out");
        int next = firstWifiSlot(wifiTryIdx + 1);
        if (next >= 0) {
            startWifiAttempt(next);
        } else {
            wifiTryIdx = -1;
            wifiNextTry = now + wifiBackoff;
            wifiBackoff = wifiBackoff * 2 > WIFI_BACKOFF_MAX_MS ? WIFI_BACKOFF_MAX_MS : wifiBackoff * 2;
        }
        return;
    }
    if (now >= wifiNextTry) startWifiAttempt(firstWifiSlot(0));
}
// Zugangsdaten per USB: Zeile "WIFI:<SSID><Tab><Passwort>"; nur wenn noch kein Passwort gespeichert ist.
// Credentials via USB: line "WIFI:<SSID><Tab><password>"; only while no password is stored yet.

void checkSerialWifi() {
    if (cfg.pass[0].length() > 0) return;
    unsigned long start = millis();
    String line;
    while (millis() - start < SERIAL_PROVISION_WINDOW_MS) {
        esp_task_wdt_reset();
        while (Serial.available()) {
            char c = (char)Serial.read();
            if (c != '\n') {
                if (c != '\r' && line.length() < 120) line += c;
                continue;
            }
            if (line.startsWith("WIFI:")) {
                int tab = line.indexOf('\t');
                String ssid = tab > 0 ? line.substring(5, tab) : line.substring(5);
                String pass = tab > 0 ? line.substring(tab + 1) : "";
                if (ssid.length() >= 1 && ssid.length() <= 32 && (pass.isEmpty() || (pass.length() >= 8 && pass.length() <= 63))) {
                    cfg.ssid[0] = ssid;
                    cfg.pass[0] = pass;
                    prefs.putString("ssid1", ssid);
                    prefs.putString("pass1", pass);
                    Serial.println("[PROV] ok");
                    logLine("[PROV] WiFi saved: " + ssid);
                    return;
                }
                Serial.println("[PROV] error");
            }
            line = "";
        }
        delay(20);
    }
}

// ---------------------------------------------------------------------------
// Befehle / commands

// Gemeinsame Befehle fuer REST-API und MQTT: pruefen, in die Warteschlange stellen; Rueckgabe leer = angenommen, sonst Fehlertext.
// Shared commands for the REST API and MQTT: validate, queue; empty return = accepted, otherwise the error text.

String commandSay(const String& textIn, const String& lang, const String& voice, int rate, int vol, bool save, bool useFx, uint64_t atMs) {
    String text = textIn;
    text.trim();
    if (text.isEmpty()) return "Kein Text angegeben";
    if (text.length() > TTS_MAX_CHARS) return "Text zu lang (max. " + String(TTS_MAX_CHARS) + " Zeichen)";
    Pending q;
    q.type = PEND_SAY;
    q.text = text;
    q.lang = lang;
    q.voice = voice;
    q.rate = rate;
    q.vol = vol;
    q.save = save;
    q.noFx = !useFx;
    q.atMs = atMs;

    // Ohne API-Schluessel nur, wenn der Text lokal gespeichert vorliegt.
    // Without an API key only if the text is stored locally.

    if (cfg.vkey.isEmpty() && ttsLocate(q).kind == 0) return "Kein VoiceRSS-API-Schluessel gespeichert";
    if (!annPush(q)) return "Warteschlange voll (max. " + String(ANN_QUEUE_LEN) + ")";
    return "";
}

// Uhrzeit als Satz in der Sprache der Stimme (de: mit Zahlwoertern, "Es ist zwoelf Uhr dreissig."; andere Sprachen mit Ziffern); leer, wenn die Uhrzeit fehlt.
// Time as a sentence in the language of the voice (de: with number words, "Es ist zwoelf Uhr dreissig."; other languages with digits); empty if the time is not known.

static String deNumber(int n, bool beforeUhr) {
    static const char* const ones[] = {"null", "eins", "zwei", "drei", "vier", "f\xC3\xBCnf", "sechs", "sieben", "acht", "neun", "zehn", "elf", "zw\xC3\xB6lf", "dreizehn", "vierzehn", "f\xC3\xBCnfzehn", "sechzehn", "siebzehn", "achtzehn", "neunzehn"};
    static const char* const tens[] = {"", "", "zwanzig", "drei\xC3\x9F" "ig", "vierzig", "f\xC3\xBCnfzig"};
    if (n < 20) return (n == 1 && beforeUhr) ? String("ein") : String(ones[n]);
    int t = n / 10, o = n % 10;
    if (o == 0) return String(tens[t]);
    return String(o == 1 ? "ein" : ones[o]) + "und" + tens[t];
}

String timeSpeechText(const String& langIn) {
    if (!timeIsValid()) return "";
    time_t now = time(nullptr);
    struct tm ti;
    localtime_r(&now, &ti);
    int h = ti.tm_hour, m = ti.tm_min;
    String lang = langIn.length() > 0 ? langIn : cfg.vlang;
    lang.toLowerCase();
    String code = lang.substring(0, 2);
    char buf[8];
    snprintf(buf, sizeof(buf), "%d:%02d", h, m);
    if (code == "de") return "Es ist " + deNumber(h, true) + " Uhr" + (m ? " " + deNumber(m, false) : String()) + ".";
    if (code == "en") return String("It is ") + buf + ".";
    if (code == "fr") return "Il est " + String(h) + " heures" + (m ? " " + String(m) : String()) + ".";
    if (code == "es") return String("Son las ") + buf + ".";
    if (code == "it") return String("Sono le ") + buf + ".";
    return String(buf);
}

String commandSayTime(const String& lang, const String& voice, int rate, int vol, bool useFx) {
    String text = timeSpeechText(lang);
    if (text.isEmpty()) return "Uhrzeit nicht verfuegbar (NTP)";
    return commandSay(text, lang, voice, rate, vol, false, useFx);
}

String commandPlayUrl(const String& urlIn, int vol) {
    String url = urlIn;
    url.trim();
    if (!url.startsWith("http://") && !url.startsWith("https://")) return "URL muss mit http:// oder https:// beginnen";
    dirSess.active = false;
    pending.type = PEND_URL;
    pending.text = url;
    pending.vol = vol;
    pending.resume = false;
    pending.force = false;
    return "";
}

// Mischt die Dateien eines Ordners (Fisher-Yates mit dem Hardware-Zufallsgenerator). Die erste Datei ist nie die, mit der die letzte
// Sitzung dieses Ordners begann (avoid), und bei einer neuen Runde nie die zuletzt gespielte; so ist die Reihenfolge jedes Mal eine andere.
// Shuffles the files of a folder (Fisher-Yates with the hardware random generator). The first file is never the one the last session of this
// folder started with (avoid), and in a new round never the one played last; so the order is different every time.

void dirShuffle(std::vector<String>& v, const String& avoid) {
    for (size_t i = v.size(); i > 1; i--) {
        size_t j = esp_random() % i;
        std::swap(v[i - 1], v[j]);
    }
    if (v.size() > 1 && avoid.length() > 0 && v[0] == avoid) {
        size_t j = 1 + esp_random() % (v.size() - 1);
        std::swap(v[0], v[j]);
    }
}

// Beginnt eine Ordner-Sitzung (shuffle = zufaellige Reihenfolge, loop = endlos); die Dateien kommen einzeln in die Warteschlange.
// Starts a folder session (shuffle = random order, loop = endless); the files are put into the queue one at a time.

String commandPlayDir(const String& refIn, int vol, bool shuffle = false, int loop = 1) {
    String dir = refIn.substring(3);
    if (!dir.startsWith("/")) dir = "/" + dir;
    std::vector<SdEntry> list;
    if (!sdReady) return "SD-Karte nicht verfuegbar";
    if (!sdListDir(dir, list)) return "Ordner nicht gefunden";
    if (!dir.endsWith("/")) dir += "/";
    DirSession s;
    for (size_t i = 0; i < list.size(); i++) {
        if (!list[i].dir) s.names.push_back("sd:" + dir + list[i].name);
    }
    if (s.names.empty()) return "Keine MP3-Dateien im Ordner";
    s.active = true;
    s.shuffle = shuffle;
    s.loop = loop;
    s.vol = vol;
    s.dir = dir;
    if (shuffle) {
        String last = prefs.getString("dirfirst", "");
        String avoid = last.startsWith(dir + "|") ? last.substring(dir.length() + 1) : String();
        dirShuffle(s.names, avoid);
        prefs.putString("dirfirst", dir + "|" + s.names[0]);
    }
    logLine("[DIR] session " + dir + ": " + String(s.names.size()) + " files" + (shuffle ? ", shuffled, first " + s.names[0] : String()) + (loop != 1 ? ", loop " + String(loop) : String()));
    dirSess = s;
    return "";
}

// Ordner-Sitzung fuer den Flash: "/" ist der Ordner der MP3-Dateien, "ansagen/" der Unterordner mit den gespeicherten Texten.
// Folder session for the flash: "/" is the folder of the MP3 files, "ansagen/" the subfolder with the saved texts.

String commandPlayDirFlash(const String& refIn, int vol, bool shuffle, int loop) {
    String sub = refIn;
    sub.trim();
    while (sub.startsWith("/")) sub.remove(0, 1);
    if (sub.endsWith("/")) sub.remove(sub.length() - 1);
    if (!sub.isEmpty() && sub != TTS_FLASH_SUB) return "Ordner nicht gefunden";
    if (!fsReady) return "Dateisystem nicht verfuegbar";
    String path = String(MP3_DIR) + (sub.isEmpty() ? String() : "/" + sub);
    String prefix = sub.isEmpty() ? String() : sub + "/";
    File d = LittleFS.open(path);
    if (!d || !d.isDirectory()) return "Ordner nicht gefunden";
    DirSession s;
    File e = d.openNextFile();
    while (e) {
        if (!e.isDirectory()) {
            String n = String(e.name());
            n = n.substring(n.lastIndexOf('/') + 1);
            String l = n;
            l.toLowerCase();
            if (l.endsWith(".mp3")) s.names.push_back(prefix + n);
        }
        e = d.openNextFile();
    }
    d.close();
    if (s.names.empty()) return "Keine MP3-Dateien im Ordner";
    std::sort(s.names.begin(), s.names.end(), [](const String& a, const String& b) { return a < b; });
    String key = "flash:/" + prefix;
    s.active = true;
    s.shuffle = shuffle;
    s.loop = loop;
    s.vol = vol;
    s.dir = key;
    if (shuffle) {
        String last = prefs.getString("dirfirst", "");
        String avoid = last.startsWith(key + "|") ? last.substring(key.length() + 1) : String();
        dirShuffle(s.names, avoid);
        prefs.putString("dirfirst", key + "|" + s.names[0]);
    }
    logLine("[DIR] session " + key + ": " + String(s.names.size()) + " files" + (shuffle ? ", shuffled, first " + s.names[0] : String()) + (loop != 1 ? ", loop " + String(loop) : String()));
    dirSess = s;
    return "";
}

// Gibt der Warteschlange die naechste Datei der Ordner-Sitzung, sobald nichts mehr wartet oder laeuft; Ansagen dazwischen kommen zuerst.
// Gives the queue the next file of the folder session as soon as nothing is waiting or running; announcements in between come first.

void dirFeed() {
    if (!dirSess.active || annCount > 0 || pending.type != PEND_NONE || announceBusy() || playState == PS_LOADING) return;
    if (millis() - dirSess.lastFeed < 400) return;
    if (!sdReady && dirSess.names.size() > 0 && dirSess.names[0].startsWith("sd:")) {   // nur Dateien der Karte brauchen die Karte / only files of the card need the card
        dirSess.active = false;
        return;
    }
    if (dirSess.pos >= dirSess.names.size()) {
        if (dirSess.loop >= 0 && dirSess.round >= dirSess.loop) {
            logLine("[DIR] session finished");
            dirSess.active = false;
            return;
        }
        dirSess.pos = 0;
        dirSess.round++;
        if (dirSess.shuffle) dirShuffle(dirSess.names, dirSess.lastPlayed);
        logLine("[DIR] new round" + String(dirSess.shuffle ? ", shuffled" : ""));
    }
    Pending q;
    q.type = PEND_FILE;
    q.text = dirSess.names[dirSess.pos++];
    q.vol = dirSess.vol;
    q.pan = dirSess.pan;
    q.panDs = dirSess.panDs;
    dirSess.lastPlayed = q.text;
    dirSess.lastFeed = millis();
    annPush(q);
}
String commandPlayDirFlash(const String& refIn, int vol, bool shuffle, int loop);

// Stereo-Position eines Aufrufs lesen: pan = off, left, right, lr, rl oder pp; pansec = Dauer eines Durchgangs in Sekunden (0,5 bis 20). Leer = allgemeine Einstellung.
// Read the stereo position of a call: pan = off, left, right, lr, rl or pp; pansec = duration of one pass in seconds (0.5 to 20). Empty = general setting.

String panArgs(String pan, String sec, int& pn, int& pds) {
    pn = -1;
    pds = -1;
    pan.trim();
    pan.toLowerCase();
    if (!pan.isEmpty()) {
        if (pan == "off" || pan == "aus" || pan == "0") pn = 0;
        else if (pan == "lr") pn = 1;
        else if (pan == "rl") pn = 2;
        else if (pan == "pp" || pan == "wandern") pn = 3;
        else if (pan == "left" || pan == "links" || pan == "l") pn = 4;
        else if (pan == "right" || pan == "rechts" || pan == "r") pn = 5;
        else return "pan: off, left, right, lr, rl oder pp";
    }
    sec.trim();
    if (!sec.isEmpty()) pds = constrain((int)(sec.toFloat() * 10.0f + 0.5f), 5, 200);
    return "";
}

String commandPlayFileFx(const String& nameIn, int vol, bool shuffle, int loop, int pan, int panDs) {
    String name = nameIn;
    name.trim();
    if (name.isEmpty()) return "Kein Dateiname angegeben";
    if (name.startsWith("sd:") && name.endsWith("/")) {
        String r = commandPlayDir(name, vol, shuffle, loop);
        if (r.isEmpty()) {
            dirSess.pan = pan;
            dirSess.panDs = panDs;
        }
        return r;
    }
    if (!name.startsWith("sd:") && name.endsWith("/")) {
        String r = commandPlayDirFlash(name, vol, shuffle, loop);
        if (r.isEmpty()) {
            dirSess.pan = pan;
            dirSess.panDs = panDs;
        }
        return r;
    }
    // Eine einzelne Datei mit loop=1 wiederholt sich endlos: eine Sitzung mit nur dieser Datei (Stopp beendet sie).
    // A single file with loop=1 repeats endlessly: a session with only this file (stop ends it).

    if (loop > 1 || loop < 0) {
        FileRef r = resolveFile(name);
        if (!r.ok) return String(r.sd && !sdReady ? "SD-Karte nicht verfuegbar" : "Datei nicht gefunden");
        DirSession s;
        s.names.push_back(name);
        s.active = true;
        s.loop = loop;
        s.vol = vol;
        s.pan = pan;
        s.panDs = panDs;
        s.dir = "loop:" + name;
        logLine("[DIR] loop session: " + name);
        dirSess = s;
        return "";
    }
    Pending q;
    q.type = PEND_FILE;
    q.text = name;
    q.vol = vol;
    q.pan = pan;
    q.panDs = panDs;
    if (!annPush(q)) return "Warteschlange voll (max. " + String(ANN_QUEUE_LEN) + ")";
    return "";
}

String commandPlayFile(const String& nameIn, int vol, bool shuffle = false, int loop = 1) {
    return commandPlayFileFx(nameIn, vol, shuffle, loop, -1, -1);
}

// Gespeicherten Platz abspielen: sel ist die Nummer 1 bis RADIO_SLOTS oder der Name (Gross-/Kleinschreibung egal).
// Play a stored slot: sel is the number 1 to RADIO_SLOTS or the name (case does not matter).

String commandPlayStation(const String& selIn, int vol) {
    String sel = selIn;
    sel.trim();
    if (sel.isEmpty()) return "Platznummer oder Name angeben";
    int slot = -1;
    if (sel.toInt() >= 1 && sel.toInt() <= RADIO_SLOTS && String(sel.toInt()) == sel) {
        slot = sel.toInt() - 1;
    } else {
        for (int i = 0; i < RADIO_SLOTS; i++) {
            if (cfg.radioName[i].length() > 0 && cfg.radioName[i].equalsIgnoreCase(sel)) slot = i;
        }
    }
    if (slot < 0) return "Platz nicht gefunden";
    if (cfg.radioUrl[slot].isEmpty()) return "Platz " + String(slot + 1) + " ist leer";
    return commandPlayUrl(cfg.radioUrl[slot], vol >= 0 ? vol : cfg.radioVol[slot]);
}

// Liste der gespeicherten Sender als JSON, fuer REST (/api/stations) und MQTT (.../stations).
// List of the stored stations as JSON, for REST (/api/stations) and MQTT (.../stations).

String stationsJson() {
    String j = "{\"stations\":[";
    bool first = true;
    for (int i = 0; i < RADIO_SLOTS; i++) {
        if (cfg.radioUrl[i].isEmpty()) continue;
        if (!first) j += ",";
        first = false;
        j += "{\"n\":" + String(i + 1) + ",\"name\":\"" + jsonEscape(cfg.radioName[i]) + "\",\"url\":\"" + jsonEscape(cfg.radioUrl[i]) + "\",\"vol\":" + (cfg.radioVol[i] >= 0 ? String(cfg.radioVol[i]) : String("null")) + "}";
    }
    return j + "]}";
}

void commandStop() {
    annClear();
    pending.type = PEND_STOP;
}

void commandVolume(int v, int ms = -1) {
    cfg.vol = constrain(v, 0, VOLUME_MAX);
    prefs.putInt("vol", cfg.vol);
    applyVolumeSmooth(cfg.vol, ms);
}

// Stumm schalten oder aufheben: on, off oder toggle (auch 1, 0, true, false). Ohne laufenden Ton gilt der Zustand sofort, sonst blendet er sanft.
// Switch mute on or off: on, off or toggle (also 1, 0, true, false). Without playing sound the state applies at once, otherwise it fades.

void publishMute();

String commandMute(const String& arg) {
    String a = arg;
    a.trim();
    a.toLowerCase();
    bool on;
    if (a == "toggle" || a == "t") on = !muted;
    else if (a == "1" || a == "true" || a == "on" || a == "yes" || a == "mute") on = true;
    else if (a == "0" || a == "false" || a == "off" || a == "no" || a == "unmute") on = false;
    else return "mute: on, off oder toggle angeben";
    muted = on;
    if (playState != PS_PLAYING) muteGainQ15 = on ? 0 : 32768;
    logLine(String("[VOL] mute ") + (on ? "on" : "off"));
    publishMute();
    return String();
}


// Steuer-Aktionen eines Pins ohne Text: Radio starten, Sender vor/zurueck, lauter/leiser, Stumm, Stopp. Bei lauter/leiser gilt die Zahl
// als Schrittweite (Standard 5).
// Control actions of a pin without text: start radio, next/previous station, louder/quieter, mute, stop. For louder/quieter the number is
// the step size (default 5).

bool pinTypeIsControl(const String& t) {
    return t == "radio" || t == "next" || t == "prev" || t == "volup" || t == "voldown" || t == "mute" || t == "stop";
}

String commandPinControl(const String& type, const String& x, int vol) {
    if (type == "stop") {
        commandStop();
        return String();
    }
    if (type == "mute") return commandMute("toggle");
    if (type == "volup" || type == "voldown") {
        int step = vol > 0 ? vol : 5;
        commandVolume(cfg.vol + (type == "volup" ? step : -step));
        return String();
    }
    String cur = wantRadioUrl.length() > 0 ? wantRadioUrl : lastRadioUrl;
    int slot = -1;
    for (int i = 0; i < RADIO_SLOTS; i++) {
        if (cfg.radioUrl[i].length() > 0 && cfg.radioUrl[i] == cur) slot = i;
    }
    if (type == "radio") {
        if (playState == PS_PLAYING && wantRadioUrl.length() > 0) return String();
        if (slot < 0) {
            for (int i = RADIO_SLOTS - 1; i >= 0; i--) {
                if (cfg.radioUrl[i].length() > 0) slot = i;
            }
        }
    } else {
        int dir = type == "next" ? 1 : -1;
        int start = slot < 0 ? (dir > 0 ? RADIO_SLOTS - 1 : 0) : slot;
        int found = -1;
        for (int k = 1; k <= RADIO_SLOTS; k++) {
            int i = ((start + dir * k) % RADIO_SLOTS + RADIO_SLOTS) % RADIO_SLOTS;
            if (cfg.radioUrl[i].length() > 0) {
                found = i;
                break;
            }
        }
        slot = found;
    }
    if (slot < 0) return "Keine Sender gespeichert";
    return commandPlayUrl(cfg.radioUrl[slot], vol >= 0 ? vol : cfg.radioVol[slot]);
}
// Zahl aus Text; leer = Standardwert def.
// Number from text; empty = default value def.

int numberOr(const String& s, int def) {
    return s.isEmpty() ? def : (int)s.toInt();
}

// Schalter aus Text: 1, true, on oder yes.
// Switch from text: 1, true, on or yes.

bool flagOn(const String& s) {
    String t = s;
    t.trim();
    t.toLowerCase();
    return t == "1" || t == "true" || t == "on" || t == "yes";
}
// Anzahl der Wiedergaben aus Text: leer, 0 oder 1 = einmal, ab 2 so oft, true/on/yes/endless oder eine negative Zahl = endlos (-1).
// Number of plays from text: empty, 0 or 1 = once, from 2 that many times, true/on/yes/endless or a negative number = endless (-1).

int loopCount(const String& s) {
    String t = s;
    t.trim();
    t.toLowerCase();
    if (t.isEmpty()) return 1;
    if (t == "true" || t == "on" || t == "yes" || t == "ja" || t == "endless" || t == "endlos") return -1;
    int v = (int)t.toInt();
    if (v < 0) return -1;
    return v < 2 ? 1 : (v > 1000 ? 1000 : v);
}
// ---------------------------------------------------------------------------
// MQTT

String playStateName() {
    if (playState == PS_LOADING) return "loading";
    if (playState == PS_PLAYING) return "playing";
    return "idle";
}

void publishStatus(bool force) {
    String now = nowText();
    if (now != lastPublishedNow && mqttClient.connected()) {
        lastPublishedNow = now;
        mqttClient.publish((mqttBaseTopic() + "/now").c_str(), now.c_str(), true);
    }
    String state = playStateName();
    if (lastError.length() > 0 && playState == PS_IDLE) state = "error: " + lastError;
    if (!force && state == lastPublishedState) return;
    lastPublishedState = state;
    if (mqttClient.connected()) mqttClient.publish((mqttBaseTopic() + "/status").c_str(), state.c_str(), true);
}

// Befehle per MQTT: say (Text oder JSON), play (URL oder Dateiname, Text oder JSON), url, file, station (Platz oder Name), stop, volume. Fehler erscheinen in status.
// Commands via MQTT: say (text or JSON), play (URL or file name, text or JSON), url, file, station (slot or name), stop, volume. Errors show up in status.

void rejectCommand(const String& why) {
    lastError = why;
    logLine("[MQTT] rejected: " + why);
    publishStatus(true);
}

// Home Assistant: MQTT-Discovery. Das Geraet legt seine Entitaeten (Status, Titel, Lautstaerke, Ansage, Stopp, Sender) selbst an.
// Home Assistant: MQTT discovery. The device creates its entities (status, title, volume, announcement, stop, station) by itself.

bool haRemovePending = false;

struct HaEnt {
    const char* comp;
    const char* key;
    const char* name;
    const char* extra;
};

static const HaEnt HA_ENTS[] = {
    {"sensor", "status", "Status", "\"stat_t\":\"~/status\",\"icon\":\"mdi:speaker\""},
    {"sensor", "now", "L\xC3\xA4uft gerade", "\"stat_t\":\"~/now\",\"icon\":\"mdi:music-note\""},
    {"number", "volume", "Lautst\xC3\xA4rke", "\"cmd_t\":\"~/volume\",\"stat_t\":\"~/volume/general\",\"min\":0,\"max\":100,\"step\":1,\"mode\":\"slider\",\"icon\":\"mdi:volume-high\""},
    {"text", "say", "Ansage", "\"cmd_t\":\"~/say\",\"min\":0,\"max\":500,\"icon\":\"mdi:account-voice\""},
    {"button", "stop", "Stopp", "\"cmd_t\":\"~/stop\",\"icon\":\"mdi:stop\""},
    {"switch", "mute", "Stumm", "\"cmd_t\":\"~/mute\",\"stat_t\":\"~/muted\",\"payload_on\":\"on\",\"payload_off\":\"off\",\"state_on\":\"on\",\"state_off\":\"off\",\"icon\":\"mdi:volume-off\""},
};

static String haTopic(const char* comp, const char* key) {
    return String("homeassistant/") + comp + "/" + cfg.host + "_" + key + "/config";
}

static String haHead(const char* key, const char* name) {
    return "{\"~\":\"" + mqttBaseTopic() + "\",\"name\":\"" + name + "\",\"uniq_id\":\"" + cfg.host + "_" + key + "\",\"avty_t\":\"~/availability\",\"dev\":{\"ids\":[\"netspeaker_" +
           cfg.host + "\"],\"name\":\"" + jsonEscape(cfg.host) + "\",\"mf\":\"NetSpeaker\",\"mdl\":\"ESP32-S3\",\"cu\":\"http://" + WiFi.localIP().toString() + "/\"},";
}

// Senderauswahl: die Namen der gespeicherten Sender als Optionen; nach jeder Aenderung der Liste neu.
// Station selection: the names of the stored stations as options; again after every change of the list.

void haSelect() {
    if (!mqttClient.connected()) return;
    String topic = haTopic("select", "station");
    String opts;
    for (int i = 0; i < RADIO_SLOTS; i++) {
        if (cfg.radioUrl[i].isEmpty() || cfg.radioName[i].isEmpty() || opts.indexOf("\"" + jsonEscape(cfg.radioName[i]) + "\"") >= 0) continue;
        opts += String(opts.isEmpty() ? "" : ",") + "\"" + jsonEscape(cfg.radioName[i]) + "\"";
    }
    if (opts.isEmpty()) {
        mqttClient.publish(topic.c_str(), (const uint8_t*)"", 0, true);
        return;
    }
    String j = haHead("station", "Sender") + "\"cmd_t\":\"~/station\",\"optimistic\":true,\"icon\":\"mdi:radio\",\"options\":[" + opts + "]}";
    mqttClient.publish(topic.c_str(), j.c_str(), true);
}

void haPublish() {
    if (!mqttClient.connected()) return;
    for (const HaEnt& e : HA_ENTS) {
        String j = haHead(e.key, e.name) + e.extra + "}";
        mqttClient.publish(haTopic(e.comp, e.key).c_str(), j.c_str(), true);
    }
    haSelect();
    logLine("[MQTT] Home Assistant discovery published");
}

void haRemove() {
    if (!mqttClient.connected()) return;
    for (const HaEnt& e : HA_ENTS) mqttClient.publish(haTopic(e.comp, e.key).c_str(), (const uint8_t*)"", 0, true);
    mqttClient.publish(haTopic("select", "station").c_str(), (const uint8_t*)"", 0, true);
    logLine("[MQTT] Home Assistant discovery removed");
}

// Veroeffentlicht die Senderliste (retained) unter <Basis>/stations; auch nach jeder Aenderung der Liste.
// Publishes the station list (retained) under <base>/stations; also after every change of the list.

void publishStations() {
    if (!mqttClient.connected()) return;
    if (!mqttClient.publish((mqttBaseTopic() + "/stations").c_str(), stationsJson().c_str(), true)) logLine("[MQTT] station list not published (too large for the buffer?)");
    if (cfg.haDisc) haSelect();
}

// Meldet die Lautstaerken per MQTT (retained): <Basis>/volume/state = gerade wirkende, <Basis>/volume/general = allgemeine.
// Reports the volumes via MQTT (retained): <base>/volume/state = currently effective, <base>/volume/general = general.

void publishMute() {
    if (!mqttClient.connected()) return;
    mqttClient.publish((mqttBaseTopic() + "/muted").c_str(), muted ? "on" : "off", true);
}

void publishVolumes(bool force) {
    if (!mqttClient.connected()) return;
    if (force || currentVolume != lastPublishedVol) {
        lastPublishedVol = currentVolume;
        mqttClient.publish((mqttBaseTopic() + "/volume/state").c_str(), String(currentVolume).c_str(), true);
    }
    if (force || cfg.vol != lastPublishedGeneral) {
        lastPublishedGeneral = cfg.vol;
        mqttClient.publish((mqttBaseTopic() + "/volume/general").c_str(), String(cfg.vol).c_str(), true);
    }
    if (force) publishMute();
}

void onMqttMessage(char* topic, uint8_t* payload, unsigned int length) {
    String t = String(topic);
    String body;
    body.reserve(length);
    for (unsigned int i = 0; i < length; i++) body += (char)payload[i];
    body.trim();
    bool isJson = body.startsWith("{");
    String base = mqttBaseTopic();
    String err;

    // Befehle an ein Gruppen-Topic gelten wie Befehle an das eigene Basis-Topic.
    // Commands sent to a group topic count like commands sent to the own base topic.

    if (!t.startsWith(base + "/")) {
        for (int i = 0; i < 5; i++) {
            String g = mqttGroupTopic(i);
            if (g.length() > 0 && t.startsWith(g + "/")) {
                t = base + t.substring(g.length());
                break;
            }
        }
    }
    if (t == base + "/saytime") {
        int v = -1, rt = 99;
        String lg, vc;
        bool fxOn = true;
        if (isJson) {
            lg = jsonGet(body, "lang");
            vc = jsonGet(body, "voice");
            rt = numberOr(jsonGet(body, "rate"), 99);
            v = numberOr(jsonGet(body, "vol"), -1);
            fxOn = jsonGet(body, "fx").isEmpty() || flagOn(jsonGet(body, "fx"));
        } else if (body.length() > 0) {
            v = numberOr(body, -1);
        }
        err = commandSayTime(lg, vc, rt, v, fxOn);
    } else if (t == base + "/say") {
        if (isJson) err = commandSay(jsonGet(body, "text"), jsonGet(body, "lang"), jsonGet(body, "voice"), numberOr(jsonGet(body, "rate"), 99), numberOr(jsonGet(body, "vol"), -1), flagOn(jsonGet(body, "save")), jsonGet(body, "fx").isEmpty() || flagOn(jsonGet(body, "fx")), strtoull(jsonGet(body, "at").c_str(), nullptr, 10));
        else err = commandSay(body, "", "", 99, -1);
    } else if (t == base + "/play" || t == base + "/url" || t == base + "/file") {
        String url = body, file = body;
        int v = -1;
        bool shuffle = false;
        int loop = 1;
        int pn = -1, pds = -1;
        String panErr;
        if (isJson) {
            url = jsonGet(body, "url");
            file = jsonGet(body, "file");
            v = numberOr(jsonGet(body, "vol"), -1);
            shuffle = flagOn(jsonGet(body, "shuffle"));
            loop = loopCount(jsonGet(body, "loop"));
            panErr = panArgs(jsonGet(body, "pan"), jsonGet(body, "pansec"), pn, pds);
        }
        bool wantUrl = t == base + "/url" || (t == base + "/play" && (url.startsWith("http://") || url.startsWith("https://")));
        if (t == base + "/file") wantUrl = false;
        if (wantUrl) err = commandPlayUrl(url, v);
        else err = panErr.isEmpty() ? commandPlayFileFx(file, v, shuffle, loop, pn, pds) : panErr;
    } else if (t == base + "/favorite") {
        if (isJson) {
            String sel = jsonGet(body, "key");
            if (sel.isEmpty()) sel = jsonGet(body, "n");
            err = commandPlayFavorite(sel, numberOr(jsonGet(body, "vol"), -1));
        } else {
            err = commandPlayFavorite(body, -1);
        }
    } else if (t == base + "/station") {
        if (isJson) err = commandPlayStation(jsonGet(body, "name").length() > 0 ? jsonGet(body, "name") : jsonGet(body, "n"), numberOr(jsonGet(body, "vol"), -1));
        else err = commandPlayStation(body, -1);
    } else if (t == base + "/list") {
        publishStations();
        publishFavorites(true);
    } else if (t == base + "/stop") {
        commandStop();
    } else if (t == base + "/mute") {
        err = commandMute(body);
    } else if (t == base + "/volume") {
        if (isJson) commandVolume(numberOr(jsonGet(body, "v"), cfg.vol), numberOr(jsonGet(body, "ms"), -1));
        else commandVolume(body.toInt());
    } else if (t == base + "/restart") {
        // Eine beim Verbinden ausgelieferte (retained) Nachricht wuerde sonst eine Neustartschleife ausloesen.
        // A (retained) message delivered right after connecting would otherwise cause a restart loop.

        if (millis() - mqttSubscribedAt < MQTT_RESTART_IGNORE_MS) err = "restart ignored right after connecting (retained?)";
        else {
            logLine("[MQTT] restart requested");
            restartAt = millis() + 300;
        }
    }
    if (err.length() > 0) rejectCommand(err);
}

// Startet das Geraet neu, sobald der per MQTT angeforderte Zeitpunkt erreicht ist (die Antwort geht vorher raus).
// Restarts the device once the time requested via MQTT is reached (the reply goes out first).

void restartWatch() {
    if (restartAt != 0 && (long)(millis() - restartAt) >= 0) {
        if (mqttClient.connected()) mqttClient.disconnect();
        prefs.putBool("quiet", true);
        ESP.restart();
    }
}
// Adresse des Brokers einmal aufloesen und merken; ein Hostname wird nur bei Bedarf neu aufgeloest (DNS kann blockieren).
// Resolve the broker address once and remember it; a host name is only resolved again when needed (DNS can block).

bool resolveBroker() {
    if (mqttIpValid && mqttIpFor == cfg.mqttServer) return true;
    IPAddress ip;
    if (!ip.fromString(cfg.mqttServer)) {
        if (!WiFi.hostByName(cfg.mqttServer.c_str(), ip)) return false;
    }
    mqttIp = ip;
    mqttIpFor = cfg.mqttServer;
    mqttIpValid = true;
    return true;
}

void mqttFailed(const String& why) {
    logLine("[MQTT] " + why);
    mqttIpValid = false;
    mqttBackoff = mqttBackoff * 2 > MQTT_BACKOFF_MAX_MS ? MQTT_BACKOFF_MAX_MS : mqttBackoff * 2;
}

// Verbindungsaufbau mit kurzem TCP-Zeitlimit, damit die Hauptschleife (und damit der Ton) hoechstens kurz stockt.
// Connecting with a short TCP timeout so the main loop (and with it the sound) only stalls briefly.

void mqttConnect() {
    if (!resolveBroker()) {
        mqttFailed("cannot resolve " + cfg.mqttServer);
        return;
    }
    mqttClient.setServer(mqttIp, cfg.mqttPort);
    mqttNet.setConnectionTimeout(MQTT_TCP_TIMEOUT_MS);
    if (!mqttNet.connected() && !mqttNet.connect(mqttIp, cfg.mqttPort)) {
        mqttFailed("broker " + mqttIp.toString() + " not reachable");
        return;
    }
    String base = mqttBaseTopic();
    bool withLogin = cfg.mqttUser.length() > 0;
    if (mqttClient.connect(defaultHost().c_str(), withLogin ? cfg.mqttUser.c_str() : nullptr, withLogin ? cfg.mqttPass.c_str() : nullptr, (base + "/availability").c_str(), 0, true, "offline")) {
        mqttEverConnected = true;
        mqttBackoff = MQTT_BACKOFF_START_MS;
        if (mqttWasConnected) mqttReconnects++;
        mqttWasConnected = true;
        mqttClient.publish((base + "/availability").c_str(), "online", true);
        mqttClient.subscribe((base + "/say").c_str());
        mqttClient.subscribe((base + "/saytime").c_str());
        mqttClient.subscribe((base + "/play").c_str());
        mqttClient.subscribe((base + "/url").c_str());
        mqttClient.subscribe((base + "/file").c_str());
        mqttClient.subscribe((base + "/station").c_str());
        mqttClient.subscribe((base + "/favorite").c_str());
        mqttClient.subscribe((base + "/list").c_str());
        mqttClient.subscribe((base + "/stop").c_str());
        mqttClient.subscribe((base + "/mute").c_str());
        mqttClient.subscribe((base + "/volume").c_str());
        mqttClient.subscribe((base + "/restart").c_str());
        for (int i = 0; i < 5; i++) {
            String g = mqttGroupTopic(i);
            bool again = false;
            for (int j = 0; j < i; j++) {
                if (g == mqttGroupTopic(j)) again = true;
            }
            if (g.length() > 0 && !again) {
                mqttClient.subscribe((g + "/#").c_str());
                logLine("[MQTT] Group topic " + g + "/#");
            }
        }
        mqttSubscribedAt = millis();
        logLine("[MQTT] Connected to " + cfg.mqttServer + ":" + String(cfg.mqttPort) + ", base " + base);
        publishStatus(true);
        publishStations();
        publishFavorites(true);
        publishVolumes(true);
        if (cfg.haDisc) haPublish();
        else if (haRemovePending) {
            haRemove();
            haRemovePending = false;
        }
    } else {
        mqttFailed("connect failed, rc=" + String(mqttClient.state()));
    }
}

void mqttReconnectNow() {
    if (mqttClient.connected()) mqttClient.disconnect();
    mqttIpValid = false;
    mqttBackoff = MQTT_BACKOFF_START_MS;
    lastMqttTry = 0;
}

void mqttWatch() {
    if (safeMode || cfg.mqttServer.isEmpty() || WiFi.status() != WL_CONNECTED) return;
    if (mqttClient.connected()) {
        mqttClient.loop();

        // Erst veroeffentlichen, wenn die Lautstaerke 0,4 s ruhig ist (beim Ein- und Ausblenden aendert sie sich laufend).
        // Publish only when the volume has been quiet for 0.4 s (it changes continuously while fading).

        if (millis() - volChangedAt > 400) publishVolumes(false);
        publishFavorites(false);
        return;
    }
    if (mqttWasConnected) {
        mqttWasConnected = false;
        mqttNet.stop();
        lastMqttTry = 0;
        mqttBackoff = MQTT_BACKOFF_START_MS;
        logLine("[MQTT] connection lost, rc=" + String(mqttClient.state()));
    }

    // Beim Abspielen seltener versuchen, damit jeder Versuch den Ton moeglichst selten stoeren kann.
    // Try less often while playing so an attempt rarely disturbs the sound.

    unsigned long interval = mqttBackoff;
    if (playState == PS_PLAYING && interval < MQTT_BACKOFF_PLAYING_MS) interval = MQTT_BACKOFF_PLAYING_MS;
    if (lastMqttTry != 0 && millis() - lastMqttTry < interval) return;
    lastMqttTry = millis();
    if (lastMqttTry == 0) lastMqttTry = 1;
    mqttConnect();
}
// ---------------------------------------------------------------------------
// Zeit und Statusanzeigen / time and status indicators

// Bis zu fuenf NTP-Server; die Netzwerk-Bibliothek fragt aber nur drei gleichzeitig. Es gelten die ersten drei belegten; kommt nach 45 s
// keine Zeit an, wechselt ntpWatch() zu den naechsten drei (der Reihe nach, mit Wiederholung).
// Up to five NTP servers; the network library only asks three at a time. The first three used ones apply; if no time arrives after 45 s,
// ntpWatch() switches to the next three (in turn, wrapping around).

int ntpOffset = 0;

int ntpCount() {
    int n = 0;
    for (int i = 0; i < 5; i++) {
        if (!cfg.ntp[i].isEmpty()) n++;
    }
    return n;
}

// Dauerhafte Puffer fuer die NTP-Servernamen: der SNTP-Dienst kopiert die Namen nicht, sondern merkt sich nur den Zeiger. Zeigte er auf lokale
// Strings, wuerde er spaeter Muell oder einen leeren Namen im DNS abfragen (alle paar Sekunden Abfragen ohne Domain).
// Persistent buffers for the NTP server names: the SNTP service does not copy the names, it keeps only the pointer. If it pointed to local
// Strings it would later ask the DNS for garbage or an empty name (queries without a domain every few seconds).

static char ntpNameBuf[3][64];

void ntpApply() {
    String list[5];
    int n = 0;
    for (int i = 0; i < 5; i++) {
        if (!cfg.ntp[i].isEmpty()) list[n++] = cfg.ntp[i];
    }
    if (n == 0) list[n++] = "pool.ntp.org";
    int m = n < 3 ? n : 3;
    for (int i = 0; i < m; i++) {
        strncpy(ntpNameBuf[i], list[(ntpOffset + i) % n].c_str(), sizeof(ntpNameBuf[i]) - 1);
        ntpNameBuf[i][sizeof(ntpNameBuf[i]) - 1] = 0;
    }
    configTzTime(cfg.tz.c_str(), ntpNameBuf[0], m > 1 ? ntpNameBuf[1] : nullptr, m > 2 ? ntpNameBuf[2] : nullptr);
}

void setupTime() {
    ntpOffset = 0;
    ntpApply();
}

// Ein NTP-Abruf ohne den SNTP-Dienst des Stacks: fragt den Server per UDP und stellt die Uhr. Faengt Faelle ab, in denen der SNTP-Dienst
// keine Zeit liefert, der Server aber erreichbar ist.
// An NTP query without the SNTP service of the stack: asks the server via UDP and sets the clock. Catches cases in which the SNTP service
// delivers no time although the server is reachable.

static bool ntpQuery(const String& server) {
    IPAddress ip;
    if (!WiFi.hostByName(server.c_str(), ip)) return false;
    WiFiUDP udp;
    uint8_t pkt[48] = {0};
    pkt[0] = 0x1B;
    udp.begin(12300 + (millis() % 1000));
    udp.beginPacket(ip, 123);
    udp.write(pkt, 48);
    udp.endPacket();
    unsigned long start = millis();
    while (millis() - start < 1500) {
        if (udp.parsePacket() >= 48) {
            udp.read(pkt, 48);
            udp.stop();
            uint32_t secs = ((uint32_t)pkt[40] << 24) | ((uint32_t)pkt[41] << 16) | ((uint32_t)pkt[42] << 8) | pkt[43];
            if (secs < 2208988800UL) return false;
            struct timeval tv = {(time_t)(secs - 2208988800UL), 0};
            settimeofday(&tv, nullptr);
            return true;
        }
        delay(10);
    }
    udp.stop();
    return false;
}

void ntpWatch() {
    static unsigned long since = 0;
    if (timeIsValid() || WiFi.status() != WL_CONNECTED) {
        since = 0;
        return;
    }
    if (since == 0) {
        since = millis();
        return;
    }
    int n = ntpCount();

    // Kommt nach 25 s keine Zeit, wird alle 15 s ein Server direkt abgefragt.
    // If no time arrives after 25 s, a server is queried directly every 15 s.

    static unsigned long lastDirect = 0;
    static int directIdx = 0;
    if (millis() - since > 25000UL && millis() - lastDirect > 15000UL) {
        lastDirect = millis();
        int pick = directIdx++ % (n > 0 ? n : 1);
        String srv = n > 0 ? String() : String("pool.ntp.org");
        for (int i = 0, k = 0; i < 5 && n > 0; i++) {
            if (cfg.ntp[i].isEmpty()) continue;
            if (k++ == pick) srv = cfg.ntp[i];
        }
        if (ntpQuery(srv)) logLine("[TIME] clock set by a direct NTP query (" + srv + ")");
        return;
    }
    if (n <= 3 || millis() - since < 45000UL) return;
    since = millis();
    ntpOffset = (ntpOffset + 3) % n;
    ntpApply();
    logLine("[TIME] no time yet, trying the next NTP servers (from number " + String(ntpOffset + 1) + ")");
}

// Zustand der Punkte in der Statusleiste: "ok", "syncing" (gelb blinkend), "playing" (gruen blinkend, nur Audio), "idle" (grau, nur Audio), "bad" oder "na".
// State of the dots in the status bar: "ok", "syncing" (blinking amber), "playing" (blinking green, audio only), "idle" (gray, audio only), "bad" or "na".

String audioDotState() {
    if (playState == PS_PLAYING) return "playing";
    if (playState == PS_LOADING) return "syncing";
    if (lastError.length() > 0) return "bad";
    return "idle";
}

String voiceDotState() {
    if (cfg.vkey.isEmpty()) return "nokey";   // kein VoiceRSS-Schluessel: roter, blinkender Punkt / no VoiceRSS key: red blinking dot
    if (voiceBusy) return "syncing";
    if (!voiceEver) return "na";
    return voiceLastOk ? "ok" : "bad";
}

String mqttDotState() {
    return mqttClient.connected() ? "ok" : "bad";
}

String timeDotState() {
    return timeIsValid() ? "ok" : "na";
}

// Zustand nach einem Neustart: Mit dem Haken "zuletzt gespielten Sender fortsetzen" merkt sich das Geraet den laufenden Sender und seine
// Lautstaerke (erst wenn sie 3 s ruhig ist) und spielt ihn nach dem Start wieder ab; ein Stopp loescht den Merker.
// State after a restart: with the checkbox "resume the last played station" the device remembers the running station and its volume
// (once it has been quiet for 3 s) and plays it again after the start; a stop deletes the memory.

void saveRadioState(const String& url, int vol) {
    if (url == cfg.lastUrl && vol == cfg.lastVol) return;
    cfg.lastUrl = url;
    cfg.lastVol = vol;
    prefs.putString("rsurl", url);
    prefs.putInt("rsvol", vol);
}

void resumeStateWatch() {
    static unsigned long lastCheck = 0;
    if (millis() - lastCheck < 2000) return;
    lastCheck = millis();
    if (!cfg.resumeLast) return;
    if (streamActive && nowKind == "radio" && playState == PS_PLAYING && !fadeInWaiting && !fadeInActive && !mixDucked && !titleBoost && millis() - volChangedAt > 3000 && wantRadioUrl == streamUrl) {
        saveRadioState(streamUrl, currentVolume);
    }
}

// ---------------------------------------------------------------------------
// Autostart: Sender 1 der Liste abspielen, wenn das Haekchen gesetzt ist (Standard: aus). Das Geraet startet sonst immer stumm.
// Autostart: play station 1 of the list if the checkbox is set (default: off). Otherwise the device always starts silent.

bool autostartDone = false;
unsigned long autostartNextTry = 0;
int autostartTries = 0;
unsigned long autostartWifiSince = 0;

// Prueft kurz, ob der Stream antwortet (HTTP-Kopf, Weiterleitungen werden verfolgt); der Ton wird dabei nicht gelesen.
// Briefly checks whether the stream answers (HTTP header, redirects are followed); the audio is not read.

bool probeStream(const String& url) {
    HTTPClient http;
    WiFiClient plain;
    WiFiClientSecure secure;
    secure.setInsecure();
    bool began = url.startsWith("https://") ? http.begin(secure, url) : http.begin(plain, url);
    if (!began) return false;
    http.setConnectTimeout(3000);
    http.setTimeout(3000);
    http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
    http.setRedirectLimit(3);
    esp_task_wdt_reset();
    int code = http.GET();
    http.end();
    esp_task_wdt_reset();
    return code >= 200 && code < 300;
}

void autostartWatch() {
    if ((!cfg.autoStart && !cfg.resumeLast) || autostartDone || safeMode) return;
    if (WiFi.status() != WL_CONNECTED) {
        autostartWifiSince = 0;
        return;
    }
    unsigned long now = millis();
    if (autostartWifiSince == 0) {
        autostartWifiSince = now;
        autostartNextTry = now + AUTOSTART_DELAY_MS;
        return;
    }

    // Hat jemand inzwischen selbst etwas gestartet, entfaellt der Autostart.
    // If somebody has started something in the meantime, the autostart is dropped.

    if (playState != PS_IDLE || pending.type != PEND_NONE || wantRadioUrl.length() > 0) {
        autostartDone = true;
        logLine("[AUTOSTART] skipped, something was started already");
        return;
    }
    if (now < autostartNextTry) return;
    String asUrl = cfg.radioUrl[0];
    int asVol = cfg.radioVol[0];
    String asName = "station 1: " + cfg.radioName[0];
    if (cfg.resumeLast && cfg.lastUrl.length() > 0) {
        asUrl = cfg.lastUrl;
        asVol = cfg.lastVol;
        asName = "the last played station";
    } else if (!cfg.autoStart) {
        autostartDone = true;
        return;
    }
    if (asUrl.isEmpty()) {
        autostartDone = true;
        logLine("[AUTOSTART] station 1 is empty, nothing to play");
        return;
    }
    if (probeStream(asUrl)) {
        autostartDone = true;
        logLine("[AUTOSTART] stream ok, playing " + asName);
        commandPlayUrl(asUrl, asVol);
        return;
    }
    autostartTries++;
    logLine("[AUTOSTART] stream not ready (try " + String(autostartTries) + " of " + String(AUTOSTART_MAX_TRIES) + ")");
    if (autostartTries >= AUTOSTART_MAX_TRIES) {
        autostartDone = true;
        logLine("[AUTOSTART] given up");
        return;
    }
    autostartNextTry = millis() + AUTOSTART_RETRY_MS;
}

// ---------------------------------------------------------------------------
// Selbstschutz / self protection

String resetReasonName() {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON: return "power-on";
        case ESP_RST_SW: return "software restart";
        case ESP_RST_PANIC: return "panic (crash)";
        case ESP_RST_INT_WDT: return "interrupt watchdog";
        case ESP_RST_TASK_WDT: return "task watchdog";
        case ESP_RST_WDT: return "other watchdog";
        case ESP_RST_BROWNOUT: return "brownout";
        case ESP_RST_DEEPSLEEP: return "deep sleep";
        case ESP_RST_USB: return "usb reset";
        default: return "other (" + String((int)esp_reset_reason()) + ")";
    }
}

bool isCrashReset() {
    esp_reset_reason_t r = esp_reset_reason();
    return r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT;
}

// Nach STABLE_BOOT_MS ohne Absturz gilt der Start als gut (Zaehler zurueck). Bleibt der freie Speicher lange zu knapp: Neustart.
// After STABLE_BOOT_MS without a crash the start counts as good (counter reset). If free memory stays too low for long: restart.

void healthWatch() {
    unsigned long now = millis();
    if (!bootMarkedStable && now > STABLE_BOOT_MS) {
        bootMarkedStable = true;
        if (bootCrashes > 0) {
            bootCrashes = 0;
            prefs.putInt("crashes", 0);
            logLine("[BOOT] stable, crash counter reset");
        }
    }
    if (ESP.getFreeHeap() < HEAP_LOW_BYTES) {
        if (heapLowSince == 0) heapLowSince = now;
        if (now - heapLowSince > HEAP_LOW_RESTART_MS) {
            logLine("[HEALTH] free heap below " + String(HEAP_LOW_BYTES) + " bytes for " + String(HEAP_LOW_RESTART_MS / 1000) + " s, restarting");
            delay(200);
            prefs.putBool("quiet", true);
            ESP.restart();
        }
    } else {
        heapLowSince = 0;
    }
}

// ---------------------------------------------------------------------------
// Web-Oberflaeche / web interface

// Laesst die Audio-Bibliothek zweimal laufen; Webseiten rufen es zwischen ihren Teilen auf, damit der Ton waehrend langer Zugriffe nicht abreisst.
// Lets the audio library run twice; web pages call it between their parts so the sound does not break off during long requests.

static inline void audioPump() {
    if (audio) {
        audio->loop();
        audio->loop();
    }
}

#include "web_ui.h"

// ---------------------------------------------------------------------------
// Arduino

// Board-LED leuchtet, solange eine Ansage geladen oder gesprochen wird (RGB-LED des Boards, sonst einfache LED).
// Board LED is lit while an announcement is being fetched or spoken (RGB LED of the board, otherwise a plain LED).

// Das Schreiben des Logs in die Datei schaltet sich nach logAutoMin Minuten selbst aus (0 = nie), damit der Flash geschont wird. Die Zeit
// laeuft ab dem Einschalten oder ab dem Start des Geraets.
// Writing the log to the file switches itself off after logAutoMin minutes (0 = never) to spare the flash. The time runs from switching on or
// from the start of the device.

void logWatch() {
    static bool was = false;
    static unsigned long since = 0;
    if (!cfg.logEnabled) {
        was = false;
        return;
    }
    if (!was) {
        was = true;
        since = millis();
        return;
    }
    if (cfg.logAutoMin > 0 && millis() - since > (unsigned long)cfg.logAutoMin * 60000UL) {
        logLine("[LOG] file logging switched off automatically after " + String(cfg.logAutoMin) + " min");
        cfg.logEnabled = false;
        prefs.putBool("log", false);
        was = false;
    }
}

void ledWatch() {
    static int last = -1;
    int on = (voiceBusy || mixAny() || (nowKind == "speech" && playState != PS_IDLE)) ? 1 : 0;
    if (on == last) return;
    last = on;
#if defined(RGB_BUILTIN)
    neopixelWrite(RGB_BUILTIN, on ? 0 : 0, on ? 40 : 0, on ? 40 : 0);
#elif defined(LED_BUILTIN)
    pinMode(LED_BUILTIN, OUTPUT);
    digitalWrite(LED_BUILTIN, on ? HIGH : LOW);
#endif
}

// Kurzer Ton "buub" beim Start, direkt ueber den I2S-Treiber (die Audio-Bibliothek wird erst bei Bedarf angelegt). Er spielt immer mit der
// Lautstaerke BOOT_TONE_VOL, unabhaengig von der allgemeinen Lautstaerke; nach einem Absturz, im abgesicherten Modus und nach einem Neustart
// per MQTT bleibt er aus.
// Short tone "buub" at the start, directly through the I2S driver (the audio library is only created when needed). It always plays at the
// volume BOOT_TONE_VOL, regardless of the general volume; after a crash, in safe mode and after a restart via MQTT it stays off.

#define BOOT_TONE_VOL 50

void bootTone() {
    int vol = BOOT_TONE_VOL;
    int bclk = pinAllowed(cfg.bclk) ? cfg.bclk : DEFAULT_PIN_BCLK;
    int lrc = pinAllowed(cfg.lrc) ? cfg.lrc : DEFAULT_PIN_LRC;
    int din = pinAllowed(cfg.din) ? cfg.din : DEFAULT_PIN_DIN;
    i2s_chan_handle_t tx = nullptr;
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    cc.auto_clear = true;
    if (i2s_new_channel(&cc, &tx, nullptr) != ESP_OK) return;
    i2s_std_config_t sc = {};
    sc.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(22050);
    sc.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
    sc.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    sc.gpio_cfg.bclk = (gpio_num_t)bclk;
    sc.gpio_cfg.ws = (gpio_num_t)lrc;
    sc.gpio_cfg.dout = (gpio_num_t)din;
    sc.gpio_cfg.din = I2S_GPIO_UNUSED;
    if (i2s_channel_init_std_mode(tx, &sc) != ESP_OK || i2s_channel_enable(tx) != ESP_OK) {
        i2s_del_channel(tx);
        return;
    }

    // Zwei kurze, abfallende Toene (hoch-tief), je mit weichem Ein- und Ausklang; die Amplitude folgt der Lautstaerkekurve, hoechstens halbe Aussteuerung.
    // Two short falling tones (high-low), each with a soft attack and release; the amplitude follows the volume curve, at most half scale.

    float amp = (float)mixGainFor(vol) / 32768.0f * 0.5f;
    struct Seg {
        float f0, f1;
        int ms;
    };
    const Seg segs[] = {{300.0f, 240.0f, 130}, {0.0f, 0.0f, 40}, {220.0f, 150.0f, 200}};
    const float rate = 22050.0f;
    int16_t buf[256 * 2];
    float phase = 0;
    for (size_t s = 0; s < sizeof(segs) / sizeof(segs[0]); s++) {
        int total = (int)(rate * segs[s].ms / 1000.0f);
        int done = 0;
        while (done < total) {
            int n = total - done > 256 ? 256 : total - done;
            for (int i = 0; i < n; i++) {
                float x = (float)(done + i) / (float)total;
                float v = 0;
                if (segs[s].f0 > 0) {
                    float f = segs[s].f0 + (segs[s].f1 - segs[s].f0) * x;
                    phase += 2.0f * 3.14159265f * f / rate;
                    if (phase > 6.2831853f) phase -= 6.2831853f;
                    float env = x < 0.1f ? x / 0.1f : (x > 0.6f ? (1.0f - x) / 0.4f : 1.0f);
                    v = (sinf(phase) + 0.25f * sinf(2.0f * phase)) / 1.25f * env * amp;
                }
                int16_t o = (int16_t)(v * 32767.0f);
                buf[2 * i] = o;
                buf[2 * i + 1] = o;
            }
            size_t written = 0;
            i2s_channel_write(tx, buf, n * 4, &written, 1000);
            done += n;
        }
    }
    memset(buf, 0, sizeof(buf));
    size_t written = 0;
    i2s_channel_write(tx, buf, sizeof(buf), &written, 1000);
    i2s_channel_disable(tx);
    i2s_del_channel(tx);
    logLine("[BOOT] start tone played");
}

void setup() {
    Serial.begin(115200);

    // Ohne angeschlossenen Monitor darf die serielle Ausgabe nicht blockieren, sonst steht die Hauptschleife und der Ton bleibt aus.
    // Without a connected monitor the serial output must not block, otherwise the main loop stalls and there is no sound.

    Serial.setTxTimeoutMs(0);
    delay(1500);
    Serial.println("[BOOT] start, reset reason " + resetReasonName());
    logMutex = xSemaphoreCreateMutex();
    sdMutex = xSemaphoreCreateMutex();
    audioEvtQueue = xQueueCreate(AUDIO_EVT_QUEUE_LEN, sizeof(AudioEvt));
    fsReady = LittleFS.begin(true);
    if (fsReady) LittleFS.mkdir(MP3_DIR);
    if (fsReady) {   // Sprachdateien fruehrerer Versionen entfernen, die Uebersetzung steckt jetzt in der Firmware / remove language files of earlier versions, the translation is part of the firmware now
        LittleFS.remove("/_silence.mp3");
        std::vector<String> oldLang;
        File ld = LittleFS.open("/");
        File le = ld ? ld.openNextFile() : File();
        while (le) {
            String n = String(le.name());
            n = n.substring(n.lastIndexOf('/') + 1);
            if (!le.isDirectory() && n.startsWith("lang_") && n.endsWith(".json")) oldLang.push_back(n);
            le = ld.openNextFile();
        }
        if (ld) ld.close();
        for (size_t i = 0; i < oldLang.size(); i++) LittleFS.remove("/" + oldLang[i]);
    }   // Rest einer fruehen Testfassung / leftover of an early test version
    loadSettings();
    fxApplyCfg();
    loadPinActions();
    logLine("[BOOT] " PROJECT_TITLE " " PROJECT_VERSION " " + String(FIRMWARE_MARKER + FIRMWARE_MARKER_PREFIX_LEN));
    bootCrashes = prefs.getInt("crashes", 0);
    if (isCrashReset()) {
        bootCrashes++;
        prefs.putInt("crashes", bootCrashes);
    }
    safeMode = bootCrashes >= CRASH_LIMIT;
    logLine("[BOOT] reset reason: " + resetReasonName() + ", crashes in a row: " + String(bootCrashes) + (safeMode ? ", SAFE MODE (no MQTT, no radio reconnect)" : ""));
    logLine("[BOOT] chip " + String(ESP.getChipModel()) + ", PSRAM " + String(ESP.getPsramSize()) + " bytes, LittleFS " + (fsReady ? "ok" : "failed"));

#if ESP_ARDUINO_VERSION_MAJOR >= 3
    esp_task_wdt_config_t wdtConfig = {.timeout_ms = WDT_TIMEOUT_S * 1000, .idle_core_mask = 0, .trigger_panic = true};
    esp_task_wdt_reconfigure(&wdtConfig);
#else
    esp_task_wdt_init(WDT_TIMEOUT_S, true);
#endif
    esp_task_wdt_add(NULL);

    bool quietStart = prefs.getBool("quiet", false);
    if (quietStart) prefs.putBool("quiet", false);
    if (cfg.bootTone && !quietStart && !safeMode && !isCrashReset()) bootTone();
    else logLine("[BOOT] start tone skipped");

    checkSerialWifi();
    WiFi.setHostname(cfg.host.c_str());
    WiFi.persistent(false);
    WiFi.setAutoReconnect(true);
    WiFi.onEvent(onWifiEvent);
    WiFi.mode(WIFI_STA);
    if (!wifiHasCredentials() || !connectWifi()) startAccessPoint();
    gotIpFlag = false;

    // Der erste Namensabruf nach dem Verbinden leert den DNS-Cache des Stacks; liefe da schon eine Zeitserver-Abfrage, stuerzt das Geraet ab
    // (assert in sys_untimeout). Deshalb jetzt einmal abrufen, bevor die Zeitabfrage startet.
    // The first name lookup after connecting clears the DNS cache of the stack; if a time server lookup were already running the device
    // would crash (assert in sys_untimeout). So do one lookup now, before the time query starts.

    IPAddress warmUp;
    if (WiFi.status() == WL_CONNECTED) WiFi.hostByName("localhost", warmUp);
    setupTime();
    setupWeb();
    sdMount();


    applyVolume(cfg.vol);
    logLine("[AUDIO] I2S pins BCLK=" + String(cfg.bclk) + " LRC=" + String(cfg.lrc) + " DIN=" + String(cfg.din) + ", free heap " + String(ESP.getFreeHeap()));

    mqttClient.setBufferSize(8192);
    mqttClient.setSocketTimeout(1);
    mqttClient.setKeepAlive(MQTT_KEEPALIVE_S);
    mqttClient.setCallback(onMqttMessage);
    logLine("[BOOT] ready");
}

void loop() {
    esp_task_wdt_reset();
    static uint32_t winStart = 0, aMax = 0, lMax = 0, bMin = 0xFFFFFFFF;
    uint32_t t0 = micros();

    // Zweimal pro Durchlauf: Bearbeitet ein Webzugriff die Schleife 40 bis 60 ms, fuellt der zweite Aufruf den Ausgabepuffer danach wieder auf.
    // Twice per pass: if a web request holds the loop for 40 to 60 ms, the second call refills the output buffer afterwards.

    if (audio) {
        audio->loop();
        audio->loop();
    }
    uint32_t t1 = micros();
    if (t1 - t0 > aMax) aMax = t1 - t0;
    if (audio) {
        uint32_t bf = audio->inBufferFilled();
        diagBufKb = bf / 1024;
        diagDecErr = audio->getDecodeErrors();
        if (bf < bMin) bMin = bf;
    }
    // Dauert ein Schritt der Schleife ueber 500 ms, steht sein Name im Log (Suche nach Blockaden).
    // If a step of the loop takes over 500 ms, its name goes to the log (hunting for blockades).

    uint32_t tk = t0, tkMax = 0;
    const char* tkName = "";
#define TICK(name) do { uint32_t tn = micros(); if (tn - tk > tkMax) { tkMax = tn - tk; tkName = name; } tk = tn; } while (0)
    TICK("audio");
    audioEventPump(); TICK("audioEventPump");
    titleWatch(); TICK("titleWatch");
    fadeInStep(); TICK("fadeInStep");
    webserver.handleClient(); TICK("webserver");
    dirFeed(); TICK("dirFeed");
    processQueue(); TICK("processQueue");
    processPending(); TICK("processPending");
    playbackWatch(); TICK("playbackWatch");
    radioKeepAlive(); TICK("radioKeepAlive");
    wifiWatch(); TICK("wifiWatch");
    mqttWatch(); TICK("mqttWatch");
    restartWatch(); TICK("restartWatch");
    healthWatch(); TICK("healthWatch");
    ledWatch(); TICK("ledWatch");
    autostartWatch(); TICK("autostartWatch");
    mixWatch(); TICK("mixWatch");
    fileFadeWatch(); TICK("fileFadeWatch");
    loudWatch(); TICK("loudWatch");
    agcWatch(); TICK("agcWatch");
    muteWatch(); TICK("muteWatch");
    pinWatch(); TICK("pinWatch");
    logWatch(); TICK("logWatch");
    ntpWatch(); TICK("ntpWatch");
    resumeStateWatch(); TICK("resumeStateWatch");
#undef TICK
    if (tkMax > 500000UL) logLine("[LOOP] stall " + String(tkMax / 1000) + " ms in " + tkName);
    uint32_t t2 = micros();
    if (t2 - t0 > lMax) lMax = t2 - t0;
    if (millis() - winStart > 5000) {
        winStart = millis();
        diagAudioMs = aMax / 1000;
        diagLoopMs = lMax / 1000;
        diagBufMinKb = (bMin == 0xFFFFFFFF ? 0 : bMin) / 1024;
        aMax = 0;
        lMax = 0;
        bMin = 0xFFFFFFFF;
    }
    delay(2);
}