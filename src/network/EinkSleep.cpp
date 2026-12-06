#include "EinkSleep.h"

#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalTiltSensor.h>
#include <Logging.h>
#include <Preferences.h>
#include <SecureHttpClient.h>
#include <WiFi.h>
#include <esp_mac.h>
#include <esp_sleep.h>

#include <cstring>
#include <ctime>
#include <memory>
#include <string>

#include <ArduinoJson.h>
#include <mbedtls/base64.h>

#include <InflateStream.h>
#include "WifiCredentialStore.h"
#include "fontIds.h"
#include "network/EinkHome.h"
#include "network/EinkRootCerts.h"

namespace einksleep {
namespace {
constexpr const char* URL = "https://eink.negentropix.app/api/device/sleep-image";
constexpr const char* NVS_NAMESPACE = "eink";
constexpr const char* IMAGE_FILE = "/.crosspoint/eink-sleep.bin";
constexpr const char* IMAGE_TMP = "/.crosspoint/eink-sleep.tmp";
constexpr const char* LOG_FILE = "/.crosspoint/eink-sleep.log";  // one line per timer wake
constexpr size_t LOG_MAX = 16 * 1024;
constexpr int W = 480, H = 800, ROW_BYTES = W / 8;
constexpr size_t IMAGE_BYTES = ROW_BYTES * H;  // 48 000
constexpr uint32_t DEFAULT_SECS = 300;
constexpr uint32_t MAX_SECS = 3600;
constexpr uint32_t OFF_CHECK_SECS = 6 * 3600;  // paired but off: look again now and then
constexpr uint32_t SOON_SECS = 15;             // first refresh after a stale button sleep
constexpr int HTTP_TIMEOUT_MS = 10000;

// Survive deep sleep (not power loss).
RTC_DATA_ATTR uint32_t backoffSecs = 0;
RTC_DATA_ATTR time_t fetchedAt = 0;
RTC_DATA_ATTR uint8_t apChannel = 0;
RTC_DATA_ATTR uint8_t apBssid[6] = {};
RTC_DATA_ATTR char apSsid[33] = {};
RTC_DATA_ATTR bool armedByUs = false;
// The status footer last drawn on the panel; a change redraws it (hub UI).
RTC_DATA_ATTR char drawnFooter[64] = {};
#if NEGX_HUB_UI
constexpr uint32_t BLE_WINDOW_MS = 5000;  // timer wake: wait this long for the phone before WiFi
#endif

struct Prefs {
  std::string token;
  std::string etag;
  bool on = false;
  uint32_t secs = DEFAULT_SECS;
};

Prefs load() {
  Prefs p;
  Preferences nvs;
  if (!nvs.begin(NVS_NAMESPACE, true)) return p;
  p.token = nvs.getString("token", "").c_str();
  p.etag = nvs.getString("etag", "").c_str();
  p.on = nvs.getBool("sleepOn", false);
  p.secs = nvs.getUInt("sleepSecs", DEFAULT_SECS);
  nvs.end();
  if (p.secs < 60 || p.secs > MAX_SECS) p.secs = DEFAULT_SECS;
  return p;
}

void putOn(bool on) {
  Preferences nvs;
  if (!nvs.begin(NVS_NAMESPACE, false)) return;
  if (nvs.getBool("sleepOn", false) != on) nvs.putBool("sleepOn", on);
  nvs.end();
}

void blit(GfxRenderer& renderer, const uint8_t* bits);

#if NEGX_HUB_UI
// The bottom band (the server draws "actualizado …" there) shows the sync
// status instead: "Synced · BT · batería 80%" or "Unsync · desde 18:10 · …".
std::string footerText() {
  std::string t = einkhome::syncLabel(false);
  t += "  ·  batería " + std::to_string(powerManager.getBatteryPercentage()) + "%";
  return t;
}

void drawFooter(GfxRenderer& renderer) {
  constexpr int BAND = 33;  // below the server's divider line
  const std::string t = footerText();
  renderer.fillRect(0, H - BAND, W, BAND, false);
  const int tw = renderer.getTextWidth(UI_10_FONT_ID, t.c_str());
  renderer.drawText(UI_10_FONT_ID, (W - tw) / 2, H - BAND + 6, t.c_str());
  strncpy(drawnFooter, t.c_str(), sizeof drawnFooter - 1);
}
#endif

void blit(GfxRenderer& renderer, const uint8_t* bits) {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  renderer.clearScreen();
  for (int y = 0; y < H; y++) {
    const uint8_t* row = bits + y * ROW_BYTES;
    for (int bx = 0; bx < ROW_BYTES; bx++) {
      const uint8_t b = row[bx];
      if (!b) continue;
      for (int i = 0; i < 8; i++) {
        if (b & (0x80 >> i)) renderer.drawPixel(bx * 8 + i, y, true);
      }
    }
  }
#if NEGX_HUB_UI
  drawFooter(renderer);
#endif
}

RTC_DATA_ATTR int lastWifiReason = 0;

bool tryJoin(const WifiCredential& cred, bool fast, unsigned long timeoutMs) {
  static bool hooked = false;
  if (!hooked) {
    hooked = true;
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
      lastWifiReason = info.wifi_sta_disconnected.reason;
      LOG_ERR("ESLP", "WiFi disconnected, reason %d", lastWifiReason);
    }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  }
  if (fast) {
    WiFi.begin(cred.ssid.c_str(), cred.password.c_str(), apChannel, apBssid);
  } else {
    WiFi.begin(cred.ssid.c_str(), cred.password.c_str());
  }
  const unsigned long start = millis();
  lastWifiReason = 0;
  // Reason 15 (4-way handshake timeout) is a wrong password: the SDK would
  // keep retrying it for the whole timeout, so give up on that network now.
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs && lastWifiReason != 15) delay(50);
  if (WiFi.status() != WL_CONNECTED) {
    LOG_ERR("ESLP", "Join %s failed (%s, status %d)", cred.ssid.c_str(), fast ? "fast" : "full", WiFi.status());
    // Stop the SDK's own reconnect attempts, which make the next scan fail (-2).
    WiFi.disconnect(false);
    delay(100);
    return false;
  }
  apChannel = WiFi.channel();
  memcpy(apBssid, WiFi.BSSID(), 6);
  strlcpy(apSsid, cred.ssid.c_str(), sizeof(apSsid));
  LOG_INF("ESLP", "WiFi %s up in %lu ms (%s)", cred.ssid.c_str(), millis() - start, fast ? "fast" : "full");
  return true;
}

}  // namespace

