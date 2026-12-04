#include "analytics.h"
#include "filament_resolve.h"
#include "i18n.h"
#include "net/ota.h"
#include "net/tls.h"
#include "product_api.h"
#include "scan_event.h"
#include "tigertag_cloud.h"
#include "version.h"

#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_random.h>
#include <mbedtls/base64.h>
#include <new>

namespace {

const char* EVENT_URL   = "https://api.tigertag.io/api:tigertag/analytics/tag";
const char* PRODUCT_URL = "https://api.tigertag.io/api:tigertag/product/get";

// The same piece product_api.cpp needs for a handshake. Short of it, the send
// waits a little and then gives up: an analytics event never asks the printer
// links to step aside, and never competes with a lookup the user is waiting on.
const uint32_t TLS_BLOCK = 40000;
const uint32_t ROOM_WAIT_MS = 10000;
// A product answer bigger than this is not read: only "is there a product" is
// asked of it.
const int MAX_BODY = 32768;
// The contract's de-duplication: one event per chip over 60 s.
const uint32_t SAME_CHIP_MS = 60000;
// How long a TigerTag+ waits for its signature verdict before it is reported
// as plain TigerTag+. The verification is about 335 ms.
const uint32_t SIG_WAIT_MS = 3000;

struct Pending {
    bool used = false;
    uint32_t at = 0;
    scan_event::Event ev;
    // The signature verdict, for a TigerTag+ read with a background check.
    bool plus = false;
    uint8_t sig = TagInfo::SIG_UNREAD;
    uint32_t sigJob = 0;
};

// app_open plus a few spools: more than this waiting means the network is
// gone, and the oldest wait is already near its end.
Pending g_queue[4];
char g_session[37] = {0};
char g_lastUid[15] = {0};
uint32_t g_lastAt = 0;
volatile bool g_busy = false;

void uuid4(char out[37]) {
    uint8_t b[16];
    esp_fill_random(b, sizeof(b));
    b[6] = (b[6] & 0x0F) | 0x40;              // version 4
    b[8] = (b[8] & 0x3F) | 0x80;              // RFC 4122 variant
    snprintf(out, 37,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

// The panel's language, as the contract's Locale: a language, and a region
// only where the firmware itself makes the distinction.
const char* locale() {
    static const char* const CODE[] = {"en", "fr", "de", "es", "it", "pl",
                                       "pt_BR", "pt_PT", "zh_CN", "ru", "nl"};
    static_assert(sizeof(CODE) / sizeof(CODE[0]) == LANG_N, "one Locale per Lang");
    const Lang l = i18n::current();
    return l < LANG_N ? CODE[l] : "";
}

Pending* slot() {
    Pending* oldest = &g_queue[0];
    for (auto& p : g_queue) {
        if (!p.used) return &p;
        if ((int32_t)(p.at - oldest->at) < 0) oldest = &p;
    }
    Serial.printf("[analytics] queue full - %s dropped\n", oldest->ev.operation);
    return oldest;
}

void stamp(scan_event::Event& e, const char* op) {
    e.operation = op;
    uuid4(e.eventId);
    memcpy(e.session, g_session, sizeof(e.session));
    e.appVersion = TIGERSPOOL_FW_VERSION;
}

// One GET with the event in the header. Returns the HTTP code (negative: no
// answer); with `product`, also whether the answer described that product.
int send(const char* url, const char* json, size_t len,
         uint32_t product = 0, bool* gotProduct = nullptr) {
    size_t b64len = 0;
    mbedtls_base64_encode(nullptr, 0, &b64len, (const unsigned char*)json, len);
    char* b64 = (char*)malloc(b64len + 1);
    if (!b64) return -4;
    if (mbedtls_base64_encode((unsigned char*)b64, b64len + 1, &b64len,
                              (const unsigned char*)json, len) != 0) {
        free(b64);
        return -5;
    }
    b64[b64len] = 0;

    int code = -100;
    {
        WiFiClientSecure c;
        tls::secure(c);
        c.setHandshakeTimeout(5);                 // seconds
        HTTPClient h;
        if (h.begin(c, url)) {
            h.setConnectTimeout(4000);
            h.setTimeout(4000);
            h.addHeader("X-TigerTag-Analytics", b64);
            code = h.GET();
            if (gotProduct) {
                *gotProduct = false;
                if (code == 200 && h.getSize() <= MAX_BODY) {
                    const String body = h.getString();
                    filament::ProductData data;
                    *gotProduct = filament::parseProduct(body.c_str(), body.length(),
                                                         product, data);
                }
            } else if (code >= 400) {
                // Xano says why in { code, message }: worth a line in the log,
                // since a rejected event is otherwise invisible.
                String why = h.getString();
                if (why.length() > 200) why.remove(200);
                Serial.printf("[analytics] rejected: %s\n", why.c_str());
            }
            h.end();
        } else {
            code = -2;
        }
    }
    free(b64);
    return code;
}

void sendTask(void* arg) {
    scan_event::Event* e = (scan_event::Event*)arg;
    const uint32_t t0 = millis();

    // Never beside the product lookup, the account sync, the presence beat or
    // a firmware download, and never into a handshake that cannot fit.
    bool room = false;
    for (;;) {
        const ota::State o = ota::state();
        if (!product_api::busy() && !ttcloud::asyncBusy() && !ttcloud::heartbeatBusy() &&
            o != ota::CHECKING && o != ota::DOWNLOADING &&
            ESP.getMaxAllocHeap() >= TLS_BLOCK) { room = true; break; }
        if (millis() - t0 >= ROOM_WAIT_MS) break;
        delay(100);
    }

    char json[640], shown[640];
    if (!room) {
        Serial.printf("[analytics] %s dropped: no room for TLS (maxblk %u)\n",
                      e->operation, (unsigned)ESP.getMaxAllocHeap());
    } else if (WiFi.status() != WL_CONNECTED) {
        Serial.printf("[analytics] %s dropped: offline\n", e->operation);
    } else {
        const bool online = strcmp(e->operation, "online") == 0;
        size_t len = scan_event::toJson(*e, json, sizeof(json));
        scan_event::toJson(*e, shown, sizeof(shown), false);
        Serial.printf("[analytics] -> %s\n", shown);

        int code;
        bool product = false;
        if (online) {
            char url[160];
            snprintf(url, sizeof(url), "%s?uid=%llu&product_id=%lu", PRODUCT_URL,
                     e->uid, (unsigned long)e->idProduct);
            code = send(url, json, len, e->idProduct, &product);
            Serial.printf("[analytics] online %s: HTTP %d, %s\n", e->uidHex, code,
                          product ? "product found" : "no product");
        } else {
            code = send(EVENT_URL, json, len);
            Serial.printf("[analytics] %s %s: HTTP %d\n", e->operation, e->uidHex, code);
        }
        // product/get answered without the product: the contract makes that a
        // `read`. Same EventId - if Xano did file an `online` after all, its
        // unique index drops this one rather than counting the spool twice.
        if (online && code > 0 && !product) {
            e->operation = "read";
            len = scan_event::toJson(*e, json, sizeof(json));
            code = send(EVENT_URL, json, len);
            Serial.printf("[analytics] read %s: HTTP %d\n", e->uidHex, code);
        }
    }
    delete e;
    g_busy = false;
    vTaskDelete(nullptr);
}

}  // namespace

namespace analytics {

void begin() {
    uuid4(g_session);
    Pending* p = slot();
    *p = Pending();
    p->used = true;
    p->at = millis();
    stamp(p->ev, "app_open");
}

void chipRead(const TagInfo& t) {
    if (!t.ok || !t.uid.length()) return;
    const bool plus = t.protocol == filament::PROTOCOL_TIGERTAG_PLUS;
    if (!plus && t.protocol != filament::PROTOCOL_TIGERTAG) return;

    char hex[15];
    snprintf(hex, sizeof(hex), "%s", t.uid.c_str());
    for (char* c = hex; *c; c++) *c = (char)toupper((unsigned char)*c);
    if (strcmp(hex, g_lastUid) == 0 && millis() - g_lastAt < SAME_CHIP_MS) return;
    memcpy(g_lastUid, hex, sizeof(g_lastUid));
    g_lastAt = millis();

    Pending* p = slot();
    *p = Pending();
    p->used = true;
    p->at = millis();
    p->plus = plus;
    p->sig = t.signature;
    p->sigJob = t.sigJob;

    scan_event::Event& e = p->ev;
    stamp(e, plus && scan_event::realProduct(t.idProduct) ? "online" : "read");
    e.chip = true;
    memcpy(e.uidHex, hex, sizeof(e.uidHex));
    e.uid = strtoull(hex, nullptr, 16);
    e.protocol = plus ? "TigerTag+" : "TigerTag";
    e.idTigerTag = t.protocol;
    e.idProduct = t.idProduct;
    e.idBrand = t.idBrand;
    e.idMaterial = t.idMaterial;
    e.colorCount = t.colorCount;
    const uint8_t rgba[3][4] = {{t.r, t.g, t.b, t.a},
                                {t.c2r, t.c2g, t.c2b, t.c2a},
                                {t.c3r, t.c3g, t.c3b, t.c3a}};
    memcpy(e.rgba, rgba, sizeof(rgba));
}

void loop() {
    if (g_busy) return;
    const uint32_t now = millis();
    Pending* next = nullptr;
    for (auto& p : g_queue) {
        if (!p.used) continue;
        if (now - p.at > MAX_WAIT_MS) {
            Serial.printf("[analytics] %s dropped: no network for %lu s\n",
                          p.ev.operation, (unsigned long)(MAX_WAIT_MS / 1000));
            p.used = false;
            continue;
        }
        if (p.plus) {
            TagInfo probe;
            probe.signature = p.sig;
            probe.sigJob = p.sigJob;
            p.sig = reader::signatureOf(probe);
            if (p.sig == TagInfo::SIG_PENDING && now - p.at < SIG_WAIT_MS) continue;
            p.ev.protocol = p.sig == TagInfo::SIG_VALID ? "TigerTag+ Certified" : "TigerTag+";
        }
        if (!next || (int32_t)(p.at - next->at) < 0) next = &p;
    }
    if (!next || WiFi.status() != WL_CONNECTED) return;

    // Read on the loop task, where the account is written; the send task gets
    // a copy and touches nothing shared.
    scan_event::Event* e = new (std::nothrow) scan_event::Event(next->ev);
    if (!e) return;
    snprintf(e->userId, sizeof(e->userId), "%s", ttcloud::uid().c_str());
    e->locale = locale();
    next->used = false;

    g_busy = true;
    // Core 0 and 16 KB, as product_api: a TLS handshake on this stack, and the
    // interface keeps core 1.
    if (xTaskCreatePinnedToCore(sendTask, "analytics", 16384, e, 1, nullptr, 0) != pdPASS) {
        Serial.println("[analytics] xTaskCreate failed - event dropped");
        delete e;
        g_busy = false;
    }
}

}  // namespace analytics
