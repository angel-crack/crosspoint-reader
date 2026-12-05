#if NEGX_HUB_UI
#include "HubActivity.h"

#include <Bitmap.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <Preferences.h>
#include <WiFi.h>
#include <Xtc.h>
#include <esp_system.h>

#include <algorithm>
#include <cstring>
#include <ctime>

#include "CrossPointSettings.h"
#include "HapticFeedback.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "activities/network/EinkActivity.h"
#include "activities/util/FrontlightPanelActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookProgress.h"

namespace {
constexpr int SIDE = 20;
constexpr int BAR_H = 56;
constexpr int RADIUS = 10;
constexpr int GAP = 12;
constexpr int THUMB_H = 120;
constexpr int THUMB_W = 80;
constexpr int FULL_REFRESH_EVERY = 10;  // tab changes between ghost-clearing refreshes
constexpr int MAX_BOOKS = 5;

// Fonts: 4 sizes.
constexpr int F_BIG = NOTOSANS_18_FONT_ID;
constexpr int F_TITLE = UI_12_FONT_ID;
constexpr int F_BODY = UI_10_FONT_ID;
constexpr int F_SMALL = SMALL_FONT_ID;

constexpr const char* TAB_LABELS[] = {"Hoy", "Leer", "Trabajo", "Vida", "Más"};
constexpr const char* DAYS[] = {"dom", "lun", "mar", "mié", "jue", "vie", "sáb"};
constexpr const char* MONTHS[] = {"ene", "feb", "mar", "abr", "may", "jun", "jul", "ago", "sep", "oct", "nov", "dic"};

// Actions (targets)
enum : int {
  A_EVENT = 1,
  A_BOOK,
  A_WORK,
  A_LIFE,
  A_PENDING,
  A_PAIR,
  A_PAGE_PREV,
  A_PAGE_NEXT,
  A_REFRESH,
  A_RECENT = 100,  // + book index
  A_LIB = 200,
  A_FILES,
  A_OPDS,
  A_PLUGINS_LEER,
  A_LIGHT = 300,
  A_WIFI,
  A_SLEEP,
  A_TRANSFER,
  A_USB,
  A_SETTINGS,
  A_CONTROLS,
  A_PLUGINS,
  A_SYSTEM,
  A_EINK,
  A_BOOT,
};

// The tab survives the silent reboot that WiFi screens do on exit (RTC_NOINIT
// keeps it through a software reset; a cold boot or wake lands on Hoy).
constexpr uint32_t TAB_MAGIC = 0x48554254;  // "HUBT"
RTC_NOINIT_ATTR uint32_t savedTabMagic;
RTC_NOINIT_ATTR uint8_t savedTab;
bool ramTabValid = false;
HubTab ramTab = HubTab::Hoy;
int requestedTab = -1;

void rememberTab(HubTab t) {
  ramTab = t;
  ramTabValid = true;
  savedTab = static_cast<uint8_t>(t);
  savedTabMagic = TAB_MAGIC;
}

bool needsWifi(int action) { return action == A_WIFI || action == A_SLEEP || action == A_TRANSFER || action == A_EINK || action == A_OPDS || action == A_PLUGINS || action == A_PLUGINS_LEER; }
}  // namespace

// --- tab selection across screens ---------------------------------------------------------

HubTab HubActivity::tabForHome(const HomeMenuItem item) {
  if (requestedTab >= 0) {
    const auto t = static_cast<HubTab>(requestedTab);
    requestedTab = -1;
    return t;
  }
  switch (item) {
    case HomeMenuItem::FILE_BROWSER:
    case HomeMenuItem::LIBRARY:
    case HomeMenuItem::OPDS_BROWSER:
      return HubTab::Leer;
    case HomeMenuItem::FILE_TRANSFER:
    case HomeMenuItem::SETTINGS_MENU:
      return HubTab::Mas;
    default:
      break;
  }
  if (!ramTabValid) {
    ramTabValid = true;
    const bool softReset = esp_reset_reason() == ESP_RST_SW;
    ramTab = softReset && savedTabMagic == TAB_MAGIC && savedTab < static_cast<uint8_t>(HubTab::Count)
                 ? static_cast<HubTab>(savedTab)
                 : HubTab::Hoy;
  }
  return ramTab;
}

void HubActivity::requestTab(const HubTab t) { requestedTab = static_cast<int>(t); }

bool HubActivity::resumeBookOnBoot() {
  Preferences prefs;
  if (!prefs.begin("hub", true)) return false;
  const bool v = prefs.getBool("bootBook", false);
  prefs.end();
  return v;
}

// --- lifecycle ------------------------------------------------------------------------------

