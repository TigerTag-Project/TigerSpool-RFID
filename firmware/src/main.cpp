// ============================================================================
//  TigerSpool RFID - main
//
//  Reads a TigerTag NFC chip and writes the filament into a printer slot.
//
//  State machine:
//    LANG -> WIFI -> (PROVISION) -> PRINTERS -> GRID -> SCAN -> REVIEW -> RESULT
//
//  Everything drawn lives in src/ui/ and is built from LVGL widgets. This file
//  owns the transitions and the data the screens read; it draws nothing itself.
//
//  Printers are imported from the user's TigerTag account into NVS namespace
//  "tigerspool" - they are never typed on this screen. See
//  docs/ARCHITECTURE.md and docs/ACCOUNT-DATA.md.
// ============================================================================
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiUdp.h>
#include <esp_wifi.h>   // esp_wifi_set_bandwidth(), esp_wifi_set_country() - see staBegin()
#include <Preferences.h>
#include <nvs.h>
#include <LovyanGFX.hpp>
#include "LGFX_ESP32_S3_Touch_LCD_2.h"
#include "config.h"
#include "i18n.h"
#include "reader.h"
#include "battery.h"
#include "tt_db.h"
#include "printer.h"
#include "backend_creality.h"
#include "backend_ff.h"
#include "backend_bambu.h"
#include "backend_snapmaker.h"
#include "backend_klipper.h"
#include "backend_elegoo.h"
#include "backend_anycubic.h"
#include "webcfg.h"
#include "net/ota.h"
#include "bambu_cloud.h"
#include "anycubic_cloud.h"
#include "bench.h"
#include <esp_sleep.h>
#include <driver/gpio.h>
#include "printer_budget.h"
#include "product_api.h"
#include <esp_task_wdt.h>
#include <lwip/sockets.h>
#include "imu.h"
#include "tigertag_cloud.h"
#include "net/tls.h"
#include "ui/lvgl_port.h"
#include "ui/screen_home.h"
#include "ui/screen_setup.h"
#include "ui/screen_slots.h"
#include "ui/screen_scan.h"
#include "ui/screen_settings.h"
#include "ui/screen_read.h"
#include "version.h"

// ---- cores -------------------------------------------------------------
#define C_BG    0x0000
#define C_HDR   0x2104
#define C_TXT   0xFFFF
#define C_DIM   0x8410
#define C_SEL   0xFFE0
#define C_OKG   0x2606
#define C_ERR   0xF800
#define C_BTNR  0x9000
#define C_BTNG  0x0480
#define C_BTNB  0x1A4B

LGFX        lcd;
LGFX_Sprite canvas(&lcd);
bool        canvasReady = false;

Preferences nvs;
String  wifiSsid, wifiPass;
// Set from ARDUINO_EVENT_WIFI_STA_DISCONNECTED, reset to 0 (no reason codes
// use it) at the start of every staBegin() - see wifiReasonIsAuthFailure().
static volatile uint8_t wifiLastDisconnectReason = 0;
PrinterCfg printers[MAX_PRINTERS];
int     selectedPrinter = 0;
// Send was pressed on the review screen and is waiting, briefly, for the
// TigerTag+ product answer - see ST_SENDING.
static bool sendWaiting = false;

PrinterBackend* backend = nullptr;

// The printer link is held open, and held open is a state machine rather than
// a call. It used to be opened by selecting a printer and closed by leaving
// the slot screen: one view, no reconnection, and nothing anywhere else on the
// device could say whether the printer was reachable.
//
// Now: as soon as there is a network and a chosen printer, connect. Retry a
// bounded number of times, then STOP and say so - an indicator that spins for
// ever is one nobody believes, and a device that reconnects for ever to a
// printer that has been sold is one that never stops using the radio.
enum LinkState : uint8_t { LINK_IDLE, LINK_TRYING, LINK_UP, LINK_GAVE_UP };
LinkState linkState   = LINK_IDLE;
uint8_t   linkTries   = 0;
uint8_t   linkBudget  = 5;      // set from LINK_MAX_TRIES / LINK_RETRY_TRIES
uint32_t  linkStartAt = 0;
int       linkPrinter = -1;
// Five attempts, and long enough between them that a printer waking from
// standby gets a chance. A connect that has not landed in eight seconds is not
// about to.
static const uint8_t  LINK_MAX_TRIES = 5;
// A retry is asked for by someone standing in front of the box, watching a
// spinner. Five more attempts is forty seconds of that, which is long enough
// to walk away from. Three is twenty-four - long enough to be a real attempt,
// short enough to wait through.
static const uint8_t  LINK_RETRY_TRIES = 3;
static const uint32_t LINK_ATTEMPT_MS = 8000;
// How long a link that has run out of attempts waits before starting over.
static const uint32_t LINK_GIVEUP_RETRY_MS = 60000;
bool webStarted = false;
static void staNoSleep();          // defined beside LOOP_WDT_S
static void staBegin();            // likewise
static bool wifiReasonIsAuthFailure(uint8_t reason);   // likewise
static const char* wifiReasonStr(uint8_t reason);      // likewise

enum State { ST_LANG, ST_WIFI, ST_AP, ST_ACCOUNT, ST_MAIN, ST_READ, ST_SETTINGS, ST_PICK, ST_SET_WIFI, ST_SET_ACCOUNT, ST_SET_SCREEN,
             ST_SET_UPDATE, ST_SET_POWER_OFF, ST_SET_RESTART, ST_SET_FACTORY, ST_PRINTER, ST_GRID, ST_SCAN, ST_SENDING, ST_RESULT,
             ST_WEB_PAIR, ST_UPDATE_NOTICE, ST_SET_READER, ST_SET_BATTERY, ST_SYNCING, ST_CLOUD_SLOT, ST_CHOOSE_PRINTERS, ST_SET_READER_HEX };
State   state = ST_LANG;
// Which screen the gear was pressed on. Settings is reachable from both faces
// of the home screen, and coming out of it onto the other one moves the ground
// under somebody who only wanted to change the brightness.
State   settingsFrom = ST_MAIN;
// Whether the language screen was opened from Settings rather than reached on
// first boot. It decides two things: that the screen offers a way back, and
// where picking a language returns to. Inferring it from WiFi.isConnected()
// used to do both, and sent anyone whose network had dropped through first-boot
// setup again.
bool    langFromSettings = false;
bool    nfcReady = false;
uint32_t nfcLastTry = 0;
int     selSlot = -1;
TagInfo tag;
bool    sendOk = false;
String  resultMsg;
uint32_t stateSince = 0;

static int printerCount() {
    int n = 0;
    for (int i = 0; i < MAX_PRINTERS; i++) if (printers[i].type != PT_NONE) n++;
    return n;
}
static const char* typeTag(PrinterType t) {
    return t == PT_CREALITY ? "K2" : t == PT_FF_C5 ? "FF C5" : t == PT_BAMBU ? "Bambu"
         : t == PT_SNAPMAKER ? "Snap" : t == PT_KLIPPER ? "Klipper" : "--";
}

// ---- "is it online?" probe (TCP connect to the control port) ------------
// K2 = ws :9999 | FlashForge C5 = HTTP :8898 | Bambu = MQTT :8883
// Records when the last OK answer came in. A failed probe does NOT hide
// A single failed probe does not hide a printer: a TCP connect fails on a cold
// ARP cache or a congested link often enough that treating one miss as "gone"
// would make the list flicker.
static uint32_t pLastSeen[MAX_PRINTERS] = { 0 };
// The tag the NFC tester is showing, so the hex view can read the same one.
static const TagInfo* readerTag = nullptr;
static uint32_t pProbeAt = 0;
static int      pProbeIdx = 0;
static const uint32_t ONLINE_TTL_MS = 25000;   // stays "online" for 25 s without an answer

// The port the reachability probe knocks on, per brand.
//
// EVERY new backend must be added here, and the failure when it is not is
// silent and total: the probe knocks on the default - Creality's 9999 - gets
// nothing, marks the printer unreachable, and the link then refuses to dial a
// printer that is sitting there answering perfectly on its own port. Elegoo and
// Anycubic shipped in that state for exactly one release; a Centauri Carbon 2
// on the bench reported "probe says unreachable, not dialling" while Tiger
// Studio was talking to it.
static uint16_t ctrlPort(PrinterType t) {
    switch (t) {
        case PT_FF_C5:     return 8898;
        case PT_BAMBU:     return 8883;
        case PT_SNAPMAKER: return 7125;
        case PT_KLIPPER:   return 7125;   // unless the host names a port - see probeOne
        case PT_ELEGOO:    return 1883;
        case PT_ANYCUBIC:  return 9883;
        default:           return 9999;   // K2
    }
}
static bool probeOne(const PrinterCfg& p) {
    // A cloud printer has nothing on this network to knock on. Probing its
    // stale LAN address would mark it unreachable and hide it behind a failure
    // screen, when the truth is simply that it is somewhere else.
    if (p.type == PT_NONE || p.cloud || p.host.isEmpty()) return false;
    WiFiClient c;
    // A Klipper host may carry its own Moonraker port ("host:7126").
    bool ok = c.connect(hostOnly(p.host).c_str(), portOf(p.host, ctrlPort(p.type)), 900);
    c.stop();
    return ok;
}
static bool isOnline(int i) {
    return printers[i].type != PT_NONE && pLastSeen[i] != 0
        && (millis() - pLastSeen[i] < ONLINE_TTL_MS);
}
static int onlineCount();                   // fwd

// The reachability probe runs on its own task, and this is not a refinement -
// it is the difference between an interface that responds and one that does
// not.
//
// probeOne() is a synchronous TCP connect with a 900 ms timeout. Called from
// the main loop, as it was, a single switched-off printer froze everything for
// most of every second: measured at 600 to 1550 ms per pass on the home
// screen, which is the screen people spend their time on. Taps landed late,
// scrolling stuttered, and nothing on screen explained why.
//
// Nothing here needs to be in the loop. The probe produces one timestamp per
// printer and the loop only ever reads them; a 32-bit store is atomic on this
// core, so there is no lock to get wrong.
static TaskHandle_t pProbeTask = nullptr;
// Incremented once per printer probed. Until a printer has been LOOKED AT, the
// absence of a timestamp means nothing, and treating it as "offline" would stop
// the very first connection of every boot.
static volatile uint32_t pProbed[MAX_PRINTERS] = {0};
// A printer tickLink() is holding back until it has been looked at, or -1.
// These go first: in turn, the eighth printer of an account where nothing
// answers was looked at more than a minute after boot.
static int firstLookWanted() {
    for (int i = 0; i < MAX_PRINTERS; i++)
        if (printers[i].type != PT_NONE && !printers[i].cloud && !pProbed[i]
            && (printers[i].visible || i == selectedPrinter)) return i;
    return -1;
}
namespace disc { void sweep(); bool sweeping(); void wait(uint32_t ms); }   // defined below

static void probeTaskFn(void*) {
    for (;;) {
        // Slow right down when nothing answers at all - wrong network,
        // everything switched off. Otherwise the log fills with connect()
        // errors and hides anything useful.
        // Short during a sweep, which only advances between two gaps.
        const uint32_t gap = disc::sweeping() ? 300 : onlineCount() > 0 ? 1200 : 6000;

        if (WiFi.status() == WL_CONNECTED) {
            const int first = firstLookWanted();
            if (first >= 0) {
                if (probeOne(printers[first])) pLastSeen[first] = millis() ? millis() : 1;
                pProbed[first]++;
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;                // no sweep and no gap until all are seen
            }
            for (int k = 0; k < MAX_PRINTERS; k++) {
                int i = (pProbeIdx + k) % MAX_PRINTERS;
                if (printers[i].type == PT_NONE) continue;
                if (probeOne(printers[i])) pLastSeen[i] = millis() ? millis() : 1;
                pProbed[i]++;
                pProbeIdx = (i + 1) % MAX_PRINTERS;
                break;
            }
        }
        disc::sweep();   // the other blocking network job, off the loop for the
                         // same reason: it waits on 254 addresses.
        disc::wait(gap);
    }
}

static void startProbeTask() {
    if (pProbeTask) return;
    // 5 KB: a socket, a connect and the short answers a search reads. Core 0,
    // because the Arduino loop and LVGL have core 1 and the whole point is to
    // stay off it.
    xTaskCreatePinnedToCore(probeTaskFn, "probe", 5120, nullptr, 1, &pProbeTask, 0);
}

static int onlineCount() {
    int n = 0;
    for (int i = 0; i < MAX_PRINTERS; i++) if (isOnline(i)) n++;
    return n;
}
// Configured printers are ALWAYS listed. Reachability is an indicator, not a
// filter: the TCP probe is not reliable enough to hide anything, and a printer
// anything: a K2 or FlashForge with LAN Mode off answers RST on that port.
static bool printerVisible(int i) {
    return printers[i].type != PT_NONE && printers[i].visible;
}

static bool printerUp(int i);               // fwd

// ---- finding printers that moved (auto-corrects wrong IPs) ---------------
// Every brand that can say who it is without a credential, and only by its
// serial number:
//
//   Bambu Lab    announces itself by SSDP, unasked: we listen on UDP 2021
//   Elegoo       answers a broadcast on UDP 52700 with its serial
//   FlashForge   :8898, says whether a serial is its own (no access code sent)
//   Snapmaker    :7125, its serial is in Moonraker's system_info
//   Creality     :9999, its serial is in the state it sends on connecting
//
// Klipper has no serial at all, and an Anycubic's /info was never read by this
// firmware: both keep the address the account gives.
//
// A Creality without a serial in the account is matched one-to-one - exactly
// one unreachable Creality against exactly one newly found Creality is an
// unambiguous pairing. No other brand is ever guessed at.
namespace disc {
    // IDLE and RECONCILE belong to the loop, SWEEP to the probe task: each
    // side hands the data over by moving the state on.
    enum St { IDLE, SWEEP, RECONCILE };
    volatile St st = IDLE;
    uint32_t lastRun = 0;
    int      cur = 1;
    IPAddress base;
    struct Found { IPAddress ip; String sn; PrinterType type; };
    Found  found[16];
    volatile int nFound = 0;         // raised once the entry is complete
    int    nApplied = 0;             // how many of them bySerial() has seen
    // What this search is for, copied by the loop: the probe task must not read
    // printers[] while a sync reloads it.
    struct Wanted { PrinterType type; String sn; bool hit; };
    Wanted wanted[MAX_PRINTERS];
    int    nWanted = 0;
    WiFiUDP ssdp, elegoo;
    bool   udpOpen = false;
    // Bambus announce every few seconds and Wi-Fi loses some of it.
    const uint32_t LISTEN_MS = 35000;

    // The serial as the printer itself writes it. A FlashForge's starts with
    // "SN", which the account may leave out - see idSerial(), tigertag_cloud.cpp.
    String wireSn(PrinterType t, const String& sn) {
        return (t == PT_FF_C5 && sn.length() && !sn.startsWith("SN")) ? "SN" + sn : sn;
    }
    bool wants(PrinterType t) {
        for (int i = 0; i < nWanted; i++) if (wanted[i].type == t && !wanted[i].hit) return true;
        return false;
    }
    void hit(PrinterType t, IPAddress ip, const String& sn) {
        for (int i = 0; i < nWanted; i++)
            if (wanted[i].type == t && sn.length() && wanted[i].sn == sn) {
                if (wanted[i].hit) return;
                wanted[i].hit = true;
            }
        if (nFound >= (int)(sizeof(found) / sizeof(found[0]))) return;
        found[nFound] = { ip, sn, t };
        nFound = nFound + 1;
        Serial.printf("[discovery] %s @ %s sn=%s\n", typeTag(t), ip.toString().c_str(), sn.c_str());
    }

    // "deviceSn": "..." - an i8 writes the space after the colon.
    String serialIn(const String& buf) {
        int a = buf.indexOf("\"deviceSn\"");
        if (a < 0 || (a = buf.indexOf(':', a)) < 0 || (a = buf.indexOf('"', a)) < 0) return "";
        const int b = buf.indexOf('"', a + 1);
        return b > a ? buf.substring(a + 1, b) : String();
    }