// Like WifiSelectionActivity's auto-connect: the last network that worked
// first (straight to its channel/BSSID), else the strongest saved network in
// a scan. The "last connected" one may simply be out of range.
bool benchNoWifi = false;
bool benchNoBt = false;

bool joinSavedWifi(const bool loadStore) {
  if (benchNoWifi) {
    LOG_INF("ESLP", "WiFi disabled from the bench");
    return false;
  }
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  // Modem power-save sleeps between beacons, adding ~100-300 ms to every TLS
  // round trip; for a few seconds of radio time, staying awake costs less.
  WiFi.setSleep(false);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  uint8_t mac[6] = {};
  if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
    char hostname[sizeof("CrossPoint-Reader-") + 12];
    snprintf(hostname, sizeof(hostname), "CrossPoint-Reader-%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2],
             mac[3], mac[4], mac[5]);
    WiFi.setHostname(hostname);
  }
  if (loadStore) WIFI_STORE.loadFromFile();

  if (apChannel != 0 && apSsid[0]) {
    const auto cred = WIFI_STORE.findCredential(apSsid);
    if (cred && tryJoin(*cred, true, 6000)) return true;
    apChannel = 0;
  }

  const std::string last = WIFI_STORE.getLastConnectedSsid();
  int tries = 0;
  // One scan can miss a nearby network; a second one costs ~3 s only when nothing matched.
  for (int scan = 0; scan < 2 && tries == 0; scan++) {
    const int n = WiFi.scanNetworks(false, true);
    LOG_INF("ESLP", "Scan: %d networks, %u saved", n, static_cast<unsigned>(WIFI_STORE.getCredentialCount()));
    // Pass 0: the last connected network if visible; pass 1: others by signal.
    for (int pass = 0; pass < 2 && tries < 2; pass++) {
      for (int i = 0; i < n && tries < 2; i++) {
        const std::string ssid = WiFi.SSID(i).c_str();
        if (ssid.empty() || (pass == 0) != (ssid == last)) continue;
        const auto cred = WIFI_STORE.findCredential(ssid);
        if (!cred) continue;
        tries++;
        WiFi.scanDelete();
        if (tryJoin(*cred, false, 12000)) return true;
        WiFi.scanNetworks(false, true);  // results were dropped; rescan for the next pass
      }
    }
    WiFi.scanDelete();
  }
  LOG_ERR("ESLP", "No saved WiFi joined (%d tried)", tries);
  return false;
}