void HubActivity::onEnter() {
  Activity::onEnter();
  rememberTab(tab);
  hasOpds = OPDS_STORE.hasServers();
  hasPlugins = SETTINGS.pluginsEnabled != 0;
  bootBook = resumeBookOnBoot();
  paired = einkhome::paired();
  {
    Preferences prefs;
    if (prefs.begin("eink", true)) {
      sleepOn = prefs.getBool("sleepOn", false);
      sleepMinutes = prefs.getUInt("sleepSecs", 300) / 60;
      prefs.end();
    }
  }
  einkhome::loadCache(data);

  books.clear();
  for (const RecentBook& b : RECENT_BOOKS.getBooks()) {
    if (static_cast<int>(books.size()) >= MAX_BOOKS) break;
    if (RecentBooksStore::isMissing(b)) continue;
    books.push_back({b, ""});
  }
  // Thumbnail paths only (constructors parse nothing); generation waits for the first paint.
  for (auto& bi : books) {
    std::string tpl = bi.book.coverBmpPath;
    if (tpl.empty() && FsHelpers::hasReflowableBookExtension(bi.book.path)) {
      auto epub = makeUniqueNoThrow<Epub>(bi.book.path, "/.crosspoint");
      if (epub) tpl = epub->getThumbBmpPath();
    } else if (tpl.empty() && FsHelpers::hasXtcExtension(bi.book.path)) {
      auto xtc = makeUniqueNoThrow<Xtc>(bi.book.path, "/.crosspoint");
      if (xtc) tpl = xtc->getThumbBmpPath();
    }
    bi.thumbPath = tpl.empty() ? "" : UITheme::getCoverThumbPath(tpl, THUMB_H);
  }
  buildEntries();
  nextRefreshCheck = millis() + 1500;  // let the first frame land first
  requestUpdate();
}

void HubActivity::buildEntries() {
  leerEntries.clear();
  leerEntries.push_back({"Biblioteca", "", A_LIB});
  leerEntries.push_back({"Explorar archivos", "", A_FILES});
  if (hasOpds) leerEntries.push_back({"Catálogos OPDS", "", A_OPDS});
  if (hasPlugins) leerEntries.push_back({"Plugins", "", A_PLUGINS_LEER});

  masEntries.clear();
  masEntries.push_back({"Luz frontal", "", A_LIGHT});
  masEntries.push_back({"Wi-Fi", "", A_WIFI});
  std::string sleepValue = !paired ? "sin emparejar" : sleepOn ? "cada " + std::to_string(sleepMinutes) + " min" : "apagada";
  masEntries.push_back({"Pantalla de reposo", sleepValue, A_SLEEP});
  masEntries.push_back({"Transferir archivos", "", A_TRANSFER});
#if FREEINK_CAP_USB_MSC
  masEntries.push_back({"USB Drive", "", A_USB});
#endif
  masEntries.push_back({"Ajustes", "", A_SETTINGS});
  masEntries.push_back({"Controles", "", A_CONTROLS});
  masEntries.push_back({"Plugins", "", A_PLUGINS});
  masEntries.push_back({"Sistema", "", A_SYSTEM});
  masEntries.push_back({"Pantallas eink", paired ? "emparejado" : "Emparejar", A_EINK});
  masEntries.push_back({"Al encender", bootBook ? "Último libro" : "Hoy", A_BOOT});
}

void HubActivity::setTab(const HubTab t) {
  if (t == tab) return;
  tab = t;
  focus = 0;
  page = 0;
  rememberTab(t);
  if (++tabChanges % FULL_REFRESH_EVERY == 0) fullRefreshNext = true;
  requestUpdate();
}

std::vector<const einkhome::TabScreen*> HubActivity::tabScreens() const {
  std::vector<const einkhome::TabScreen*> out;
  const char* app = tab == HubTab::Trabajo ? "negentropix" : "mylife";
  for (const auto& s : data.screens) {
    if (s.app == app) out.push_back(&s);
  }
  return out;
}

// --- input ------------------------------------------------------------------------------------

void HubActivity::loop() {
  // Background data (Hoy, Trabajo, Vida).
  if (einkhome::take(data)) requestUpdate();
  if (pendingLaunch >= 0 && !einkhome::running()) {
    const int a = pendingLaunch;
    pendingLaunch = -1;
    launch(a);
    return;
  }
  if (paired && (long)(millis() - nextRefreshCheck) >= 0) {
    nextRefreshCheck = millis() + 5000;
    if (einkhome::maybeStart(data)) requestUpdate();  // shows "actualizando"
  }
  // The clock on the status line.
  struct tm now {};
  if (halClock.localTime(now) && now.tm_min != lastMinute) {
    if (lastMinute >= 0) requestUpdate();
    lastMinute = now.tm_min;
  }

  if (mappedInput.wasHomeGesture()) {
    setTab(HubTab::Hoy);
    return;
  }

  const int tabCount = static_cast<int>(HubTab::Count);
  const auto cur = static_cast<int>(tab);
  int tx = 0, ty = 0;
  if (mappedInput.wasScreenTapped(tx, ty)) {
    const int width = renderer.getScreenWidth();
    const int height = renderer.getScreenHeight();
    if (ty >= height - BAR_H) {
      const int t = std::clamp(tx * tabCount / std::max(width, 1), 0, tabCount - 1);
      haptic_feedback::touchAction();
      setTab(static_cast<HubTab>(t));
      return;
    }
    int action = -1;
    {
      RenderLock lock(*this);
      for (const auto& tg : targets) {
        if (tx >= tg.x && tx < tg.x + tg.w && ty >= tg.y && ty < tg.y + tg.h) {
          action = tg.action;
          break;
        }
      }
    }
    if (action >= 0) {
      haptic_feedback::touchAction();
      activate(action);
    }
    return;
  }

  const auto swipe = mappedInput.wasSwipe();
  const bool paging = tab == HubTab::Trabajo || tab == HubTab::Vida;
  if (swipe == MappedInputManager::SwipeDir::Left) {
    setTab(static_cast<HubTab>((cur + 1) % tabCount));
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Right) {
    setTab(static_cast<HubTab>((cur + tabCount - 1) % tabCount));
    return;
  }

  if (mappedInput.wasPressed(MappedInputManager::Button::Right)) {
    setTab(static_cast<HubTab>((cur + 1) % tabCount));
    return;
  }
  if (mappedInput.wasPressed(MappedInputManager::Button::Left)) {
    setTab(static_cast<HubTab>((cur + tabCount - 1) % tabCount));
    return;
  }
  // Press, not release: the release of a Back that closed the previous screen lands here.
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    setTab(HubTab::Hoy);
    return;
  }

  const bool down = mappedInput.wasPressed(MappedInputManager::Button::Down) ||
                    mappedInput.wasPressed(MappedInputManager::Button::PageForward) ||
                    swipe == MappedInputManager::SwipeDir::Up;
  const bool up = mappedInput.wasPressed(MappedInputManager::Button::Up) ||
                  mappedInput.wasPressed(MappedInputManager::Button::PageBack) ||
                  swipe == MappedInputManager::SwipeDir::Down;
  if (paging && (down || up)) {
    activate(down ? A_PAGE_NEXT : A_PAGE_PREV);
    return;
  }
  if (down || up) {
    int count = 0;
    {
      RenderLock lock(*this);
      count = static_cast<int>(std::count_if(targets.begin(), targets.end(), [](const Target& t) { return t.focusable; }));
    }
    if (count > 0) {
      focus = (focus + (down ? 1 : count - 1)) % count;
      requestUpdate();
    }
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (paging) {
      activate(A_REFRESH);
      return;
    }
    int action = -1;
    {
      RenderLock lock(*this);
      int i = 0;
      for (const auto& tg : targets) {
        if (!tg.focusable) continue;
        if (i++ == focus) {
          action = tg.action;
          break;
        }
      }
    }
    if (action >= 0) activate(action);
  }
}

