#pragma once

#include <SecureHttpClient.h>

#include <memory>
#include <string>
#include <vector>

#include "activities/Activity.h"

/**
 * EinkActivity: screens from eink.negentropix.app (Angel's own server).
 *
 * First use pairs the reader: the server hands out a 6-character code shown
 * here, the owner types it in the web (Lectores → Emparejar lector), and the
 * reader receives a device token it keeps in NVS (namespace "eink").
 * After that it downloads the feed (/api/device/feed, v1: screens with a title
 * and plain-text lines) every `refreshMinutes` and pages through the screens
 * with the buttons. HTTPS is verified against the Let's Encrypt roots.
 *
 * Reached from File Transfer → "Pantallas eink"; Back leaves (and, like
 * Calibre, restarts quietly to give the reader its heap back).
 */
class EinkActivity final : public Activity {
 public:
  explicit EinkActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("Eink", renderer, mappedInput) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return state == State::PAIRING || state == State::SHOWING; }

 private:
  enum class State { WIFI, WORKING, PAIRING, SHOWING, ERROR };

  struct Screen {
    std::string title;
    std::vector<std::string> lines;
  };

  State state = State::WIFI;
  std::string status;  // what WORKING is doing / why ERROR
  std::string token;   // device token (empty until paired)

  // Pairing
  std::string pairingId;
  std::string pollSecret;
  std::string code;
  unsigned long pairingEndsAt = 0;
  unsigned long nextPollAt = 0;

  // Feed
  std::vector<Screen> screens;
  int page = 0;
  int refreshMinutes = 15;
  std::string updatedAt;  // HH:MM of the server when fetched
  std::string feedError;  // last refresh failed (old screens stay)
  unsigned long nextFetchAt = 0;
  bool freshData = false;  // next render does a deeper refresh
  bool timeSynced = false;
  bool exitRequested = false;
  // One client for the whole visit: keep-alive reuses the TLS session, so the
  // pairing polls and refreshes skip the ~5 s handshake.
  std::unique_ptr<freeink::SecureHttpClient> http;

  void onWifiReady();
  void startPairing();
  void pollPairing();
  void fetchFeed();
  void setError(const std::string& message);

  int request(const char* method, const std::string& path, const std::string& body,
              const std::vector<std::pair<std::string, std::string>>& headers, std::string& out);

  void renderPairing(int width, int height) const;
  void renderScreen(int width, int height) const;
  void drawLine(int fontId, int x, int y, int width, const std::string& line) const;
};
