#pragma once
// One analytics event as TigerTag's contract v2 spells it (TigerTag-Manager,
// docs/analytics.md): the JSON that goes, base64-encoded, into the
// X-TigerTag-Analytics header.
//
// Header-only and free of Arduino, so the exact payload can be compiled and
// printed on a computer - which is how a field is checked before a device
// ever sends it. analytics.cpp fills the struct and does the network.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace scan_event {

struct Event {
    const char* operation = "";      // "app_open", "online" or "read"
    char eventId[37] = {0};          // UUID v4, one per event
    char session[37] = {0};          // UUID v4, one per boot
    const char* appVersion = "";
    const char* locale = "";         // the panel's language, empty to leave out
    char userId[64] = {0};           // the linked account's uid, empty when none

    // The chip, for a chip event only.
    bool chip = false;
    char uidHex[15] = {0};           // uppercase, whole bytes
    unsigned long long uid = 0;      // the same seven bytes as one number
    const char* protocol = "";       // "TigerTag", "TigerTag+", "TigerTag+ Certified"
    uint32_t idTigerTag = 0;         // page 0x04 as read, so Xano can check the format
    uint32_t idProduct = 0;          // 0 or 0xFFFFFFFF: left out
    uint16_t idBrand = 0, idMaterial = 0;
    uint8_t colorCount = 1;
    uint8_t rgba[3][4] = {{0}};
};

// A real catalogue product: the contract forbids sending 0 or 0xFFFFFFFF.
inline bool realProduct(uint32_t id) { return id != 0 && id != 0xFFFFFFFFu; }

// Appends to a fixed buffer and remembers whether it ran out, so a payload is
// either whole or refused - never a truncated JSON that Xano files as
// rejected.
struct Out {
    char* p; size_t cap; size_t n = 0; bool full = false;
    Out(char* buf, size_t c) : p(buf), cap(c) { if (cap) p[0] = 0; }
    void raw(const char* s) {
        const size_t l = strlen(s);
        if (full || n + l + 1 > cap) { full = true; return; }
        memcpy(p + n, s, l + 1); n += l;
    }
    void str(const char* s) {                 // a JSON string, escaped
        raw("\"");
        for (; *s && !full; s++) {
            const unsigned char c = (unsigned char)*s;
            char e[8];
            if (c == '"' || c == '\\') { e[0] = '\\'; e[1] = (char)c; e[2] = 0; }
            else if (c < 0x20)         snprintf(e, sizeof(e), "\\u%04x", c);
            else                       { e[0] = (char)c; e[1] = 0; }
            raw(e);
        }
        raw("\"");
    }
    void key(const char* k) { if (n > 1) raw(","); str(k); raw(":"); }
    void field(const char* k, const char* v) { key(k); str(v); }
    void number(const char* k, unsigned long long v) {
        char b[24]; snprintf(b, sizeof(b), "%llu", v); key(k); raw(b);
    }
};

// Writes the event's JSON into `buf`. Returns its length, or 0 when it did not
// fit. `withUser` false leaves the account out - for the serial log, which
// never carries who the device belongs to.
inline size_t toJson(const Event& e, char* buf, size_t cap, bool withUser = true) {
    Out o(buf, cap);
    o.raw("{");
    o.number("V", 2);
    o.field("EventId", e.eventId);
    o.field("Session", e.session);
    o.field("Operation", e.operation);
    o.field("App", "spool");
    o.field("Device", "TigerSpool");
    o.field("Platform", "esp32");
    o.field("AppVersion", e.appVersion);
    if (e.locale && *e.locale) o.field("Locale", e.locale);
    if (e.chip) {
        o.field("Reader", "spool");
        o.field("UidHex", e.uidHex);
        // The decimal form too, as a string: the builds before UidHex read it,
        // and Xano takes UidHex first when both are there.
        char dec[24]; snprintf(dec, sizeof(dec), "%llu", e.uid);
        o.field("Uid", dec);
        o.field("Protocol", e.protocol);
        o.number("IdTigerTag", e.idTigerTag);
        if (realProduct(e.idProduct)) o.number("IdProduct", e.idProduct);
        if (e.idBrand)    o.number("IdBrand", e.idBrand);
        if (e.idMaterial) o.number("IdMaterial", e.idMaterial);
        static const char* const COLOR[3] = {"Color", "Color2", "Color3"};
        const uint8_t colors = e.colorCount < 1 ? 1 : (e.colorCount > 3 ? 3 : e.colorCount);
        for (uint8_t i = 0; i < colors; i++) {
            char c[16];
            snprintf(c, sizeof(c), "%u,%u,%u", e.rgba[i][0], e.rgba[i][1], e.rgba[i][2]);
            o.field(COLOR[i], c);
        }
        o.number("Alpha", e.rgba[0][3]);
    }
    if (withUser && *e.userId) o.field("UserId", e.userId);
    o.raw("}");
    return o.full ? 0 : o.n;
}

}  // namespace scan_event