void HubActivity::activate(const int action) {
  switch (action) {
    case A_EVENT:
    case A_WORK:
    case A_PENDING:
      setTab(HubTab::Trabajo);
      return;
    case A_LIFE:
      setTab(HubTab::Vida);
      return;
    case A_PAIR:
      setTab(HubTab::Mas);
      return;
    case A_BOOK:
      if (!books.empty()) {
        activityManager.goToReader(books[0].book.path);
      } else {
        setTab(HubTab::Leer);
      }
      return;
    case A_PAGE_NEXT:
    case A_PAGE_PREV: {
      const int n = static_cast<int>(tabScreens().size());
      if (n > 1) {
        page = (page + (action == A_PAGE_NEXT ? 1 : n - 1)) % n;
        requestUpdate();
      }
      return;
    }
    case A_REFRESH:
      if (einkhome::maybeStart(data, true)) requestUpdate();
      return;
    case A_BOOT: {
      bootBook = !bootBook;
      Preferences prefs;
      if (prefs.begin("hub", false)) {
        prefs.putBool("bootBook", bootBook);
        prefs.end();
      }
      buildEntries();
      requestUpdate();
      return;
    }
    default:
      break;
  }
  if (action >= A_RECENT && action < A_RECENT + MAX_BOOKS) {
    const size_t i = action - A_RECENT;
    if (i < books.size()) activityManager.goToReader(books[i].book.path);
    return;
  }
  if (needsWifi(action) && einkhome::running()) {
    pendingLaunch = action;  // the background refresh holds the radio for a few seconds
    requestUpdate();
    return;
  }
  launch(action);
}

void HubActivity::launch(const int action) {
  switch (action) {
    case A_LIB:
      activityManager.goToLibrary();
      break;
    case A_FILES:
      activityManager.goToFileBrowser();
      break;
    case A_OPDS:
      activityManager.goToBrowser();
      break;
    case A_PLUGINS_LEER:
    case A_PLUGINS:
      activityManager.goToPlugins(hasOpds);
      break;
    case A_LIGHT:
      activityManager.pushActivity(std::make_unique<FrontlightPanelActivity>(renderer, mappedInput));
      break;
    case A_WIFI:
      activityManager.goToSettings(SettingsSection::Network);
      break;
    case A_SLEEP:
    case A_EINK:
      activityManager.replaceActivity(std::make_unique<EinkActivity>(renderer, mappedInput));
      break;
    case A_TRANSFER:
      activityManager.goToFileTransfer();
      break;
    case A_USB:
      activityManager.goToUsbDrive();
      break;
    case A_SETTINGS:
      activityManager.goToSettings();
      break;
    case A_CONTROLS:
      activityManager.goToSettings(SettingsSection::Controls);
      break;
    case A_SYSTEM:
      activityManager.goToSettings(SettingsSection::General);
      break;
    default:
      break;
  }
}

// --- covers -----------------------------------------------------------------------------------

void HubActivity::prepareCovers() {
  for (auto& bi : books) {
    if (bi.thumbPath.empty() || Storage.exists(bi.thumbPath.c_str())) continue;
    bool ok = false;
    if (FsHelpers::hasReflowableBookExtension(bi.book.path)) {
      auto epub = makeUniqueNoThrow<Epub>(bi.book.path, "/.crosspoint");
      ok = epub && epub->generateThumbBmpFromSource(THUMB_H);
    } else if (FsHelpers::hasXtcExtension(bi.book.path)) {
      auto xtc = makeUniqueNoThrow<Xtc>(bi.book.path, "/.crosspoint");
      ok = xtc && xtc->load() && xtc->generateThumbBmp(THUMB_H);
    }
    if (!ok) bi.thumbPath.clear();
  }
  if (!books.empty()) bookProgress = loadBookProgress(books[0].book.path);
}