    // Minimal WS handshake, then ask for printerInfo. Returns the deviceSn if
    // this really is a K2.
    bool probe(IPAddress ip, String& sn) {
        WiFiClient c;
        if (!c.connect(ip, 9999, 1500)) { c.stop(); return false; }
        c.print(F("GET / HTTP/1.1\r\nHost: k\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                  "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n"));
        String buf; uint32_t t0 = millis();
        // A second, not a quarter: an i8 on Wi-Fi took 460 ms to answer, and only
        // a host with this port open gets this far.
        while (millis() - t0 < 1000 && buf.indexOf("\r\n\r\n") < 0) {
            while (c.available()) buf += (char)c.read();
            delay(5);
        }
        if (buf.indexOf(" 101 ") < 0 && buf.indexOf("101 Switching") < 0) { c.stop(); return false; }
        // masked WS text frame carrying the request
        const char* req = "{\"method\":\"get\",\"params\":{\"printerInfo\":1}}";
        uint8_t rl = strlen(req), hdr[6] = { 0x81, (uint8_t)(0x80 | rl), 0x00, 0x00, 0x00, 0x00 };
        c.write(hdr, 6);
        for (uint8_t i = 0; i < rl; i++) { uint8_t x = req[i]; c.write(&x, 1); }
        // Read ~500 ms of answer and look for deviceSn / hostname inside the
        // frames. What came in with the handshake is kept: the printer sends its
        // whole state - 3 KB, the serial in it - the moment it accepts, and only
        // changes after that.
        buf = buf.substring(buf.indexOf("\r\n\r\n") + 4); t0 = millis();
        while (millis() - t0 < 500 && buf.length() < 4096 && serialIn(buf).isEmpty()) {
            while (c.available()) buf += (char)c.read();
            delay(5);
        }
        c.stop();
        bool isK2 = buf.indexOf("hostname") >= 0 || buf.indexOf("deviceSn") >= 0
                 || buf.indexOf("modelVersion") >= 0;
        sn = serialIn(buf);
        return isK2;
    }

    // Which of these addresses have the port open, asked all at once.
    //
    // One at a time allowed each 150 ms, and an i8 on Wi-Fi often takes longer:
    // it was found by one search and missed by the next. Five together can be
    // given 600 ms and the whole network still takes less time.
    const int BATCH = 5;
    uint8_t openOf(const IPAddress* ip, int n, uint16_t port) {
        int fd[BATCH]; uint8_t open = 0;
        for (int i = 0; i < n; i++) {
            fd[i] = lwip_socket(AF_INET, SOCK_STREAM, 0);
            if (fd[i] < 0) continue;
            lwip_fcntl(fd[i], F_SETFL, lwip_fcntl(fd[i], F_GETFL, 0) | O_NONBLOCK);
            sockaddr_in a = {};
            a.sin_family = AF_INET; a.sin_port = htons(port); a.sin_addr.s_addr = (uint32_t)ip[i];
            lwip_connect(fd[i], (sockaddr*)&a, sizeof(a));
        }
        uint8_t settled = 0;
        for (const uint32_t t0 = millis(); millis() - t0 < 600; ) {
            fd_set w; FD_ZERO(&w); int top = -1;
            for (int i = 0; i < n; i++)
                if (fd[i] >= 0 && !(settled & (1 << i))) { FD_SET(fd[i], &w); if (fd[i] > top) top = fd[i]; }
            if (top < 0) break;
            timeval tv = { 0, 100000 };
            if (lwip_select(top + 1, nullptr, &w, nullptr, &tv) <= 0) continue;
            for (int i = 0; i < n; i++) {
                if (fd[i] < 0 || (settled & (1 << i)) || !FD_ISSET(fd[i], &w)) continue;
                int err = 0; socklen_t len = sizeof(err);
                lwip_getsockopt(fd[i], SOL_SOCKET, SO_ERROR, &err, &len);
                settled |= 1 << i;
                if (!err) open |= 1 << i;
            }
        }
        for (int i = 0; i < n; i++) if (fd[i] >= 0) lwip_close(fd[i]);
        return open;
    }

    // One short HTTP exchange. Empty when nobody is there.
    String ask(IPAddress ip, uint16_t port, const String& request) {
        WiFiClient c;
        if (!c.connect(ip, port, 1500)) { c.stop(); return ""; }
        c.print(request);
        String buf; const uint32_t t0 = millis();
        while (millis() - t0 < 2000 && buf.length() < 4096 && (c.connected() || c.available())) {
            while (c.available() && buf.length() < 4096) buf += (char)c.read();
            delay(5);
        }
        c.stop();
        return buf;
    }
    String ffAsk(IPAddress ip, const String& sn) {
        const String body = "{\"serialNumber\":\"" + sn + "\",\"checkCode\":\"\"}";
        return ask(ip, 8898, "POST /detail HTTP/1.1\r\nHost: " + ip.toString() +
                   "\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " +
                   body.length() + "\r\n\r\n" + body);
    }
    void knockFlashForge(IPAddress ip) {
        // A serial that is nobody's first. An AD5X ignores the field and would
        // say yes to any of them; only a printer that refuses this one is
        // telling the truth about the next.
        if (ffAsk(ip, "SN0").indexOf("SN is different") < 0) return;
        for (int i = 0; i < nWanted; i++) {
            if (wanted[i].type != PT_FF_C5 || wanted[i].hit) continue;
            // Its own serial and no access code: "Access code is different".
            if (ffAsk(ip, wanted[i].sn).indexOf("Access code") >= 0) { hit(PT_FF_C5, ip, wanted[i].sn); return; }
        }
    }
    void matchIn(PrinterType t, IPAddress ip, const String& text) {
        for (int i = 0; i < nWanted; i++)
            if (wanted[i].type == t && !wanted[i].hit && text.indexOf(wanted[i].sn) >= 0) {
                hit(t, ip, wanted[i].sn); return;
            }
    }

    void drain() {
        if (!udpOpen) return;
        for (WiFiUDP* u : { &ssdp, &elegoo })
            while (u->parsePacket() > 0) {
                char b[600];
                const int n = u->read(b, sizeof(b) - 1);
                if (n <= 0) continue;
                b[n] = 0;
                matchIn(u == &ssdp ? PT_BAMBU : PT_ELEGOO, u->remoteIP(), b);
            }
    }
    void wait(uint32_t ms) {
        // The UDP queue is a few packets deep and a room full of Bambus fills
        // it, so it is emptied during the gap and not after it.
        for (const uint32_t t0 = millis(); millis() - t0 < ms; ) {
            if (st == SWEEP) drain();
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }

    bool move(int i, int j, const char* how) {
        const String s = found[j].ip.toString();
        if (s == printers[i].host) return false;
        Serial.printf("[discovery] %s: IP %s -> %s (%s)\n", printers[i].name.c_str(),
                      printers[i].host.c_str(), s.c_str(), how);
        printers[i].host = s; char k[6]; snprintf(k, sizeof(k), "p%dh", i);
        nvs.begin("tigerspool", false);
        nvs.putString(k, s);
        nvs.end();
        pLastSeen[i] = 0; pProbed[i] = 0;                 // look again, first
        return true;
    }
    bool isSerialOf(const PrinterCfg& p, const Found& f) {
        return f.sn.length() && f.type == p.type && !p.cloud && f.sn == wireSn(p.type, p.sn);
    }
    // 1) match on the serial: certain, so it is applied as soon as the printer
    // is found and not at the end of a search that can take three minutes.
    void bySerial() {
        for (; nApplied < nFound; nApplied++)
            for (int i = 0; i < MAX_PRINTERS; i++)
                if (isSerialOf(printers[i], found[nApplied]) && !printerUp(i)) { move(i, nApplied, "serial"); break; }
    }
    // 2) match 1:1 (exactly one offline K2 <-> exactly one found that is no
    // other printer's, by its serial). Only once the whole network was seen.
    void oneToOne() {
        int io = -1, jo = -1, no = 0, nj = 0;
        for (int i = 0; i < MAX_PRINTERS; i++)
            if (printers[i].type == PT_CREALITY && !isOnline(i)) { no++; io = i; }
        for (int j = 0; j < nFound; j++) {
            if (found[j].type != PT_CREALITY) continue;
            bool known = false;
            for (int i = 0; i < MAX_PRINTERS; i++) if (isSerialOf(printers[i], found[j])) known = true;
            if (!known) { nj++; jo = j; }
        }
        if (no == 1 && nj == 1) move(io, jo, "1:1");
    }

    // Split in two on purpose.
    //
    // sweep() waits on 254 addresses, per port. In the loop it was 600 ms of
    // frozen interface, sixty-odd times in a row, every time a Creality was
    // unreachable. It runs on the probe task now.
    //
    // start() and finish() stay in the loop, because they read and rewrite
    // printers[] and commit to NVS while the screens are reading that same
    // array. The slow half moved; the half that touches shared state did not.
    void start() {
        if (st != IDLE || (lastRun && millis() - lastRun < 180000)) return;   // at most every 3 min
        nWanted = 0;
        for (int i = 0; i < MAX_PRINTERS; i++) {
            const PrinterCfg& p = printers[i];
            if (p.type != PT_CREALITY && p.type != PT_BAMBU && p.type != PT_ELEGOO
                && p.type != PT_FF_C5 && p.type != PT_SNAPMAKER) continue;
            // Only a printer this device is meant to reach, and cannot.
            if (p.cloud || !pProbed[i] || printerUp(i)) continue;
            if (!p.visible && i != selectedPrinter) continue;
            if (p.sn.isEmpty() && p.type != PT_CREALITY) continue;   // nothing to know it by
            wanted[nWanted++] = { p.type, wireSn(p.type, p.sn), false };
        }
        if (!nWanted) return;
        base = WiFi.localIP(); nFound = 0; nApplied = 0; cur = 1;
        lastRun = millis() ? millis() : 1;
        Serial.printf("[discovery] looking for %d printer(s) on %d.%d.%d.x\n", nWanted, base[0], base[1], base[2]);
        st = SWEEP;
    }

    void sweep() {
        if (st != SWEEP) return;
        if (!udpOpen) {
            udpOpen = true;
            if (wants(PT_BAMBU))  ssdp.beginMulticast(IPAddress(239, 255, 255, 250), 2021);
            if (wants(PT_ELEGOO)) elegoo.begin(52701);
        }
        if (wants(PT_ELEGOO)) {
            IPAddress all = base; all[3] = 255;
            elegoo.beginPacket(all, 52700);
            elegoo.print("{\"id\":0,\"method\":7000}");
            elegoo.endPacket();
        }
        const bool k2 = wants(PT_CREALITY), ff = wants(PT_FF_C5), snap = wants(PT_SNAPMAKER);
        if (!k2 && !ff && !snap) cur = 255;                  // nobody left to knock for
        // At most four batches a call, whatever the number of ports: the
        // reachability probe waits behind this one.
        for (int b = 4 / max(1, (int)k2 + ff + snap); b > 0 && cur <= 254; b--) {
            IPAddress ip[BATCH]; int n = 0;
            for (; n < BATCH && cur <= 254; cur++) {
                ip[n] = base; ip[n][3] = cur;
                if (ip[n] != WiFi.localIP()) n++;
            }
            for (PrinterType t : { PT_CREALITY, PT_FF_C5, PT_SNAPMAKER }) {
                if (!(t == PT_CREALITY ? k2 : t == PT_FF_C5 ? ff : snap)) continue;
                const uint8_t open = openOf(ip, n, ctrlPort(t));
                for (int i = 0; i < n; i++) {
                    if (!(open & (1 << i))) continue;
                    if (t == PT_FF_C5) knockFlashForge(ip[i]);
                    else if (t == PT_CREALITY) { String sn; if (probe(ip[i], sn)) hit(t, ip[i], sn); }
                    else matchIn(t, ip[i], ask(ip[i], 7125, "GET /machine/system_info HTTP/1.1\r\nHost: " +
                                               ip[i].toString() + "\r\nConnection: close\r\n\r\n"));
                }
            }
        }
        const bool listening = (wants(PT_BAMBU) || wants(PT_ELEGOO)) && millis() - lastRun < LISTEN_MS;
        if (cur > 254 && !listening) {
            ssdp.stop(); elegoo.stop(); udpOpen = false;
            st = RECONCILE;
        }
    }

    bool sweeping() { return st == SWEEP; }

    // Called on every screen: tied to the printer list, a finished sweep waited
    // there for somebody to open it, no other could start, and a printer that
    // moved meanwhile was never found. Not while a sync is writing printers, or
    // has and is not loaded yet - the positions in NVS are then not the ones in
    // printers[], and an address would be saved under another printer.
    void finish() {
        if (st == IDLE || ttcloud::asyncBusy() || ttcloud::changePending()) return;
        bySerial();
        if (st != RECONCILE) return;
        bySerial();                      // one found between those two lines
        oneToOne();
        Serial.printf("[discovery] done: %d found on the LAN\n", (int)nFound);
        st = IDLE;
    }
}

// ---- printer list helpers ------------------------------------------------
// Everything that used to draw is gone: the screens live in src/ui/ and are
// built from LVGL widgets. What is left here is the data the screens need.

static int visiblePrinters(int idx[MAX_PRINTERS]) {
    int n = 0;
    for (int i = 0; i < MAX_PRINTERS; i++) if (printerVisible(i)) idx[n++] = i;
    return n;
}


// ---- NVS ---------------------------------------------------------------
// One-time migration from the prototype's namespaces.
//
// The prototype stored everything under "k2cfg" (and the account under
// "ttcfg"), names that belong to a Creality-only ancestor. Renaming them was
// right; dropping the data was not. Without this, every existing device reboots
// into the setup portal and its owner has to type a Wi-Fi password again to
// recover a device that was working - which is exactly the friction this
// product exists to remove.
//
// Runs once: the copy is persisted, so the old namespace is read at most one
// more time in the life of a device.
static void migrateLegacyConfig() {
    Preferences dst;
    dst.begin("tigerspool", true);
    bool alreadyDone = dst.getString("ssid", "").length() || dst.getBool("migrated", false);
    dst.end();
    if (alreadyDone) return;

    Preferences src;
    if (!src.begin("k2cfg", true)) return;
    String ssid = src.getString("ssid", "");
    if (ssid.isEmpty()) { src.end(); return; }

    dst.begin("tigerspool", false);
    dst.putString("ssid", ssid);
    dst.putString("pass", src.getString("pass", ""));
    // NOT the language: the prototype ordered its enum PT, EN, ES, FR and this
    // firmware orders it EN, FR, DE, ES, ... Carrying the old index over would
    // silently pick a different language. The picker asks once instead.
    dst.putInt("printerIdx", src.getInt("psel", 0));
    for (int i = 0; i < MAX_PRINTERS; i++) {
        char k[6];
        snprintf(k, sizeof(k), "p%dt", i); dst.putInt(k, src.getInt(k, 0));
        snprintf(k, sizeof(k), "p%dn", i); dst.putString(k, src.getString(k, ""));
        snprintf(k, sizeof(k), "p%dh", i); dst.putString(k, src.getString(k, ""));
        snprintf(k, sizeof(k), "p%ds", i); dst.putString(k, src.getString(k, ""));
        snprintf(k, sizeof(k), "p%dc", i); dst.putString(k, src.getString(k, ""));
        // The three Anycubic fields did not exist in the prototype's namespace,
        // so they copy across as empty and the next account sync fills them.
        snprintf(k, sizeof(k), "p%dd", i); dst.putString(k, src.getString(k, ""));
        snprintf(k, sizeof(k), "p%du", i); dst.putString(k, src.getString(k, ""));
        snprintf(k, sizeof(k), "p%dm", i); dst.putString(k, src.getString(k, ""));
        snprintf(k, sizeof(k), "p%dk", i); dst.putBool(k, src.getBool(k, false));
    }
    dst.putBool("migrated", true);
    dst.end();
    src.end();

    // The account session lived in its own namespace and moves with it.
    Preferences oldAcc, newAcc;
    if (oldAcc.begin("ttcfg", true)) {
        String refresh = oldAcc.getString("refresh", "");
        if (refresh.length()) {
            newAcc.begin("tsaccount", false);
            newAcc.putString("refresh", refresh);
            newAcc.putString("email", oldAcc.getString("email", ""));
            newAcc.putString("uid",   oldAcc.getString("uid", ""));
            newAcc.end();
        }
        oldAcc.end();
    }
    Serial.printf("[config] migrated k2cfg -> tigerspool (network '%s')\n", ssid.c_str());
}

static void loadCfg() {
    nvs.begin("tigerspool", true);
    wifiSsid = nvs.getString("ssid", "");
    wifiPass = nvs.getString("pass", "");
    selectedPrinter     = nvs.getInt("printerIdx", 0);
    for (int i = 0; i < MAX_PRINTERS; i++) {
        char k[6];
        snprintf(k, sizeof(k), "p%dt", i); printers[i].type = (PrinterType)nvs.getInt(k, 0);
        snprintf(k, sizeof(k), "p%dn", i); printers[i].name = nvs.getString(k, "");
        snprintf(k, sizeof(k), "p%dh", i); printers[i].host = nvs.getString(k, "");
        snprintf(k, sizeof(k), "p%ds", i); printers[i].sn   = nvs.getString(k, "");
        snprintf(k, sizeof(k), "p%dc", i); printers[i].cc   = nvs.getString(k, "");
        snprintf(k, sizeof(k), "p%dd", i); printers[i].devId = nvs.getString(k, "");
        snprintf(k, sizeof(k), "p%du", i); printers[i].user  = nvs.getString(k, "");
        snprintf(k, sizeof(k), "p%dm", i); printers[i].model = nvs.getString(k, "");
        snprintf(k, sizeof(k), "p%dk", i); printers[i].cloud = nvs.getBool(k, false);
        snprintf(k, sizeof(k), "p%dv", i); printers[i].visible = nvs.getBool(k, true);
    }

    String oldK2 = nvs.getString("k2ip", "");
    nvs.end();

    // Printer records are eleven NVS keys each, and the partition is fixed at
    // 20 KB and frozen - it cannot grow over the air. With MAX_PRINTERS raised
    // this is the number that decides whether the limit is really gone, so it
    // is printed rather than assumed.
    {
        nvs_stats_t st;
        if (nvs_get_stats(nullptr, &st) == ESP_OK)
            Serial.printf("[config] NVS %u/%u entries used (%u free)\n",
                          (unsigned)st.used_entries, (unsigned)st.total_entries,
                          (unsigned)st.free_entries);
    }

    // Legacy single-printer format: one "k2ip" key becomes printer 0, and the
    // conversion is persisted so this is read at most once more.
    if (printers[0].type == PT_NONE && oldK2.length()) {
        printers[0].type = PT_CREALITY; printers[0].name = "K2"; printers[0].host = oldK2;
        nvs.begin("tigerspool", false);
        nvs.putInt("p0t", PT_CREALITY);
        nvs.putString("p0n", "K2");
        nvs.putString("p0h", oldK2);
        nvs.remove("k2ip");
        nvs.end();
        Serial.println("[config] migrado k2ip -> p0 (K2)");
    }
    if (selectedPrinter < 0 || selectedPrinter >= MAX_PRINTERS || printers[selectedPrinter].type == PT_NONE) {
        selectedPrinter = 0;
        for (int i = 0; i < MAX_PRINTERS; i++) if (printers[i].type != PT_NONE) { selectedPrinter = i; break; }
    }
}
// Visibility is the user's, not the account's: a sync must never put a printer
// back on screen that someone deliberately hid.
// Screen preferences. Both are the user's and both survive a reboot: a device
// that forgets it was dimmed is a device that blinds someone every morning.
// Full brightness until the user says otherwise. The first thing a new owner
// sees is the setup screens, often in a lit room, and a dimmed panel there
// reads as a dull product; lowering it is one row under Display. A device that
// has stored a brightness keeps it - this is only the value with none saved.
static const uint8_t BRIGHTNESS_DEFAULT = 100;
uint8_t screenBrightness = BRIGHTNESS_DEFAULT;
int     screenSleepSec   = 60;
int     screenRotation   = SCR_ROTATION;
bool    screenAutoRot    = false;

static void loadScreenPrefs() {
    nvs.begin("tigerspool", true);
    screenBrightness = (uint8_t)nvs.getInt("bright", BRIGHTNESS_DEFAULT);
    screenSleepSec   = nvs.getInt("sleep", 60);
    // A device that has never been told which way up it is asks the
    // accelerometer, once. Anything the user does afterwards in the Display
    // setting overwrites this, and it never runs again because the key now
    // exists.
    screenRotation = nvs.getInt("rot", -1);
    screenAutoRot  = nvs.getInt("autorot", 0) != 0;
    if (screenRotation < 0) {
        int fromImu = imu::suggestedRotation();
        screenRotation = (fromImu >= 0) ? fromImu : SCR_ROTATION;
        Serial.printf("[ui] first boot: orientation %d %s\n", screenRotation,
                      fromImu >= 0 ? "from the accelerometer" : "(flat - kept the default)");
    }
    nvs.end();
    lvgl_port::setBacklight(screenBrightness);
}
static void saveScreenPrefs() {
    nvs.begin("tigerspool", false);
    nvs.putInt("bright", screenBrightness);
    nvs.putInt("sleep", screenSleepSec);
    nvs.putInt("rot", screenRotation);
    nvs.putInt("autorot", screenAutoRot ? 1 : 0);
    nvs.end();
    lvgl_port::setBacklight(screenBrightness);
}

static void savePrinterVisible(int i, bool v) {
    char k[6];
    snprintf(k, sizeof(k), "p%dv", i);
    nvs.begin("tigerspool", false);
    nvs.putBool(k, v);
    nvs.end();
    printers[i].visible = v;
}

static void saveSel(int i) {
    nvs.begin("tigerspool", false);
    nvs.putInt("printerIdx", i);
    nvs.end();
}

// ---- Wi-Fi / startup -------------------------------------------------------
static const uint32_t WIFI_TIMEOUT_MS = 30000;   // 30 s per attempt; on failure -> the setup AP

static bool wifiConnect() {
    if (wifiSsid.isEmpty()) return false;      // no network saved -> setup portal
    staBegin();
    // Pump LVGL at full rate and touch the screen only when the countdown
    // actually ticks. This loop used to redraw the screen and then sleep for
    // 250 ms, which gave the spinner four frames a second - and since the
    // redraw rebuilt the whole screen, each of those four frames started a
    // brand new spinner at zero. Between the two it did not turn at all. This
    // is the first screen anyone sees on a cold boot, so it is also the first
    // impression the device makes.
    uint32_t t0 = millis();
    int lastLeft = -1;
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_TIMEOUT_MS) {
        // A wrong password fails the same way every retry the driver makes on
        // its own - waiting out the rest of 30 s only delays the portal that
        // is the actual fix. A weak or absent AP gets the full timeout, since
        // that one can genuinely resolve itself a few seconds in.
        if (wifiReasonIsAuthFailure(wifiLastDisconnectReason)) break;
        int left = (int)((WIFI_TIMEOUT_MS - (millis() - t0)) / 1000) + 1;
        if (left != lastLeft) {
            lastLeft = left;
            screen_setup::showWifiConnecting(wifiSsid.c_str(), left);
        }
        lvgl_port::loop();
        delay(5);
    }
    if (WiFi.status() != WL_CONNECTED) {
        Serial.printf("[wifi] gave up after %lu s - %s\n",
                      (unsigned long)((millis() - t0) / 1000),
                      wifiReasonStr(wifiLastDisconnectReason));
        screen_setup::showWifiFailed(wifiSsid.c_str());
        lvgl_port::loop();
        return false;
    }
    // Which radio, and how well: on a network with several access points the
    // address alone does not say which one the device chose.
    Serial.printf("[wifi] OK %s  %d dBm  bssid %s  ch %d\n", WiFi.localIP().toString().c_str(),
                  WiFi.RSSI(), WiFi.BSSIDstr().c_str(), WiFi.channel());
    return true;
}
static void closeAllLinks();
static void onWifiUp() {
    // Confirm the running image so the bootloader stops treating it as a
    // candidate, and say in the log whether there is a slot to update into.
    ota::begin();
    if (!webStarted) { webcfg::begin(); webStarted = true; }
    // Registered once Wi-Fi exists, never before: ESP-IDF runs shutdown
    // handlers in reverse order of registration, so this one runs ahead of
    // the Wi-Fi driver's own and the DISCONNECTs still have a radio to leave by.
    static bool closeOnRestart = false;
    if (!closeOnRestart) closeOnRestart = esp_register_shutdown_handler(closeAllLinks) == ESP_OK;
}

// Where to go once there is a network. An unlinked device has nothing to show
// on the printer list, so it asks for the account first - that is the step that
// fills the list.
static State afterWifi() {
    return ttcloud::haveSession() ? ST_MAIN : ST_ACCOUNT;
}
// Set by startConfigAP once the QR is on the panel, so ST_AP does not encode
// it a second time. Encoding the QR is the most expensive thing on that screen.
static bool apScreenDrawn = false;

// The portal was opened from Settings > Wi-Fi, so there is a saved network to
// go back to and its screens carry a back arrow.
static bool s_apFromSettings = false;
// The portal was opened straight after the language was picked on a first
// boot. Its screens then carry a back arrow to the language screen: a wrong
// tap there - Español for Français, a row apart - otherwise left the whole
// setup in a language nobody at the device reads, with no way back to it.
static bool s_apFromLang = false;
static int  s_apShown = -1;               // -1 nothing, 0 join, 1 portal - see ST_AP
// The portal opened because the saved network did not answer, and that network
// may only be late: after a power cut this device is up long before the router
// is. So ST_AP dials it again once a minute while no phone is on the portal.
static bool     s_apRetrySaved = false;
static bool     s_apTrying = false;       // one of those attempts is in the air
static uint32_t s_apTryAt = 0;            // when it began, or a phone was last seen
static const uint32_t AP_RETRY_MS     = 60000;
static const uint32_t AP_RETRY_FOR_MS = 20000;

static void startConfigAP() {
    // The QR goes up FIRST, and the radio work happens behind it.
    //
    // The SSID is derived from the MAC, so it is known before the radio has
    // done anything - there is no reason to make someone watch a dead screen
    // while the access point comes up. Drawn the other way round, choosing a
    // language on a new device was followed by seconds of nothing, which reads
    // as a device that has crashed rather than one that is working.
    screen_setup::showWifi(webcfg::apName(), webcfg::apPass(), s_apFromSettings || s_apFromLang);
    lvgl_port::loop();
    apScreenDrawn = true;
    s_apShown = 0;

    // Not after a refused password, which only the portal can fix, nor when the
    // user opened the portal to change network. Read before beginAP(), whose
    // own disconnect overwrites the reason.
    s_apRetrySaved = !s_apFromSettings && !wifiSsid.isEmpty()
                  && !wifiReasonIsAuthFailure(wifiLastDisconnectReason);
    s_apTrying = false;
    s_apTryAt = millis();

    webcfg::beginAP();
    state = ST_AP;
    stateSince = millis();
}
static void goAfterLang() {
    // Already associated while the language screen was up? Then there is
    // nothing to wait for.
    if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("[wifi] already up: %s\n", WiFi.localIP().toString().c_str());
        onWifiUp(); state = afterWifi(); stateSince = millis();
        return;
    }
    if (wifiConnect()) { onWifiUp(); state = afterWifi(); stateSince = millis(); }
    else {
        // No usable network -> open the setup portal. The way back to the
        // language is only for a device that has never had a network: one whose
        // saved network simply did not answer is not being set up, and a back
        // arrow to the language list would be an odd thing to offer it.
        s_apFromSettings = false;
        s_apFromLang = wifiSsid.isEmpty();
        startConfigAP();
    }
}
static void backToPrinters() {
    screen_home::leave();            // force a full LVGL repaint on re-entry
    screen_slots::invalidate();
    // The session STAYS UP. It used to be torn down here, so the link existed
    // in exactly one view and every return to the list cost a reconnection on
    // the way back in. Leaving a screen is not a reason to hang up on a
    // printer.
    selSlot = -1;
    state = ST_PRINTER;
    stateSince = millis();
}
// Brings the link up and keeps it up. Called every loop; does nothing at all
// once connected, which is the common case.
// One link per BRAND, and that is the whole trick.
//
// Holding several printers open sounds like it needs one backend object per
// printer, and one day it will. But every backend is a singleton per brand, and
// a fleet is usually one machine per brand - so binding each brand's backend to
// at most one printer buys simultaneous connections for the price of an array
// and no change to any backend at all. Measured first: a plain MQTT session
// costs about 3 KB and a setInsecure TLS one about 38 KB, and three TLS
// sessions open together still leave 79 KB of internal RAM.
//
// THE LIMIT THIS LEAVES, stated so nobody discovers it as a bug: two printers
// of the SAME brand still cannot both be connected. The second would overwrite
// the first's host, topics and slots, because that state lives in file statics
// inside the backend. Whichever appears first in the list wins, and the other
// is simply not linked.
struct Link {
    int             printer = -1;
    PrinterBackend* be      = nullptr;
    LinkState       state   = LINK_IDLE;
    uint8_t         tries   = 0;
    uint8_t         budget  = LINK_MAX_TRIES;
    uint32_t        startAt = 0;
    // Has THIS link ever called begin() on the backend it points at?
    //
    // It has to be asked, because the backend is shared by every printer of a
    // brand. A link that had just taken the backend from a sibling found it
    // still reporting connected() - to the sibling - and declared itself up
    // without ever dialling: a Creator 5 Pro that is not on the network at all
    // showed a green dot and four slots, which were the AD5X's slots read from
    // the AD5X's session. The device was not wrong about the connection; it was
    // wrong about whose it was.
    bool            dialled = false;
    // The printer's settings this link was opened with. An account sync can
    // change them under a link that is up - a new address, a new access code,
    // or another machine altogether at this position - and a link does not
    // re-read them until it dials again, which an open link never does.
    uint32_t        cfg     = 0;
    // The probe could not see the printer when this link gave up.
    bool            gone    = false;
};

// Everything a backend is begun with, folded into one number.
static uint32_t cfgSig(const PrinterCfg& p) {
    uint32_t h = 2166136261u;                         // FNV-1a
    auto mix = [&h](const String& s) {
        for (size_t i = 0; i < s.length(); i++) { h ^= (uint8_t)s[i]; h *= 16777619u; }
        h ^= 0xff; h *= 16777619u;                    // field separator
    };
    h ^= (uint32_t)p.type; h *= 16777619u;
    h ^= p.cloud ? 1u : 0u; h *= 16777619u;
    mix(p.host); mix(p.sn); mix(p.cc); mix(p.devId); mix(p.user); mix(p.model);
    return h;
}
// No longer one per brand: one per PRINTER, up to what the heap allows.
static const int MAX_LINKS = 10;
static Link links[MAX_LINKS];

// Which link, if any, is allowed to be in the middle of connecting.
//
// Opening a connection blocks the loop: a TCP connect, and for a cloud printer
// a DNS lookup and a TLS handshake on top. Six backends retrying together -
// which is what happens the moment Wi-Fi drops, since they all fail at once and
// all back off by the same interval - put a dozen seconds of blocking calls in
// a single pass, and the panel stays lit and stops answering. One at a time,
// and the interface keeps running.
//
// The slot covers the WHOLE attempt, not just the call that starts it. Gating
// only the pump was worse than not gating at all: tickLink counted an attempt,
// the backend never got the loop() that actually dials, and a link burned all
// five attempts and gave up without once having tried to reach the printer.
static int      s_dialer = -1;
static uint32_t s_dialerSince = 0;

// One backend OBJECT per printer, built when the link opens and destroyed with
// it. They used to be six globals, one per brand, and that single fact was the
// cause of everything that follows: two printers of one brand shared a socket,
// a set of slots and a connected flag, so the second could not be reached at
// all and - worse - inherited the first's answers. A Creator 5 Pro that was not
// even on the network showed a green dot and the AD5X's four spools.
static PrinterBackend* newBackend(PrinterType t) {
    switch (t) {
        case PT_FF_C5:     return new FlashForgeC5Backend();
        case PT_BAMBU:     return new BambuBackend();
        case PT_SNAPMAKER: return new SnapmakerBackend();
        case PT_KLIPPER:   return new KlipperBackend();
        case PT_ELEGOO:    return new ElegooBackend();
        case PT_ANYCUBIC:  return new AnycubicBackend();
        default:           return new CrealityBackend();
    }
}

static void dropLink(Link& l) {
    if (l.be) { l.be->stop(); delete l.be; }
    l = Link{};
}

// Every link closed the way the printer expects - an MQTT DISCONNECT, a
// WebSocket close - before the device goes away. A restart or a power-off used
// to just vanish, and the printer kept the session until its own timeout. A
// Bambu A1 holds three sessions at most and refuses the fourth, so a box
// restarted a few times in a row, beside Tiger Studio, locked itself and
// Studio out of the printer it had just been talking to.
//
// Runs on every esp_restart() - Settings, factory reset, the web page, the end
// of an update - as a shutdown handler (registered in onWifiUp), and by hand
// before deep sleep, which does not run them.
static void closeAllLinks() {
    int n = 0;
    for (int i = 0; i < MAX_LINKS; i++)
        if (links[i].be) { dropLink(links[i]); n++; }
    if (!n) return;
    Serial.printf("[link] %d link(s) closed before shutdown\n", n);
    delay(100);                  // let the last packets and FINs leave
}

// What one more open connection costs, and why there is a floor at all.
//
// A link is not free: a Bambu holds a TLS session and a 50 KB MQTT receive
// buffer, because a fully loaded X1 answers pushall with about that much in one
// message. Several of those at once is how an ESP32 runs out of internal RAM -
// and the first thing to fail is not a printer link but the next HTTPS request,
// which is the account sync. That failure was watched happening on the bench.
//
// So links are opened while there is room and not after. A printer left without
// one reads as disconnected, which is the truth: the device is not talking to
// it. The alternative - opening it anyway - is a reset.
// What one more open connection costs, measured rather than guessed.
//
// A link is not free, and the brands are not comparable: a Bambu holds a TLS
// session AND a receive buffer big enough for a pushall, while a FlashForge
// holds nothing at all between two HTTP calls. These are the numbers this
// device showed on the bench, rounded up.
//
// They are used BEFORE opening a link, not after. The first version of this
// checked the free heap against a fixed floor and let the link open; the cost
// then landed during the handshake, took the heap under the safety floor, and
// the link was closed again seconds later. Deciding with the price in hand is
// what makes a link that is opened a link that stays.
// What one connection costs in INTERNAL RAM, measured by /api/memtest: every
// link closed, the account sync held off, printers opened one at a time and
// each read after ten settled seconds. On this bench, 2026-09-10:
//
//   brand        internal    psram    what the internal part is
//   Bambu fg     47.8 KB     51.2 KB  a TLS session
//   Bambu bg     43.9 KB      8.2 KB  the same TLS session
//   Anycubic     39.4 KB     16.4 KB  a TLS session
//   Snapmaker     4.9 KB      0       a WebSocket
//   Creality      3.9 KB      0       a WebSocket
//   Elegoo        2.1 KB      8.2 KB  plain MQTT, no TLS
//   FlashForge   ~1   KB      0       HTTP, nothing held between requests
//
// The MQTT buffers are NOT in that column, and the first version of this table
// was built on the belief that they were. This framework is compiled with
// CONFIG_SPIRAM_USE_MALLOC and a 4 KB internal threshold, so any buffer larger
// than that is placed in PSRAM without being asked - the 50 KB Bambu buffer
// included. What does land in internal RAM is mbedTLS, which the same config
// pins there (CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC). So the price of a printer is,
// to within a few kilobytes, whether it speaks TLS.
//
// The margin over each measurement is about a fifth.
static uint32_t linkCost(PrinterType t, bool foreground) {
    (void)foreground;              // the buffer that differs is in PSRAM
    switch (t) {
        case PT_BAMBU:     return 56000;
        case PT_ANYCUBIC:  return 48000;
        case PT_SNAPMAKER: return 8000;
        // The same WebSocket client and Moonraker as Snapmaker, charged like it.
        // Not measured on this device: no Klipper printer on the bench.
        case PT_KLIPPER:   return 8000;
        case PT_CREALITY:  return 6000;
        case PT_ELEGOO:    return 4000;
        case PT_FF_C5:     return 3000;
        default:           return 16000;
    }
}

// The line the device will not cross. Below it, one background link is closed
// on the spot: staying up matters more than a dot being green.
// Low enough to be about survival and nothing else.
//
// It was 55 KB, which is roughly what one TLS request needs - so the floor was
// really saying "always keep room for an account sync", and it paid for that
// room by closing printer links that were working. Six links leave this device
// at about 40 KB free and it runs there for hours; what it cannot survive is
// running out. A sync that cannot allocate fails and is retried, and a brand
// that does not answer now keeps the printers it already knew, so the cost of
// being squeezed is a late refresh rather than a lost list.
static const uint32_t LINK_HEAP_HARD = 32000;

// A link closed by that safety net waits before being tried again, so the two
// rules cannot take turns opening and closing the same printer. Half a minute,
// flat - it used to grow to eight, which is how printers with room to spare
// sat red for minutes with 150 KB free. The wait is for a heap that was short
// a moment ago, not a punishment the printer has to serve out.
static const uint32_t LINK_DEFER_MS = 30000;
static uint32_t linkDeferUntil[MAX_PRINTERS] = { 0 };
static bool deferred(int pi) {
    return linkDeferUntil[pi] && (int32_t)(linkDeferUntil[pi] - millis()) > 0;
}
static void defer(int pi) { linkDeferUntil[pi] = millis() + LINK_DEFER_MS; }

// The price of opening THIS printer's link, which for a cloud Bambu depends on
// whether a cloud session is already open. The first one pays for the TLS
// session; every later one only adds a subscription to it - a few hundred
// bytes of table and nothing else. Charging each the full 56 KB would refuse
// printers the shared session was built to let in.
static uint32_t priceOf(const PrinterCfg& p, bool foreground) {
    if (p.type == PT_BAMBU && p.cloud && bambu_cloud::active()) return 4000;
    // Not measured for Anycubic: no bench has had a second cloud Anycubic. It is
    // the cloud Bambu's figure - see printer_budget.h.
    if (p.type == PT_ANYCUBIC && p.cloud && anycubic_cloud::active()) return 4000;
    if (p.type == PT_ANYCUBIC && p.cloud) return 56000;   // 51 KB measured
    return linkCost(p.type, foreground);
}
static bool roomFor(const PrinterCfg& p, bool foreground) {
    return ESP.getFreeHeap() > LINK_HEAP_HARD + priceOf(p, foreground);
}
static bool s_heapWarned = false;

static Link* linkFor(int printerIdx) {
    for (int i = 0; i < MAX_LINKS; i++)
        if (links[i].printer == printerIdx) return &links[i];
    return nullptr;
}

// A printer is UP when the box holds a live link to it, or when it answered
// the reachability probe recently. One rule for the dot on the home screen,
// the up/total count, and printers_online in the account - so Studio and the
// box can never disagree about the same printer.
static bool printerUp(int i) {
    const Link* l = linkFor(i);
    return (l && l->be && l->state == LINK_UP) || isOnline(i);
}

// Which printers get a link: the ones the user left switched on. The toggle in
// Settings used to decide only what the home screen listed; it decides what the
// box talks to now, which is what someone ticking it expects.
// Has anyone ever chosen which printers this device talks to?
//
// Set once, by the setup step. Without the flag the chooser would come back
// after every sign-in and wipe a selection the user had already made; with it,
// the step belongs to setting the box up - and to a factory reset, which
// clears the flag with everything else.
static bool printersChosen() {
    Preferences k; k.begin("tigerspool", true);
    const bool v = k.getBool("pchosen", false);
    k.end();
    return v;
}
static void markPrintersChosen() {
    Preferences k; k.begin("tigerspool", false);
    k.putBool("pchosen", true);
    k.end();
}

static void assignLinks() {
    // Drop the links of printers the user has switched off.
    for (int i = 0; i < MAX_LINKS; i++) {
        Link& l = links[i];
        if (l.printer < 0) continue;
        const PrinterCfg& p = printers[l.printer];
        if (p.type == PT_NONE || (!p.visible && l.printer != selectedPrinter)) { dropLink(l); continue; }
        if (l.cfg != cfgSig(p)) {
            Serial.printf("[link] %s: settings changed - reconnecting\n", p.name.c_str());
            dropLink(l);
        }
    }

    // ONE new link per pass. Not one per settled link - one per pass.
    //
    // A pass that opened eight links measured the same free heap for all eight
    // and admitted every one of them; they then all paid at once and the safety
    // floor closed half of them again. Opening one is enough to fix that,
    // because this function runs from linkTick() and the backend's begin() and
    // connect() both run before it is called again: by the next pass the heap
    // already reflects what was decided in this one.
    //
    // Waiting for the new link to REACH "up" was the first version and it was
    // worse than the problem. One printer that is switched off spends forty
    // seconds failing five attempts, and every other printer on the account sat
    // red behind it for that whole time.
    for (int pass = 0; pass < 2; pass++)
    for (int pi = 0; pi < MAX_PRINTERS; pi++) {
        // The selected printer is placed FIRST, so that when memory is short it
        // is the one screen someone is actually looking at that gets the link.
        if ((pass == 0) != (pi == selectedPrinter)) continue;
        const PrinterCfg& p = printers[pi];
        if (p.type == PT_NONE) continue;
        if (!p.visible && pi != selectedPrinter) continue;
        if (linkFor(pi)) continue;
        if (pi != selectedPrinter && deferred(pi)) continue;

        if (!roomFor(p, pi == selectedPrinter)) {
            // The selected printer does not queue behind a background one: it
            // takes the room from the last link that nobody is looking at.
            if (pi == selectedPrinter) {
                for (int i = MAX_LINKS - 1; i >= 0; i--)
                    if (links[i].printer >= 0 && links[i].printer != selectedPrinter) {
                        Serial.printf("[link] heap %u - closing %s to make room for %s\n",
                                      (unsigned)ESP.getFreeHeap(),
                                      printers[links[i].printer].name.c_str(),
                                      p.name.c_str());
                        defer(links[i].printer);
                        dropLink(links[i]);
                        break;
                    }
            }
            if (!roomFor(p, pi == selectedPrinter)) {
                if (!s_heapWarned) {
                    s_heapWarned = true;
                    Serial.printf("[link] heap %u, '%s' needs %u - stays closed\n",
                                  (unsigned)ESP.getFreeHeap(), p.name.c_str(),
                                  (unsigned)priceOf(p, pi == selectedPrinter));
                }
                if (pi != selectedPrinter) defer(pi);
                continue;
            }
        }

        for (int i = 0; i < MAX_LINKS; i++) {
            if (links[i].printer >= 0) continue;
            links[i] = Link{};
            links[i].printer = pi;
            links[i].be = newBackend(p.type);
            links[i].cfg = cfgSig(p);
            s_heapWarned = false;
            return;                      // let this one settle before the next
        }
    }
}

// One link's state machine - the same one that used to be the only one.
static void tickLink(Link& l) {
    const PrinterCfg& p = printers[l.printer];
    // A cloud printer IS dialled - just not on this network. Its backend
    // connects to the maker's broker instead, so the only thing that does not
    // apply is the reachability probe below, which knocks on a LAN address
    // that was never going to answer.

    if (l.be && l.dialled && l.be->connected()) {
        if (l.state != LINK_UP) {
            l.state = LINK_UP; l.tries = 0;
            Serial.printf("[link] up: %s  (heap %u, largest block %u)\n",
                          p.name.c_str(), (unsigned)ESP.getFreeHeap(),
                          (unsigned)ESP.getMaxAllocHeap());
        }
        return;
    }
    // Giving up is a pause, not a verdict.
    //
    // It used to be terminal: five failed attempts and the link never dialled
    // again until somebody tapped the printer. That is a box which, left alone
    // for an afternoon, ends with every dot red - a printer rebooted, a switch
    // blinked, the Wi-Fi dropped for ten seconds - and only a finger brings any
    // of them back. The retry button is for impatience, not for correctness.
    //
    // A minute is long enough not to hammer a machine that is genuinely off,
    // and short enough that a printer switched on comes up while its owner is
    // still in the room.
    //
    // Unless it was not there and the probe sees it now: its dot is green from
    // that moment, and opening it showed "connection failed" until the minute
    // was up. A printer that was there and refused still waits it out.
    if (l.state == LINK_GAVE_UP) {
        const bool back = l.gone && isOnline(l.printer);
        if (!back && millis() - l.startAt < LINK_GIVEUP_RETRY_MS) return;
        l.tries = 0; l.state = LINK_IDLE; l.gone = false;
        Serial.printf("[link] trying %s again\n", p.name.c_str());
    }
    if (l.state == LINK_UP) { l.state = LINK_IDLE; l.tries = 0; }
    if (l.state == LINK_TRYING && millis() - l.startAt < LINK_ATTEMPT_MS) return;

    if (l.tries >= l.budget) {
        l.state = LINK_GAVE_UP;
        l.gone = !p.cloud && !isOnline(l.printer);
        if (l.be) l.be->stop();
        Serial.printf("[link] gave up on %s after %u tries\n", p.name.c_str(), l.budget);
        return;
    }

    // Do not dial a printer the probe says is not there.
    //
    // Measured: backend->loop() spends over a second inside a blocking TCP
    // connect for an unreachable host, in the main loop, on every screen. The
    // reachability probe runs on its own task and already knows; asking it is
    // free. A printer never probed waits for its first look, which comes within
    // a second or so: at boot the absence of a timestamp means "not looked at
    // yet", and dialling on that held the loop 2.5 s per attempt (measured).
    // Once probed, the attempt is still spent, so the user reaches the failure
    // screen just as fast.
    if (!p.cloud && !pProbed[l.printer] && pProbeTask) return;
    if (!p.cloud && pProbed[l.printer] && !isOnline(l.printer)) {
        if (l.be) l.be->stop();
        l.tries++; l.startAt = millis(); l.state = LINK_TRYING;
        Serial.printf("[link] attempt %u/%u to %s (%s) - probe says unreachable,"
                      " not dialling\n", l.tries, l.budget, p.name.c_str(), p.host.c_str());
        return;
    }

    // NOT while somebody is using the screen.
    //
    // begin() opens a socket, and a TLS handshake on this loop blocks it for
    // more than a second. The loop is also what reads the back chevron and
    // every other tap, so a dial started in the moment after a press is a
    // press that appears to do nothing. Navigation comes first; a printer that
    // has been off for a minute can wait another half second.
    if (lvgl_port::sinceTouchMs() < 600) return;

    // Wait for the slot rather than spending an attempt without dialling.
    const int me = (int)(&l - links);
    if (s_dialer >= 0 && s_dialer != me) return;
    s_dialer = me; s_dialerSince = millis();

    l.be->begin(p);
    l.dialled = true;
    l.tries++; l.startAt = millis(); l.state = LINK_TRYING;
    Serial.printf("[link] attempt %u/%u to %s\n", l.tries, l.budget, p.name.c_str());
}

// Background links stand down while the device needs a TLS session.
//
// WHY THIS IS NOT ABOUT FREE MEMORY. With six printers connected this device
// reports 66 KB free and its LARGEST CONTIGUOUS BLOCK is 29 KB. A TLS session
// needs about 40 KB in one piece, so every HTTPS request failed instantly -
// the account refresh, and the update check, which put "manifest HTTP -1" on
// the update screen. The total said there was room; the shape of the heap said
// otherwise, and the shape is what an allocator has to satisfy.
//
// Admission cannot fix this by holding a reserve: a reserve big enough for TLS
// is most of what the links are using, and it would be held permanently for
// something that happens every few minutes for two seconds. So the links give
// the room back when it is actually needed, and take it again afterwards. A
// device that cannot update itself is not a trade worth making for a dot.
//
// The selected printer keeps its link: that is the screen someone is looking
// at, and one connection is not what stands between the heap and a handshake.
// Except during a firmware download - see standDownForTls().
static bool needsTheNetwork() {
    const ota::State o = ota::state();
    return ttcloud::asyncBusy() || o == ota::CHECKING || o == ota::DOWNLOADING
        || product_api::busy();
}

// Which of those actually needs the links to step aside.
//
// The product lookup is the exception: it asks only when the largest free
// block is already too small for a handshake. Standing five links down for
// it cost nothing during the request - the loop's worst pass stayed at 115 ms
// - and then 800-900 ms AFTER it, while they dialled back in, which is exactly
// when someone is pressing Send. With room to spare it only holds new links
// back until it is done.
static bool needsTheRoom() {
    const ota::State o = ota::state();
    return ttcloud::asyncBusy() || ttcloud::needsRoom()
        || o == ota::CHECKING || o == ota::DOWNLOADING
        || product_api::needsRoom();
}

static void standDownForTls() {
    static bool wasQuiet = false;
    static bool wasDownloading = false;
    const bool quiet = needsTheRoom();
    // A download starts from a check, which is already quiet: entering it is
    // its own trigger, or the rule below for the selected link never runs.
    const bool downloading = ota::state() == ota::DOWNLOADING;
    if (quiet && (!wasQuiet || (downloading && !wasDownloading))) {
        // A cloud Bambu frees nothing by leaving while the shared session stays
        // open - and it stays open as long as the selected printer is a cloud
        // Bambu too. Closing one then cost an unsubscribe, a resubscribe and a
        // full pushall for zero bytes returned: seen in the log as the same
        // printer republishing its whole state after every account sync.
        const PrinterCfg* sel = (selectedPrinter >= 0) ? &printers[selectedPrinter] : nullptr;
        const bool sessionStays = sel && sel->type == PT_BAMBU && sel->cloud;
        // A firmware download takes EVERY link down, the selected printer's
        // too. It is two megabytes over one TLS session for a minute or more,
        // with the update screen in front of the user - nobody is using the
        // printer. Keeping the selected link was how an update died on the
        // bench: a cloud Anycubic's session stayed up beside the download, the
        // download stalled at 442 KB, and the network did not come back.
        const bool everything = downloading;
        int freed = 0;
        const uint32_t t0 = millis();
        for (int i = 0; i < MAX_LINKS; i++) {
            if (links[i].printer < 0) continue;
            if (!everything && links[i].printer == selectedPrinter) continue;
            const PrinterCfg& p = printers[links[i].printer];
            if (sessionStays && p.type == PT_BAMBU && p.cloud) continue;
            dropLink(links[i]);              // no deferral: they come straight back
            freed++;
        }
        if (freed)
            Serial.printf("[link] %d link(s) stood down for a TLS session"
                          " in %lu ms (largest block was %u)\n",
                          freed, (unsigned long)(millis() - t0), (unsigned)ESP.getMaxAllocHeap());
    }
    if (!quiet && wasQuiet)
        Serial.printf("[link] network free again, largest block %u\n",
                      (unsigned)ESP.getMaxAllocHeap());
    wasQuiet = quiet;
    wasDownloading = downloading;
}

// ---------------------------------------------------------------------------
//  Memory test: what one printer connection actually costs.
//
//  Started from /api/memtest and reported on the serial console. It exists
//  because every number measured in normal running was polluted: links opened
//  several at a time, an account sync allocated a TLS session in the middle,
//  and the sum of per-link deltas came to 193 KB against 135 KB measured on the
//  whole - so neither was a fact about a printer.
//
//  Here nothing else is allowed to move. Every link is closed, the account
//  sync is held off, and printers are opened ONE at a time in list order: each
//  must reach "up" and then sit for ten seconds before its cost is read, so a
//  reading is the settled price of that one connection and nothing else. The
//  selected printer is left selected, so a Bambu among them pays the full-size
//  buffer and the others the small one, exactly as in service.
//
//  It stops on its own before the heap reaches the survival floor, and hands
//  the links back to normal management when it is done.
// ---------------------------------------------------------------------------
volatile bool g_memtestRequested = false;      // set by webcfg's /api/memtest
// ?all=1 - include printers switched off in Settings, to find the ceiling
// rather than just price the current set. Nothing is saved; the switches
// are not touched.
volatile bool g_memtestAll = false;
static bool     s_memtest = false;
static int      s_mtNext = 0;                  // next printer index to try
static int      s_mtLink = -1;                 // link slot being measured
static uint32_t s_mtSince = 0;                 // when the current step began
static uint32_t s_mtUpAt = 0;                  // when the current link came up
static uint32_t s_mtFree = 0, s_mtBlock = 0, s_mtPsram = 0;

static const char* brandName(PrinterType t) {
    switch (t) {
        case PT_BAMBU:     return "bambu";
        case PT_ANYCUBIC:  return "anycubic";
        case PT_SNAPMAKER: return "snapmaker";
        case PT_KLIPPER:   return "klipper";
        case PT_CREALITY:  return "creality";
        case PT_ELEGOO:    return "elegoo";
        case PT_FF_C5:     return "flashforge";
        default:           return "?";
    }
}

static void mtSnapshot() {
    s_mtFree  = ESP.getFreeHeap();
    s_mtBlock = ESP.getMaxAllocHeap();
    s_mtPsram = ESP.getFreePsram();
}

static void memtestTick() {
    if (g_memtestRequested) {
        g_memtestRequested = false;
        for (int i = 0; i < MAX_LINKS; i++) if (links[i].printer >= 0) dropLink(links[i]);
        s_memtest = true; s_mtNext = 0; s_mtLink = -1; s_mtSince = millis();
        Serial.println("[memtest] started: every link closed, account sync held off");
        return;
    }
    if (!s_memtest) return;

    // Let the heap come to rest after closing everything before the baseline.
    if (s_mtLink < 0 && s_mtNext == 0) {
        if (millis() - s_mtSince < 8000) return;
        mtSnapshot();
        Serial.printf("[memtest] baseline, 0 links: free %u  largest %u  psram %u\n",
                      (unsigned)s_mtFree, (unsigned)s_mtBlock, (unsigned)s_mtPsram);
    }

    // A link is being measured: wait for it to come up, then to settle.
    if (s_mtLink >= 0) {
        Link& l = links[s_mtLink];
        const bool up = l.be && l.state == LINK_UP;
        if (up && !s_mtUpAt) s_mtUpAt = millis();
        const bool timedOut = millis() - s_mtSince > 30000;
        if (!(up && millis() - s_mtUpAt > 10000) && !timedOut) return;

        const PrinterCfg& p = printers[l.printer];
        const uint32_t f = ESP.getFreeHeap(), bl = ESP.getMaxAllocHeap(), ps = ESP.getFreePsram();
        Serial.printf("[memtest] %-10s %-22s %s  cost %6ld  psram %6ld  ->  free %u  largest %u\n",
                      brandName(p.type), p.name.c_str(),
                      up ? (l.printer == selectedPrinter ? "UP fg" : "UP bg") : "DOWN ",
                      (long)s_mtFree - (long)f, (long)s_mtPsram - (long)ps,
                      (unsigned)f, (unsigned)bl);
        s_mtFree = f; s_mtBlock = bl; s_mtPsram = ps;
        s_mtLink = -1;
    }

    // Next printer - or stop, before the survival floor gets close.
    while (s_mtNext < MAX_PRINTERS) {
        const int pi = s_mtNext++;
        const PrinterCfg& p = printers[pi];
        if (p.type == PT_NONE) continue;
        if (!g_memtestAll && !p.visible && pi != selectedPrinter) continue;
        if (ESP.getFreeHeap() < LINK_HEAP_HARD + 16000) {
            Serial.printf("[memtest] stopped: %u free, too close to the floor for another\n",
                          (unsigned)ESP.getFreeHeap());
            s_mtNext = MAX_PRINTERS;
            break;
        }
        for (int i = 0; i < MAX_LINKS; i++) {
            if (links[i].printer >= 0) continue;
            links[i] = Link{};
            links[i].printer = pi;
            links[i].be = newBackend(p.type);
            links[i].cfg = cfgSig(p);
            s_mtLink = i; s_mtSince = millis(); s_mtUpAt = 0;
            return;
        }
        Serial.println("[memtest] stopped: no free link slot");
        s_mtNext = MAX_PRINTERS;
    }

    int up = 0;
    for (int i = 0; i < MAX_LINKS; i++) if (links[i].state == LINK_UP) up++;
    Serial.printf("[memtest] done: %d link(s) up, free %u  largest %u  psram %u\n",
                  up, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap(),
                  (unsigned)ESP.getFreePsram());
    s_memtest = false;
}

static void linkTick() {
    if (!WiFi.isConnected()) return;
    // From here and not from the printer list: links are dialled on every
    // screen, and tickLink() asks the probe before each one.
    startProbeTask();
    disc::finish();              // the sweep itself runs on the probe task
    disc::start();

    // Release the dialling slot when its attempt is over - connected, gone, or
    // out of time. The timeout is the backstop: a backend that never resolves
    // must not hold every other printer hostage.
    if (s_dialer >= 0) {
        const Link& d = links[s_dialer];
        if (d.printer < 0 || !d.be || d.be->connected()
            || millis() - s_dialerSince > LINK_ATTEMPT_MS + 4000)
            s_dialer = -1;
    }

    memtestTick();
    if (!s_memtest) {
        standDownForTls();
        // Nothing is opened while a handshake needs the room.
        if (!needsTheNetwork()) assignLinks();
    }
    for (int i = 0; i < MAX_LINKS; i++)
        if (links[i].printer >= 0) tickLink(links[i]);

    // A floor that is checked CONTINUOUSLY, not only when a link opens.
    //
    // The cost of a link lands when it connects, not when it is created: TLS
    // and the MQTT buffer are allocated during the handshake. Checking the heap
    // before opening one therefore protects nothing - measured on the bench,
    // the free heap fell to 17 KB with the largest free block at 7 KB, which is
    // not a device that is about to work. The last background link goes when
    // that happens, and the user is looking at none of it.
    // Sustained, not instantaneous.
    //
    // The heap dips hard and briefly all the time: an account sync opens a TLS
    // session and parses its answer, which is fifty-odd kilobytes for a second
    // or two. Reacting to the dip closed a working link every few minutes and
    // the printer's dot went red for no reason a user could see - the memory
    // was back before the screen had finished redrawing. What matters is a
    // shortage that LASTS.
    static uint32_t lowSince = 0;
    if (ESP.getFreeHeap() >= LINK_HEAP_HARD) lowSince = 0;
    else if (!lowSince) lowSince = millis() ? millis() : 1;

    if (lowSince && millis() - lowSince > 3000) {
        lowSince = 0;
        for (int i = MAX_LINKS - 1; i >= 0; i--)
            if (links[i].printer >= 0 && links[i].printer != selectedPrinter) {
                Serial.printf("[link] heap %u - closing %s to stay alive\n",
                              (unsigned)ESP.getFreeHeap(),
                              printers[links[i].printer].name.c_str());
                defer(links[i].printer);
                dropLink(links[i]);
                break;
            }
    }

    // What the screens read. They only ever show one printer at a time, so the
    // selected link is published through the names they already use.
    Link* sel = (selectedPrinter >= 0) ? linkFor(selectedPrinter) : nullptr;
    // And the one being looked at is the one allowed to be greedy.
    for (int i = 0; i < MAX_LINKS; i++)
        if (links[i].be) links[i].be->setForeground(links[i].printer == selectedPrinter);
    backend   = sel ? sel->be : nullptr;
    linkState = sel ? sel->state : LINK_IDLE;
    linkTries = sel ? sel->tries : 0;
    linkBudget = sel ? sel->budget : LINK_MAX_TRIES;
}

// The user asking again. The address may be what was wrong, so the account is
// re-read before the next attempt rather than retrying the same stale host
// five more times.
static void linkRetry() {
    ttcloud::startAsyncSync();
    Link* l = (selectedPrinter >= 0) ? linkFor(selectedPrinter) : nullptr;
    if (l) { l->tries = 0; l->budget = LINK_RETRY_TRIES; l->state = LINK_IDLE; }
    Serial.println("[link] retry requested - re-reading the account first");
}

static void selectPrinter(int i) {
    if (i < 0 || i >= MAX_PRINTERS || printers[i].type == PT_NONE) return;
    selectedPrinter = i; saveSel(i);
    // The link is not opened here any more - linkTick owns it, and it will
    // have noticed the printer changed before the next frame is drawn.
    linkTick();
    selSlot = -1; resultMsg = "";
    state = ST_GRID; stateSince = millis();
    Serial.printf("[ui] printer %d '%s' (%s)\n", i, printers[i].name.c_str(), typeTag(printers[i].type));
}

// ---- setup / loop -----------------------------------------------------
// A switch asking to turn a printer on is granted only if the load budget has
// the load slots for it - see printer_budget.h. Turning one OFF is always granted.
//
// This is where the device used to say nothing: the printer was switched on,
// its link was refused later for want of memory, and its dot stayed red with
// no reason anybody could read. Deciding here, at the switch, means the answer
// comes while the person is looking at the choice they just made - and the
// gauge on the same screen says why.
static uint32_t s_refusedAt = 0;
static void tryToggle(int t) {
    if (t < 0 || t >= MAX_PRINTERS) return;
    const bool turningOn = !printers[t].visible;
    if (turningOn) {
        const uint16_t after = budget::used(printers, MAX_PRINTERS, selectedPrinter, t);
        if (after > budget::LOAD_SLOTS) {
            s_refusedAt = millis() ? millis() : 1;
            Serial.printf("[budget] '%s' refused: %u of %u load slots\n",
                          printers[t].name.c_str(), (unsigned)after, (unsigned)budget::LOAD_SLOTS);
            return;
        }
    }
    savePrinterVisible(t, turningOn);
}
static bool justRefused() { return s_refusedAt && millis() - s_refusedAt < 2500; }
static uint16_t loadSlotsUsed() { return budget::used(printers, MAX_PRINTERS, selectedPrinter); }

// A loop that stops must not stay stopped.
//
// It happened: the panel lit, every printer frozen on screen, no reply on the
// network, no line on the console - and no way back but the power switch,
// because nothing was watching the main loop. The task watchdog only watched
// the idle task. Now it watches this loop too, and a pass that does not come
// back within LOOP_WDT_S seconds panics - which prints a backtrace of exactly
// where it was stuck, and reboots the device into a working state. A frozen
// box that nobody can explain becomes a restart that says why.
//
// Thirty seconds, not the framework's five. The longest legitimate thing this
// loop does is a TLS connect - a five second handshake plus a six second read
// limit - and a watchdog that fires on a slow printer would be a new fault,
// not a guard against one.
static const uint32_t LOOP_WDT_S = 30;

// Modem sleep OFF, on every station connection.
//
// Arduino leaves it on by default: the radio sleeps between the access point's
// beacons and the access point holds inbound packets until it wakes. That is
// the right trade on a battery and the wrong one here - this device runs from a
// wall socket and its whole job is answering: the web page, the screen capture,
// the printers' own pushes. Measured with it on, pings to the device ranged
// from 18 ms to a full second, which is that sleep's signature.
//
// What it did NOT cause, and this was tested rather than assumed: the device
// going unreachable from the network altogether, pings lost at 97% while its
// own printer connections carried on. That persisted with sleep off, with no
// cloud session at all, and on the published 1.45.2 flashed back for the
// purpose. It was the radio link, at -75 to -88 dBm - and the link was that
// weak because of the choice staBegin() now makes differently, below.
// The setup portal already turned sleep off, for the reasons above.
static void staNoSleep() { WiFi.setSleep(false); }

// Associate to the NEAREST access point that advertises the network.
//
// The driver's default is WIFI_FAST_SCAN: it stops at the first access point
// it hears with the right name and never compares signals, and it caches that
// radio's BSSID and returns to it on every reconnect, reboot included. On a
// network with several access points under one name - a mesh, or one router
// broadcasting sibling networks - that pins the device to whichever radio it
// happened to hear first. Measured on the bench: associated at -79 dBm while
// its own scan heard the same network at -47. The TigerScale beside it showed
// full signal on the same network; it had found and fixed the same thing
// (-79 against -35 one metre away), and this is its fix: erase the cached
// association, sweep every channel, connect by signal. One full scan per
// connect, a second or two, against 30 dB.
//
// The scan and sort methods also go into the driver's configuration, so its
// own automatic reconnects after a drop choose the same way.
//
// A wrong password and a weak signal both surface as WL_CONNECT_FAILED /
// WL_DISCONNECTED to WiFi.status() - nothing there says which. The disconnect
// event does, but only for ONE of the three codes that look like it.
//
// AUTH_FAIL means the credentials were refused, and no amount of retrying
// fixes that. AUTH_EXPIRE and HANDSHAKE_TIMEOUT do NOT: a four-way handshake
// whose frames are lost on a weak link times out exactly like a wrong key, and
// treating those as a refusal drops somebody at the edge of coverage into the
// setup portal in two seconds instead of giving them the thirty the timeout
// exists for - and a portal cannot fix a signal. So only the unambiguous code
// cuts the wait short; the other two are left to the timeout, which is what
// they are for.
static bool wifiReasonIsAuthFailure(uint8_t reason) {
    return reason == WIFI_REASON_AUTH_FAIL;
}

static const char* wifiReasonStr(uint8_t reason) {
    switch (reason) {
        case WIFI_REASON_AUTH_EXPIRE:       return "auth expired";
        case WIFI_REASON_AUTH_FAIL:         return "wrong password";
        case WIFI_REASON_HANDSHAKE_TIMEOUT: return "handshake timeout (wrong password, or a weak link)";
        case WIFI_REASON_NO_AP_FOUND:       return "AP not found";
        case WIFI_REASON_BEACON_TIMEOUT:    return "beacon timeout (weak signal)";
        case WIFI_REASON_ASSOC_FAIL:        return "association refused";
        case WIFI_REASON_ASSOC_LEAVE:       return "disconnected by us";
        case 0:                             return "not yet known";
        default:                            return "other";
    }
}

static void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event != ARDUINO_EVENT_WIFI_STA_DISCONNECTED) return;
    wifiLastDisconnectReason = info.wifi_sta_disconnected.reason;
    Serial.printf("[wifi] disconnected: %s (reason %d)\n",
                  wifiReasonStr(wifiLastDisconnectReason), wifiLastDisconnectReason);
}

