#pragma once
#if NEGX_HUB_UI

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>

/**
 * Sync with the owner's phone over Bluetooth LE (hub UI), tried before WiFi.
 *
 * The reader is a GATT peripheral for a short window; the Negentropix iPhone
 * app (central) connects, proves it holds this reader's key, pulls the queued
 * reading sessions, relays them to eink.negentropix.app over its own internet,
 * and writes back what the reader would have fetched (home, tabs, sleep
 * picture). Nothing is accepted without a valid MAC.
 *
 * Key: HMAC-SHA256(key = hex SHA-256 of the device token, "negx-ble-v1"). The
 * server stores that hash, so it can give the key to the owner's phone; the
 * key itself never goes over the air.
 *
 * Service 4e580001-2f6b-4c2e-9a6d-3f0b5e1c0a01:
 *   …02 INFO  read   {"v":1,"kid","nonce","n","len","etag","bat","fw","now"}
 *   …03 CTRL  write  {"op":"auth","mac"} · {"op":"get","off"} · {"op":"put","what","len"}
 *                    · {"op":"end","mac"} · {"op":"ack","n","mac"} · {"op":"done"}
 *   …04 OUT   read   the answer to the last CTRL write ({"ok":…} or a chunk of the sessions)
 *   …05 IN    write  payload bytes after a "put"
 * MACs (hex HMAC-SHA256 with the key): auth "auth|<nonce>", payload
 * "put|<nonce>|<what>|<body>", ack "ack|<nonce>|<n>".
 *
 * Runs on the caller's task (the hub worker or the timer wake) and blocks for
 * the window; NimBLE is brought up and fully released each time (~46 KB of
 * internal RAM while up). Never runs while the page-turner radio is up.
 */
namespace blesync {

struct Result {
  bool synced = false;                       // the phone finished ("done") and sent at least "home"
  bool connected = false;                    // a central connected at all
  size_t acked = 0;                          // sessions the phone confirmed eink took
  std::map<std::string, std::string> got;    // verified payloads by name (home, trabajo, vida, sleep, meta)
};

// sessionsBody/count: the upload batch (readinglog::batch). windowMs: how long
// to advertise waiting for the phone; once connected it gets up to 25 s more.
Result exchange(const std::string& token, const std::string& sessionsBody, size_t count, const std::string& etag,
                uint32_t windowMs);

// The phone's clock in the verified "meta" payload, for a reader whose clock isn't set.
void adoptPhoneTime(const Result& r);

}  // namespace blesync

#endif  // NEGX_HUB_UI