// --- drawing ----------------------------------------------------------------------------------

void HubActivity::addTarget(const int x, const int y, const int w, const int h, const int action, const bool focusable) {
  targets.push_back({x, y, w, h, action, focusable});
  if (focusable) ++targetsFocusCount;
}

void HubActivity::drawCard(const int x, const int y, const int w, const int h, const bool isFocused) const {
  renderer.drawRoundedRect(x, y, w, h, isFocused ? 3 : 1, RADIUS, true);
}

void HubActivity::drawProgress(const int x, const int y, const int w, const int pct) const {
  constexpr int H = 8;
  renderer.drawRoundedRect(x, y, w, H, 1, H / 2, true);
  const int fill = std::clamp(pct, 0, 100) * (w - 4) / 100;
  if (fill > 0) renderer.fillRoundedRect(x + 2, y + 2, fill, H - 4, (H - 4) / 2, Color::Black);
}

void HubActivity::drawCover(const BookInfo& b, const int x, const int y, const int w, const int h) const {
  bool drawn = false;
  if (coversReady && !b.thumbPath.empty()) {
    HalFile file;
    if (Storage.openFileForRead("HUB", b.thumbPath, file)) {
      Bitmap bmp(file);
      if (bmp.parseHeaders() == BmpReaderError::Ok && bmp.getWidth() > 0 && bmp.getHeight() > 0) {
        drawn = GUI.drawCoverThumbFill(renderer, bmp, Rect{x, y, w, h});
      }
      file.close();
    }
  }
  if (!drawn) GUI.drawCoverPlaceholder(renderer, Rect{x, y, w, h});
  renderer.drawRect(x, y, w, h);
}

// Lines from the server are plain text; 2+ spaces split "label   value" (value
// flush right) and leading spaces indent, as in the Pantallas eink screen.
void HubActivity::drawLine(const int fontId, int x, const int y, int width, const std::string& line) const {
  const size_t start = line.find_first_not_of(' ');
  if (start == std::string::npos) return;
  if (start > 0) {
    x += 20;
    width -= 20;
  }
  const std::string text = line.substr(start);
  const size_t gap = text.rfind("  ");
  if (gap != std::string::npos && gap > 0) {
    const size_t valueStart = text.find_first_not_of(' ', gap);
    if (valueStart != std::string::npos) {
      const std::string value = text.substr(valueStart);
      const std::string label = text.substr(0, text.find_last_not_of(' ', gap) + 1);
      const int valueWidth = renderer.getTextWidth(fontId, value.c_str());
      renderer.drawText(fontId, x + width - valueWidth, y, value.c_str());
      renderer.drawText(fontId, x, y, renderer.truncatedText(fontId, label.c_str(), width - valueWidth - 16).c_str());
      return;
    }
  }
  renderer.drawText(fontId, x, y, renderer.truncatedText(fontId, text.c_str(), width).c_str());
}

int HubActivity::drawStatus(const int width) const {
  const int y = 10;
  char left[48] = "";
  struct tm now {};
  if (halClock.localTime(now) && now.tm_year > 100) {
    char clock[12] = "";
    halClock.formatTime(clock, sizeof(clock), SETTINGS.clockFormat == 1);
    snprintf(left, sizeof(left), "%s %d %s · %s", DAYS[now.tm_wday % 7], now.tm_mday, MONTHS[now.tm_mon % 12], clock);
  }
  renderer.drawText(F_SMALL, SIDE, y, left);

  // Right: Wi-Fi, battery.
  const int pct = powerManager.getBatteryPercentage();
  const std::string battery = std::to_string(pct) + "%";
  int x = width - SIDE - renderer.getTextWidth(F_SMALL, battery.c_str());
  renderer.drawText(F_SMALL, x, y, battery.c_str());
  // Battery outline
  constexpr int BW = 22, BH = 11;
  const int bx = x - BW - 8;
  const int by = y + std::max(0, (renderer.getLineHeight(F_SMALL) - BH) / 2);
  renderer.drawRect(bx, by, BW, BH);
  renderer.fillRect(bx + BW, by + 3, 2, BH - 6);
  renderer.fillRect(bx + 2, by + 2, std::clamp(pct, 0, 100) * (BW - 4) / 100, BH - 4);
  x = bx;
  const char* wifi = einkhome::running() ? "sincronizando" : WiFi.status() == WL_CONNECTED ? "Wi-Fi" : "";
  if (wifi[0]) {
    x -= renderer.getTextWidth(F_SMALL, wifi) + 12;
    renderer.drawText(F_SMALL, x, y, wifi);
  }
  return y + renderer.getLineHeight(F_SMALL) + 10;
}

int HubActivity::drawTitle(int y, const char* title, const std::string& right) const {
  renderer.drawText(F_BIG, SIDE, y, title, true, EpdFontFamily::BOLD);
  if (!right.empty()) {
    const int w = renderer.getTextWidth(F_SMALL, right.c_str());
    const int ry = y + renderer.getLineHeight(F_BIG) - renderer.getLineHeight(F_SMALL) - 4;
    renderer.drawText(F_SMALL, renderer.getScreenWidth() - SIDE - w, ry, right.c_str());
  }
  return y + renderer.getLineHeight(F_BIG) + 4;
}

