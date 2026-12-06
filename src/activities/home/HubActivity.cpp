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
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "CrossPointSettings.h"
#include "HapticFeedback.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "activities/home/HubDetailActivity.h"
#include "activities/network/EinkActivity.h"
#include "activities/util/FrontlightPanelActivity.h"
#include "components/UITheme.h"
#include "components/themes/hub/HubTheme.h"
#include "fontIds.h"
#include "network/EinkSleep.h"
#include "network/ReadingLog.h"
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
  A_FILTER = 400,  // + tenant index (0 = all)
  A_ITEM = 500,    // + itemRefs index
};

enum : uint8_t { P_HEAD, P_EVENT, P_ROW, P_METRIC, P_PROGRESS, P_TEXT };
constexpr int CARD_PAD = 16;  // inside a section card
constexpr int CARD_END = 8;   // under the last piece of a card

// The tab survives the silent reboot that WiFi screens do on exit (RTC_NOINIT
// keeps it through a software reset; a cold boot or wake lands on Hoy).
constexpr uint32_t TAB_MAGIC = 0x48554254;  // "HUBT"
RTC_NOINIT_ATTR uint32_t savedTabMagic;
RTC_NOINIT_ATTR uint8_t savedTab;
bool ramTabValid = false;
HubTab ramTab = HubTab::Hoy;
int requestedTab = -1;
int benchAction = -1;  // CMD:GOTO: an action to run once the hub has drawn (-2: first ticket)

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

