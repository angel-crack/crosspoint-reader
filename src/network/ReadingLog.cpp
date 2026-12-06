#if NEGX_HUB_UI
#include "ReadingLog.h"

#include <ArduinoJson.h>
#include <HalStorage.h>
#include <Logging.h>
#include <esp_random.h>

#include <ctime>
#include <vector>

namespace readinglog {
namespace {
constexpr const char* QUEUE = "/.crosspoint/reading-sessions.jsonl";
constexpr const char* DAYS = "/.crosspoint/reading-days.json";
constexpr const char* TMP = "/.crosspoint/reading.tmp";
constexpr size_t QUEUE_CAP = 96 * 1024;  // ~400 sessions; the oldest go first
constexpr uint32_t MIN_SECONDS = 60;
constexpr size_t MAX_DAYS = 14;
constexpr int64_t MIN_EPOCH = 1600000000;  // the server refuses earlier times (clock not set)

// At most `max` bytes, never ending inside a UTF-8 sequence (the server refuses invalid UTF-8).
std::string utf8Prefix(const std::string& s, const size_t max) {
  if (s.size() <= max) return s;
  size_t n = max;
  while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
  return s.substr(0, n);
}

bool writeAll(const char* path, const std::string& body) {
  Storage.ensureDirectoryExists("/.crosspoint");
  HalFile f;
  if (!Storage.openFileForWrite("READ", TMP, f)) return false;
  const bool ok = f.write(body.data(), body.size()) == body.size();
  f.close();
  return ok && Storage.replaceFile(TMP, path);
}

std::string readAll(const char* path, const size_t cap) {
  std::string out;
  if (Storage.exists(path)) Storage.readFileToString("READ", path, cap, out);
  return out;
}

std::string dayKey(const int64_t epoch) {
  const time_t t = static_cast<time_t>(epoch);
  struct tm lt {};
  localtime_r(&t, &lt);
  char buf[12];
  strftime(buf, sizeof(buf), "%Y-%m-%d", &lt);
  return buf;
}

void addToDay(const Session& s) {
  JsonDocument doc;
  const std::string raw = readAll(DAYS, 8 * 1024);
  if (raw.empty() || deserializeJson(doc, raw)) doc.clear();
  JsonArray days = doc["days"].is<JsonArray>() ? doc["days"].as<JsonArray>() : doc["days"].to<JsonArray>();
  const std::string key = dayKey(s.start);
  JsonObject day;
  for (JsonObject d : days) {
    if (key == (d["d"] | "")) day = d;
  }
  if (day.isNull()) {
    day = days.add<JsonObject>();
    day["d"] = key;
    day["s"] = 0;
    day["p"] = 0;
  }
  day["s"] = (day["s"] | 0) + static_cast<int>(s.activeSeconds);
  day["p"] = (day["p"] | 0) + s.pages;
  while (days.size() > MAX_DAYS) days.remove(0);
  std::string out;
  serializeJson(doc, out);
  writeAll(DAYS, out);
}
}  // namespace

void record(const Session& s) {
  if (s.activeSeconds < MIN_SECONDS || s.start < MIN_EPOCH || s.end < s.start) {
    LOG_DBG("READ", "Session of %lus not kept", static_cast<unsigned long>(s.activeSeconds));
    return;
  }
  char id[17];
  snprintf(id, sizeof(id), "%08lx%08lx", static_cast<unsigned long>(esp_random()), static_cast<unsigned long>(esp_random()));
  JsonDocument doc;
  doc["id"] = id;
  doc["doc"] = s.document;
  doc["title"] = utf8Prefix(s.title, 120);
  doc["author"] = utf8Prefix(s.author, 80);
  doc["start"] = s.start;
  doc["end"] = s.end;
  doc["secs"] = s.activeSeconds;
  doc["pages"] = s.pages;
  doc["startBp"] = s.startBp;
  doc["endBp"] = s.endBp;
  std::string line;
  serializeJson(doc, line);

  std::string queue = readAll(QUEUE, QUEUE_CAP + 4096);
  queue += line;
  queue += '\n';
  if (queue.size() > QUEUE_CAP) {
    // Keep the newest: cut at a line start past the overflow.
    const size_t cut = queue.find('\n', queue.size() - QUEUE_CAP);
    queue.erase(0, cut == std::string::npos ? queue.size() : cut + 1);
  }
  if (!writeAll(QUEUE, queue)) LOG_ERR("READ", "Could not save the reading session");
  addToDay(s);
  LOG_INF("READ", "Session kept: %lus, %u pages", static_cast<unsigned long>(s.activeSeconds), s.pages);
}

std::string batch(size_t& count, const size_t max) {
  count = 0;
  const std::string queue = readAll(QUEUE, QUEUE_CAP + 4096);
  if (queue.empty()) return "";
  std::string body = "{\"sessions\":[";
  size_t sent = 0;
  size_t pos = 0;
  JsonDocument check;
  // `count` is every line taken (dropUploaded removes them all); a line that is not
  // a JSON object (a torn SD write) is left out, so it can't block the queue.
  while (pos < queue.size() && sent < max) {
    const size_t nl = queue.find('\n', pos);
    const size_t end = nl == std::string::npos ? queue.size() : nl;
    if (end > pos) {
      count++;
      if (!deserializeJson(check, queue.c_str() + pos, end - pos) && check.is<JsonObject>()) {
        if (sent) body += ',';
        body.append(queue, pos, end - pos);
        sent++;
      } else {
        LOG_ERR("READ", "Skipping a damaged queued session");
      }
    }
    pos = end + 1;
  }
  body += "]}";
  if (count && !sent) {
    // Only damaged lines: drop them and look again.
    dropUploaded(count);
    return batch(count, max);
  }
  return sent ? body : "";
}

void dropUploaded(const size_t count) {
  if (count == 0) return;
  std::string queue = readAll(QUEUE, QUEUE_CAP + 4096);
  size_t pos = 0;
  for (size_t i = 0; i < count && pos < queue.size(); i++) {
    // Skip empty lines the same way batch() does.
    while (pos < queue.size() && queue[pos] == '\n') pos++;
    const size_t nl = queue.find('\n', pos);
    pos = nl == std::string::npos ? queue.size() : nl + 1;
  }
  queue.erase(0, pos);
  if (queue.find_first_not_of('\n') == std::string::npos) {
    Storage.remove(QUEUE);
  } else {
    writeAll(QUEUE, queue);
  }
}

bool pending() { return Storage.exists(QUEUE); }

Day today() {
  Day out;
  const std::string raw = readAll(DAYS, 8 * 1024);
  JsonDocument doc;
  if (raw.empty() || deserializeJson(doc, raw)) return out;
  const std::string key = dayKey(time(nullptr));
  for (JsonObjectConst d : doc["days"].as<JsonArrayConst>()) {
    if (key == (d["d"] | "")) {
      out.minutes = (d["s"] | 0) / 60;
      out.pages = d["p"] | 0;
    }
  }
  return out;
}

}  // namespace readinglog

#endif  // NEGX_HUB_UI