// Small line icons, drawn so the active tab can show them white on black.
void HubActivity::drawTabIcon(const HubTab t, const int cx, const int cy, const bool ink) const {
  const Color c = ink ? Color::Black : Color::White;
  switch (t) {
    case HubTab::Hoy: {  // sun
      renderer.drawRoundedRect(cx - 6, cy - 6, 12, 12, 2, 6, ink);
      for (int i = 0; i < 8; i++) {
        static constexpr int dx[] = {0, 7, 10, 7, 0, -7, -10, -7};
        static constexpr int dy[] = {-10, -7, 0, 7, 10, 7, 0, -7};
        renderer.fillRect(cx + dx[i] - 1, cy + dy[i] - 1, 3, 3, ink);
      }
      break;
    }
    case HubTab::Leer:  // open book
      renderer.drawRect(cx - 11, cy - 8, 11, 16, 2, ink);
      renderer.drawRect(cx, cy - 8, 11, 16, 2, ink);
      break;
    case HubTab::Trabajo:  // briefcase
      renderer.drawRoundedRect(cx - 11, cy - 5, 22, 15, 2, 3, ink);
      renderer.drawRect(cx - 4, cy - 9, 8, 5, 2, ink);
      renderer.fillRect(cx - 11, cy + 1, 22, 2, ink);
      break;
    case HubTab::Vida: {  // heart
      renderer.fillRoundedRect(cx - 10, cy - 8, 11, 11, 5, c);
      renderer.fillRoundedRect(cx - 1, cy - 8, 11, 11, 5, c);
      const int xs[] = {cx - 10, cx + 10, cx};
      const int ys[] = {cy - 1, cy - 1, cy + 10};
      renderer.fillPolygon(xs, ys, 3, ink);
      break;
    }
    case HubTab::Mas:  // three dots
      for (int i = -1; i <= 1; i++) renderer.fillRoundedRect(cx + i * 8 - 3, cy - 3, 6, 6, 3, c);
      break;
    default:
      break;
  }
}

void HubActivity::drawTabBar(const int width, const int height) const {
  const int top = height - BAR_H;
  renderer.fillRect(0, top, width, 1, true);
  const int n = static_cast<int>(HubTab::Count);
  const int cellW = width / n;
  for (int i = 0; i < n; i++) {
    const int x = i * cellW;
    const bool active = i == static_cast<int>(tab);
    if (active) renderer.fillRoundedRect(x + 4, top + 5, cellW - 8, BAR_H - 10, 8, Color::Black);
    drawTabIcon(static_cast<HubTab>(i), x + cellW / 2, top + 19, !active);
    const int lw = renderer.getTextWidth(F_SMALL, TAB_LABELS[i]);
    renderer.drawText(F_SMALL, x + (cellW - lw) / 2, top + 32, TAB_LABELS[i], !active);
  }
}

void HubActivity::renderList(const std::vector<Entry>& entries, const int x, int y, const int width, const int rowH,
                             const int bottom) {
  for (const auto& e : entries) {
    if (y + rowH > bottom) break;
    const bool f = focused();
    if (f) renderer.fillRoundedRect(x, y + 2, width, rowH - 4, 8, Color::Black);
    const int ty = y + (rowH - renderer.getLineHeight(F_BODY)) / 2;
    renderer.drawText(F_BODY, x + 12, ty, e.label.c_str(), !f);
    const std::string right = e.value.empty() ? ">" : e.value + "  >";
    const int rw = renderer.getTextWidth(F_SMALL, right.c_str());
    renderer.drawText(F_SMALL, x + width - 12 - rw, y + (rowH - renderer.getLineHeight(F_SMALL)) / 2, right.c_str(), !f);
    if (!f) renderer.fillRect(x + 12, y + rowH - 1, width - 24, 1, true);
    addTarget(x, y, width, rowH, e.action);
    y += rowH;
  }
}