namespace {
bool joinWifi() { return joinSavedWifi(true); }

bool saveImage(const std::string& data) {
  Storage.ensureDirectoryExists("/.crosspoint");
  HalFile f;
  if (!Storage.openFileForWrite("ESLP", IMAGE_TMP, f)) return false;
  const bool ok = f.write(data.data(), data.size()) == data.size();
  f.close();
  return ok && Storage.replaceFile(IMAGE_TMP, IMAGE_FILE);
}

// Opening the USB serial port resets the chip, so a timer wake can't be
// watched live; it leaves a line here instead (print it with CMD:ESLPLOG).
void logCycle(int code, unsigned long wifiMs, unsigned long awakeMs, bool drew) {
  // wifiMs: from the start of the cycle; awakeMs: since boot.
  HalFile f;
  if (Storage.exists(LOG_FILE) && Storage.openFileForRead("ESLP", LOG_FILE, f)) {
    const bool full = f.size() > LOG_MAX;
    f.close();
    if (full) Storage.remove(LOG_FILE);
  }
  HalFile out = Storage.open(LOG_FILE, O_WRONLY | O_CREAT | O_APPEND);
  if (!out) return;
  char line[96];
  const int n = snprintf(line, sizeof line, "%ld code=%d wifi=%lums awake=%lums drew=%d backoff=%u\n",
                         static_cast<long>(time(nullptr)), code, wifiMs, awakeMs, drew, static_cast<unsigned>(backoffSecs));
  out.write(line, n);
  out.close();
}

[[noreturn]] void sleepAgain(bool displayUp) {
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }
  halTiltSensor.deepSleep();
  if (displayUp) display.deepSleep();
  Storage.prepareForDeepSleep();
  armTimer(false);
  powerManager.startDeepSleep(gpio);
  for (;;) {
  }  // startDeepSleep() does not return
}
}  // namespace

void saveFromFeed(bool enabled, uint32_t refreshSeconds) {
  Preferences nvs;
  if (!nvs.begin(NVS_NAMESPACE, false)) return;
  if (nvs.getBool("sleepOn", false) != enabled) nvs.putBool("sleepOn", enabled);
  if (refreshSeconds >= 60 && refreshSeconds <= MAX_SECS && nvs.getUInt("sleepSecs", 0) != refreshSeconds) {
    nvs.putUInt("sleepSecs", refreshSeconds);
  }
  nvs.end();
}

bool showsSleepScreen() {
  const Prefs p = load();
  return !p.token.empty() && p.on && Storage.exists(IMAGE_FILE);
}

bool drawCached(GfxRenderer& renderer) {
  if (!showsSleepScreen()) return false;
  HalFile f;
  if (!Storage.openFileForRead("ESLP", IMAGE_FILE, f)) return false;
  std::unique_ptr<uint8_t[]> bits(new (std::nothrow) uint8_t[IMAGE_BYTES]);
  const bool ok = bits && f.size() == IMAGE_BYTES && f.read(bits.get(), IMAGE_BYTES) == static_cast<int>(IMAGE_BYTES);
  f.close();
  if (!ok) return false;
  display.setInverted(false);
  blit(renderer, bits.get());
  renderer.displayBuffer(HalDisplay::HALF_REFRESH);
  return true;
}

