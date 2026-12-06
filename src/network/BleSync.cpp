#if NEGX_HUB_UI
#include "BleSync.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <BleKeyboardHost.h>
#include <HalPowerManager.h>
#include <Logging.h>
#include <NimBLEDevice.h>
#include <WiFi.h>
#include <TrustedTime.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>

#include <atomic>
#include <cstring>
#include <ctime>

namespace blesync {
namespace {
constexpr const char* SVC = "4e580001-2f6b-4c2e-9a6d-3f0b5e1c0a01";
constexpr const char* INFO = "4e580002-2f6b-4c2e-9a6d-3f0b5e1c0a01";
constexpr const char* CTRL = "4e580003-2f6b-4c2e-9a6d-3f0b5e1c0a01";
constexpr const char* OUT = "4e580004-2f6b-4c2e-9a6d-3f0b5e1c0a01";
constexpr const char* IN = "4e580005-2f6b-4c2e-9a6d-3f0b5e1c0a01";
constexpr size_t ATTR_MAX = 512;
constexpr size_t CHUNK = 480;
constexpr size_t PAYLOAD_MAX = 64 * 1024;
constexpr uint32_t CONNECTED_MS = 25000;  // the exchange once a phone is connected
// NimBLE takes ~46 KB of internal RAM while up (BlePageTurner's S3 measurement); keep the reader room.
constexpr size_t MIN_FREE = 80 * 1024;
// Its allocations are small (task stacks, mbufs); the S3's internal heap rarely
// offers one block over ~24-32 KB after a few WiFi/BT cycles, so ask for less.
constexpr size_t MIN_BLOCK = 16 * 1024;

std::string hex(const uint8_t* b, const size_t n) {
  static const char* digits = "0123456789abcdef";
  std::string s(n * 2, '0');
  for (size_t i = 0; i < n; i++) {
    s[2 * i] = digits[b[i] >> 4];
    s[2 * i + 1] = digits[b[i] & 15];
  }
  return s;
}

std::string sha256Hex(const std::string& in) {
  uint8_t h[32];
  mbedtls_sha256(reinterpret_cast<const uint8_t*>(in.data()), in.size(), h, 0);
  return hex(h, 32);
}

void hmac(const uint8_t* key, const size_t keyLen, const std::string& msg, uint8_t out[32]) {
  mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, keyLen,
                  reinterpret_cast<const uint8_t*>(msg.data()), msg.size(), out);
}

// Everything a connection touches. Written on NimBLE's host task while the
// window is open; exchange() reads it only after NimBLE is shut down.
struct State {
  uint8_t key[32]{};
  std::string nonce;
  std::string sessions;
  bool authed = false;
  std::string putWhat;
  std::string putBuf;
  size_t putLen = 0;
  Result result;
  std::atomic<bool> connected{false};
  std::atomic<bool> gone{false};
  std::atomic<bool> done{false};
  NimBLECharacteristic* out = nullptr;
};
State* st = nullptr;

bool macOk(const std::string& msg, const char* givenHex) {
  if (!givenHex || strlen(givenHex) != 64) return false;
  uint8_t mac[32];
  hmac(st->key, sizeof st->key, msg, mac);
  const std::string want = hex(mac, 32);
  uint8_t diff = 0;
  for (size_t i = 0; i < 64; i++) diff |= static_cast<uint8_t>(want[i] ^ givenHex[i]);
  return diff == 0;
}

void answer(const bool ok, const char* err = nullptr) {
  std::string s = ok ? "{\"ok\":true}" : std::string("{\"ok\":false,\"err\":\"") + (err ? err : "bad") + "\"}";
  st->out->setValue(s);
}

void onCtrl(const std::string& raw) {
  JsonDocument doc;
  if (deserializeJson(doc, raw)) return answer(false, "json");
  const char* op = doc["op"] | "";
  if (strcmp(op, "auth") == 0) {
    st->authed = macOk("auth|" + st->nonce, doc["mac"] | "");
    LOG_INF("BLES", "Phone auth %s", st->authed ? "ok" : "refused");
    return answer(st->authed, "auth");
  }
  if (!st->authed) return answer(false, "auth");
  if (strcmp(op, "get") == 0) {
    const size_t off = doc["off"] | 0;
    st->out->setValue(off < st->sessions.size() ? st->sessions.substr(off, CHUNK) : std::string());
  } else if (strcmp(op, "put") == 0) {
    st->putWhat = doc["what"] | "";
    st->putLen = doc["len"] | 0;
    st->putBuf.clear();
    const bool ok = !st->putWhat.empty() && st->putLen > 0 && st->putLen <= PAYLOAD_MAX;
    if (ok) st->putBuf.reserve(st->putLen);
    answer(ok, "len");
  } else if (strcmp(op, "end") == 0) {
    const bool ok = st->putBuf.size() == st->putLen &&
                    macOk("put|" + st->nonce + "|" + st->putWhat + "|" + st->putBuf, doc["mac"] | "");
    if (ok) st->result.got[st->putWhat] = std::move(st->putBuf);
    LOG_INF("BLES", "Payload %s (%u bytes) %s", st->putWhat.c_str(), static_cast<unsigned>(st->putLen), ok ? "ok" : "refused");
    st->putBuf.clear();
    st->putWhat.clear();
    answer(ok, "mac");
  } else if (strcmp(op, "ack") == 0) {
    const size_t n = doc["n"] | 0;
    const bool ok = macOk("ack|" + st->nonce + "|" + std::to_string(n), doc["mac"] | "");
    if (ok) st->result.acked = n;
    answer(ok, "mac");
  } else if (strcmp(op, "done") == 0) {
    answer(true);
    st->done.store(true, std::memory_order_release);
  } else {
    answer(false, "op");
  }
}

class CtrlCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c, NimBLEConnInfo&) override { onCtrl(std::string(c->getValue())); }
};

class InCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* c, NimBLEConnInfo&) override {
    if (!st->authed || st->putWhat.empty()) return;
    const NimBLEAttValue v = c->getValue();
    if (st->putBuf.size() + v.size() <= st->putLen) st->putBuf.append(reinterpret_cast<const char*>(v.data()), v.size());
  }
};

class ServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer*, NimBLEConnInfo& info) override {
    st->connected.store(true, std::memory_order_release);
    st->result.connected = true;
    LOG_INF("BLES", "Phone connected (%s)", info.getAddress().toString().c_str());
  }
  void onDisconnect(NimBLEServer*, NimBLEConnInfo&, int reason) override {
    LOG_INF("BLES", "Phone disconnected (%d)", reason);
    st->gone.store(true, std::memory_order_release);
  }
};

CtrlCallbacks ctrlCallbacks;
InCallbacks inCallbacks;
ServerCallbacks serverCallbacks;

bool radioFree() {
  auto& hid = freeink::BleKeyboardHost::getInstance();
  if (hid.isRunning() || hid.isStopping() || NimBLEDevice::isInitialized()) {
    LOG_INF("BLES", "Bluetooth busy (page turner); skipping");
    return false;
  }
  if (ESP.getFreeHeap() < MIN_FREE || ESP.getMaxAllocHeap() < MIN_BLOCK) {
    LOG_INF("BLES", "Not enough RAM for Bluetooth (free %u, block %u)", static_cast<unsigned>(ESP.getFreeHeap()),
            static_cast<unsigned>(ESP.getMaxAllocHeap()));
    return false;
  }
  return true;
}
}  // namespace

