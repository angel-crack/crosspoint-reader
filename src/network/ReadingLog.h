#pragma once
#if NEGX_HUB_UI

#include <cstddef>
#include <cstdint>
#include <string>

/**
 * Reading sessions for the hub UI's reading habit (MyLife "negentropix.reading").
 *
 * ReaderActivity hands over each finished session (its ReaderSession: active
 * seconds count only page-turn intervals of 2–1800 s). Sessions under 60 s are
 * dropped; the rest go to an append-only queue on the SD card
 * (/.crosspoint/reading-sessions.jsonl, newest kept when it grows past the cap)
 * and into a per-day summary (/.crosspoint/reading-days.json) for offline display.
 * The hub's background worker uploads the queue to eink.negentropix.app
 * (POST /api/device/reading-sessions; ids make retries harmless).
 */
namespace readinglog {

struct Session {
  std::string document;  // KOReader document id (stable across renames)
  std::string title;
  std::string author;
  int64_t start = 0;  // epoch seconds
  int64_t end = 0;
  uint32_t activeSeconds = 0;
  uint16_t pages = 0;
  uint16_t startBp = 0;  // progress, basis points (0..10000)
  uint16_t endBp = 0;
};

void record(const Session& s);

// Upload: the JSON body for up to `max` queued sessions ({"sessions": [...]}),
// and how many it holds (0 = nothing queued). After a 2xx, dropUploaded(count).
std::string batch(size_t& count, size_t max = 40);
void dropUploaded(size_t count);
// Whether an upload answered with `code` is finished with: accepted (2xx), or refused
// for good (400, 413, 422: retrying the same batch can never work, and a stuck
// queue would bring the radio up every few minutes).
inline bool uploadDone(const int code) { return (code >= 200 && code < 300) || code == 400 || code == 413 || code == 422; }
bool pending();  // anything queued

struct Day {
  int minutes = 0;
  int pages = 0;
};
// Today's reading on this reader (local day), from the per-day summary.
Day today();

}  // namespace readinglog

#endif  // NEGX_HUB_UI
