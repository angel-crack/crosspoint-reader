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
#include <esp_sleep.h>

#include <ctime>
#include <memory>
#include <string>

#include "WifiCredentialStore.h"
#include "network/EinkRootCerts.h"

namespace einksleep {
namespace {
constexpr const char* URL = "https://eink.negentropix.app/api/device/sleep-image";
constexpr const char* NVS_NAMESPACE = "eink";
constexpr const char* IMAGE_FILE = "/.crosspoint/eink-sleep.bin";
constexpr const char* IMAGE_TMP = "/.crosspoint/eink-sleep.tmp";
constexpr int W = 480, H = 800, ROW_BYTES = W / 8;
constexpr size_t IMAGE_BYTES = ROW_BYTES * H;  // 48 000
constexpr uint32_t DEFAULT_SECS = 300;
constexpr uint32_t MAX_SECS = 3600;
constexpr uint32_t OFF_CHECK_SECS = 6 * 3600;  // paired but off: look again now and then
constexpr uint32_t SOON_SECS = 15;             // first refresh after a stale button sleep
constexpr unsigned long WIFI_TIMEOUT_MS = 8000;
constexpr int HTTP_TIMEOUT_MS = 10000;

// Survive deep sleep (not power loss).
RTC_DATA_ATTR uint32_t backoffSecs = 0;
RTC_DATA_ATTR time_t fetchedAt = 0;
RTC_DATA_ATTR uint8_t apChannel = 0;
RTC_DATA_ATTR uint8_t apBssid[6] = {};
RTC_DATA_ATTR bool armedByUs = false;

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
}

bool joinWifi() {
  WIFI_STORE.loadFromFile();
  const std::string ssid = WIFI_STORE.getLastConnectedSsid();
  const auto cred = ssid.empty() ? std::nullopt : WIFI_STORE.findCredential(ssid);
  if (!cred) {
    LOG_ERR("ESLP", "No saved WiFi to join");
    return false;
  }
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  // Reusing the last channel/BSSID skips the scan (~1-2 s).
  const bool fast = apChannel != 0;
  if (fast) {
    WiFi.begin(cred->ssid.c_str(), cred->password.c_str(), apChannel, apBssid);
  } else {
    WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  }
  const unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_TIMEOUT_MS) delay(50);
  if (WiFi.status() != WL_CONNECTED) {
    apChannel = 0;  // maybe the AP moved: scan next time
    LOG_ERR("ESLP", "WiFi join failed (%s)", fast ? "fast" : "scan");
    return false;
  }
  apChannel = WiFi.channel();
  memcpy(apBssid, WiFi.BSSID(), 6);
  LOG_INF("ESLP", "WiFi up in %lu ms", millis() - start);
  return true;
}

bool saveImage(const std::string& data) {
  Storage.ensureDirectoryExists("/.crosspoint");
  HalFile f;
  if (!Storage.openFileForWrite("ESLP", IMAGE_TMP, f)) return false;
  const bool ok = f.write(data.data(), data.size()) == data.size();
  f.close();
  return ok && Storage.replaceFile(IMAGE_TMP, IMAGE_FILE);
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
    if (p.on && stale) secs = SOON_SECS;
  } else if (backoffSecs > secs) {
    secs = backoffSecs;
  }
  esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(secs) * 1000000ULL);
  armedByUs = true;
  LOG_DBG("ESLP", "Timer wake in %u s", static_cast<unsigned>(secs));
}

bool isTimerWake() { return armedByUs && esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER; }

void runTimerWake(GfxRenderer& renderer, void (*beginDisplay)()) {
  const unsigned long t0 = millis();
  const Prefs p = load();
  LOG_INF("ESLP", "Timer wake (on=%d, every %u s)", p.on, static_cast<unsigned>(p.secs));
  if (p.token.empty()) sleepAgain(false);

  bool drew = false;
  bool failed = true;
  if (joinWifi()) {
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
      const int code = http.GET();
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
  }
  if (failed) {
    const uint32_t base = backoffSecs ? backoffSecs : p.secs;
    backoffSecs = base * 2 > MAX_SECS ? MAX_SECS : base * 2;
    LOG_ERR("ESLP", "Refresh failed; next try in %u s", static_cast<unsigned>(backoffSecs));
  } else {
    backoffSecs = 0;
    fetchedAt = time(nullptr);
  }
  LOG_INF("ESLP", "Awake %lu ms%s", millis() - t0, drew ? " (redrawn)" : "");
  sleepAgain(drew);
}

}  // namespace einksleep
