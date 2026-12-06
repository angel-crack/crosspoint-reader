#include <HalClock.h>
#include "EinkHome.h"

#include <ArduinoJson.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Preferences.h>
#include <SecureHttpClient.h>
#include <TrustedTime.h>
#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstring>
#include <ctime>
#include <memory>

#include "WifiCredentialStore.h"
#include "network/BleSync.h"
#include "network/ReadingLog.h"
#include "network/EinkRootCerts.h"
#include "network/EinkSleep.h"

namespace einkhome {
namespace {
constexpr const char* BASE = "https://eink.negentropix.app/api/device/";
constexpr const char* CACHE_FILE = "/.crosspoint/eink-home.json";
constexpr const char* CACHE_TMP = "/.crosspoint/eink-home.tmp";
constexpr const char* TAB_PATHS[] = {"tab/trabajo", "tab/vida"};
constexpr const char* TAB_FILES[] = {"/.crosspoint/eink-tab-trabajo.json", "/.crosspoint/eink-tab-vida.json"};
constexpr size_t MAX_BODY = 48 * 1024;
constexpr int64_t STALE_SECS = 5 * 60;
constexpr unsigned long RETRY_MS = 5 * 60 * 1000UL;
constexpr int64_t TIMER_WAKE_SECS = 10 * 60;  // sleep-screen wakes refresh it at most this often
constexpr int HTTP_TIMEOUT_MS = 12000;
constexpr size_t MAX_SCREENS = 16;
constexpr size_t MAX_LINES = 40;
constexpr uint32_t BLE_WINDOW_MS = 6000;  // advertise this long for the phone before WiFi

RTC_DATA_ATTR int64_t timerWakeFetchedAt = 0;

// One refresh at a time: a few GETs in one WiFi session. The worker owns
// `jobs` until state is Done.
enum JobState : int { Idle, Running, Done };
struct Job {
  std::string path;  // under BASE
  std::string body;
  int code = 0;
  std::string post;  // POST this JSON instead of a GET
};
constexpr const char* SESSIONS_PATH = "reading-sessions";
size_t jobSessions = 0;  // queued reading sessions in this refresh's POST
std::atomic<int> jobState{Idle};
std::string jobToken;
std::vector<Job> jobs;
bool jobIsItem = false;
int jobCode = 0;  // the WiFi / clock step, else the first request's code
SyncVia jobVia = SyncVia::None;
std::string jobSleep;  // the phone's sleep-picture payload, saved by take()
unsigned long lastStartMs = 0;
bool startedOnce = false;

std::string loadToken() {
  Preferences prefs;
  if (!prefs.begin("eink", true)) return "";
  std::string t = prefs.getString("token", "").c_str();
  prefs.end();
  return t;
}

int get(const std::string& token, const std::string& path, std::string& out, const std::string* post = nullptr) {
  const std::string url = std::string(BASE) + path;
  freeink::SecureHttpClient http;
  http.setCACert(EINK_ROOT_CAS);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.setReuse(false);
  http.setUserAgent("CrossPoint-ESP32-" CROSSPOINT_VERSION);
  if (!http.begin(url.c_str())) return -1;
  http.addHeader("Accept", "application/json");
  http.addHeader("Authorization", "Bearer " + token);
  http.addHeader("X-Firmware", "crosspoint " CROSSPOINT_VERSION);
  http.addHeader("X-Battery", std::to_string(powerManager.getBatteryPercentage()));
  if (post) http.addHeader("Content-Type", "application/json");
  const int code = post ? http.POST(*post) : http.GET();
  if (code >= 200 && code < 300) out = http.getString();
  http.end();
  if (out.size() > MAX_BODY) {
    out.clear();
    return -2;
  }
  LOG_INF("HOME", "%s -> %d (%u bytes)", path.c_str(), code, static_cast<unsigned>(out.size()));
  return code;
}

const char* bleName(const std::string& path) {
  if (path == "home") return "home";
  if (path == TAB_PATHS[0]) return "trabajo";
  if (path == TAB_PATHS[1]) return "vida";
  return "";
}

std::string loadEtag() {
  Preferences prefs;
  if (!prefs.begin("eink", true)) return "";
  std::string t = prefs.getString("etag", "").c_str();
  prefs.end();
  return t;
}

// Bluetooth first: fills the jobs as if they had been fetched. False when no phone finished.
bool workerBluetooth() {
  if (einksleep::benchNoBt) return false;
  if (jobIsItem) return false;
  const Job* post = !jobs.empty() && jobs.front().path == SESSIONS_PATH ? &jobs.front() : nullptr;
  blesync::Result r = blesync::exchange(jobToken, post ? post->post : "", post ? jobSessions : 0, loadEtag(), BLE_WINDOW_MS);
  if (!r.synced) return false;
  for (auto& j : jobs) {
    if (j.path == SESSIONS_PATH) {
      j.code = r.acked == jobSessions ? 200 : 0;
      continue;
    }
    const auto it = r.got.find(bleName(j.path));
    if (it != r.got.end()) {
      j.body = std::move(it->second);
      j.code = 200;
    }
  }
  const auto sl = r.got.find("sleep");
  if (sl != r.got.end()) jobSleep = std::move(sl->second);
  blesync::adoptPhoneTime(r);
  return true;
}

void worker(void*) {
  {
    HalPowerManager::Lock speed;
    const unsigned long t0 = millis();
    jobVia = SyncVia::None;
    if (workerBluetooth()) {
      jobVia = SyncVia::Bluetooth;
      jobCode = 200;
    } else if (WIFI_STORE.getCredentialCount() == 0) {
      jobCode = -4;
    } else if (einksleep::joinSavedWifi(false)) {
      constexpr time_t YEAR_2025 = 1735689600;
      if (time(nullptr) > YEAR_2025 || trustedtime::syncNow(8000)) {
        for (auto& j : jobs) {
          j.code = get(jobToken, j.path, j.body, j.post.empty() ? nullptr : &j.post);
          // Right after the BT window the first connection sometimes stalls; one retry.
          if (j.code < 0) j.code = get(jobToken, j.path, j.body, j.post.empty() ? nullptr : &j.post);
        }
        jobCode = jobs.empty() ? 0 : jobs.front().code;
        for (const auto& j : jobs) {
          if (j.path == "home" && j.code == 200) jobVia = SyncVia::Wifi;
        }
      } else {
        jobCode = -3;
      }
    } else {
      jobCode = -4;
    }
    if (WiFi.getMode() != WIFI_MODE_NULL) {
      WiFi.disconnect(true);
      WiFi.mode(WIFI_OFF);
    }
    LOG_INF("HOME", "Refresh done in %lu ms (code %d, via %d)", millis() - t0, jobCode, static_cast<int>(jobVia));
  }
  jobState.store(Done, std::memory_order_release);
  vTaskDelete(nullptr);
}

bool saveFile(const std::string& body, const char* file) {
  Storage.ensureDirectoryExists("/.crosspoint");
  HalFile f;
  if (!Storage.openFileForWrite("HOME", CACHE_TMP, f)) return false;
  const bool ok = f.write(body.data(), body.size()) == body.size();
  f.close();
  return ok && Storage.replaceFile(CACHE_TMP, file);
}

bool saveCache(const std::string& body) { return saveFile(body, CACHE_FILE); }

bool startJobs(std::vector<std::string> paths, const bool item, std::string post = "") {
  jobToken = loadToken();
  if (jobToken.empty()) return false;
  WIFI_STORE.loadFromFile();
  // Without a saved WiFi only the phone (Bluetooth) can sync, and items need WiFi.
  if (WIFI_STORE.getCredentialCount() == 0 && item) return false;
  jobs.clear();
  jobSleep.clear();
  for (auto& p : paths) jobs.push_back({std::move(p), "", 0, ""});
  if (!post.empty()) jobs.insert(jobs.begin(), Job{SESSIONS_PATH, "", 0, std::move(post)});
  jobIsItem = item;
  jobCode = 0;
  jobState.store(Running, std::memory_order_release);
  // TLS (wolfSSL, small stack) peaks around 12 KB; the loop task uses 24 KB for the same work.
  if (xTaskCreatePinnedToCore(&worker, "EinkHome", 20 * 1024, nullptr, 1, nullptr, 0) != pdPASS) {
    LOG_ERR("HOME", "Could not start the refresh task");
    jobs.clear();
    jobState.store(Idle, std::memory_order_release);
    return false;
  }
  LOG_INF("HOME", "Background refresh started (%u requests, heap %u)", static_cast<unsigned>(jobs.size()),
          static_cast<unsigned>(ESP.getFreeHeap()));
  return true;
}

bool parse(const std::string& json, Data& out) {
  JsonDocument doc;
  if (deserializeJson(doc, json)) return false;
  Data d;
  d.ts = doc["ts"] | static_cast<int64_t>(0);
  d.updatedAt = doc["updatedAt"] | "";
  JsonObjectConst ev = doc["nextEvent"];
  if (!ev.isNull()) {
    d.hasEvent = true;
    d.event.title = ev["title"] | "";
    d.event.start = ev["start"] | "";
    d.event.end = ev["end"] | "";
    d.event.day = ev["day"] | "";
    d.event.tenant = ev["tenant"] | "";
    d.event.startTs = ev["startTs"] | static_cast<int64_t>(0);
  }
  d.criticalTickets = doc["criticalTickets"].isNull() ? -1 : doc["criticalTickets"].as<int>();
  d.openTickets = doc["openTickets"].isNull() ? -1 : doc["openTickets"].as<int>();
  d.budgetPct = doc["budgetPct"].isNull() ? -1 : doc["budgetPct"].as<int>();
  d.spent = doc["spent"] | "";
  JsonObjectConst rd = doc["reading"];
  if (!rd.isNull()) {
    d.readingMinutes = rd["minutes"] | -1;
    d.readingGoal = rd["goal"] | 30;
    d.readingStreak = rd["streak"] | 0;
  }
  for (JsonObjectConst p : doc["pending"].as<JsonArrayConst>()) {
    if (d.pending.size() >= 3) break;
    d.pending.push_back({p["title"] | "", p["tag"] | ""});
  }
  for (JsonObjectConst s : doc["screens"].as<JsonArrayConst>()) {
    if (d.screens.size() >= MAX_SCREENS) break;
    TabScreen sc;
    sc.app = s["app"] | "";
    sc.title = s["title"] | "";
    for (JsonVariantConst line : s["lines"].as<JsonArrayConst>()) {
      if (sc.lines.size() >= MAX_LINES) break;
      sc.lines.emplace_back(line | "");
    }
    d.screens.push_back(std::move(sc));
  }
  d.valid = true;
  out = std::move(d);
  return true;
}
}  // namespace

bool parseTab(const std::string& json, TabData& out) {
  JsonDocument doc;
  if (deserializeJson(doc, json)) return false;
  TabData d;
  d.updatedAt = doc["updatedAt"] | "";
  d.notice = doc["notice"] | "";
  for (JsonObjectConst t : doc["tenants"].as<JsonArrayConst>()) {
    if (d.tenants.size() >= 8) break;
    d.tenants.push_back({t["id"] | "", t["short"] | "", t["name"] | ""});
  }
  for (JsonObjectConst s : doc["sections"].as<JsonArrayConst>()) {
    if (d.sections.size() >= 8) break;
    Section sec;
    sec.id = s["id"] | "";
    sec.title = s["title"] | "";
    sec.empty = s["empty"] | "";
    sec.error = s["error"] | "";
    for (JsonObjectConst b : s["blocks"].as<JsonArrayConst>()) {
      if (sec.blocks.size() >= 24) break;
      Block bl;
      const char* t = b["t"] | "";
      if (strcmp(t, "event") == 0) {
        bl.type = BlockType::Event;
      } else if (strcmp(t, "list") == 0) {
        bl.type = BlockType::List;
      } else if (strcmp(t, "metric") == 0) {
        bl.type = BlockType::Metric;
      } else if (strcmp(t, "progress") == 0) {
        bl.type = BlockType::Progress;
      } else {
        continue;  // newer block types: skipped by older firmware
      }
      bl.time = b["time"] | "";
      bl.end = b["end"] | "";
      bl.title = b["title"] | "";
      bl.tenant = b["tenant"] | "";
      bl.tenantId = b["tenantId"] | "";
      bl.location = b["location"] | "";
      bl.id = b["id"] | "";
      bl.label = b["label"] | "";
      bl.value = b["value"] | "";
      bl.sub = b["sub"] | "";
      bl.pct = b["pct"] | 0;
      for (JsonObjectConst r : b["rows"].as<JsonArrayConst>()) {
        if (bl.rows.size() >= 16) break;
        bl.rows.push_back({r["label"] | "", r["value"] | "", r["badge"] | "", r["kind"] | "", r["id"] | "", r["tenantId"] | ""});
      }
      sec.blocks.push_back(std::move(bl));
    }
    d.sections.push_back(std::move(sec));
  }
  d.valid = true;
  out = std::move(d);
  return true;
}

bool parseItem(const std::string& json, Item& out) {
  JsonDocument doc;
  if (deserializeJson(doc, json)) return false;
  Item it;
  it.kind = doc["kind"] | "";
  it.title = doc["title"] | "";
  it.subtitle = doc["subtitle"] | "";
  for (JsonObjectConst f : doc["fields"].as<JsonArrayConst>()) it.fields.emplace_back(f["label"] | "", f["value"] | "");
  for (JsonObjectConst s : doc["sections"].as<JsonArrayConst>()) it.sections.emplace_back(s["title"] | "", s["text"] | "");
  it.valid = !it.title.empty();
  out = std::move(it);
  return out.valid;
}

bool paired() { return !loadToken().empty(); }

bool loadCache(Data& out) {
  if (!Storage.exists(CACHE_FILE)) return false;
  std::string body;
  if (!Storage.readFileToString("HOME", CACHE_FILE, MAX_BODY, body)) return false;
  return parse(body, out);
}

bool running() { return jobState.load(std::memory_order_acquire) == Running; }

bool maybeStart(const Data& current, const bool force) {
  if (jobState.load(std::memory_order_acquire) != Idle) return false;
  if (!force) {
    if (startedOnce && millis() - lastStartMs < RETRY_MS) return false;
    const time_t now = time(nullptr);
    // A finished reading session makes the cache stale (Hoy shows today's reading).
    if (!readinglog::pending() && current.valid && current.ts > 0 && now - current.ts < STALE_SECS && now >= current.ts) return false;
  }
  if (WiFi.getMode() != WIFI_MODE_NULL) return false;  // someone else owns the radio
  // Count this as a try even when it stops below, so the checks run every few minutes, not every loop.
  startedOnce = true;
  lastStartMs = millis();
  // Reading sessions go first: the home summary that follows already counts them.
  std::string sessions = readinglog::batch(jobSessions);
  return startJobs({"home", TAB_PATHS[0], TAB_PATHS[1]}, false, std::move(sessions));
}

int take(Data& out) {
  if (jobIsItem || jobState.load(std::memory_order_acquire) != Done) return 0;
  std::vector<Job> done = std::move(jobs);
  jobs.clear();
  jobState.store(Idle, std::memory_order_release);
  noteSync(jobVia != SyncVia::None, jobVia);
  if (!jobSleep.empty()) {
    einksleep::applyPhoneSleep(jobSleep, nullptr);
    jobSleep.clear();
  }
  int changed = 0;
  for (auto& j : done) {
    if (j.path == SESSIONS_PATH) {
      if (readinglog::uploadDone(j.code)) readinglog::dropUploaded(jobSessions);
      jobSessions = 0;
      continue;
    }
    if (j.code != 200 || j.body.empty()) continue;
    if (j.path == "home") {
      Data fresh;
      if (!parse(j.body, fresh)) {
        LOG_ERR("HOME", "Bad home JSON (%u bytes)", static_cast<unsigned>(j.body.size()));
        continue;
      }
      saveCache(j.body);
      out = std::move(fresh);
      changed |= TOOK_HOME;
    }
    for (int t = 0; t < 2; t++) {
      if (j.path == TAB_PATHS[t] && saveFile(j.body, TAB_FILES[t])) changed |= t == 0 ? TOOK_TRABAJO : TOOK_VIDA;
    }
  }
  return changed | TOOK_ENDED;
}

bool loadTab(const int tab, std::string& body) {
  if (tab < 0 || tab > 1 || !Storage.exists(TAB_FILES[tab])) return false;
  return Storage.readFileToString("HOME", TAB_FILES[tab], MAX_BODY, body);
}

bool startItem(const std::string& kind, const std::string& id) {
  if (jobState.load(std::memory_order_acquire) != Idle || WiFi.getMode() != WIFI_MODE_NULL) return false;
  return startJobs({"item/" + kind + "/" + id}, true);
}

int takeItem(std::string& body) {
  if (!jobIsItem || jobState.load(std::memory_order_acquire) != Done) return 0;
  const int code = jobs.empty() ? jobCode : (jobs.front().code ? jobs.front().code : jobCode);
  if (!jobs.empty()) body = std::move(jobs.front().body);
  jobs.clear();
  jobIsItem = false;
  jobState.store(Idle, std::memory_order_release);
  return code == 0 ? -4 : code;
}

void refreshOnTimerWake(const std::string& token) {
  const time_t now = time(nullptr);
  if (token.empty() || (timerWakeFetchedAt > 0 && now >= timerWakeFetchedAt && now - timerWakeFetchedAt < TIMER_WAKE_SECS))
    return;
  std::string body;
  size_t count = 0;
  const std::string sessions = readinglog::batch(count);
  if (count && readinglog::uploadDone(get(token, SESSIONS_PATH, body, &sessions))) readinglog::dropUploaded(count);
  body.clear();
  if (get(token, "home", body) == 200) {
    Data check;
    if (parse(body, check) && saveCache(body)) timerWakeFetchedAt = now;
  }
  for (int t = 0; t < 2; t++) {
    body.clear();
    if (get(token, TAB_PATHS[t], body) == 200) saveFile(body, TAB_FILES[t]);
  }
}

SyncStatus syncStatus() {
  SyncStatus out;
  Preferences prefs;
  if (!prefs.begin("hub", true)) return out;
  out.synced = prefs.getBool("syncOk", false);
  out.via = static_cast<SyncVia>(prefs.getUChar("syncVia", 0));
  out.at = prefs.getLong64("syncAt", 0);
  prefs.end();
  return out;
}

// The RTC keeps better time than the system clock, which drifts between NTP syncs.
static time_t wallNow() {
  struct tm t {};
  if (halClock.localTime(t)) return mktime(&t);
  return time(nullptr);
}

void noteSync(const bool ok, const SyncVia via) {
  Preferences prefs;
  if (!prefs.begin("hub", false)) return;
  if (prefs.getBool("syncOk", false) != ok) prefs.putBool("syncOk", ok);
  if (ok) {
    if (prefs.getUChar("syncVia", 0) != static_cast<uint8_t>(via)) prefs.putUChar("syncVia", static_cast<uint8_t>(via));
    prefs.putLong64("syncAt", static_cast<int64_t>(wallNow()));
  }
  prefs.end();
}

std::string syncLabel(const bool withTime) {
  const SyncStatus s = syncStatus();
  char when[24] = "";
  if (s.at > 0) {
    static const char* MONTHS[] = {"ene", "feb", "mar", "abr", "may", "jun", "jul", "ago", "sep", "oct", "nov", "dic"};
    const time_t at = static_cast<time_t>(s.at);
    const time_t now = wallNow();
    struct tm a {}, n {};
    localtime_r(&at, &a);
    localtime_r(&now, &n);
    if (a.tm_year == n.tm_year && a.tm_yday == n.tm_yday) {
      snprintf(when, sizeof when, "%02d:%02d", a.tm_hour, a.tm_min);
    } else {
      snprintf(when, sizeof when, "%d %s %02d:%02d", a.tm_mday, MONTHS[a.tm_mon % 12], a.tm_hour, a.tm_min);
    }
  }
  if (!s.synced) return s.at > 0 ? std::string("Unsync · desde ") + when : "Unsync";
  std::string out = s.via == SyncVia::Bluetooth ? "Synced · BT" : "Synced · Wi-Fi";
  if (withTime && when[0]) out += std::string(" ") + when;
  return out;
}

bool syncOverBluetooth(const std::string& token, const std::string& etag, const uint32_t windowMs, std::string& sleep) {
  size_t count = 0;
  const std::string sessions = readinglog::batch(count);
  blesync::Result r = blesync::exchange(token, sessions, count, etag, windowMs);
  if (!r.synced) return false;
  if (count && r.acked == count) readinglog::dropUploaded(count);
  Data check;
  const auto home = r.got.find("home");
  if (parse(home->second, check) && saveCache(home->second)) timerWakeFetchedAt = time(nullptr);
  for (int t = 0; t < 2; t++) {
    const auto it = r.got.find(t == 0 ? "trabajo" : "vida");
    if (it != r.got.end()) saveFile(it->second, TAB_FILES[t]);
  }
  const auto sl = r.got.find("sleep");
  if (sl != r.got.end()) sleep = std::move(sl->second);
  blesync::adoptPhoneTime(r);
  noteSync(true, SyncVia::Bluetooth);
  return true;
}

}  // namespace einkhome
