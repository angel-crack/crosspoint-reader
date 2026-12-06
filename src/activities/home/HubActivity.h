#pragma once
#if NEGX_HUB_UI

#include <string>
#include <vector>

#include "activities/ActivityManager.h"
#include "RecentBooksStore.h"
#include "activities/Activity.h"
#include "network/EinkHome.h"

enum class HubTab : uint8_t { Hoy, Leer, Trabajo, Vida, Mas, Count };

/**
 * Hub start screen of the X4 Pro eink build (-DNEGX_HUB_UI=1): five tabs on
 * a bottom bar (Hoy · Leer · Trabajo · Vida · Más) in place of Home. Hoy and
 * the Trabajo / Vida tabs draw eink.negentropix.app data cached on the SD card
 * (network/EinkHome); entries open the existing activities. The reader itself
 * is unchanged.
 *
 * Input: tap a tab or a card; Left/Right change tab; Up/Down move the focus (or
 * page in Trabajo/Vida); Confirm opens it; Back and the Home key go to Hoy.
 */
class HubActivity final : public Activity {
 public:
  HubActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, HubTab tab, bool cleanInitialRefresh)
      : Activity("Home", renderer, mappedInput), tab(tab), cleanInitialRefresh(cleanInitialRefresh) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isHomeActivity() const override { return true; }

  // The tab goHome() opens: the one asked for (Home key: Hoy), else the last
  // one shown (kept across the heap-defrag reboot after WiFi screens).
  static HubTab tabForHome(HomeMenuItem item);
  static void requestTab(HubTab t);
  // Setting "Al encender": true = resume the last book on wake, false = Hoy.
  static bool resumeBookOnBoot();
  // Serial CMD:GOTO <name> (bench screenshots): hoy, leer, trabajo, vida, mas,
  // ajustes, sistema, controles, wifi, biblioteca, archivos, luz, transferir.
  static void benchGoto(const char* name);

 private:
  struct Target {
    int x, y, w, h;
    int action;
    bool focusable;
  };
  struct BookInfo {
    RecentBook book;
    std::string thumbPath;  // the THUMB_H thumbnail BMP (may not exist yet)
  };
  struct Entry {
    std::string label;
    std::string value;
    int action;
  };

  HubTab tab;
  const bool cleanInitialRefresh;
  bool firstRenderDone = false;
  bool coversReady = false;
  int bookProgress = -1;
  int localReadMinutes = 0;  // today, this reader (network/ReadingLog)
  int focus = 0;
  int page = 0;  // Trabajo / Vida
  int tabChanges = 0;
  bool fullRefreshNext = false;
  bool paired = false;
  bool sleepOn = false;
  unsigned sleepMinutes = 0;
  bool bootBook = false;
  bool hasOpds = false;
  bool hasPlugins = false;
  int pendingLaunch = -1;  // a WiFi screen waiting for the background refresh to end
  int lastMinute = -1;
  unsigned long nextRefreshCheck = 0;

  einkhome::Data data;
  // Trabajo / Vida as typed blocks (0 = trabajo, 1 = vida), cached on the SD card.
  einkhome::TabData tabData[2];
  std::string tenantFilter;  // Trabajo: "" = all tenants
  int tabPage = 0;
  int renderedTabPage = -1;  // the page itemRefs belong to
  std::vector<int> tabPageStarts;  // first piece of each page; written by render
  struct ItemRef {
    std::string kind, id;
  };
  std::vector<ItemRef> itemRefs;  // tap targets of the shown page; written by render
  struct Piece {
    uint8_t kind;
    int16_t sec;
    const einkhome::Block* b;
    const einkhome::Block* b2;  // metric pair
    const einkhome::Row* r;
    bool lastInBlock;
    int h;
  };
  std::vector<Piece> pieces;  // render only
  std::vector<BookInfo> books;
  std::vector<Entry> leerEntries;
  std::vector<Entry> masEntries;
  std::vector<Target> targets;  // written by render (under the render lock), read by loop

  void setTab(HubTab t);
  void buildEntries();
  void activate(int action);
  void launch(int action);
  bool prepareCovers();
  std::vector<const einkhome::TabScreen*> tabScreens() const;

  // Drawing (render task)
  int drawStatus(int width) const;
  int drawTitle(int y, const char* title, const std::string& right) const;
  void drawTabBar(int width, int height) const;
  void drawTabIcon(HubTab t, int cx, int cy, bool ink) const;
  void drawCard(int x, int y, int w, int h, bool focused) const;
  void drawCover(const BookInfo& b, int x, int y, int w, int h) const;
  void drawProgress(int x, int y, int w, int pct) const;
  void drawLine(int fontId, int x, int y, int width, const std::string& line) const;
  void addTarget(int x, int y, int w, int h, int action, bool focusable = true);
  bool focused() const { return static_cast<int>(targetsFocusCount) == focus; }
  void renderHoy(int width, int top, int bottom);
  void renderLeer(int width, int top, int bottom);
  void renderData(int width, int top, int bottom);
  void loadTabs(int which);
  bool blockVisible(const std::string& tenantId) const;
  void buildPieces(const einkhome::TabData& d);
  int layoutPage(const einkhome::TabData& d, int start, int top, int bottom, int width, bool draw);
  void drawPiece(const einkhome::TabData& d, const Piece& p, int x, int y, int w);
  int sectionHeaderH() const;
  void drawSectionHeader(const einkhome::Section& s, int x, int y, int w, bool cont);
  void renderTab(int width, int top, int bottom);
  void renderMas(int width, int top, int bottom);
  void renderList(const std::vector<Entry>& entries, int x, int y, int width, int rowH, int bottom);
  mutable size_t targetsFocusCount = 0;
};

#endif  // NEGX_HUB_UI