void HubActivity::renderHoy(const int width, int y, const int bottom) {
  const int cw = width - 2 * SIDE;
  // Summary line.
  std::string summary;
  if (!data.valid) {
    summary = books.empty() ? "Bienvenido" : "Sigue leyendo";
  } else {
    const int pend = static_cast<int>(data.pending.size());
    summary = std::to_string(pend) + (pend == 1 ? " pendiente" : " pendientes");
    if (data.criticalTickets > 0) summary += " · " + std::to_string(data.criticalTickets) + (data.criticalTickets == 1 ? " crítico" : " críticos");
  }
  const std::string right = data.valid && !data.updatedAt.empty() ? "actualizado " + data.updatedAt : "";
  y = drawTitle(y, "Hoy", right);
  renderer.drawText(F_BODY, SIDE, y, summary.c_str());
  y += renderer.getLineHeight(F_BODY) + GAP;

  const int lhS = renderer.getLineHeight(F_SMALL);
  const int lhT = renderer.getLineHeight(F_TITLE);
  const int lhB = renderer.getLineHeight(F_BODY);

  // (a) Next event / pairing.
  {
    const int h = 16 + lhS + 4 + lhT + 4 + lhB + 14;
    const bool f = focused();
    drawCard(SIDE, y, cw, h, f);
    int ty = y + 14;
    if (!paired || !data.valid) {
      renderer.drawText(F_SMALL, SIDE + 16, ty, paired ? "SIN DATOS AÚN" : "EINK.NEGENTROPIX.APP");
      ty += lhS + 4;
      renderer.drawText(F_TITLE, SIDE + 16, ty, paired ? "Sincroniza con Wi-Fi" : "Empareja el lector en Más", true,
                        EpdFontFamily::BOLD);
      ty += lhT + 4;
      renderer.drawText(F_BODY, SIDE + 16, ty,
                        paired ? "Se actualiza solo con una red guardada." : "Verás tu agenda, tickets y gastos aquí.");
      addTarget(SIDE, y, cw, h, paired ? A_REFRESH : A_PAIR);
    } else if (data.hasEvent) {
      const auto& ev = data.event;
      std::string label = "SIGUIENTE";
      const time_t now = time(nullptr);
      const long mins = ev.startTs > 0 ? static_cast<long>((ev.startTs - now) / 60) : -1;
      if (mins >= 0 && mins < 120) {
        label += " · EN " + std::to_string(mins) + " MIN";
      } else if (ev.day == "mañana") {
        label += " · MAÑANA";
      } else if (mins < 0 && ev.startTs > 0) {
        label += " · AHORA";
      }
      renderer.drawText(F_SMALL, SIDE + 16, ty, label.c_str());
      ty += lhS + 4;
      renderer.drawText(F_TITLE, SIDE + 16, ty, renderer.truncatedText(F_TITLE, ev.title.c_str(), cw - 32, EpdFontFamily::BOLD).c_str(),
                        true, EpdFontFamily::BOLD);
      ty += lhT + 4;
      std::string when = ev.start + (ev.end.empty() ? "" : "–" + ev.end);
      if (!ev.tenant.empty()) when += " · " + ev.tenant;
      renderer.drawText(F_BODY, SIDE + 16, ty, when.c_str());
      addTarget(SIDE, y, cw, h, A_EVENT);
    } else {
      renderer.drawText(F_SMALL, SIDE + 16, ty, "AGENDA");
      ty += lhS + 4;
      renderer.drawText(F_TITLE, SIDE + 16, ty, "Nada más por hoy", true, EpdFontFamily::BOLD);
      ty += lhT + 4;
      renderer.drawText(F_BODY, SIDE + 16, ty, "Tu agenda de Negentropix está libre.");
      addTarget(SIDE, y, cw, h, A_EVENT);
    }
    y += h + GAP;
  }

  // (b) Current book.
  {
    const int h = THUMB_H + 24;
    const bool f = focused();
    drawCard(SIDE, y, cw, h, f);
    if (!books.empty()) {
      const auto& b = books[0];
      drawCover(b, SIDE + 12, y + 12, THUMB_W, THUMB_H);
      const int tx = SIDE + 12 + THUMB_W + 16;
      const int tw = cw - (tx - SIDE) - 16;
      int ty = y + 14;
      renderer.drawText(F_SMALL, tx, ty, "LEYENDO");
      ty += lhS + 4;
      for (const auto& l : renderer.wrappedText(F_TITLE, b.book.title.c_str(), tw, 2, EpdFontFamily::BOLD)) {
        renderer.drawText(F_TITLE, tx, ty, l.c_str(), true, EpdFontFamily::BOLD);
        ty += lhT;
      }
      if (!b.book.author.empty()) {
        renderer.drawText(F_BODY, tx, ty + 2, renderer.truncatedText(F_BODY, b.book.author.c_str(), tw).c_str());
      }
      const int py = y + h - 14 - lhS;
      if (bookProgress >= 0) {
        const std::string pct = std::to_string(bookProgress) + "%";
        const int pw = renderer.getTextWidth(F_SMALL, pct.c_str());
        drawProgress(tx, py + (lhS - 8) / 2, tw - pw - 10, bookProgress);
        renderer.drawText(F_SMALL, tx + tw - pw, py, pct.c_str());
      } else {
        renderer.drawText(F_SMALL, tx, py, "Toca para seguir leyendo");
      }
    } else {
      renderer.drawText(F_TITLE, SIDE + 16, y + 20, "Ningún libro abierto", true, EpdFontFamily::BOLD);
      renderer.drawText(F_BODY, SIDE + 16, y + 20 + lhT + 6, "Abre uno desde Leer.");
    }
    addTarget(SIDE, y, cw, h, A_BOOK);
    y += h + GAP;
  }

  // (c) Trabajo / Vida tiles.
  {
    const int tileW = (cw - GAP) / 2;
    const int h = 14 + lhS + 4 + renderer.getLineHeight(F_BIG) + 2 + lhS + 12;
    for (int i = 0; i < 2; i++) {
      const int x = SIDE + i * (tileW + GAP);
      const bool f = focused();
      drawCard(x, y, tileW, h, f);
      int ty = y + 14;
      renderer.drawText(F_SMALL, x + 14, ty, i == 0 ? "TRABAJO" : "VIDA");
      ty += lhS + 4;
      std::string big = "–";
      std::string small;
      if (i == 0) {
        if (data.criticalTickets >= 0) {
          big = std::to_string(data.criticalTickets);
          small = data.criticalTickets == 1 ? "ticket crítico" : "tickets críticos";
          if (data.openTickets >= 0) small += " · " + std::to_string(data.openTickets) + " abiertos";
        } else {
          small = "Negentropix sin conectar";
        }
      } else {
        if (data.budgetPct >= 0) {
          big = std::to_string(data.budgetPct) + "%";
          small = "del ingreso";
        } else if (!data.spent.empty()) {
          big = data.spent;
          small = "gastado este mes";
        } else {
          small = "MyLife sin conectar";
        }
      }
      renderer.drawText(F_BIG, x + 14, ty, renderer.truncatedText(F_BIG, big.c_str(), tileW - 28, EpdFontFamily::BOLD).c_str(), true,
                        EpdFontFamily::BOLD);
      ty += renderer.getLineHeight(F_BIG) + 2;
      renderer.drawText(F_SMALL, x + 14, ty, renderer.truncatedText(F_SMALL, small.c_str(), tileW - 28).c_str());
      addTarget(x, y, tileW, h, i == 0 ? A_WORK : A_LIFE);
    }
    y += h + GAP;
  }

  // (d) Pending today.
  if (data.valid && y + 40 < bottom) {
    const int rows = std::max<int>(1, data.pending.size());
    const int rowH = lhB + 10;
    const int h = std::min(bottom - y, 14 + lhS + 6 + rows * rowH + 8);
    const bool f = focused();
    drawCard(SIDE, y, cw, h, f);
    int ty = y + 14;
    renderer.drawText(F_SMALL, SIDE + 16, ty, "PENDIENTE HOY");
    ty += lhS + 6;
    if (data.pending.empty()) {
      renderer.drawText(F_BODY, SIDE + 16, ty, "Nada pendiente.");
    }
    for (const auto& p : data.pending) {
      if (ty + rowH > y + h) break;
      int tagW = 0;
      if (!p.tag.empty()) {
        tagW = renderer.getTextWidth(F_SMALL, p.tag.c_str()) + 12;
        renderer.drawRoundedRect(SIDE + cw - 16 - tagW, ty, tagW, lhS + 4, 1, 4, true);
        renderer.drawText(F_SMALL, SIDE + cw - 16 - tagW + 6, ty + 2, p.tag.c_str());
      }
      renderer.fillRoundedRect(SIDE + 16, ty + lhB / 2 - 3, 6, 6, 3, Color::Black);
      const std::string t = renderer.truncatedText(F_BODY, p.title.c_str(), cw - 48 - tagW - 8);
      renderer.drawText(F_BODY, SIDE + 30, ty, t.c_str());
      ty += rowH;
    }
    addTarget(SIDE, y, cw, h, A_PENDING);
  }
}

