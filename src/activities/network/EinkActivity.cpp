#include "EinkActivity.h"

#include <ArduinoJson.h>
#include <GfxRenderer.h>
#include <HalPowerManager.h>
#include <Preferences.h>
#include <TrustedTime.h>
#include <WiFi.h>

#include <algorithm>
#include <ctime>

#include "MappedInputManager.h"
#include "SilentRestart.h"
#include "WifiSelectionActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/EinkRootCerts.h"
#include "network/EinkSleep.h"
#include "util/TaskWatchdog.h"

namespace {
constexpr const char* SERVER = "https://eink.negentropix.app";
constexpr const char* NVS_NAMESPACE = "eink";
constexpr int HTTP_TIMEOUT_MS = 15000;
constexpr unsigned long POLL_MS = 5000;
constexpr unsigned long RETRY_MS = 60000;  // after a failed refresh
constexpr size_t MAX_SCREENS = 20;
constexpr size_t MAX_LINES = 40;

std::string loadToken() {
  Preferences prefs;
  if (!prefs.begin(NVS_NAMESPACE, true)) return "";
  std::string t = prefs.getString("token", "").c_str();
  prefs.end();
  return t;
}

void saveToken(const std::string& t) {
  Preferences prefs;
  if (!prefs.begin(NVS_NAMESPACE, false)) return;
  if (t.empty()) {
    prefs.remove("token");
  } else {
    prefs.putString("token", t.c_str());
  }
  prefs.end();
}

// "HH:MM" from an ISO time like 2026-12-04T09:30:00-05:00.
std::string clockOf(const char* iso) {
  if (!iso) return "";
  const char* t = strchr(iso, 'T');
  return t && strlen(t) >= 6 ? std::string(t + 1, 5) : "";
}
}  // namespace

void EinkActivity::onEnter() {
  Activity::onEnter();
  token = loadToken();
  state = State::WIFI;
  requestUpdate();
  if (WiFi.status() == WL_CONNECTED) {
    onWifiReady();
    return;
  }
  WiFi.mode(WIFI_STA);
  startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                         [this](const ActivityResult& result) {
                           if (result.isCancelled) {
                             exitRequested = true;
                           } else {
                             onWifiReady();
                           }
                         });
}

void EinkActivity::onExit() {
  Activity::onExit();
  http.reset();
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    delay(30);
    silentRestart();
  }
}

void EinkActivity::onWifiReady() {
  // Certificates are checked against the clock: get real time first.
  status = "Sincronizando la hora…";
  state = State::WORKING;
  requestUpdateAndWait();
  // The X4 Pro's RTC usually has the time already; only wait for SNTP without it.
  constexpr time_t YEAR_2025 = 1735689600;
  timeSynced = time(nullptr) > YEAR_2025 || trustedtime::syncNow(8000);
  if (!timeSynced) LOG_ERR("EINK", "SNTP sync failed; TLS may reject the certificate");
  if (token.empty()) {
    startPairing();
  } else {
    fetchFeed();
  }
}

int EinkActivity::request(const char* method, const std::string& path, const std::string& body,
                          const std::vector<std::pair<std::string, std::string>>& headers, std::string& out) {
  resetTaskWatchdogIfSubscribed();
  if (!http) {
    http = std::make_unique<freeink::SecureHttpClient>();
    http->setCACert(EINK_ROOT_CAS);
    http->setTimeout(HTTP_TIMEOUT_MS);
    http->setUserAgent("CrossPoint-ESP32-" CROSSPOINT_VERSION);
  }
  if (!http->begin(std::string(SERVER) + path)) return -1;
  http->addHeader("Accept", "application/json");
  if (!body.empty()) http->addHeader("Content-Type", "application/json");
  for (const auto& h : headers) http->addHeader(h.first, h.second);
  const int code = http->sendRequest(method, body);
  out = http->getString();
  if (code < 0) http->end();  // a broken connection: start clean next time
  resetTaskWatchdogIfSubscribed();
  LOG_DBG("EINK", "%s %s -> %d (%u bytes, heap %u)", method, path.c_str(), code, (unsigned)out.size(),
          (unsigned)ESP.getFreeHeap());
  return code;
}

void EinkActivity::setError(const std::string& message) {
  status = message;
  state = State::ERROR;
  requestUpdate();
}

// --- pairing -------------------------------------------------------------------

void EinkActivity::startPairing() {
  status = "Pidiendo un código…";
  state = State::WORKING;
  requestUpdateAndWait();

  JsonDocument req;
  req["model"] = "x4-pro";
  req["firmware"] = "crosspoint " CROSSPOINT_VERSION;
  std::string body;
  serializeJson(req, body);
  std::string out;
  const int code = request("POST", "/api/device/pair", body, {}, out);
  JsonDocument doc;
  if (code != 201 || deserializeJson(doc, out)) {
    setError(code < 0 ? "No se pudo conectar con eink.negentropix.app" : "El servidor respondió " + std::to_string(code));
    return;
  }
  pairingId = doc["pairingId"] | "";
  pollSecret = doc["pollSecret"] | "";
  this->code = doc["code"] | "";
  pairingEndsAt = millis() + (doc["expiresIn"] | 600) * 1000UL;
  nextPollAt = millis() + POLL_MS;
  state = State::PAIRING;
  requestUpdate();
}