// The country the AP says it is in, not the country we were built in.
//
// This firmware installs from a browser and ships wherever someone opens that
// page. Channels 12 and 13 are not permitted under FCC rules, and
// WIFI_COUNTRY_POLICY_MANUAL is precisely the mode that IGNORES the country an
// access point advertises and applies this table instead - so a device pinned
// to ETSI and carried to the United States would be using two channels it must
// not. WIFI_COUNTRY_POLICY_AUTO adopts the country from the AP's beacon, which
// is what a device sold internationally wants, and falls back to this table
// until it hears one.
//
// "01" is the world-safe default: the eleven channels every region allows, at
// the chip's rated 802.11n ceiling of 19.5 dBm (datasheet Table 6-2) - the
// same number WiFi.setTxPower() asks for below, so the two agree rather than
// one silently overriding the other. In Europe the AP's beacon widens this to
// thirteen on its own.
static const wifi_country_t WIFI_COUNTRY_DEFAULT = {
    .cc = "01", .schan = 1, .nchan = 11, .max_tx_power = 78,
    .policy = WIFI_COUNTRY_POLICY_AUTO,
};

static void staBegin() {
    static bool eventHandlerAdded = false;
    if (!eventHandlerAdded) { WiFi.onEvent(onWifiEvent); eventHandlerAdded = true; }
    wifiLastDisconnectReason = 0;  // this attempt has not failed yet
    WiFi.disconnect(true, true);   // drop the association, erase the cached AP
    delay(50);
    WiFi.mode(WIFI_STA);
    esp_wifi_set_country(&WIFI_COUNTRY_DEFAULT);
    // 40 MHz roughly doubles the raw bit rate this device never uses - a tag
    // scan and an MQTT ping do not need it - and the datasheet prices that
    // width at 9-11 dB of RX sensitivity, MCS-for-MCS (Table 6-4: HT20 MCS7
    // -82.4 dBm against HT40 MCS7 -71.4 dBm), plus worse adjacent-channel
    // rejection (Table 6-6: 20 dB against 16 dB). On a link that is already
    // marginal, that is the antenna-orientation swing measured on the bench,
    // spent on throughput nothing here asks for.
    esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    // 19.5 dBm is not an arbitrary maximum: it is the chip's own rated
    // ceiling for 802.11n (datasheet Table 6-2), which is the mode this
    // device negotiates. Measured on the bench to move RX by nothing - RSSI
    // is what this device hears, and TX power only changes what the AP
    // hears - but it is free, so it stays on for the AP's side of the link.
    WiFi.setTxPower(WIFI_POWER_19_5dBm);
    WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
    staNoSleep();
}