void HubActivity::renderLeer(const int width, int y, const int bottom) {
  const int cw = width - 2 * SIDE;
  const int lhS = renderer.getLineHeight(F_SMALL);
  const int lhT = renderer.getLineHeight(F_TITLE);
  y = drawTitle(y, "Leer", "");
  y += 4;
  if (!books.empty()) {
    // Continue card.
    const int h = THUMB_H + 24;
    const bool f = focused();
    drawCard(SIDE, y, cw, h, f);
    const auto& b = books[0];
    drawCover(b, SIDE + 12, y + 12, THUMB_W, THUMB_H);
    const int tx = SIDE + 12 + THUMB_W + 16;
    const int tw = cw - (tx - SIDE) - 16;
    int ty = y + 14;
    renderer.drawText(F_SMALL, tx, ty, "CONTINUAR");
    ty += lhS + 4;
    for (const auto& l : renderer.wrappedText(F_TITLE, b.book.title.c_str(), tw, 2, EpdFontFamily::BOLD)) {
      renderer.drawText(F_TITLE, tx, ty, l.c_str(), true, EpdFontFamily::BOLD);
      ty += lhT;
    }
    if (!b.book.author.empty())
      renderer.drawText(F_BODY, tx, ty + 2, renderer.truncatedText(F_BODY, b.book.author.c_str(), tw).c_str());
    if (bookProgress >= 0) {
      const std::string pct = std::to_string(bookProgress) + "%";
      const int pw = renderer.getTextWidth(F_SMALL, pct.c_str());
      const int py = y + h - 14 - lhS;
      drawProgress(tx, py + (lhS - 8) / 2, tw - pw - 10, bookProgress);
      renderer.drawText(F_SMALL, tx + tw - pw, py, pct.c_str());
    }
    addTarget(SIDE, y, cw, h, A_RECENT);
    y += h + GAP + 4;

    // Recent covers.
    if (books.size() > 1) {
      renderer.drawText(F_SMALL, SIDE, y, "RECIENTES");
      y += lhS + 8;
      const int n = std::min<int>(books.size() - 1, 4);
      const int step = (cw + GAP) / 4;
      for (int i = 0; i < n; i++) {
        const int x = SIDE + i * step;
        const int w = step - GAP;
        const int ch = w * 3 / 2;
        const bool cf = focused();
        drawCover(books[i + 1], x, y, w, ch);
        if (cf) renderer.drawRoundedRect(x - 4, y - 4, w + 8, ch + 8, 3, 6, true);
        addTarget(x, y, w, ch, A_RECENT + i + 1);
        if (i == n - 1) y += ch + GAP + 8;
      }
    }
  } else {
    renderer.drawText(F_BODY, SIDE, y, "Aún no has abierto libros.");
    y += renderer.getLineHeight(F_BODY) + GAP;
  }
  renderList(leerEntries, SIDE - 8, y, cw + 16, 48, bottom);
}