void EinkActivity::pollPairing() {
  nextPollAt = millis() + POLL_MS;
  if ((long)(millis() - pairingEndsAt) > 0) {
    startPairing();  // expired: show a new code
    return;
  }
  std::string out;
  const int code = request("GET", "/api/device/pair/" + pairingId, "", {{"X-Pair-Secret", pollSecret}}, out);
  if (code == 404) {
    startPairing();
    return;
  }
  JsonDocument doc;
  if (code != 200 || deserializeJson(doc, out)) return;  // try again on the next poll
  if (strcmp(doc["status"] | "", "paired") != 0) return;
  token = doc["token"] | "";
  saveToken(token);
  pollSecret.clear();
  fetchFeed();
}

// --- feed ----------------------------------------------------------------------

void EinkActivity::fetchFeed() {
  if (screens.empty()) {
    status = "Bajando tus pantallas…";
    state = State::WORKING;
    requestUpdateAndWait();
  }
  std::string out;
  const int code = request(
      "GET", "/api/device/feed", "",
      {{"Authorization", "Bearer " + token},
       {"X-Firmware", "crosspoint " CROSSPOINT_VERSION},
       {"X-Battery", std::to_string(powerManager.getBatteryPercentage())}},
      out);

  if (code == 401) {  // forgotten in the web: pair again
    token.clear();
    saveToken("");
    screens.clear();
    startPairing();
    return;
  }

  JsonDocument doc;
  if (code != 200 || deserializeJson(doc, out)) {
    feedError = code < 0 ? "Sin conexión con el servidor" : "Error del servidor (" + std::to_string(code) + ")";
    nextFetchAt = millis() + RETRY_MS;
    if (screens.empty()) {
      setError(feedError);
    } else {
      requestUpdate();
    }
    return;
  }
  out.clear();
  out.shrink_to_fit();

  std::vector<Screen> fresh;
  for (JsonObject s : doc["screens"].as<JsonArray>()) {
    if (fresh.size() >= MAX_SCREENS) break;
    Screen screen;
    screen.title = s["title"] | "";
    for (JsonVariant line : s["lines"].as<JsonArray>()) {
      if (screen.lines.size() >= MAX_LINES) break;
      screen.lines.emplace_back(line | "");
    }
    fresh.push_back(std::move(screen));
  }
  if (fresh.empty()) fresh.push_back({"eink", {"No hay pantallas.", "Elígelas en eink.negentropix.app → Lectores."}});
  screens = std::move(fresh);
  page = std::min(page, static_cast<int>(screens.size()) - 1);
  refreshMinutes = std::max(1, static_cast<int>(doc["refreshMinutes"] | 15));
  einksleep::saveFromFeed(doc["sleep"]["enabled"] | false, doc["sleep"]["refreshSeconds"] | 300);
  updatedAt = clockOf(doc["serverTime"] | "");
  feedError.clear();
  nextFetchAt = millis() + refreshMinutes * 60000UL;
  freshData = true;
  state = State::SHOWING;
  requestUpdate();
}

// --- loop ----------------------------------------------------------------------

void EinkActivity::loop() {
  if (exitRequested || mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    finish();
    return;
  }
  const unsigned long now = millis();

  if (state == State::PAIRING && (long)(now - nextPollAt) >= 0) {
    pollPairing();
    return;
  }

  if (state == State::ERROR && mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    token.empty() ? startPairing() : fetchFeed();
    return;
  }

  if (state != State::SHOWING) return;

  const bool next = mappedInput.wasPressed(MappedInputManager::Button::Right) ||
                    mappedInput.wasPressed(MappedInputManager::Button::Down) ||
                    mappedInput.wasPressed(MappedInputManager::Button::PageForward);
  const bool prev = mappedInput.wasPressed(MappedInputManager::Button::Left) ||
                    mappedInput.wasPressed(MappedInputManager::Button::Up) ||
                    mappedInput.wasPressed(MappedInputManager::Button::PageBack);
  const int count = static_cast<int>(screens.size());
  if (next && count > 1) {
    page = (page + 1) % count;
    requestUpdate();
  } else if (prev && count > 1) {
    page = (page + count - 1) % count;
    requestUpdate();
  } else if (mappedInput.wasPressed(MappedInputManager::Button::Confirm) || (long)(now - nextFetchAt) >= 0) {
    fetchFeed();
  }
}

// --- drawing -------------------------------------------------------------------