// Proactive roaming -----------------------------------------------------------
//
// staBegin() picks the best AP once, at the moment it runs. That covers a
// cold boot and a genuine drop, but not the case that motivated it in the
// first place: still associated, never dropped, just to the wrong radio.
// A stationary device parked at the edge of one AP's cell and in easy reach
// of a much stronger one can sit there indefinitely, because nothing asks
// "is there something better" while the link is technically fine.
//
// So, every ROAM_CHECK_MS while connected: a background scan, and if some
// other AP on the same SSID beats the current one by more than
// ROAM_HYSTERESIS_DB, reassociate through staBegin(). The hysteresis exists
// so two APs a couple of dB apart do not fight over a device sitting at the
// midpoint between them.
static const uint32_t ROAM_CHECK_MS      = 60000;
static const int8_t   ROAM_HYSTERESIS_DB = 8;

// ---- presence: telling the account this device is here ---------------------
//
// One Firestore write, so Studio can list this TigerSpool, show it online and
// know which printers it is standing in front of. The contract - the field
// names, the server timestamp, the full-then-deltas rule - is the TigerScale's,
// on purpose: see docs/PRESENCE.md.
//
// Two cadences and a force flag. Thirty seconds awake, five minutes with the
// screen off, and immediately for anything a PERSON does and then watches for:
// a spool written, a cable plugged, the screen going dark. Those are the beats
// somebody is waiting on, and making them wait five minutes reads as an app
// that has lost the device.
static uint32_t presenceAt    = 0;
static bool     presenceFull  = true;    // the next beat writes identity too
static bool     presenceForce = true;
static bool     presenceUsed  = false;   // a spool was written since the last beat
static uint32_t presenceHold  = 0;       // millis until which beats are held off