void HubActivity::renderData(const int width, int y, const int bottom) {
  const int cw = width - 2 * SIDE;
  const auto screens = tabScreens();
  const int n = static_cast<int>(screens.size());
  if (page >= n) page = 0;
  const std::string right = n > 1 ? std::to_string(page + 1) + "/" + std::to_string(n) : "";
  y = drawTitle(y, tab == HubTab::Trabajo ? "Trabajo" : "Vida", right);
  y += 6;
  const int lhS = renderer.getLineHeight(F_SMALL);
  if (n == 0) {
    const int h = 120;
    drawCard(SIDE, y, cw, h, false);
    const char* l1 = !paired ? "Empareja el lector en Más" : !data.valid ? "Sin datos aún" : tab == HubTab::Trabajo ? "Conecta Negentropix" : "Conecta MyLife";
    const char* l2 = !paired ? "Así verás aquí tus datos." : !data.valid ? "Se bajan solos con una red Wi-Fi guardada." : "En eink.negentropix.app → Lectores → Conexiones.";
    renderer.drawText(F_TITLE, SIDE + 16, y + 24, l1, true, EpdFontFamily::BOLD);
    for (const auto& l : renderer.wrappedText(F_BODY, l2, cw - 32, 2)) {
      renderer.drawText(F_BODY, SIDE + 16, y + 24 + renderer.getLineHeight(F_TITLE) + 8, l.c_str());
      break;
    }
    addTarget(SIDE, y, cw, h, paired ? A_REFRESH : A_PAIR);
    return;
  }
  const auto& sc = *screens[page];
  const int footer = bottom - lhS - 6;
  const int cardBottom = footer - 10;
  drawCard(SIDE, y, cw, cardBottom - y, false);
  int ty = y + 16;
  renderer.drawText(F_TITLE, SIDE + 16, ty,
                    renderer.truncatedText(F_TITLE, sc.title.c_str(), cw - 32, EpdFontFamily::BOLD).c_str(), true,
                    EpdFontFamily::BOLD);
  ty += renderer.getLineHeight(F_TITLE) + 8;
  renderer.fillRect(SIDE + 16, ty, cw - 32, 1, true);
  ty += 12;
  const int lh = renderer.getLineHeight(F_BODY) + 6;
  for (const auto& line : sc.lines) {
    if (ty + lh > cardBottom - 8) break;
    if (!line.empty()) drawLine(F_BODY, SIDE + 16, ty, cw - 32, line);
    ty += line.empty() ? lh / 2 : lh;
  }
  // Paging: left/right halves of the card.
  addTarget(SIDE, y, cw / 2, cardBottom - y, A_PAGE_PREV, false);
  addTarget(SIDE + cw / 2, y, cw - cw / 2, cardBottom - y, A_PAGE_NEXT, false);

  // Footer: page dots + update time.
  const int dotsW = n * 14;
  for (int i = 0; i < n && n > 1; i++) {
    const int dx = SIDE + i * 14;
    if (i == page) {
      renderer.fillRoundedRect(dx, footer + lhS / 2 - 4, 8, 8, 4, Color::Black);
    } else {
      renderer.drawRoundedRect(dx, footer + lhS / 2 - 4, 8, 8, 1, 4, true);
    }
  }
  std::string foot = einkhome::running() ? "actualizando…" : data.updatedAt.empty() ? "" : "act. " + data.updatedAt;
  if (pendingLaunch >= 0) foot = "un momento…";
  const int fw = renderer.getTextWidth(F_SMALL, foot.c_str());
  renderer.drawText(F_SMALL, SIDE + cw - fw, footer, foot.c_str());
  (void)dotsW;
}

void HubActivity::renderMas(const int width, int y, const int bottom) {
  y = drawTitle(y, "Más", pendingLaunch >= 0 ? "un momento…" : "");
  y += 4;
  renderList(masEntries, SIDE - 8, y, width - 2 * SIDE + 16, 46, bottom);
}

void HubActivity::render(RenderLock&&) {
  const int width = renderer.getScreenWidth();
  const int height = renderer.getScreenHeight();
  targets.clear();
  targetsFocusCount = 0;
  renderer.clearScreen();

  const int top = drawStatus(width);
  const int bottom = height - BAR_H - 10;
  switch (tab) {
    case HubTab::Hoy:
      renderHoy(width, top, bottom);
      break;
    case HubTab::Leer:
      renderLeer(width, top, bottom);
      break;
    case HubTab::Trabajo:
    case HubTab::Vida:
      renderData(width, top, bottom);
      break;
    case HubTab::Mas:
    default:
      renderMas(width, top, bottom);
      break;
  }
  if (focus >= static_cast<int>(targetsFocusCount)) focus = 0;
  drawTabBar(width, height);

  const bool deep = (cleanInitialRefresh && !firstRenderDone) || fullRefreshNext;
  fullRefreshNext = false;
  renderer.displayBuffer(deep ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);

  if (!firstRenderDone) {
    firstRenderDone = true;
    requestUpdate();  // next pass: covers and progress
  } else if (!coversReady) {
    prepareCovers();
    coversReady = true;
    if (!books.empty()) requestUpdate();
  }
}

#endif  // NEGX_HUB_UI