Result exchange(const std::string& token, const std::string& sessionsBody, const size_t count, const std::string& etag,
                const uint32_t windowMs) {
  Result empty;
  if (token.empty() || windowMs == 0 || !radioFree()) return empty;

  State state;
  st = &state;
  const std::string tokenHash = sha256Hex(token);
  hmac(reinterpret_cast<const uint8_t*>(tokenHash.data()), tokenHash.size(), "negx-ble-v1", state.key);
  const std::string kid = sha256Hex("kid|" + tokenHash).substr(0, 16);
  uint8_t nonce[16];
  esp_fill_random(nonce, sizeof nonce);
  state.nonce = hex(nonce, sizeof nonce);
  state.sessions = sessionsBody;

  JsonDocument info;
  info["v"] = 1;
  info["kid"] = kid;
  info["nonce"] = state.nonce;
  info["n"] = count;
  info["len"] = sessionsBody.size();
  info["etag"] = etag;
  info["bat"] = powerManager.getBatteryPercentage();
  info["fw"] = CROSSPOINT_VERSION;
  info["now"] = static_cast<int64_t>(time(nullptr));
  std::string infoJson;
  serializeJson(info, infoJson);

  const unsigned long t0 = millis();
  // Start the WiFi driver first: WiFi brought up only after the BT controller has
  // been torn down misses its AP and stalls (seen on the S3). Callers turn it off.
  if (WiFi.getMode() == WIFI_MODE_NULL) WiFi.mode(WIFI_STA);
  if (!NimBLEDevice::init("X4-" + kid.substr(0, 4))) {
    LOG_ERR("BLES", "NimBLE init failed");
    st = nullptr;
    return empty;
  }
  NimBLEDevice::setMTU(ATTR_MAX + 5);
  NimBLEServer* server = NimBLEDevice::createServer();
  server->setCallbacks(&serverCallbacks, false);
  NimBLEService* svc = server->createService(SVC);
  svc->createCharacteristic(INFO, NIMBLE_PROPERTY::READ, ATTR_MAX)->setValue(infoJson);
  svc->createCharacteristic(CTRL, NIMBLE_PROPERTY::WRITE, ATTR_MAX)->setCallbacks(&ctrlCallbacks);
  state.out = svc->createCharacteristic(OUT, NIMBLE_PROPERTY::READ, ATTR_MAX);
  svc->createCharacteristic(IN, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR, ATTR_MAX)->setCallbacks(&inCallbacks);
  svc->start();
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->addServiceUUID(SVC);
  adv->setName("X4-" + kid.substr(0, 4));
  adv->setMinInterval(32);  // 20-30 ms: found quickly in a short window
  adv->setMaxInterval(48);
  const bool advertising = adv->start();
  LOG_INF("BLES", "Advertising for %u ms (%s, heap %u)", static_cast<unsigned>(windowMs), advertising ? "ok" : "failed",
          static_cast<unsigned>(ESP.getFreeHeap()));

  unsigned long deadline = t0 + windowMs;
  bool extended = false;
  while (advertising && !state.done.load(std::memory_order_acquire) && !state.gone.load(std::memory_order_acquire) &&
         static_cast<long>(millis() - deadline) < 0) {
    if (!extended && state.connected.load(std::memory_order_acquire)) {
      extended = true;
      deadline = millis() + CONNECTED_MS;
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  if (state.done.load(std::memory_order_acquire)) vTaskDelay(pdMS_TO_TICKS(150));  // let the last answer go out
  adv->stop();
  if (server->getConnectedCount() > 0) {
    for (const uint16_t h : server->getPeerDevices()) server->disconnect(h);
    vTaskDelay(pdMS_TO_TICKS(200));
  }
  NimBLEDevice::deinit(true);

  Result r = std::move(state.result);
  r.synced = state.done.load(std::memory_order_acquire) && r.got.count("home") > 0;
  st = nullptr;
  LOG_INF("BLES", "Done in %lu ms: connected=%d synced=%d acked=%u payloads=%u heap %u", millis() - t0, r.connected,
          r.synced, static_cast<unsigned>(r.acked), static_cast<unsigned>(r.got.size()),
          static_cast<unsigned>(ESP.getFreeHeap()));
  return r;
}

void adoptPhoneTime(const Result& r) {
  const auto it = r.got.find("meta");
  if (it == r.got.end()) return;
  JsonDocument doc;
  if (deserializeJson(doc, it->second)) return;
  const int64_t now = doc["now"] | static_cast<int64_t>(0);
  if (now > 0 && trustedtime::trustedNow() == 0) {
    trustedtime::adopt(now);
    trustedtime::note();
  }
}

}  // namespace blesync

#endif  // NEGX_HUB_UI