static void presenceTick() {
    // The outcome of the last beat, sent from its own task - see
    // ttcloud::startAsyncHeartbeat(). Handled here, on the loop that owns the
    // state it changes.
    {
        bool ok = false, full = false; String err;
        if (ttcloud::takeHeartbeat(ok, full, err)) {
            static int fails = 0;
            if (ok) {
                if (full) Serial.printf("[presence] registered as %s\n",
                                        ttcloud::deviceId().c_str());
                // A failed full beat STAYS full: half a document in Studio is
                // worse than a document that appears thirty seconds later.
                if (full) presenceFull = false;
                fails = 0;
            } else if (++fails >= 3) {
                // Three refusals in a row is not a passing fault. Hold off for
                // five minutes so a misconfigured account costs a beat now and
                // then rather than a TLS handshake every thirty seconds.
                presenceHold = millis() + 300000UL;
                if (fails == 3) Serial.printf("[presence] holding off 5 min: %s\n", err.c_str());
            }
        }
    }
    if (ttcloud::heartbeatBusy()) return;
    if (!ttcloud::haveSession() || WiFi.status() != WL_CONNECTED) return;
    // One TLS session at a time. The account sync, the product endpoint and
    // this all want the same 16 KB contiguous block, and two of them at once
    // is how the device ends up with none.
    if (ttcloud::asyncBusy() || ttcloud::needsRoom()) return;

    // Signed difference, so a hold in the future is a hold: `millis() - hold`
    // on unsigned values is enormous rather than negative, which is how a
    // back-off turns into a free pass.
    if (presenceHold && (int32_t)(millis() - presenceHold) < 0) return;

    const uint32_t every = lvgl_port::asleep() ? 300000UL : 30000UL;
    if (!presenceForce && presenceAt && millis() - presenceAt < every) return;

    // Nor while somebody is using the screen - same reason as the dialler: this
    // is a blocking HTTPS round trip on the loop that answers taps.
    if (lvgl_port::sinceTouchMs() < 600) return;

    // No room for a handshake: skip this beat rather than fail it. The next
    // one is thirty seconds away and the heap moves constantly.
    if (ESP.getMaxAllocHeap() < 24000) { presenceAt = millis(); return; }

    ttcloud::Presence p;
    p.wifiDbm        = WiFi.isConnected() ? WiFi.RSSI() : 0;
    p.ip             = WiFi.localIP().toString();
    p.batteryPresent = battery::present();
    p.batteryPercent = battery::present() ? battery::percent() : -1;
    p.charging       = battery::charging();
    p.chargingKnown  = battery::present();
    // This board has no USB-detect line. With no cell there is nothing else it
    // could be running on; with one, the charger holding the rail up is the
    // only evidence available. Stated here rather than guessed at in Studio.
    p.onUsb          = !battery::present() || battery::charging();
    p.screenOff      = lvgl_port::asleep();
    p.usedNow        = presenceUsed;

    static String ids[MAX_PRINTERS];
    static bool   up[MAX_PRINTERS];
    int nIds = 0, active = 0;
    for (int i = 0; i < MAX_PRINTERS; i++) {
        if (printers[i].type == PT_NONE || !printers[i].visible) continue;
        active++;
        const String id = ttcloud::printerDocId(i);
        if (id.length()) { up[nIds] = printerUp(i); ids[nIds++] = id; }
    }
    p.printersActive = active;
    p.printerIds     = ids;
    p.printerIdCount = nIds;
    p.printerUp      = up;

    // Off the main loop: the beat is a TLS request of about a second and a
    // half, and on the loop it froze the screen that long every thirty seconds.
    if (!ttcloud::startAsyncHeartbeat(p, presenceFull)) return;
    presenceAt = millis();
    // The force flag is spent whatever happens. Left set on a failure it
    // bypasses the rate limit on the very next pass, and a device whose
    // account refuses the write - wrong rules, expired token - hammers it
    // several times a second instead of once every thirty.
    presenceForce = false;
    // "Used" is reported by this beat; a spool written from now on belongs to
    // the next one.
    presenceUsed = false;
}

// Anything a person performs and then looks for. Called every pass; it only
// costs a handful of comparisons.
static void presenceWatch() {
    static bool wasCharging = false, wasPresent = false, wasAsleep = false;
    static int  wasActive = -1;
    static uint32_t wasIp = 0;
    int active = 0;
    for (int i = 0; i < MAX_PRINTERS; i++)
        if (printers[i].type != PT_NONE && printers[i].visible) active++;
    const bool charging = battery::charging(), present = battery::present();
    const bool asleep = lvgl_port::asleep();
    // A new address is worth a beat of its own. It is what somebody uses to
    // reach the box - and the moment they need it is right after the router
    // handed out a different one, which is exactly when a five-minute-old
    // document is wrong.
    const uint32_t ip = WiFi.isConnected() ? (uint32_t)WiFi.localIP() : 0;
    if (charging != wasCharging || present != wasPresent ||
        asleep != wasAsleep || active != wasActive || ip != wasIp) {
        wasCharging = charging; wasPresent = present;
        wasAsleep = asleep; wasActive = active; wasIp = ip;
        presenceForce = true;
    }
}

static void roamCheck() {
    static uint32_t lastCheck   = 0;
    static bool     scanPending = false;

    if (!WiFi.isConnected()) { scanPending = false; return; }

    // Never in the middle of a write.
    //
    // Roaming means WiFi.disconnect(), which takes every socket with it -
    // measured on the bench, four to fifteen seconds before the printers are
    // back. That is a fair price at any other moment and not at this one: a
    // reassociation landing between Send and the printer's answer turns a
    // spool write into a failure the user watches happen. The scan itself is
    // held back too, not just the move, because the answer usually arrives
    // within the second or two a scan lasts.
    if (sendWaiting) return;

    // Nor while the screen is showing a spool being reviewed or sent: the
    // states around a write are short, and waiting one more minute costs
    // nothing next to writing to a printer that has just gone away.
    if (state == ST_SCAN || state == ST_SENDING || state == ST_RESULT) return;

    if (!scanPending) {
        const uint32_t now = millis();
        if (now - lastCheck < ROAM_CHECK_MS) return;
        lastCheck = now;
        WiFi.scanDelete();
        // Async and hidden-included, the same call the setup portal uses for
        // its own background scan - it shares the radio with the active
        // connection rather than tearing it down.
        if (WiFi.scanNetworks(true, true) != WIFI_SCAN_FAILED) scanPending = true;
        return;
    }

    const int n = WiFi.scanComplete();
    if (n == WIFI_SCAN_RUNNING) return;    // not back yet - try again next pass
    scanPending = false;
    if (n <= 0) { WiFi.scanDelete(); return; }

    const String curBssid  = WiFi.BSSIDstr();
    const int    curRssi   = WiFi.RSSI();
    String       bestBssid = curBssid;
    int          bestRssi  = curRssi;
    for (int i = 0; i < n; i++) {
        if (WiFi.SSID(i) != wifiSsid) continue;
        if (WiFi.RSSI(i) > bestRssi) { bestRssi = WiFi.RSSI(i); bestBssid = WiFi.BSSIDstr(i); }
    }
    WiFi.scanDelete();

    if (bestBssid != curBssid && bestRssi - curRssi >= ROAM_HYSTERESIS_DB) {
        Serial.printf("[wifi] roaming: %s at %d dBm beats %s at %d dBm by %d dB\n",
                      bestBssid.c_str(), bestRssi, curBssid.c_str(), curRssi, bestRssi - curRssi);
        staBegin();
    }
}


// "Off", on a board with no power switch: deep sleep, the panel dark, and the
// one way back is the USB cable - unplug it, plug it back in. RESET works too.
// No button wakes it: off means off, not a button brushed in a bag.
//
// WITHOUT a battery that is simply what happens: unplugging cuts the power and
// plugging in boots it.
//
// WITH a battery - declared or not - it is not: the cell keeps the board powered, so plugging in
// does not reset anything and the device would stay "off" for ever. The cable
// is seen instead the way battery.cpp sees it - the charger lifts the voltage
// on the battery pin by 20-40 mV the moment it is connected. So the device
// wakes every OFF_CHECK_S seconds, reads that pin without lighting anything,
// and boots only when it has risen past the lowest it has read since going
// off. Tracking the lowest, not the first, is what lets it turn off WHILE
// plugged in: unplugging then lowers the floor, and plugging back in rises
// above it. Each check is a few milliseconds of a sleeping device.
//
// The backlight pin is driven low and HELD: GPIO pads float in deep sleep, and
// a floating backlight line lights the panel of a device that says it is off.
// setup() releases the hold only when it is really booting.
//
static const uint32_t OFF_MAGIC   = 0x0FF0FF00u;
static const int      OFF_CHECK_S = 3;
static const int      OFF_STEP_MV = 6;     // battery.cpp's STEP_MV, plus a margin
RTC_DATA_ATTR static uint32_t s_offMagic  = 0;
RTC_DATA_ATTR static int      s_offFloorMv = 0;