// Lines come from the server as plain text. A run of 2+ spaces after some text
// splits a "label   value" line: the value goes flush right. Leading spaces indent.
void EinkActivity::drawLine(const int fontId, int x, const int y, int width, const std::string& line) const {
  size_t start = line.find_first_not_of(' ');
  if (start == std::string::npos) return;
  if (start > 0) {
    x += 24;
    width -= 24;
  }
  std::string text = line.substr(start);
  const size_t gap = text.rfind("  ");
  if (gap != std::string::npos && gap > 0) {
    const size_t valueStart = text.find_first_not_of(' ', gap);
    if (valueStart != std::string::npos) {
      const std::string value = text.substr(valueStart);
      std::string label = text.substr(0, text.find_last_not_of(' ', gap) + 1);
      const int valueWidth = renderer.getTextWidth(fontId, value.c_str());
      renderer.drawText(fontId, x + width - valueWidth, y, value.c_str());
      label = renderer.truncatedText(fontId, label.c_str(), width - valueWidth - 16);
      renderer.drawText(fontId, x, y, label.c_str());
      return;
    }
  }
  renderer.drawText(fontId, x, y, renderer.truncatedText(fontId, text.c_str(), width).c_str());
}

void EinkActivity::renderPairing(const int width, const int height) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int side = metrics.contentSidePadding;
  int y = height / 5;
  renderer.drawCenteredText(UI_12_FONT_ID, y, "Empareja este lector", true, EpdFontFamily::BOLD);
  y += renderer.getLineHeight(UI_12_FONT_ID) * 2;

  // The code, spaced out and big enough to read across the room.
  std::string spaced;
  for (char c : code) {
    if (!spaced.empty()) spaced += ' ';
    spaced += c;
  }
  renderer.drawCenteredText(NOTOSANS_18_FONT_ID, y, spaced.c_str(), true, EpdFontFamily::BOLD);
  y += renderer.getLineHeight(NOTOSANS_18_FONT_ID) * 2;

  for (const auto& l : renderer.wrappedText(UI_10_FONT_ID,
                                            "En tu teléfono o computador abre eink.negentropix.app → Lectores → "
                                            "Emparejar lector, y escribe este código.",
                                            width - side * 2, 4)) {
    renderer.drawCenteredText(UI_10_FONT_ID, y, l.c_str());
    y += renderer.getLineHeight(UI_10_FONT_ID);
  }
  y += renderer.getLineHeight(UI_10_FONT_ID);
  renderer.drawCenteredText(SMALL_FONT_ID, y, "Caduca en 10 minutos; luego sale uno nuevo.");
}

void EinkActivity::renderScreen(const int width, const int height) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int side = metrics.contentSidePadding;
  const Screen& sc = screens[page];

  int y = metrics.topPadding + 12;
  const std::string title = renderer.truncatedText(NOTOSANS_16_FONT_ID, sc.title.c_str(), width - side * 2,
                                                   EpdFontFamily::BOLD);
  renderer.drawText(NOTOSANS_16_FONT_ID, side, y, title.c_str(), true, EpdFontFamily::BOLD);
  y += renderer.getLineHeight(NOTOSANS_16_FONT_ID) + 6;
  renderer.fillRect(side, y, width - side * 2, 2, true);
  y += 14;

  const int lineHeight = renderer.getLineHeight(UI_12_FONT_ID) + 4;
  const int footerTop = height - metrics.buttonHintsHeight - renderer.getLineHeight(SMALL_FONT_ID) - 10;
  for (const auto& line : sc.lines) {
    if (y + lineHeight > footerTop) break;
    if (!line.empty()) drawLine(UI_12_FONT_ID, side, y, width - side * 2, line);
    y += line.empty() ? lineHeight / 2 : lineHeight;
  }

  std::string foot = std::to_string(page + 1) + "/" + std::to_string(screens.size());
  if (!updatedAt.empty()) foot += "  ·  act. " + updatedAt;
  if (!feedError.empty()) foot += "  ·  " + feedError;
  renderer.drawText(SMALL_FONT_ID, side, footerTop, renderer.truncatedText(SMALL_FONT_ID, foot.c_str(), width - side * 2).c_str());

  const auto labels = mappedInput.mapLabels("Salir", "Actualizar", "Anterior", "Siguiente");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void EinkActivity::render(RenderLock&&) {
  const int width = renderer.getScreenWidth();
  const int height = renderer.getScreenHeight();
  renderer.clearScreen();

  switch (state) {
    case State::SHOWING:
      renderScreen(width, height);
      break;
    case State::PAIRING:
      renderPairing(width, height);
      break;
    case State::ERROR: {
      int y = height / 3;
      renderer.drawCenteredText(UI_12_FONT_ID, y, "No se pudo cargar", true, EpdFontFamily::BOLD);
      y += renderer.getLineHeight(UI_12_FONT_ID) * 2;
      renderer.drawCenteredText(UI_10_FONT_ID, y, status.c_str());
      const auto labels = mappedInput.mapLabels("Salir", "Reintentar", "", "");
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
      break;
    }
    case State::WIFI:
    case State::WORKING:
      renderer.drawCenteredText(UI_12_FONT_ID, height / 2, state == State::WIFI ? "Conectando al WiFi…" : status.c_str());
      break;
  }

  if (freshData) {
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);  // new data: clear the ghosting
    freshData = false;
  } else {
    renderer.displayBuffer();
  }
}