void HubActivity::benchGoto(const char* name) {
  static constexpr const char* TABS[] = {"hoy", "leer", "trabajo", "vida", "mas"};
  for (int i = 0; i < static_cast<int>(HubTab::Count); i++) {
    if (strcmp(name, TABS[i]) == 0) {
      requestTab(static_cast<HubTab>(i));
      activityManager.goHome();
      return;
    }
  }
  if (strcmp(name, "nobt") == 0 || strcmp(name, "bt") == 0) {  // WiFi-only comparison, until reboot
    einksleep::benchNoBt = name[0] == 'n';
    return;
  }
  if (strcmp(name, "nowifi") == 0 || strcmp(name, "wifi") == 0) {  // Unsync test, until reboot
    einksleep::benchNoWifi = name[0] == 'n';
    return;
  }
  if (strcmp(name, "sync") == 0) {  // a forced sync from Hoy (Bluetooth, then WiFi)
    benchAction = A_REFRESH;
    requestTab(HubTab::Hoy);
    activityManager.goHome();
    return;
  }
  if (strncmp(name, "filtro", 6) == 0 || strcmp(name, "ticket") == 0) {
    benchAction = name[0] == 't' ? -2 : A_FILTER + atoi(name + 6);
    requestTab(HubTab::Trabajo);
    activityManager.goHome();
    return;
  }
  if (strcmp(name, "ajustes") == 0) activityManager.goToSettings();
  else if (strcmp(name, "sistema") == 0) activityManager.goToSettings(SettingsSection::General);
  else if (strcmp(name, "controles") == 0) activityManager.goToSettings(SettingsSection::Controls);
  else if (strcmp(name, "wifi") == 0) activityManager.goToSettings(SettingsSection::Network);
  else if (strcmp(name, "biblioteca") == 0) activityManager.goToLibrary();
  else if (strcmp(name, "archivos") == 0) activityManager.goToFileBrowser();
  else if (strcmp(name, "transferir") == 0) activityManager.goToFileTransfer();
  else if (strcmp(name, "luz") == 0) {
    extern GfxRenderer renderer;
    extern MappedInputManager mappedInputManager;
    activityManager.pushActivity(std::make_unique<FrontlightPanelActivity>(renderer, mappedInputManager));
  }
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
  loadTabs(3);
  localReadMinutes = readinglog::today().minutes;
  {
    Preferences prefs;
    if (prefs.begin("hub", true)) {
      tenantFilter = prefs.getString("tenant", "").c_str();
      prefs.end();
    }
  }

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

void HubActivity::loadTabs(const int which) {
  for (int i = 0; i < 2; i++) {
    if (!(which & (1 << i))) continue;
    std::string body;
    einkhome::TabData d;
    if (einkhome::loadTab(i, body) && einkhome::parseTab(body, d)) tabData[i] = std::move(d);
  }
}

void HubActivity::setTab(const HubTab t) {
  if (t == tab) return;
  tab = t;
  focus = 0;
  page = 0;
  tabPage = 0;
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
  if (const int took = einkhome::take(data)) {
    if (took & (einkhome::TOOK_TRABAJO | einkhome::TOOK_VIDA)) {
      RenderLock lock(*this);
      loadTabs((took & einkhome::TOOK_TRABAJO ? 1 : 0) | (took & einkhome::TOOK_VIDA ? 2 : 0));
      tabPage = 0;
    }
    requestUpdate();
  }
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

  if (benchAction != -1 && firstRenderDone && (renderedTabPage == tabPage || benchAction == A_REFRESH)) {
    int a = benchAction;
    benchAction = -1;
    if (a == -2) {
      RenderLock lock(*this);
      a = -1;
      for (size_t i = 0; i < itemRefs.size(); i++) {
        if (itemRefs[i].kind == "ticket") {
          a = A_ITEM + static_cast<int>(i);
          break;
        }
      }
      if (a < 0 && tabPage + 1 < static_cast<int>(tabPageStarts.size())) {
        tabPage++;  // tickets further down: look on the next page
        benchAction = -2;
        requestUpdate();
        return;
      }
    }
    if (a >= 0) activate(a);
    return;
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
      const int which = tab == HubTab::Trabajo ? 0 : 1;
      if (tabData[which].valid) {
        RenderLock lock(*this);
        const int n = static_cast<int>(tabPageStarts.size());
        const int next = std::clamp(tabPage + (action == A_PAGE_NEXT ? 1 : -1), 0, std::max(n - 1, 0));
        if (next != tabPage) {
          tabPage = next;
          requestUpdate();
        }
        return;
      }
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
  if (action >= A_FILTER && action < A_ITEM) {
    const auto& tenants = tabData[0].tenants;
    const int i = action - A_FILTER;
    tenantFilter = i == 0 || i > static_cast<int>(tenants.size()) ? "" : tenants[i - 1].id;
    Preferences prefs;
    if (prefs.begin("hub", false)) {
      prefs.putString("tenant", tenantFilter.c_str());
      prefs.end();
    }
    tabPage = 0;
    requestUpdate();
    return;
  }
  if (action >= A_ITEM) {
    ItemRef ref;
    {
      RenderLock lock(*this);
      const size_t i = action - A_ITEM;
      if (i >= itemRefs.size()) return;
      ref = itemRefs[i];
    }
    activityManager.pushActivity(std::make_unique<HubDetailActivity>(renderer, mappedInput, ref.kind, ref.id));
    return;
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

// Generates at most one missing thumbnail per call; returns true when one was
// tried (the caller repaints and calls again).
bool HubActivity::prepareCovers() {
  if (!books.empty() && bookProgress < 0) bookProgress = loadBookProgress(books[0].book.path);
  for (auto& bi : books) {
    if (bi.thumbPath.empty() || Storage.exists(bi.thumbPath.c_str())) continue;
    // The generator writes to the book's own cache path, which can differ from the
    // recent-books coverBmpPath: use what it wrote, or give up on this cover, so a
    // missing file is never retried on every repaint.
    std::string made;
    if (FsHelpers::hasReflowableBookExtension(bi.book.path)) {
      auto epub = makeUniqueNoThrow<Epub>(bi.book.path, "/.crosspoint");
      if (epub && epub->generateThumbBmpFromSource(THUMB_H)) made = epub->getThumbBmpPath(THUMB_H);
    } else if (FsHelpers::hasXtcExtension(bi.book.path)) {
      auto xtc = makeUniqueNoThrow<Xtc>(bi.book.path, "/.crosspoint");
      if (xtc && xtc->load() && xtc->generateThumbBmp(THUMB_H)) made = xtc->getThumbBmpPath(THUMB_H);
    }
    if (!Storage.exists(bi.thumbPath.c_str())) {
      bi.thumbPath = !made.empty() && Storage.exists(made.c_str()) ? made : "";
    }
    return true;
  }
  return false;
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
  if (firstRenderDone && !b.thumbPath.empty()) {
    HalFile file;
    if (Storage.openFileForRead("HUB", b.thumbPath, file)) {
      Bitmap bmp(file);
      if (bmp.parseHeaders() == BmpReaderError::Ok && bmp.getWidth() > 0 && bmp.getHeight() > 0) {
        drawn = GUI.drawCoverThumbFill(renderer, bmp, Rect{x, y, w, h});
      }
      file.close();
    }
  }
  if (!drawn) {
    // No thumbnail (yet, or the book has no cover): the title on a plain card.
    renderer.fillRect(x, y, w, h, false);
    renderer.fillRect(x + 4, y + 4, 3, h - 8, true);  // spine
    const int tx = x + 12;
    const int tw = w - 18;
    int ty = y + 10;
    const int lh = renderer.getLineHeight(F_SMALL);
    const int maxLines = std::max(1, (h - 20) / lh - (b.book.author.empty() ? 0 : 1));
    for (const auto& l : renderer.wrappedText(F_SMALL, b.book.title.c_str(), tw, maxLines, EpdFontFamily::BOLD)) {
      renderer.drawText(F_SMALL, tx, ty, l.c_str(), true, EpdFontFamily::BOLD);
      ty += lh;
    }
    if (!b.book.author.empty() && ty + lh <= y + h - 6) {
      renderer.drawText(F_SMALL, tx, y + h - 8 - lh, renderer.truncatedText(F_SMALL, b.book.author.c_str(), tw).c_str());
    }
  }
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

int HubActivity::drawStatus(const int width) const { return hubstyle::drawStatusLine(renderer, 10, width); }

int HubActivity::drawTitle(const int y, const char* title, const std::string& right) const {
  return hubstyle::drawTitle(renderer, SIDE, y, renderer.getScreenWidth() - 2 * SIDE, title, right.c_str());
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
  // Sync status (phone over Bluetooth, else WiFi, else unsynced) in place of "actualizado".
  const std::string right = einkhome::running() ? "sincronizando…" : einkhome::paired() ? einkhome::syncLabel() : "";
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
      // Today's reading (habit "Leer N min"): this reader's own count until the server's catches up.
      std::string label = "LEYENDO";
      const int mins = std::max(localReadMinutes, data.readingMinutes);
      if (mins > 0 || data.readingMinutes >= 0) {
        label += " · HOY " + std::to_string(mins) + "/" + std::to_string(data.readingGoal) + " MIN";
        if (data.readingStreak > 1) label += " · RACHA " + std::to_string(data.readingStreak);
      }
      renderer.drawText(F_SMALL, tx, ty, renderer.truncatedText(F_SMALL, label.c_str(), tw).c_str());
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
  std::string foot = einkhome::running() ? "sincronizando…" : einkhome::paired() ? einkhome::syncLabel() : "";
  if (pendingLaunch >= 0) foot = "un momento…";
  const int fw = renderer.getTextWidth(F_SMALL, foot.c_str());
  renderer.drawText(F_SMALL, SIDE + cw - fw, footer, foot.c_str());
  (void)dotsW;
}

// --- Trabajo / Vida as typed blocks -------------------------------------------------------------

bool HubActivity::blockVisible(const std::string& tenantId) const {
  return tab != HubTab::Trabajo || tenantFilter.empty() || tenantId.empty() || tenantId == tenantFilter;
}

void HubActivity::buildPieces(const einkhome::TabData& d) {
  pieces.clear();
  const int lhS = renderer.getLineHeight(F_SMALL);
  const int lhB = renderer.getLineHeight(F_BODY);
  const int lhBig = renderer.getLineHeight(F_BIG);
  for (int si = 0; si < static_cast<int>(d.sections.size()); si++) {
    const auto& sec = d.sections[si];
    const auto sec16 = static_cast<int16_t>(si);
    pieces.push_back({P_HEAD, sec16, nullptr, nullptr, nullptr, false, sectionHeaderH()});
    const size_t before = pieces.size();
    if (sec.error.empty()) {
      for (size_t bi = 0; bi < sec.blocks.size(); bi++) {
        const auto& b = sec.blocks[bi];
        switch (b.type) {
          case einkhome::BlockType::Event:
            if (blockVisible(b.tenantId)) pieces.push_back({P_EVENT, sec16, &b, nullptr, nullptr, true, 10 + lhB + 2 + lhS + 10});
            break;
          case einkhome::BlockType::List: {
            const einkhome::Row* last = nullptr;
            for (const auto& r : b.rows)
              if (blockVisible(r.tenantId)) last = &r;
            for (const auto& r : b.rows) {
              if (blockVisible(r.tenantId)) pieces.push_back({P_ROW, sec16, &b, nullptr, &r, &r == last, lhB + 18});
            }
            break;
          }
          case einkhome::BlockType::Metric: {
            const einkhome::Block* pair = nullptr;
            if (bi + 1 < sec.blocks.size() && sec.blocks[bi + 1].type == einkhome::BlockType::Metric) pair = &sec.blocks[++bi];
            const bool sub = !b.sub.empty() || (pair && !pair->sub.empty());
            pieces.push_back({P_METRIC, sec16, &b, pair, nullptr, true, 8 + lhS + 2 + lhBig + (sub ? 2 + lhS : 0) + 8});
            break;
          }
          case einkhome::BlockType::Progress:
            if (blockVisible(b.tenantId))
              pieces.push_back({P_PROGRESS, sec16, &b, nullptr, nullptr, true, 8 + lhB + 6 + 8 + (b.sub.empty() ? 0 : 4 + lhS) + 8});
            break;
        }
      }
    }
    if (pieces.size() == before) pieces.push_back({P_TEXT, sec16, nullptr, nullptr, nullptr, true, lhB + 18});
  }
}

int HubActivity::sectionHeaderH() const { return 14 + renderer.getLineHeight(F_TITLE) + 8; }

void HubActivity::drawSectionHeader(const einkhome::Section& s, const int x, const int y, const int w, const bool cont) {
  // Count what is shown: rows and events after the tenant filter.
  int count = 0;
  bool counted = false;
  for (const auto& b : s.blocks) {
    if (b.type == einkhome::BlockType::Event) {
      counted = true;
      count += blockVisible(b.tenantId);
    } else if (b.type == einkhome::BlockType::List && s.id != "categories" && s.id != "balances" && s.id != "recent") {
      counted = true;
      for (const auto& r : b.rows) count += blockVisible(r.tenantId);
    }
  }
  const std::string right = cont ? "continúa" : counted && count > 0 ? std::to_string(count) : "";
  const int rw = right.empty() ? 0 : renderer.getTextWidth(F_SMALL, right.c_str()) + 12;
  const std::string title = renderer.truncatedText(F_TITLE, s.title.c_str(), w - 2 * CARD_PAD - rw, EpdFontFamily::BOLD);
  renderer.drawText(F_TITLE, x + CARD_PAD, y + 14, title.c_str(), true, EpdFontFamily::BOLD);
  if (rw) {
    renderer.drawText(F_SMALL, x + w - CARD_PAD - rw + 12, y + 14 + (renderer.getLineHeight(F_TITLE) - renderer.getLineHeight(F_SMALL)) / 2,
                      right.c_str());
  }
}

void HubActivity::drawPiece(const einkhome::TabData& d, const Piece& p, const int x, const int y, const int w) {
  const int lhS = renderer.getLineHeight(F_SMALL);
  const int lhB = renderer.getLineHeight(F_BODY);
  const int ix = x + CARD_PAD;
  const int iw = w - 2 * CARD_PAD;
  auto itemTarget = [&](const std::string& kind, const std::string& id, const int ty, const int th) {
    if (kind.empty() || id.empty() || itemRefs.size() >= 400) return;
    addTarget(x, ty, w, th, A_ITEM + static_cast<int>(itemRefs.size()));
    itemRefs.push_back({kind, id});
  };
  switch (p.kind) {
    case P_HEAD:
      drawSectionHeader(d.sections[p.sec], x, y, w, false);
      break;
    case P_TEXT: {
      const auto& sec = d.sections[p.sec];
      const std::string t = sec.error.empty() ? sec.empty : "No se pudo actualizar: " + sec.error;
      renderer.drawText(F_BODY, ix, y + 8, renderer.truncatedText(F_BODY, t.c_str(), iw).c_str());
      break;
    }
    case P_EVENT: {
      const auto& b = *p.b;
      constexpr int TIME_W = 64;
      const bool allDay = b.time.empty();
      renderer.drawText(F_BODY, ix, y + 10, allDay ? "Todo" : b.time.c_str(), true, EpdFontFamily::BOLD);
      const std::string under = allDay ? "el día" : b.end;
      if (!under.empty()) renderer.drawText(F_SMALL, ix, y + 10 + lhB + 2, under.c_str());
      const int tx = ix + TIME_W;
      renderer.drawText(F_BODY, tx, y + 10, renderer.truncatedText(F_BODY, b.title.c_str(), iw - TIME_W, EpdFontFamily::BOLD).c_str(), true,
                        EpdFontFamily::BOLD);
      std::string meta = b.tenant;
      if (!b.location.empty()) meta += (meta.empty() ? "" : " · ") + b.location;
      if (!meta.empty()) renderer.drawText(F_SMALL, tx, y + 10 + lhB + 2, renderer.truncatedText(F_SMALL, meta.c_str(), iw - TIME_W).c_str());
      if (!p.lastInBlock) renderer.fillRect(ix, y + p.h - 1, iw, 1, true);
      itemTarget("event", b.id, y, p.h);
      break;
    }
    case P_ROW: {
      const auto& r = *p.r;
      const int ty = y + 9;
      // Value: right-aligned, never wrapped.
      const int vw = renderer.getTextWidth(F_BODY, r.value.c_str(), EpdFontFamily::BOLD);
      if (!r.value.empty()) renderer.drawText(F_BODY, ix + iw - vw, ty, r.value.c_str(), true, EpdFontFamily::BOLD);
      int right = ix + iw - vw - (r.value.empty() ? 0 : 10);
      int left = ix;
      if (!r.badge.empty()) {
        const int bw = renderer.getTextWidth(F_SMALL, r.badge.c_str()) + 12;
        const int bh = lhS + 4;
        const int by = ty + (lhB - bh) / 2;
        // Tickets lead with their severity (S1 filled); other badges sit by the value.
        const bool lead = r.kind == "ticket";
        const int bx = lead ? ix : right - bw;
        const bool solid = lead && r.badge == "S1";
        if (solid) {
          renderer.fillRoundedRect(bx, by, bw, bh, 4, Color::Black);
        } else {
          renderer.drawRoundedRect(bx, by, bw, bh, 1, 4, true);
        }
        renderer.drawText(F_SMALL, bx + 6, by + 2, r.badge.c_str(), !solid);
        if (lead) {
          left = ix + bw + 8;
        } else {
          right -= bw + 8;
        }
      }
      renderer.drawText(F_BODY, left, ty, renderer.truncatedText(F_BODY, r.label.c_str(), std::max(right - left, 20)).c_str());
      if (!p.lastInBlock) renderer.fillRect(ix, y + p.h - 1, iw, 1, true);
      itemTarget(r.kind, r.id, y, p.h);
      break;
    }
    case P_METRIC: {
      const einkhome::Block* ms[2] = {p.b, p.b2};
      const int cols = p.b2 ? 2 : 1;
      const int colW = (iw - (cols - 1) * GAP) / cols;
      for (int i = 0; i < cols; i++) {
        const auto& m = *ms[i];
        const int mx = ix + i * (colW + GAP);
        int my = y + 8;
        renderer.drawText(F_SMALL, mx, my, renderer.truncatedText(F_SMALL, m.label.c_str(), colW).c_str());
        my += lhS + 2;
        renderer.drawText(F_BIG, mx, my, renderer.truncatedText(F_BIG, m.value.c_str(), colW, EpdFontFamily::BOLD).c_str(), true,
                          EpdFontFamily::BOLD);
        my += renderer.getLineHeight(F_BIG) + 2;
        if (!m.sub.empty()) renderer.drawText(F_SMALL, mx, my, renderer.truncatedText(F_SMALL, m.sub.c_str(), colW).c_str());
      }
      break;
    }
    case P_PROGRESS: {
      const auto& b = *p.b;
      int py = y + 8;
      const std::string pct = std::to_string(b.pct) + "%";
      const int pw = renderer.getTextWidth(F_BODY, pct.c_str(), EpdFontFamily::BOLD);
      renderer.drawText(F_BODY, ix + iw - pw, py, pct.c_str(), true, EpdFontFamily::BOLD);
      renderer.drawText(F_BODY, ix, py, renderer.truncatedText(F_BODY, b.label.c_str(), iw - pw - 12).c_str());
      py += lhB + 6;
      drawProgress(ix, py, iw, b.pct);
      py += 8 + 4;
      if (!b.sub.empty()) renderer.drawText(F_SMALL, ix, py, renderer.truncatedText(F_SMALL, b.sub.c_str(), iw).c_str());
      break;
    }
    default:
      break;
  }
}

// Places pieces from `start` while they fit; draws them when asked. Returns
// the index after the last placed piece.
int HubActivity::layoutPage(const einkhome::TabData& d, const int start, const int top, const int bottom, const int width,
                            const bool draw) {
  const int cw = width - 2 * SIDE;
  int y = top;
  int sec = -1;
  int cardTop = 0;
  int i = start;
  const int n = static_cast<int>(pieces.size());
  auto closeCard = [&]() {
    if (sec >= 0 && draw) drawCard(SIDE, cardTop, cw, y + CARD_END - cardTop, false);
    if (sec >= 0) y += CARD_END + GAP;
  };
  for (; i < n; i++) {
    const auto& p = pieces[i];
    const bool newSec = p.sec != sec;
    const int headH = newSec && p.kind != P_HEAD ? sectionHeaderH() : 0;
    const int need = (newSec && sec >= 0 ? CARD_END + GAP : 0) + headH + p.h + CARD_END;
    // A header never ends a page alone.
    const int withNext = p.kind == P_HEAD && i + 1 < n ? pieces[i + 1].h : 0;
    if (i > start && y + need + withNext > bottom) break;
    if (newSec) {
      closeCard();
      sec = p.sec;
      cardTop = y;
      if (p.kind != P_HEAD) {
        if (draw) drawSectionHeader(d.sections[sec], SIDE, y, cw, true);
        y += headH;
      }
    }
    if (draw) drawPiece(d, p, SIDE, y, cw);
    y += p.h;
  }
  closeCard();
  return i;
}

void HubActivity::renderTab(const int width, int y, const int bottom) {
  const bool trabajo = tab == HubTab::Trabajo;
  const auto& d = tabData[trabajo ? 0 : 1];
  const int cw = width - 2 * SIDE;
  const int lhS = renderer.getLineHeight(F_SMALL);
  itemRefs.clear();

  if (trabajo && d.tenants.size() > 1) {
    bool known = tenantFilter.empty();
    for (const auto& t : d.tenants) known |= t.id == tenantFilter;
    if (!known) tenantFilter.clear();
  }
  buildPieces(d);

  std::string right = einkhome::running() ? "sincronizando…" : einkhome::paired() ? einkhome::syncLabel() : "";
  if (pendingLaunch >= 0) right = "un momento…";
  y = drawTitle(y, trabajo ? "Trabajo" : "Vida", right);

  // Tenant filter pills (Trabajo, more than one tenant).
  if (trabajo && d.tenants.size() > 1) {
    y += 2;
    int px = SIDE;
    const int ph = lhS + 14;
    for (int i = 0; i <= static_cast<int>(d.tenants.size()); i++) {
      const std::string label = i == 0 ? "Todos" : d.tenants[i - 1].shortName;
      const bool on = i == 0 ? tenantFilter.empty() : d.tenants[i - 1].id == tenantFilter;
      const int pw = renderer.getTextWidth(F_SMALL, label.c_str()) + 28;
      if (px + pw > SIDE + cw) break;
      if (on) {
        renderer.fillRoundedRect(px, y, pw, ph, ph / 2, Color::Black);
      } else {
        renderer.drawRoundedRect(px, y, pw, ph, 1, ph / 2, true);
      }
      renderer.drawText(F_SMALL, px + 14, y + 7, label.c_str(), !on);
      addTarget(px, y - 4, pw, ph + 8, A_FILTER + i, false);
      px += pw + 8;
    }
    y += ph;
  }
  const int contentTop = y + 10;

  // Pages, measured with the same layout the drawing uses.
  const int footer = bottom - lhS;
  const int pagesBottom = footer - 8;
  tabPageStarts.clear();
  for (int s = 0; s < static_cast<int>(pieces.size());) {
    tabPageStarts.push_back(s);
    const int next = layoutPage(d, s, contentTop, pagesBottom, width, false);
    s = next > s ? next : s + 1;
  }
  if (tabPageStarts.empty()) tabPageStarts.push_back(0);
  tabPage = std::clamp(tabPage, 0, static_cast<int>(tabPageStarts.size()) - 1);
  const int nPages = static_cast<int>(tabPageStarts.size());

  if (!d.notice.empty() && pieces.empty()) {
    renderer.drawText(F_BODY, SIDE, contentTop, renderer.truncatedText(F_BODY, d.notice.c_str(), cw).c_str());
  }
  layoutPage(d, tabPageStarts[tabPage], contentTop, pagesBottom, width, true);
  renderedTabPage = tabPage;

  // Footer: page and how to move.
  if (nPages > 1) {
    const std::string pg = std::to_string(tabPage + 1) + "/" + std::to_string(nPages);
    const int pw = renderer.getTextWidth(F_SMALL, pg.c_str());
    renderer.drawText(F_SMALL, SIDE + cw - pw, footer, pg.c_str());
    for (int i = 0; i < nPages && i < 12; i++) {
      const int dx = SIDE + i * 14;
      if (i == tabPage) {
        renderer.fillRoundedRect(dx, footer + lhS / 2 - 4, 8, 8, 4, Color::Black);
      } else {
        renderer.drawRoundedRect(dx, footer + lhS / 2 - 4, 8, 8, 1, 4, true);
      }
    }
  } else if (!d.notice.empty() && !pieces.empty()) {
    renderer.drawText(F_SMALL, SIDE, footer, renderer.truncatedText(F_SMALL, d.notice.c_str(), cw).c_str());
  }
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
      if (tabData[tab == HubTab::Trabajo ? 0 : 1].valid) {
        renderTab(width, top, bottom);
      } else {
        renderData(width, top, bottom);  // older server: plain-text screens
      }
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
    // One cover per pass so a slow EPUB never holds the screen; repaint after each.
    const bool tried = prepareCovers();
    coversReady = !tried;
    if (tried || bookProgress >= 0) {
      if (tab == HubTab::Hoy || tab == HubTab::Leer) requestUpdate();
    }
  }
}

#endif  // NEGX_HUB_UI