static int batteryPinMv() {
    uint32_t sum = 0;
    for (int i = 0; i < 8; i++) sum += analogReadMilliVolts(BATTERY_ADC_PIN);
    return (int)(sum / 8);
}

// Called first thing in setup(). Returns only if the device should boot.
static void stayOffUnlessPlugged() {
    if (s_offMagic != OFF_MAGIC) return;
    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER) {
        const int mv = batteryPinMv();
        if (mv < s_offFloorMv + OFF_STEP_MV) {
            if (mv < s_offFloorMv) s_offFloorMv = mv;
            esp_sleep_enable_timer_wakeup((uint64_t)OFF_CHECK_S * 1000000ULL);
            esp_deep_sleep_start();
        }
    }
    s_offMagic = 0;      // plugged in, or a reset: boot
}

static void powerOff() {
    Serial.println("[ui] turning off on request");
    closeAllLinks();             // deep sleep runs no shutdown handler
    Serial.flush();
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    lcd.setBrightness(0);
    lcd.sleep();
    pinMode(1, OUTPUT);
    digitalWrite(1, LOW);
    gpio_hold_en(GPIO_NUM_1);
    gpio_deep_sleep_hold_en();
    // Always, whether a battery is DECLARED or not: a cell that is fitted but
    // never declared keeps the board just as powered, and a device that
    // trusted the declaration here stayed off for good on the bench. Without a
    // cell the check costs nothing - unplugging ends it with the power.
    s_offMagic = OFF_MAGIC;
    s_offFloorMv = batteryPinMv();
    esp_sleep_enable_timer_wakeup((uint64_t)OFF_CHECK_S * 1000000ULL);
    delay(50);
    esp_deep_sleep_start();
}

void setup() {
    // Turned off with a battery fitted: go straight back to sleep unless the
    // USB cable has just been plugged in. See powerOff().
    stayOffUnlessPlugged();
    // Coming back from "off": the backlight line is still held low - let the
    // panel have it again.
    gpio_hold_dis(GPIO_NUM_1);
    Serial.begin(115200);
    delay(150);
    tls::usePsram();                         // before any TLS session exists
    esp_task_wdt_init(LOOP_WDT_S, true);     // reconfigures the running TWDT
    lcd.init();
    lcd.setRotation(SCR_ROTATION);
    lcd.setBrightness(200);

    // The boot screen, pushed straight from flash before LVGL exists. Drawn
    // here and not later because "here" is the first instant the panel can show
    // anything: everything after this line - LVGL, the language table, the NVS
    // read, the reader handshake - happens with the logo already up.
    //
    // Held for a second, and the second is not wasted: the deadline is set
    // here and only waited out at the END of setup(), so the whole boot -
    // LVGL, the language table, NVS, the reader - happens inside it. On a
    // board that takes longer than a second to come up, nothing is added at
    // all. Without this the device boots faster than the eye reads, and the
    // logo is a flicker nobody can see.
    lvgl_port::drawSplash();
    const uint32_t splashUntil = millis() + 1000;

    canvas.setPsram(true);
    canvas.setColorDepth(16);
    canvasReady = (canvas.createSprite(SCR_W, SCR_H) != nullptr);

    // (panel colour self-test lived here; re-add it if the tint returns)

    // LVGL owns the printer list. The remaining screens are still raw-drawn and
    // are being ported one at a time - see docs/MIGRATION.md.
    lvgl_port::begin();

    i18n::begin();
    migrateLegacyConfig();     // must run before anything reads the new namespace
    loadCfg();
    imu::begin();          // before loadScreenPrefs: first boot asks it
    loadScreenPrefs();
    // After lvgl_port::begin(), because turning the panel repaints it. The
    // boot logo above was drawn at the compiled default, which is the right
    // way up for the reference shell; a device mounted the other way sees the
    // logo one way and everything after it the other, for one second.
    lvgl_port::setRotation(screenRotation);
    ttcloud::begin();

    tt_db::begin();
    battery::begin();
    nfcReady = reader::begin();
    if (!nfcReady) Serial.printf("[reader] %s\n", reader::lastError().c_str());

    if (i18n::chosen()) {
        goAfterLang();
    } else {
        // First boot. Start associating NOW, in the background, while the user
        // reads the language list: the radio has nothing else to do and the
        // choice takes a few seconds. By the time they tap, the network is
        // usually already up, so the Wi-Fi step is skipped entirely instead of
        // making them wait for something that could have happened already.
        //
        // On a genuinely new device there are no credentials and this does
        // nothing, which is the correct outcome too.
        if (!wifiSsid.isEmpty()) {
            staBegin();
            Serial.printf("[wifi] associating to '%s' behind the language screen\n",
                          wifiSsid.c_str());
        }
        langFromSettings = false;
        state = ST_LANG; stateSince = millis();
    }

    // Whatever is left of the splash's second. Usually nothing: the work above
    // has already spent it.
    while ((int32_t)(splashUntil - millis()) > 0) delay(5);

}