void armTimer(bool fromButton) {
  const Prefs p = load();
  armedByUs = false;
  if (p.token.empty()) return;
  uint32_t secs = p.on ? p.secs : OFF_CHECK_SECS;
  if (fromButton) {
    backoffSecs = 0;
    const time_t now = time(nullptr);
    const bool stale = fetchedAt == 0 || now < fetchedAt || now - fetchedAt >= static_cast<time_t>(p.secs);
    // Off may be stale too: the web may have just turned it on. One quick
    // check per manual sleep costs a few seconds of WiFi.
    if (!p.on || stale) secs = SOON_SECS;
  } else if (backoffSecs > secs) {
    secs = backoffSecs;
  }
  esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(secs) * 1000000ULL);
  armedByUs = true;
  LOG_INF("ESLP", "Timer wake in %u s (on=%d)", static_cast<unsigned>(secs), p.on);
}

bool isTimerWake() { return armedByUs && esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER; }

namespace {
// Join, fetch, maybe redraw. Returns whether it drew.
bool refresh(GfxRenderer& renderer, void (*beginDisplay)()) {
  const unsigned long t0 = millis();
  const Prefs p = load();
  // Full speed while the radio is up: TLS (software ECC) is most of the wake,
  // and a faster CPU means less radio-on time.
  HalPowerManager::Lock speed;
  const uint32_t mhz = getCpuFrequencyMhz();
  if (mhz < 240) setCpuFrequencyMhz(240);
  LOG_INF("ESLP", "Refresh (on=%d, every %u s, cpu %u->%u MHz)", p.on, static_cast<unsigned>(p.secs),
          static_cast<unsigned>(mhz), static_cast<unsigned>(getCpuFrequencyMhz()));
  if (p.token.empty()) return false;

  bool drew = false;
  bool failed = true;
  int code = 0;
  unsigned long wifiMs = 0;
  bool wifiTried = false;
#if NEGX_HUB_UI
  // The phone over Bluetooth first; WiFi only when it doesn't answer.
  std::string phoneSleep;
  if (einkhome::syncOverBluetooth(p.token, p.etag, BLE_WINDOW_MS, phoneSleep)) {
    code = 1;  // "via phone" in the wake log
    failed = false;
    std::string bits;
    if (!phoneSleep.empty() && applyPhoneSleep(phoneSleep, &bits) && bits.size() == IMAGE_BYTES) {
      beginDisplay();
      display.setInverted(false);
      blit(renderer, reinterpret_cast<const uint8_t*>(bits.data()));
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
      drew = true;
    }
  } else
#endif
  if ((wifiTried = true) && joinWifi()) {
    wifiMs = millis() - t0;
    freeink::SecureHttpClient http;
    http.setCACert(EINK_ROOT_CAS);
    http.setTimeout(HTTP_TIMEOUT_MS);
    http.setReuse(false);  // one request; "Connection: close" also ends bodyless 304/204 replies
    http.setUserAgent("CrossPoint-ESP32-" CROSSPOINT_VERSION);
    const uint16_t battery = powerManager.getBatteryPercentage();
    if (http.begin(std::string(URL) + "?battery=" + std::to_string(battery))) {
      http.addHeader("Authorization", "Bearer " + p.token);
      http.addHeader("X-Firmware", "crosspoint " CROSSPOINT_VERSION);
      if (!p.etag.empty()) http.addHeader("If-None-Match", p.etag);
      code = http.GET();
      const std::string refresh = http.getHeader("x-refresh-seconds");
      const uint32_t secs = refresh.empty() ? 0 : strtoul(refresh.c_str(), nullptr, 10);
      LOG_INF("ESLP", "sleep-image -> %d (%d bytes)", code, http.getSize());
      if (code == 200 && http.getSize() == static_cast<int>(IMAGE_BYTES) &&
          http.getHeader("x-image-format") == "1bpp-msb-480x800") {
        const std::string etag = http.getHeader("etag");
        beginDisplay();
        display.setInverted(false);
        blit(renderer, reinterpret_cast<const uint8_t*>(http.getString().data()));
        renderer.displayBuffer(HalDisplay::HALF_REFRESH);
        drew = true;
        if (saveImage(http.getString())) {
          Preferences nvs;
          if (nvs.begin(NVS_NAMESPACE, false)) {
            nvs.putString("etag", etag.c_str());
            nvs.end();
          }
        }
        saveFromFeed(true, secs);
        failed = false;
      } else if (code == 304) {
        saveFromFeed(true, secs);
        failed = false;
      } else if (code == 204 || code == 401) {
        putOn(false);  // turned off in the web, or the reader was removed
        failed = false;
      }
    }
    http.end();
    einkhome::refreshOnTimerWake(p.token);
  }
#if NEGX_HUB_UI
  if (wifiTried) einkhome::noteSync(!failed, einkhome::SyncVia::Wifi);
  // The status footer changed (Synced → Unsync, BT ↔ Wi-Fi): redraw the cached picture with it.
  if (!drew && p.on && strncmp(drawnFooter, footerText().c_str(), sizeof drawnFooter - 1) != 0 && Storage.exists(IMAGE_FILE)) {
    HalFile f;
    std::unique_ptr<uint8_t[]> bits(new (std::nothrow) uint8_t[IMAGE_BYTES]);
    if (bits && Storage.openFileForRead("ESLP", IMAGE_FILE, f)) {
      const bool ok = f.size() == IMAGE_BYTES && f.read(bits.get(), IMAGE_BYTES) == static_cast<int>(IMAGE_BYTES);
      f.close();
      if (ok) {
        beginDisplay();
        display.setInverted(false);
        blit(renderer, bits.get());
        renderer.displayBuffer(HalDisplay::HALF_REFRESH);
        drew = true;
      }
    }
  }
#endif
  if (failed) {
    const uint32_t base = backoffSecs ? backoffSecs : p.secs;
    backoffSecs = base * 2 > MAX_SECS ? MAX_SECS : base * 2;
    LOG_ERR("ESLP", "Refresh failed; next try in %u s", static_cast<unsigned>(backoffSecs));
  } else {
    backoffSecs = 0;
    fetchedAt = time(nullptr);
  }
  LOG_INF("ESLP", "Awake %lu ms%s", millis() - t0, drew ? " (redrawn)" : "");
  logCycle(code, wifiMs, millis(), drew);  // millis() counts from boot
  if (getCpuFrequencyMhz() != mhz) setCpuFrequencyMhz(mhz);
  return drew;
}
}  // namespace

