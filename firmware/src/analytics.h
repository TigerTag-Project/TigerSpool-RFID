#pragma once
#include "reader.h"

// TigerTag's scan analytics: one event per spool read, so a brand's figures in
// the Manager count the spools a TigerSpool sees. Contract v2, the same
// endpoint and header as Tiger Studio and the mobile app (TigerTag-Manager,
// docs/analytics.md); the payload itself is scan_event.h.
//
// Fire and forget. An event is sent on a task of its own and nothing waits for
// it; an event that finds no network within MAX_WAIT_MS, or no room for a TLS
// handshake, is dropped and never sent again.
//
// A TigerTag+ carrying a catalogue product goes through product/get, which
// records the event as `online` after answering. If that answer holds no
// product, the same event (same EventId, so Xano never keeps both) goes to
// analytics/tag as a `read`. Every other TigerTag is a `read`.
namespace analytics {

constexpr uint32_t MAX_WAIT_MS = 120000;

// Makes this boot's Session and queues its `app_open`. Once, in setup().
void begin();

// A spool's chip was just read. Call it once per spool placed: it drops a
// second event for the same chip inside 60 s (the contract's rule), and a
// chip that is not a TigerTag or TigerTag+ is not reported.
void chipRead(const TagInfo& t);

// From the loop: starts the next send when the network and the signature
// verdict are in. Cheap when there is nothing to do.
void loop();

}  // namespace analytics