void loop() {
    // Joined on the FIRST pass, not in setup(): setup() waits on Wi-Fi at
    // boot, which is slow on a weak link and entirely legitimate, and a
    // watchdog that fired there would turn a slow start into a boot loop.
    static bool watched = false;
    if (!watched) { esp_task_wdt_add(nullptr); watched = true; }
    esp_task_wdt_reset();                    // one feed per pass - see LOOP_WDT_S
    BENCH_BEGIN();

    // The config page belongs to the network, not to a screen: as soon as there
    // is an address, http://tigerspool.local answers. That also means the setup
    // screens are reachable for a remote screenshot, which is how this UI gets
    // checked without someone standing in front of the device.
    if (!webStarted && WiFi.status() == WL_CONNECTED) onWifiUp();

    // Wi-Fi is dialled once at boot and never again - until now.
    //
    // If the association fails at startup, or the access point drops it later,
    // the device sits there for ever with a lit screen, every printer red and
    // no route to the account: watched happening twice today, once at boot and
    // once mid-session, on a link measured at -80 dBm where the radio is at the
    // edge of what it can hold. Arduino's own auto-reconnect did not bring it
    // back either time.
    //
    // So: after fifteen seconds down, ask again, and keep asking every thirty.
    // A device left alone on a bad afternoon has to end up connected, because
    // nobody is going to power-cycle it.
    if (!wifiSsid.isEmpty() && state != ST_AP && state != ST_WIFI) {
        static uint32_t downSince = 0, lastRetry = 0;
        if (WiFi.status() == WL_CONNECTED) { downSince = 0; lastRetry = 0; }
        else {
            const uint32_t now = millis();
            if (!downSince) downSince = now ? now : 1;
            else if (now - downSince > 15000 && now - lastRetry > 30000) {
                lastRetry = now;
                Serial.printf("[wifi] down for %lus - associating to '%s' again (%s)\n",
                              (unsigned long)((now - downSince) / 1000),
                              wifiSsid.c_str(), wifiReasonStr(wifiLastDisconnectReason));
                staBegin();
            }
        }
        roamCheck();
    }

    // The backlight is the only thing that sleeps. Everything below this line
    // keeps running whether the screen is lit or not.
    // Follow the accelerometer, but only when the user asked for it and only
    // on a reading the sensor is sure of. Checked once a second: turning a box
    // over is not a gesture that needs millisecond response, and polling an
    // I2C sensor the touch panel shares is not free.
    if (screenAutoRot) {
        static uint32_t lastLook = 0;
        if (millis() - lastLook > 1000) {
            lastLook = millis();
            int want = imu::suggestedRotation();
            if (want >= 0 && want != screenRotation) {
                screenRotation = want;
                lvgl_port::setRotation(want);
                nvs.begin("tigerspool", false);
                nvs.putInt("rot", want);
                nvs.end();
            }
        }
    }

    // The screen never sleeps during setup. Every one of these states puts
    // something on the panel that has to be READ off it - a QR code to scan, a
    // pairing code to type, a network being joined - and a screen that goes
    // dark while someone is holding a phone up to it is a screen that has
    // failed at its one job. The sleep timeout is for the home screen, where
    // the device sits idle between spools.
    const bool inSetup = (state == ST_LANG || state == ST_WIFI || state == ST_AP
                       || state == ST_ACCOUNT || state == ST_WEB_PAIR);
    lvgl_port::sleepTick(inSetup ? 0 : screenSleepSec, screenBrightness);
    BENCH_MARK("wifi+imu+sleep");

    // A heartbeat for the heap, every thirty seconds.
    //
    // Links open and close over hours, and each cycle builds and destroys a
    // backend. Whether that returns everything it took cannot be seen from a
    // single reading - only from the trend - and the device has already been
    // found at two kilobytes free with its network stack unable to open a
    // socket while it still believed it was on Wi-Fi. This line is what makes
    // the difference between a leak and a busy afternoon visible.
    {
        static uint32_t lastHeapLog = 0;
        if (millis() - lastHeapLog > 30000) {
            lastHeapLog = millis();
            int live = 0;
            for (int i = 0; i < MAX_LINKS; i++) if (links[i].state == LINK_UP) live++;
            // PSRAM alongside the internal heap, because the two answer
            // different questions. Internal RAM is what a socket, a TLS session
            // and an MQTT buffer come out of, and it is the one that runs out.
            // The 8 MB of PSRAM is almost untouched - LVGL's heap lives there
            // and nothing else does - so knowing how much of it is idle is how
            // anyone decides whether moving a buffer there is worth the work.
            Serial.printf("[heap] %u free, %u largest, psram %u/%u free, "
                          "%d link(s) up, wifi=%d rssi=%d\n",
                          (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap(),
                          (unsigned)ESP.getFreePsram(), (unsigned)ESP.getPsramSize(),
                          live, (int)WiFi.isConnected(), (int)WiFi.RSSI());
            // On the same half-minute, and on one line, so a board that has
            // been running for an hour can be read back rather than watched.
            Serial.printf("[batt] %d mV at the pin, %.2f V at the cell, %d%%%s\n",
                          battery::millivolts(), battery::volts(),
                          battery::percent(),
                          battery::present() ? "" : " (no battery)");
        }
    }

    // The account is kept fresh from here rather than from one screen, so the
    // freshness the header reports is a fact about the network and not about
    // where the user happens to be standing.
    if (!s_memtest && ttcloud::due() && !ttcloud::asyncBusy()) ttcloud::startAsyncSync();
    BENCH_MARK("sync-start");


    // Every open link, not only the selected one. A connection nobody is
    // looking at still has to be pumped or it drops, and the whole point of
    // holding several is that switching to one costs nothing.
    //
    // But only ONE of them may try to CONNECT at a time.
    //
    // Pumping a live connection is cheap. Opening one is not: it is a blocking
    // TCP connect, and for the cloud printers a DNS lookup and a TLS handshake
    // on top. Six backends all retrying at once - which is exactly what happens
    // the moment the Wi-Fi drops, because they all fail together and all back
    // off by the same four seconds - put a dozen seconds of blocking calls into
    // a single pass of the loop. The screen stays lit and stops responding, and
    // the device looks dead while it is working perfectly hard at nothing.
    //
    // A live link is pumped every pass. A dead one gets its turn, one at a
    // time, and the others wait. Recovery takes a moment longer and the
    // interface never stops answering.
    for (int i = 0; i < MAX_LINKS; i++) {
        Link& l = links[i];
        if (l.printer < 0 || !l.be) continue;
        // A live connection is pumped every pass: that is cheap and it is what
        // keeps it alive. A dead one is pumped only while it holds the dialling
        // slot, because for it loop() IS the blocking connect.
        if (l.be->connected() || i == s_dialer) {
            const uint32_t t0 = millis();
            l.be->loop();
            // A frame between printers, not one after all of them.
            //
            // Measured on a bench with six: a Bambu's MQTT pass costs about 60
            // ms - the TLS read of a 30 KB report, not the parsing of it,
            // which is under 10 - and they were all run back to back before
            // the screen was allowed to draw. That is a third of a second of
            // dead panel per pass, and it is what the interface feels like
            // rather than what any one printer costs. Pumping here caps the
            // gap at ONE printer's turn.
            if (millis() - t0 > 10) lvgl_port::loop();
        }
    }
    linkTick();                  // keep the printer links up, everywhere
    BENCH_MARK("links");
    battery::loop();             // one ADC read every two seconds
    presenceWatch();             // notice what deserves an immediate beat
    presenceTick();              // and tell the account this device is here
    BENCH_MARK("batt+presence");
    if (webStarted || webcfg::apActive()) webcfg::loop();
    BENCH_MARK("web");
    {
        // The account page's switch, through the device's own - one budget,
        // one owner. It asks for a state, so a double request cannot flip twice.
        int wi; bool won;
        while (webcfg::takePrinterSwitch(wi, won))
            if (printers[wi].visible != won) tryToggle(wi);
    }

    // A Google pairing started from the phone puts the same QR on this screen
    // for as long as it is waiting. Two reasons, and the second is the one that
    // made it worth doing: someone who started on their phone can finish on a
    // PC by scanning the box instead of retyping a code, and a box that is
    // waiting stops looking like a box that is idle.
    //
    // Read here rather than pushed from webcfg: the web server runs in the
    // same loop but state belongs to this file, and a screen driven from two
    // places disagrees with itself after the next redraw.
    {
        static State beforePair = ST_PRINTER;
        String purl, pcode; int pleft = 0;
        bool pairing = webcfg::webPairing(purl, pcode, pleft);
        if (pairing && state != ST_WEB_PAIR) {
            beforePair = state;
            screen_home::leave();
            state = ST_WEB_PAIR; stateSince = millis();
        } else if (!pairing && state == ST_WEB_PAIR) {
            screen_setup::hide();
            screen_home::leave();
            state = beforePair; stateSince = millis();
        }
        if (state == ST_WEB_PAIR) {
            screen_setup::showPairing(purl.c_str(), pcode.c_str(), pleft);
            lvgl_port::loop();
            if (webStarted || webcfg::apActive()) webcfg::loop();
            webcfg::pairTick();      // the device asks, not the phone
            return;
        }
    }

    // One check, once, a little after boot. It is what lets the Settings menu
    // colour the Update row before anyone opens the update page - the only
    // announcement a waiting update gets. Deliberately not repeated on a timer:
    // nothing here needs to know within the hour, and a device that phones home
    // every few minutes is a device that phones home for no reason.
    // Twenty seconds after boot, then every six hours.
    //
    // The boot check alone was not enough: this box sits on a shelf next to a
    // printer and plenty of them will never be switched off. A device that
    // checks once in its life learns about one update and then stops.
    static const uint32_t CHECK_EVERY_MS = 6UL * 60 * 60 * 1000;
    static uint32_t nextCheckAt = 20000;
    static bool     everChecked = false;
    if (WiFi.isConnected() && (int32_t)(millis() - nextCheckAt) >= 0) {
        if (ota::checkAsync()) { everChecked = true; nextCheckAt = millis() + CHECK_EVERY_MS; }
        else                     nextCheckAt = millis() + 60000;   // busy or offline: soon
    }

    // The reference tables go stale the same way the firmware does -
    // continuously and invisibly - so they are checked on the same six-hour
    // rhythm. On a DIFFERENT clock, though, and that is not cosmetic: three
    // TLS sessions at once is more internal RAM than this board has spare
    // while LVGL holds its draw buffers, and the third one simply fails to
    // connect. Measured, not guessed - the first version of this fired
    // alongside the update check and the account sync, and returned a refused
    // connection every time. Ninety seconds after boot, then every six hours,
    // and never while one of the other two is already talking.
    static uint32_t nextDbAt = 90000;
    if (WiFi.isConnected() && (int32_t)(millis() - nextDbAt) >= 0
        && ota::state() != ota::CHECKING && ota::state() != ota::DOWNLOADING
        && !ttcloud::asyncBusy()) {
        if (tt_db::updateAsync()) nextDbAt = millis() + CHECK_EVERY_MS;
        else                      nextDbAt = millis() + 60000;
    }

    // Told once per version, not once per boot and not once per check. An
    // update the device never mentions is an update nobody installs - the
    // orange row in Settings is seen only by someone who already went looking
    // - but repeating it every six hours for a version already declined is
    // nagging, and nagging is what teaches people to dismiss without reading.
    // A NEWER version speaks up again, because it is news.
    //
    // Held to the home screen so it cannot land on top of a spool being
    // assigned.
    static String notifiedVersion;
    if (everChecked && (state == ST_PRINTER || state == ST_MAIN) && ota::state() == ota::AVAILABLE
        && notifiedVersion != ota::latestVersion()) {
        notifiedVersion = ota::latestVersion();
        screen_home::leave();
        screen_settings::invalidate();
        state = ST_UPDATE_NOTICE; stateSince = millis();
    }

    if (!nfcReady && millis() - nfcLastTry > 2000) {
        nfcLastTry = millis();
        // A quick probe first, and the full start only when something answers.
        // Retried the full way, a board with no reader - one not wired yet, on a
        // first setup - blocked this loop 1 430 ms in every 3 400: the
        // language list stuttered as it scrolled and a tap took a second to
        // land. Measured on a board without a PN532.
        // The probe costs 32 ms on that board; the full start, 1 430.
        if (reader::probe()) nfcReady = reader::begin();
        if (nfcReady) Serial.println("[reader] PN532 OK (retry)");
    }

    BENCH_MARK("pre-state");
    switch (state) {

    case ST_LANG: {
        screen_setup::showLanguage(false, langFromSettings);
        lvgl_port::loop();

        // Opened from Settings to see which language is set, and closed again
        // without touching it. Without this the only way out was to pick one.
        if (langFromSettings && screen_setup::takeBack()) {
            screen_setup::hide();
            screen_settings::invalidate();
            state = ST_SETTINGS; stateSince = millis();
            break;
        }

        int pick = screen_setup::takeLanguage();
        if (pick >= 0) {
            i18n::set((Lang)pick);
            screen_setup::hide();
            if (langFromSettings) {
                screen_settings::invalidate();
                state = ST_SETTINGS; stateSince = millis();
            } else {
                goAfterLang();
            }
        }
        break;
    }

    case ST_WIFI:
        s_apFromSettings = false;
        s_apFromLang = false;
        startConfigAP();                      // Wi-Fi failed -> AP portal
        return;

    case ST_AP: {
        // The portal joins the network on its own and takes the access point
        // down afterwards. Nothing tells this state machine, so it has to
        // notice - without this the device sits on the setup screen forever
        // while it is already online, which is exactly what it did.
        if (WiFi.status() == WL_CONNECTED) {
            if (s_apTrying) {             // the saved network came back by itself
                s_apTrying = false;
                WiFi.persistent(true);
                WiFi.setAutoReconnect(true);
                webcfg::closeAP();
            }
            loadCfg();                    // the portal wrote new credentials
            onWifiUp();
            screen_setup::hide();
            s_apFromSettings = false;
            s_apFromLang = false;
            Serial.printf("[wifi] portal joined '%s' as %s\n",
                          WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
            state = afterWifi(); stateSince = millis();
            break;
        }
        // Drawn once. The screen has nothing that changes: encoding the QR is
        // the most expensive thing on it, and the payload never varies.
        // Two screens, and which one is up is decided by whether anybody has
        // joined yet.
        //
        // Before: the Wi-Fi QR. After: a QR pointing at the portal itself.
        // That second one is the fallback for a phone whose captive-portal
        // sheet never opens - the page is up and reachable the whole time, and
        // this is how someone reaches it without being read an IP address out
        // loud. It costs nothing to show, because the moment a phone is
        // associated the join QR has done its job and is only in the way.
        //
        // Drawn on the transition, never every pass: encoding a QR is the most
        // expensive thing on either screen.
        // Back, when there is somewhere to go back to: close the access point,
        // rejoin the network that was saved all along, and return to the Wi-Fi
        // screen it was opened from.
        if (s_apFromSettings && screen_setup::takeBack()) {
            webcfg::endAP();
            WiFi.persistent(true);
            WiFi.setAutoReconnect(true);
            staBegin();
            s_apFromSettings = false;
            s_apShown = -1;
            screen_setup::hide();
            screen_settings::invalidate();
            Serial.printf("[wifi] setup left from its back arrow - rejoining '%s'\n",
                          wifiSsid.c_str());
            state = ST_SET_WIFI; stateSince = millis();
            break;
        }
        // Back on a first boot: close the access point and pick the language
        // again. Choosing one opens the portal afresh.
        if (s_apFromLang && screen_setup::takeBack()) {
            webcfg::endAP();
            s_apFromLang = false;
            s_apShown = -1;
            screen_setup::hide();
            langFromSettings = false;
            Serial.println("[wifi] setup left from its back arrow - choosing the language again");
            state = ST_LANG; stateSince = millis();
            break;
        }
        int want = webcfg::apClients() > 0 ? 1 : 0;
        // The saved network, again - see s_apRetrySaved. Never with a phone on
        // the portal: the access point follows the station's channel, and an
        // attempt would drop the phone while its owner is typing.
        if (s_apRetrySaved) {
            const uint32_t since = millis() - s_apTryAt;
            if (want) {
                if (s_apTrying) { WiFi.disconnect(); s_apTrying = false; }
                s_apTryAt = millis();
            } else if (s_apTrying && since > AP_RETRY_FOR_MS) {
                WiFi.disconnect();
                s_apTrying = false;
            } else if (!s_apTrying && since > AP_RETRY_MS) {
                Serial.printf("[wifi] setup open - trying '%s' again\n", wifiSsid.c_str());
                // Not staBegin(): it drops to station mode, and the access
                // point with it.
                WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
                WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
                WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
                staNoSleep();
                s_apTrying = true;
                s_apTryAt = millis();
            }
        }
        if (s_apShown != want) {
            const bool back = s_apFromSettings || s_apFromLang;
            if (want) screen_setup::showPortalReady(webcfg::url().c_str(), back);
            else      screen_setup::showWifi(webcfg::apName(), webcfg::apPass(), back);
            s_apShown = want;
            apScreenDrawn = true;
        }
        lvgl_port::loop();
        return;
    }

    // ---- linking the TigerTag account -----------------------------------
    //
    // The QR carries the code in its URL, so scanning it is the whole
    // interaction. See docs/ACCOUNT-PAIRING.md.
    //
    // pairStart and pairPoll are blocking HTTPS calls. They stall the UI for
    // about a second each, which is visible but not confusing on a screen that
    // is already showing a countdown; moving them onto the sync task is worth
    // doing once the settings screen needs the same flow.
    case ST_ACCOUNT: {
        // Ask which route first: an account made with Google has no password
        // to type, one made with an email has no Google to fall back on, and
        // the device cannot tell them apart. One tap, and it removes the dead
        // end where someone reaches a screen that cannot serve them.
        static enum { CHOICE, EMAIL, STARTING, POLLING, FAILED } step = CHOICE;
        static String code, verifyUrl, pollToken;
        static uint32_t startedAt = 0, lastPoll = 0;
        static int intervalS = 5;
        static String failReason;

        if (step == CHOICE) {
            screen_setup::showSignInChoice();
            lvgl_port::loop();
            int c = screen_setup::takeSignInChoice();
            if (c == 0) { screen_setup::hide(); step = EMAIL; }
            else if (c == 1) { screen_setup::hide(); step = STARTING; }
            break;
        }

        // Email and password happen on the phone, on the device's own page,
        // where there is a keyboard and a password manager. The QR is just the
        // address - nothing to read off this screen and type into that one.
        if (step == EMAIL) {
            // /login, not "/": the configuration page opens with the Wi-Fi
            // picker and buries the account form below it, so a phone scanning
            // this QR landed on a network selector.
            String url = String("http://") + WiFi.localIP().toString() + "/login";
            screen_setup::showEmailPairing(url.c_str());
            lvgl_port::loop();
            if (screen_setup::takeBack()) { screen_setup::hide(); step = CHOICE; break; }
            // The page signs in; this notices when it has.
            if (ttcloud::haveSession()) {
                Serial.printf("[account] linked as %s\n", ttcloud::email().c_str());
                screen_setup::hide();
                step = CHOICE;
                state = printersChosen() ? ST_MAIN : ST_CHOOSE_PRINTERS;
                stateSince = millis();
            }
            break;
        }

        // Fetch the code on a task and show a spinner that actually spins.
        // Rendering a placeholder QR and swapping it for the real one a second
        // later invites someone to scan the wrong thing.
        if (step == STARTING) {
            static bool launched = false;
            if (!launched) { launched = ttcloud::startPairAsync(); }

            screen_setup::showPreparing();
            lvgl_port::loop();
            if (screen_setup::takeBack()) {
                screen_setup::hide(); launched = false; step = CHOICE; break;
            }

            String err;
            int r = ttcloud::pairAsyncTake(code, verifyUrl, pollToken, intervalS, err);
            if (r == 1) {
                launched = false; screen_setup::hide();
                startedAt = millis(); lastPoll = 0; step = POLLING;
            } else if (r == -1) {
                launched = false; failReason = err; screen_setup::hide(); step = FAILED;
            }
            break;
        }

        if (step == POLLING) {
            int left = 600 - (int)((millis() - startedAt) / 1000);
            // Expired. Straight back to the sign-in choice, not to an error
            // screen waiting for a tap: a code that ran out is not a failure,
            // it is a device nobody got to in ten minutes, and what it should
            // offer is the same choice as before. Starting Google again from
            // there fetches a fresh code.
            if (left <= 0) {
                Serial.println("[account] pairing code expired - back to the sign-in choice");
                screen_setup::hide();
                step = CHOICE;
                break;
            }
            screen_setup::showPairing(verifyUrl.c_str(), code.c_str(), left);
            lvgl_port::loop();
            if (screen_setup::takeBack()) { screen_setup::hide(); step = CHOICE; break; }

            if (millis() - lastPoll >= (uint32_t)intervalS * 1000) {
                lastPoll = millis();
                String customToken, email, err;
                int r = ttcloud::pairPoll(pollToken, customToken, email, err);
                if (r == 1) {
                    if (ttcloud::signInWithCustomToken(customToken, email, err)) {
                        Serial.printf("[account] linked as %s\n", email.c_str());
                        screen_setup::hide();
                        step = CHOICE;                // ready for a next time
                        state = printersChosen() ? ST_MAIN : ST_CHOOSE_PRINTERS;
                        stateSince = millis();
                        break;
                    }
                    failReason = err; step = FAILED;
                } else if (r == 2 || r == 3) {
                    failReason = i18n::T(S_ERR); step = FAILED;
                }
            }
            break;
        }

        // FAILED: say so, and let a tap start over rather than stranding here.
        screen_setup::showPairFailed(failReason.c_str());
        lvgl_port::loop();
        if (screen_setup::takeStartPairing()) { screen_setup::hide(); step = CHOICE; }
        break;
    }

    // The first screen: printers, or the reader. Two things the box does, and
    // until now only one of them had a way in from the outside - the reader was
    // a page of a bench instrument inside Settings.
    case ST_MAIN: {
        {
            // The two questions are asked SEPARATELY on purpose. "Did my own
            // async sync land" and "did the printer list change" are not the
            // same thing: a sign-in from the web page used to sync on this very
            // loop, and left nothing for asyncTake to hand back. It goes through
            // the task now, but the two tests stay apart so it cannot regress.
            // Nested, this test skipped that change entirely and the device
            // kept an empty list until it was restarted - which is why signing
            // in with an email used to reboot the box.
            String s;
            const bool took = ttcloud::asyncTake(s);
            if (ttcloud::consumeChanged()) {
                loadCfg();
                if (took) resultMsg = s;
                for (int i = 0; i < MAX_PRINTERS; i++) pLastSeen[i] = 0;
            }
        }
        int up = 0, total = 0;
        for (int i = 0; i < MAX_PRINTERS; i++) {
            if (printers[i].type == PT_NONE || !printers[i].visible) continue;
            total++;
            if (printerUp(i)) up++;
        }
        screen_home::showMain(up, total, nfcReady,
                              WiFi.isConnected() ? WiFi.RSSI() : 0,
                              ttcloud::health());
        lvgl_port::loop();

        if (screen_home::takeGoPrinters()) {
            state = ST_PRINTER; stateSince = millis();
        } else if (screen_home::takeGoReader()) {
            screen_home::leave();
            screen_read::invalidate();
            state = ST_READ; stateSince = millis();
        } else if (screen_home::takeSettingsTap()) {
            screen_home::leave();
            screen_settings::invalidate();
            settingsFrom = ST_MAIN;
            state = ST_SETTINGS; stateSince = millis();
        }
        break;
    }

    // Reader mode. The same polling discipline as the tester in Settings, and
    // for the same reason: reader::read() is 575 ms, so it runs once per spool
    // rather than once per frame, and what was read stays on screen when the
    // spool is taken away - that is the moment somebody wants to look at it.
    case ST_READ: {
        static TagInfo seen;
        static uint8_t seenUid[7] = {0};
        static uint8_t seenLen = 0;
        static uint32_t lastPoll = 0;

        if (nfcReady && millis() - lastPoll > 300) {
            lastPoll = millis();
            uint8_t uid[7] = {0}; uint8_t ul = 0;
            if (reader::present(uid, &ul)
                && (!seen.ok || ul != seenLen || memcmp(uid, seenUid, ul) != 0)) {
                TagInfo t;
                if (reader::read(t, true)) {
                    seen = t;
                    memcpy(seenUid, uid, ul > 7 ? 7 : ul);
                    seenLen = ul;
                    Serial.printf("[reader] tag %s read\n", t.uid.c_str());
                }
            }
        }
        if (seen.ok) seen.signature = reader::signatureOf(seen);
        if (seen.ok) screen_read::showTag(seen);
        else         screen_read::showWaiting();
        lvgl_port::loop();

        if (screen_read::takeBack()) {
            seen = TagInfo();
            seenLen = 0;
            screen_read::invalidate();
            state = ST_MAIN; stateSince = millis();
        }
        break;
    }

    case ST_PRINTER: {
        // FETCHING happens in loop(), on every screen. APPLYING happens here.
        //
        // The split matters: a fetch is harmless wherever it runs, but reloading
        // printers[] while the slot grid is open would move the selection out
        // from under the user. Tying both to this screen meant a device parked
        // on a printer never talked to the account at all, and came back with a
        // stale indicator that blamed the network for our own scheduling.
        {
            // The two questions are asked SEPARATELY on purpose. "Did my own
            // async sync land" and "did the printer list change" are not the
            // same thing: a sign-in from the web page used to sync on this very
            // loop, and left nothing for asyncTake to hand back. It goes through
            // the task now, but the two tests stay apart so it cannot regress.
            // Nested, this test skipped that change entirely and the device
            // kept an empty list until it was restarted - which is why signing
            // in with an email used to reboot the box.
            String s;
            const bool took = ttcloud::asyncTake(s);
            if (ttcloud::consumeChanged()) {
                loadCfg();
                if (took) resultMsg = s;
                for (int i = 0; i < MAX_PRINTERS; i++) pLastSeen[i] = 0;
            }
        }

        {
            // A dot is green if the probe saw the printer OR a link to it is
            // open - and the link is the better witness of the two. The probe
            // walks one printer at a time and its timestamp expires, so with
            // four printers a machine the box is actively talking to could
            // still show red between two sweeps. Nothing about that was
            // explicable from the outside.
            uint8_t dot[MAX_PRINTERS];
            for (int i = 0; i < MAX_PRINTERS; i++) {
                const Link* l = linkFor(i);
                if (printerUp(i))
                    dot[i] = screen_home::DOT_UP;
                // Blue while the device is actually dialling it. A printer
                // being connected to is not a printer that is off, and the
                // difference is exactly the few seconds somebody stands there
                // wondering whether anything is happening.
                else if (l && l->state == LINK_TRYING)
                    dot[i] = screen_home::DOT_TRYING;
                else
                    dot[i] = screen_home::DOT_OFF;
            }
            screen_home::show(printers, MAX_PRINTERS, selectedPrinter,
                              dot, ttcloud::asyncBusy(),
                              WiFi.isConnected() ? WiFi.RSSI() : 0,
                              ttcloud::health());
        }
        lvgl_port::loop();

        {
            int tapped = screen_home::takeTappedPrinter();
            if (tapped >= 0) { screen_home::leave(); selectPrinter(tapped); }
            else if (screen_home::takePickTap()) {
                // The empty list's own button. Straight to the picker: the
                // list is empty either because everything is hidden or
                // because the account has not been read yet, and that screen
                // answers both.
                screen_home::leave();
                screen_settings::invalidate();
                state = ST_PICK; stateSince = millis();
            }
            else if (screen_home::takeSettingsTap()) {
                screen_home::leave();
                screen_settings::invalidate();
                settingsFrom = ST_PRINTER;
                state = ST_SETTINGS; stateSince = millis();
            }
            else if (screen_home::takeBack()) {
                state = ST_MAIN; stateSince = millis();
            }
        }
        break;
    }

    case ST_SETTINGS: {
        int visible = 0, total = 0;
        for (int i = 0; i < MAX_PRINTERS; i++) {
            if (printers[i].type == PT_NONE) continue;
            total++; if (printers[i].visible) visible++;
        }
        // WiFi.SSID() and ttcloud::email() both return String BY VALUE. Held
        // in named locals, or the temporary dies at the end of the statement
        // and the struct carries a pointer into freed memory - which showed up
        // as an empty Wi-Fi value on the menu, not as a crash.
        String ssid  = WiFi.SSID();
        String who   = ttcloud::displayName();

        screen_settings::MenuState menu{};
        menu.wifiUp   = WiFi.isConnected();
        menu.signedIn = ttcloud::haveSession();
        menu.network  = menu.wifiUp   ? ssid.c_str()  : i18n::T(S_OFFLINE);
        menu.account  = menu.signedIn ? who.c_str()   : i18n::T(S_ADD_WEB);
        menu.visiblePrinters = visible;
        menu.totalPrinters   = total;
        menu.updateWaiting   = (ota::state() == ota::AVAILABLE);
        menu.latest          = ota::latestVersion();
        // -1 on a board with no cell on the connector, which is what takes the
        // row off the menu rather than showing an empty one.
        // Always on the menu now: it is where a battery is declared, so hiding
        // it when there is none hides the only way to say there is one.
        menu.batteryPct      = battery::declared() ? battery::percent() : -2;
        menu.batteryCharging = battery::present() && battery::charging();
        screen_settings::showMenu(menu);
        lvgl_port::loop();

        if (screen_settings::takeBack()) {
            screen_home::leave();
            state = settingsFrom; stateSince = millis(); break;
        }
        switch (screen_settings::takeEntry()) {
            case screen_settings::E_PRINTERS:
                // Refresh the account on the way in. This is the one screen
                // where somebody is looking at the printer list and expecting
                // it to match what they just did in Tiger Studio, so it is the
                // one moment freshness is worth a request. The cached list is
                // drawn immediately and the answer updates it when it lands -
                // there is nothing to wait for.
                //
                // This is what a permanent connection would buy, bought at the
                // moment it is worth something instead of continuously.
                ttcloud::startAsyncSync();
                screen_settings::invalidate();
                state = ST_PICK; stateSince = millis();
                break;
            case screen_settings::E_LANGUAGE:
                screen_setup::hide();
                langFromSettings = true;
                state = ST_LANG; stateSince = millis();
                break;
            case screen_settings::E_WIFI:
                screen_settings::invalidate();
                state = ST_SET_WIFI; stateSince = millis(); break;
            case screen_settings::E_ACCOUNT:
                screen_settings::invalidate();
                state = ST_SET_ACCOUNT; stateSince = millis(); break;
            case screen_settings::E_SCREEN:
                screen_settings::invalidate();
                state = ST_SET_SCREEN; stateSince = millis(); break;
            case screen_settings::E_READER:
                screen_settings::invalidate();
                state = ST_SET_READER; stateSince = millis();
                break;
            case screen_settings::E_BATTERY:
                screen_settings::invalidate();
                state = ST_SET_BATTERY; stateSince = millis();
                break;
            case screen_settings::E_UPDATE:
                screen_settings::invalidate();
                // Opening the page is the question. Asking the user to then
                // press "check" was making them state an intent they had
                // already stated by arriving. checkAsync() declines by itself
                // when it is busy or offline, so the button stays for the
                // offline case and for a retry.
                ota::checkAsync();
                state = ST_SET_UPDATE; stateSince = millis(); break;
            case screen_settings::E_POWER_OFF:
                screen_settings::invalidate();
                state = ST_SET_POWER_OFF; stateSince = millis(); break;
            case screen_settings::E_RESTART:
                screen_settings::invalidate();
                state = ST_SET_RESTART; stateSince = millis(); break;
            case screen_settings::E_FACTORY:
                screen_settings::invalidate();
                state = ST_SET_FACTORY; stateSince = millis(); break;
            default: break;
        }
        break;
    }

    case ST_PICK: {
        // The sync started on the way in lands here, while the list is on
        // screen - and nothing picked it up: the list it was opened for stayed
        // the one it replaced until the user left for the home screen. An
        // account cut from nineteen printers to seven still showed nineteen
        // on the one screen opened to check it.
        {
            String s;
            ttcloud::asyncTake(s);
            if (ttcloud::consumeChanged()) {
                loadCfg();
                for (int i = 0; i < MAX_PRINTERS; i++) pLastSeen[i] = 0;
            }
        }
        screen_settings::showPrinters(printers, MAX_PRINTERS, ttcloud::asyncBusy(),
                                      loadSlotsUsed(), justRefused());
        lvgl_port::loop();

        if (screen_settings::takeReload()) {
            Serial.println("[account] manual refresh from the printer list");
            ttcloud::startAsyncSync();       // may already be running; fine
            screen_setup::hide();
            state = ST_SYNCING; stateSince = millis(); break;
        }

        int t = screen_settings::takeToggled();
        if (t >= 0) tryToggle(t);

        if (screen_settings::takeBack()) {
            screen_settings::invalidate();
            state = ST_SETTINGS; stateSince = millis();
        }
        break;
    }

    // Every settings view returns to the menu the same way, so the way back is
    // learned once.
    #define BACK_TO_SETTINGS()                                   \
        if (screen_settings::takeBack()) {                       \
            screen_settings::invalidate();                       \
            state = ST_SETTINGS; stateSince = millis(); break;   \
        }

    case ST_SET_WIFI: {
        screen_settings::showWifi(
            WiFi.isConnected() ? WiFi.SSID().c_str() : "",
            WiFi.isConnected() ? WiFi.localIP().toString().c_str() : "-",
            WiFi.macAddress().c_str(),
            WiFi.isConnected(),
            WiFi.isConnected() ? WiFi.channel() : 0,
            WiFi.isConnected() ? WiFi.RSSI() : 0);
        lvgl_port::loop();
        BACK_TO_SETTINGS();
        if (screen_settings::takeAction() == screen_settings::A_CHANGE_WIFI) {
            // Straight to the portal, without wiping the saved network: if the
            // user changes their mind the old one is still there.
            screen_setup::hide();
            screen_setup::takeBack();        // a stale press must not leave at once
            s_apFromSettings = true;
            s_apFromLang = false;
            startConfigAP();
        }
        break;
    }

    case ST_SET_ACCOUNT: {
        int n = 0;
        for (int i = 0; i < MAX_PRINTERS; i++) if (printers[i].type != PT_NONE) n++;
        screen_settings::showAccount(ttcloud::email().c_str(), n, ttcloud::haveSession());
        lvgl_port::loop();
        BACK_TO_SETTINGS();
        if (screen_settings::takeAction() == screen_settings::A_SIGN_OUT) {
            // The imported printers go with the session. Leaving them would
            // show a list belonging to an account nobody is logged into.
            ttcloud::forget();
            nvs.begin("tigerspool", false);
            for (int i = 0; i < MAX_PRINTERS; i++) {
                char k[6];
                snprintf(k, sizeof(k), "p%dt", i); nvs.putInt(k, 0);
            }
            nvs.end();
            loadCfg();
            screen_home::leave(); screen_settings::invalidate();
            Serial.println("[account] signed out, imported printers cleared");
            state = ST_ACCOUNT; stateSince = millis();
        }
        break;
    }

    case ST_SET_SCREEN: {
        screen_settings::showScreen(screenBrightness, screenSleepSec,
                                    screenRotation, screenAutoRot);
        lvgl_port::loop();
        BACK_TO_SETTINGS();
        int b = screen_settings::takeBrightness();
        int sl = screen_settings::takeSleep();
        if (b >= 0)  { screenBrightness = (uint8_t)b; saveScreenPrefs();
                       screen_settings::invalidate(); }
        if (sl >= 0) { screenSleepSec = sl; saveScreenPrefs();
                       screen_settings::invalidate(); }
        int r = screen_settings::takeRotation();
        if (r != screen_settings::ROT_NONE) {
            screenAutoRot = (r == screen_settings::AUTO_ROT);
            if (!screenAutoRot) { screenRotation = r; lvgl_port::setRotation(r); }
            saveScreenPrefs();
            screen_settings::invalidate();
        }
        break;
    }

    case ST_SET_UPDATE: {
        screen_settings::showUpdate(TIGERSPOOL_FW_VERSION, "stable",
                                    (int)ota::state(), ota::latestVersion(),
                                    ota::percent());
        lvgl_port::loop();

        // The new image is written and verified; the bootloader will start it.
        // The pause is so the screen that says so is actually read.
        if (ota::state() == ota::DONE) {
            if (millis() - stateSince > 1500) { delay(200); ESP.restart(); }
            break;
        }

        // No leaving mid-write: Back would return to Settings while the
        // download task keeps writing the spare slot, and the next screen would
        // give no sign that anything was happening.
        if (ota::state() != ota::DOWNLOADING) BACK_TO_SETTINGS();
        break;
    }

    case ST_UPDATE_NOTICE: {
        screen_settings::showUpdateNotice(TIGERSPOOL_FW_VERSION, ota::latestVersion());
        lvgl_port::loop();
        screen_settings::Action a = screen_settings::takeAction();
        if (a == screen_settings::A_INSTALL_NOW) {
            // Start it here rather than dropping the user on the update page
            // to press Install a second time. They just pressed Install.
            ota::applyAsync();
            screen_settings::invalidate();
            state = ST_SET_UPDATE; stateSince = millis();
        } else if (a == screen_settings::A_LATER) {
            screen_settings::invalidate();
            screen_home::leave();
            state = ST_MAIN; stateSince = millis();
        }
        break;
    }

    case ST_SET_READER: {
        // Reads continuously while this screen is up. It is the one place
        // whose whole purpose is "does the reader work", so it should answer
        // that by working rather than by claiming to.
        // Read ONCE per spool, not once per frame.
        //
        // Measured: reader::read() is 575 ms - nine page transactions and an
        // ECDSA verification - and this screen used to call it on every pass
        // for as long as a tag sat on the reader. One frame every 610 ms, a
        // back chevron that only answered if you pressed it in the gap, and a
        // device that looked hung. The screen shows what is on the chip, and
        // what is on the chip does not change while it lies there.
        //
        // The poll is rate-limited too: it is 33 ms with a tag in the field and
        // up to 120 without one, which at frame rate is most of the loop.
        static TagInfo seen;
        readerTag = seen.ok ? &seen : nullptr;
        static uint8_t seenUid[7] = {0};
        static uint8_t seenLen = 0;
        static uint32_t lastPoll = 0;

        // What is read STAYS on the screen when the spool is taken away.
        //
        // This is a bench instrument. The reason to hold a spool against the
        // box is to get its values on screen; the reason to take it away is to
        // read them. Clearing on removal meant the answer vanished at the exact
        // moment somebody wanted to look at it, and it also made the display
        // flicker whenever detection dropped a poll - which it does, because
        // the exchange is 120 ms through a field the tag sits at the edge of.
        //
        // The results are replaced when a DIFFERENT chip arrives, and cleared
        // by leaving the screen. Presenting the same spool again changes
        // nothing, because nothing about it has changed.
        if (nfcReady && millis() - lastPoll > 300) {
            lastPoll = millis();
            uint8_t uid[7] = {0}; uint8_t ul = 0;
            if (reader::present(uid, &ul)
                && (!seen.ok || ul != seenLen || memcmp(uid, seenUid, ul) != 0)) {
                TagInfo t;
                if (reader::read(t)) {
                    seen = t;
                    memcpy(seenUid, uid, ul > 7 ? 7 : ul);
                    seenLen = ul;
                    Serial.printf("[reader] tag %s read\n", t.uid.c_str());
                }
            }
        }
        screen_settings::showReader(nfcReady, reader::lastError().c_str(),
                                    seen.ok ? &seen : nullptr);
        lvgl_port::loop();
        // One take, one use. This read the flag to clear `seen` and then let
        // BACK_TO_SETTINGS ask for it again - by which time it was already
        // spent, so the chevron cleared the tag and stayed put. With a spool
        // sitting on the reader the tag came straight back, and the screen
        // could not be left at all.
        if (screen_settings::takeHex()) {
            screen_settings::invalidate();
            state = ST_SET_READER_HEX; stateSince = millis();
            break;
        }
        if (screen_settings::takeBack()) {
            seen = TagInfo();
            screen_settings::invalidate();
            state = ST_SETTINGS; stateSince = millis();
        }
        break;
    }

    // The raw pages, on their own. The tag lives in ST_SET_READER's own static,
    // so this state borrows it through a pointer the reader case publishes -
    // the alternative was copying a TagInfo, with its eight Strings, on every
    // frame of a screen that only reads it.
    case ST_SET_READER_HEX: {
        screen_settings::showReaderHex(readerTag);
        lvgl_port::loop();
        if (screen_settings::takeBack()) {
            screen_settings::invalidate();
            state = ST_SET_READER; stateSince = millis();
        }
        break;
    }

    case ST_SET_BATTERY: {
        // The declaration is taken BEFORE the screen is drawn. Taken after, the
        // first draw of the pass still carried the old answer, so the view
        // flipped back for one frame before flipping again.
        {
            const int d = screen_settings::takeBatteryDeclare();
            if (d >= 0) {
                battery::declare(d == 1);
                presenceForce = true;   // Studio should hear about it at once
            }
        }
        screen_settings::showBattery(battery::volts(), battery::percent(),
                                     battery::charging(), battery::minutesLeft(),
                                     battery::declared());
        lvgl_port::loop();
        if (screen_settings::takeBack()) {
            screen_settings::invalidate();
            state = ST_SETTINGS; stateSince = millis();
        }
        break;
    }

    // A screen for the wait, not a spinning icon in a corner.
    //
    // The account read takes about fifteen seconds. A tinted glyph is a still
    // picture and a still picture is what makes someone press the button
    // again; a screen that says what is happening is unmistakable, and it also
    // stops the list being touched while it is about to be rebuilt underneath.
    case ST_SYNCING: {
        screen_setup::showBusy(i18n::T(S_TT_IMPORTING), false);
        lvgl_port::loop();
        // A minimum on screen, or a cached answer flashes it for one frame and
        // reads as a glitch rather than as work done.
        if (!ttcloud::asyncBusy() && millis() - stateSince > 900) {
            String sum;
            if (ttcloud::asyncTake(sum) && ttcloud::consumeChanged()) {
                loadCfg();
                for (int i = 0; i < MAX_PRINTERS; i++) pLastSeen[i] = 0;
            }
            screen_setup::hide();
            screen_settings::invalidate();
            state = ST_PICK; stateSince = millis();
        }
        break;
    }

    // The one step between an account and a working device: which printers.
    //
    // Nothing arrives selected. An account with thirteen printers would
    // otherwise have the box dialling all thirteen on its first boot - not
    // what anyone wants, and more than its memory holds. What the user turns on
    // here is what it talks to.
    case ST_CHOOSE_PRINTERS: {
        static bool entered = false;
        static uint32_t touched = 0;      // printers the user has decided about

        if (!entered) {
            entered = true; touched = 0;
            for (int i = 0; i < MAX_PRINTERS; i++)
                if (printers[i].visible) savePrinterVisible(i, false);
            ttcloud::startAsyncSync();    // the account was linked a moment ago
        }

        // A sync landing while this screen is up brings printers that were not
        // in the list when it was drawn. They arrive switched off like the
        // rest; only the ones the user has actually touched keep their state.
        {
            String s;
            if (ttcloud::asyncTake(s) && ttcloud::consumeChanged()) {
                loadCfg();
                for (int i = 0; i < MAX_PRINTERS; i++)
                    if (!(touched & (1u << i)) && printers[i].visible)
                        savePrinterVisible(i, false);
            }
        }

        screen_settings::showChoosePrinters(printers, MAX_PRINTERS,
                                            ttcloud::asyncBusy(),
                                            loadSlotsUsed(), justRefused());
        lvgl_port::loop();

        int t = screen_settings::takeToggled();
        if (t >= 0) { touched |= (1u << t); tryToggle(t); }

        if (screen_settings::takeChosen()) {
            markPrintersChosen();
            entered = false;
            screen_settings::invalidate();
            state = ST_PRINTER; stateSince = millis();
        }
        break;
    }

    case ST_SET_POWER_OFF: {
        screen_settings::showPowerOff();
        lvgl_port::loop();
        BACK_TO_SETTINGS();
        if (screen_settings::takeAction() == screen_settings::A_POWER_OFF) powerOff();
        break;
    }

    case ST_SET_RESTART: {
        screen_settings::showRestart();
        lvgl_port::loop();
        BACK_TO_SETTINGS();
        if (screen_settings::takeAction() == screen_settings::A_RESTART) {
            Serial.println("[ui] restarting on request");
            delay(150); ESP.restart();
        }
        break;
    }

    case ST_SET_FACTORY: {
        screen_settings::showFactory();
        lvgl_port::loop();
        if (screen_settings::takeAction() == screen_settings::A_FACTORY) {
            Serial.println("[config] factory reset from settings");
            const char* names[] = { "tigerspool", "tsaccount", "k2cfg", "ttcfg" };
            for (const char* ns : names) {
                Preferences w;
                if (w.begin(ns, false)) { w.clear(); w.end(); }
            }
            delay(200); ESP.restart();
        }
        BACK_TO_SETTINGS();
        break;
    }

    case ST_GRID: {
        screen_slots::show(printers[selectedPrinter].name.c_str(), backend,
                           selSlot, nfcReady, (int)linkState,
                           linkTries, linkBudget, ttcloud::asyncBusy(),
                           readOnly(printers[selectedPrinter]));
        lvgl_port::loop();

        if (screen_slots::takeCancelLink()) {
            Link* l = linkFor(selectedPrinter);
            if (l) {
                if (l->be) l->be->stop();
                l->state = LINK_GAVE_UP;      // the retry button starts it again
                Serial.printf("[link] cancelled by the user: %s\n",
                              printers[selectedPrinter].name.c_str());
            }
        }
        if (screen_slots::takeRetry()) { linkRetry(); screen_slots::invalidate(); break; }
        if (screen_slots::takeBack()) { backToPrinters(); break; }
        int slot = screen_slots::takeTappedSlot();
        if (slot >= 0) {
            selSlot = slot; resultMsg = "";
            // A cloud printer is read here and written nowhere. The tap is
            // answered with why, instead of opening a scan whose Send could
            // never land.
            if (readOnly(printers[selectedPrinter])) {
                screen_slots::invalidate();
                state = ST_CLOUD_SLOT; stateSince = millis();
            } else {
                screen_scan::invalidate();
                state = ST_SCAN; stateSince = millis();
            }
        }
        break;
    }

    case ST_CLOUD_SLOT: {
        screen_slots::showCloudNotice(backend ? backend->slotLabel(selSlot) : "?");
        lvgl_port::loop();
        if (screen_slots::takeBack()) {
            selSlot = -1;
            screen_slots::invalidate();
            state = ST_GRID; stateSince = millis();
        }
        break;
    }

    case ST_SCAN: {
        screen_scan::showScan(backend ? backend->slotLabel(selSlot) : "?");
        lvgl_port::loop();

        if (screen_scan::takeCancel()) {
            selSlot = -1; screen_slots::invalidate();
            state = ST_GRID; break;
        }
        // Same rate limit, for the same reason: an empty field costs a 120 ms
        // timeout, and paying it every pass is most of a frame budget on the
        // one screen whose whole content is an animation.
        static uint32_t lastScanPoll = 0;
        if (millis() - lastScanPoll > 300) {
            lastScanPoll = millis();
            if (reader::present()) {
                // Signature checked in the background: the send does not wait
                // for it, and the result screen shows it when it is in.
                if (reader::read(tag, true) && tag.ok) {
                    // A TigerTag+ going to a printer that uses the product
                    // answer - a Creality, or a Bambu it can write to: ask
                    // TigerTag about the product now, while the review is on
                    // screen, so the answer is usually in before Send.
                    const PrinterCfg& to = printers[selectedPrinter];
                    if (to.type == PT_CREALITY || (to.type == PT_BAMBU && !to.cloud))
                        product_api::request(tag);
                    // Straight into the send. The slot was chosen and the spool
                    // was presented; asking a third time to approve what the
                    // user is visibly doing only stands in the way.
                    sendWaiting = true;
                    state = ST_SENDING; stateSince = millis();
                }
                // The reader's own complaint goes to the log, not onto the
                // screen. A red line under "present the spool" while somebody
                // is presenting the spool reads as a fault they have caused,
                // and the fix it names - hold it closer - is what the screen
                // is already asking for.
                else Serial.printf("[reader] %s\n", reader::lastError().c_str());
            }
        }
        break;
    }

    case ST_SENDING: {
        // The same screen the user is already looking at, unchanged: the
        // write is short, and a screen that appears and vanishes inside a
        // second reads as a fault rather than as progress.
        screen_scan::showScan(backend ? backend->slotLabel(selSlot) : "?");
        BENCH_MARK("send:draw");
        lvgl_port::loop();
        BENCH_MARK("send:lvgl");

        // The chevron still works, and it is the only way out: it cancels
        // while the product answer is still being waited for. Once the write
        // itself starts it runs to its end - it is a single blocking call.
        if (screen_scan::takeCancel()) {
            sendWaiting = false;
            selSlot = -1; screen_slots::invalidate();
            state = ST_GRID; break;
        }
        // The send waits for the product endpoint only while its fetch for
        // THIS spool is still inside its budget, and the screen keeps drawing
        // meanwhile. Past the budget the send goes ahead without it - once:
        // an answer that turns up later is kept for next time, never sent.
        if (sendWaiting && !product_api::waiting(tag.idProduct)) {
            sendWaiting = false;
            sendOk = backend && backend->connected() && backend->assign(selSlot, tag);
            BENCH_MARK("send:assign");
            char m[48];
            if (sendOk) snprintf(m, sizeof(m), i18n::T(S_UPDATED), backend->slotLabel(selSlot));
            else        snprintf(m, sizeof(m), "%s",
                                 (backend && backend->connected()) ? i18n::T(S_SEND_FAIL)
                                                                   : i18n::T(S_PRINTER_OFF));
            resultMsg = m;
            // The one event worth interrupting the cadence for: Studio's
            // "last used" is what tells a user which box did the job.
            if (sendOk) { presenceUsed = true; presenceForce = true; }
            // Re-read the printer's own state: several of these protocols
            // acknowledge a command they ignored, so the colour that actually
            // landed is the only thing worth showing.
            if (sendOk) backend->refresh();
            BENCH_MARK("send:refresh");
            state = ST_RESULT; stateSince = millis();
        }
        break;
    }

    case ST_RESULT: {
        // Five seconds, counted down on screen, and a tap anywhere ends it
        // sooner. A success now carries an instruction - which slot to put the
        // spool in - so it has to stay long enough to be read, and it has to
        // say that it is going away.
        const uint32_t RESULT_MS = 5000;
        const uint32_t since = millis() - stateSince;
        tag.signature = reader::signatureOf(tag);
        screen_scan::showResult(backend ? backend->slotLabel(selSlot) : "?",
                                sendOk, resultMsg.c_str(), tag,
                                since >= RESULT_MS ? 0 : RESULT_MS - since);
        BENCH_MARK("result:draw");
        lvgl_port::loop();
        BENCH_MARK("result:lvgl");

        // A failure still waits to be read: there is no countdown on it,
        // because taking in what went wrong takes longer than five seconds.
        if (screen_scan::takeDismiss() || (sendOk && since > RESULT_MS)) {
            selSlot = -1; screen_slots::invalidate();
            state = ST_GRID;
        }
        break;
    }
    }

    // Sleep for as long as LVGL says it has nothing to do, and no longer.
    //
    // A flat 15 ms was paid on every pass, including the passes where LVGL had
    // an animation in hand and wanted the CPU immediately: a scroll gave up a
    // frame in three for nothing. lv_timer_handler() returns the time it is
    // happy to wait; 15 ms remains the ceiling, so an idle device costs the
    // same as before.
    BENCH_MARK("state");
    BENCH_PASS((int)state);
    {
        uint32_t want = lvgl_port::idleMs();
        if (want > 15) want = 15;
        delay(want ? want : 1);
    }

}