bool applyPhoneSleep(const std::string& json, std::string* bits) {
  JsonDocument doc;
  if (deserializeJson(doc, json)) return false;
  const bool on = doc["on"] | false;
  const uint32_t refreshSecs = doc["refresh"] | 0;
  if (!on) {
    putOn(false);
    return true;
  }
  const char* z = doc["z"] | "";
  if (!z[0]) {  // unchanged
    saveFromFeed(true, refreshSecs);
    return true;
  }
  // base64 → zlib → 48 000 bytes of 1-bit picture.
  size_t zlen = 0;
  const size_t b64len = strlen(z);
  std::unique_ptr<uint8_t[]> packed(new (std::nothrow) uint8_t[b64len * 3 / 4 + 4]);
  if (!packed || mbedtls_base64_decode(packed.get(), b64len * 3 / 4 + 4, &zlen, reinterpret_cast<const uint8_t*>(z), b64len) != 0) {
    LOG_ERR("ESLP", "Phone picture: bad base64");
    return false;
  }
  std::string out(IMAGE_BYTES, '\0');
  InflateStream inflate;
  if (!inflate.init(false)) return false;
  inflate.setSource(packed.get(), zlen);
  inflate.setZlibWrapped();
  if (!inflate.read(reinterpret_cast<uint8_t*>(&out[0]), IMAGE_BYTES)) {
    LOG_ERR("ESLP", "Phone picture: inflate failed");
    return false;
  }
  inflate.deinit();
  if (saveImage(out)) {
    Preferences nvs;
    if (nvs.begin(NVS_NAMESPACE, false)) {
      nvs.putString("etag", (doc["etag"] | ""));
      nvs.end();
    }
  }
  saveFromFeed(true, refreshSecs);
  fetchedAt = time(nullptr);
  if (bits) *bits = std::move(out);
  return true;
}

void runTimerWake(GfxRenderer& renderer, void (*beginDisplay)()) { sleepAgain(refresh(renderer, beginDisplay)); }

void refreshNow(GfxRenderer& renderer) {
  refresh(renderer, [] {});
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
}

}  // namespace einksleep
