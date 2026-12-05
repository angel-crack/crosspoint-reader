#pragma once

#include <cstdint>
#include <string>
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
  std::vector<Pending> pending;
  std::vector<TabScreen> screens;
};

bool paired();
bool loadCache(Data& out);

// Worker refresh. maybeStart() starts one when paired, a WiFi is saved, the
// cache is older than 5 minutes and the last try was over 5 minutes ago (force
// skips the age checks). take() returns true once, on the main task, when a
// refresh brought new data (already saved and parsed into out).
bool maybeStart(const Data& current, bool force = false);
bool running();
bool take(Data& out);

// From the sleep screen's timer wake (WiFi already up, main task).
void refreshOnTimerWake(const std::string& token);

}  // namespace einkhome
