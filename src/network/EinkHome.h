#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

/**
 * Data for the hub UI (Hoy, Trabajo, Vida) from eink.negentropix.app
 * (GET /api/device/home, device token from pairing).
 *
 * The last answer is kept on the SD card (/.crosspoint/eink-home.json) so the
 * hub draws at once and offline. Refreshes run on a worker task (join a saved
 * WiFi, one HTTPS request, WiFi off); the main task parses and saves the body.
 * Timer wakes of the eink sleep screen refresh it too.
 */
namespace einkhome {

struct Event {
  std::string title;
  std::string start;  // "HH:MM"
  std::string end;
  std::string day;  // "hoy" | "mañana"
  std::string tenant;
  int64_t startTs = 0;
};

struct Pending {
  std::string title;
  std::string tag;
};

struct TabScreen {
  std::string app;  // "negentropix" | "mylife"
  std::string title;
  std::vector<std::string> lines;
};

struct Data {
  bool valid = false;
  int64_t ts = 0;          // server time of the answer (UTC epoch)
  std::string updatedAt;   // "HH:MM", server local time
  bool hasEvent = false;
  Event event;
  int criticalTickets = -1;  // -1: unknown (app not connected)
  int openTickets = -1;
  int budgetPct = -1;
  std::string spent;
  int readingMinutes = -1;  // today, from the server (-1: unknown)
  int readingGoal = 30;
  int readingStreak = 0;
  std::vector<Pending> pending;
  std::vector<TabScreen> screens;
};

// GET /api/device/tab/{trabajo|vida}: sections of typed blocks (x4-flasher
// backend/app/tabs.py). Rows, events and progress bars carry their tenant so
// the tab can filter its cached copy.
enum class BlockType : uint8_t { Event, List, Metric, Progress };

struct Row {
  std::string label, value, badge, kind, id, tenantId;
};

struct Block {
  BlockType type = BlockType::List;
  std::string time, end, title, tenant, tenantId, location, id;  // event
  std::string label, value, sub;                                 // metric / progress
  int pct = 0;
  std::vector<Row> rows;  // list
};

struct Section {
  std::string id, title, empty, error;
  std::vector<Block> blocks;
};

struct Tenant {
  std::string id, shortName, name;
};

struct TabData {
  bool valid = false;
  std::string updatedAt;
  std::string notice;
  std::vector<Tenant> tenants;
  std::vector<Section> sections;
};

// GET /api/device/item/{kind}/{id}: one ticket (GCI), task or event.
struct Item {
  bool valid = false;
  std::string kind, title, subtitle;
  std::vector<std::pair<std::string, std::string>> fields;    // label, value
  std::vector<std::pair<std::string, std::string>> sections;  // title, plain text
};

bool parseTab(const std::string& json, TabData& out);
bool parseItem(const std::string& json, Item& out);

bool paired();
bool loadCache(Data& out);

// Worker refresh of Hoy and the Trabajo / Vida tabs. maybeStart() starts one
// when paired, a WiFi is saved, the cache is older than 5 minutes and the last
// try was over 5 minutes ago (force skips the age checks). take() runs once on
// the main task when the refresh ends: it saves what came and returns TOOK_*
// bits (Hoy parsed into out; tabs saved for loadTab).
// TOOK_ENDED alone: nothing new, but the sync status changed (redraw it).
enum : int { TOOK_HOME = 1, TOOK_TRABAJO = 2, TOOK_VIDA = 4, TOOK_ENDED = 8 };
bool maybeStart(const Data& current, bool force = false);
bool running();
int take(Data& out);
// The cached tab JSON (0 = trabajo, 1 = vida; GET /api/device/tab/...).
bool loadTab(int tab, std::string& body);

// One item for a detail screen (GET /api/device/item/{kind}/{id}) on the same
// worker. takeItem() returns 0 while it runs, then the HTTP code (< 0: no
// WiFi / no clock / network error) with the body.
bool startItem(const std::string& kind, const std::string& id);
int takeItem(std::string& body);

// From the sleep screen's timer wake (WiFi already up, main task).
void refreshOnTimerWake(const std::string& token);

// Sync status: the last refresh went through the phone over Bluetooth, through
// WiFi, or failed both (unsynced). Kept in NVS ("hub": syncOk, syncVia, syncAt).
enum class SyncVia : uint8_t { None = 0, Bluetooth = 1, Wifi = 2 };
struct SyncStatus {
  bool synced = false;
  SyncVia via = SyncVia::None;
  int64_t at = 0;  // the last successful sync (epoch)
};
SyncStatus syncStatus();
void noteSync(bool ok, SyncVia via);
// "Synced · BT 19:42" / "Synced · Wi-Fi 19:42" / "Unsync · desde 18:10" ("Unsync" if never).
// withTime=false drops the time of a successful sync (the sleep screen footer).
std::string syncLabel(bool withTime = true);

// Sleep screen timer wake: the phone over Bluetooth first (uploads the queued
// sessions, saves Hoy and the tabs). True when it synced; `sleep` then holds the
// phone's sleep-picture payload (see einksleep::applyPhoneSleep).
bool syncOverBluetooth(const std::string& token, const std::string& etag, uint32_t windowMs, std::string& sleep);

}  // namespace einkhome
