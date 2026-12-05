#if NEGX_HUB_UI
#include "HubTheme.h"

#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>
#include <string>

#include "CrossPointSettings.h"
#include "components/HeaderBackTapTarget.h"
#include "fontIds.h"
#include "network/EinkHome.h"

namespace hubstyle {
namespace {
constexpr const char* DAYS[] = {"dom", "lun", "mar", "mié", "jue", "vie", "sáb"};
constexpr const char* MONTHS[] = {"ene", "feb", "mar", "abr", "may", "jun", "jul", "ago", "sep", "oct", "nov", "dic"};
}  // namespace

int drawStatusLine(const GfxRenderer& renderer, const int y, const int width) {
  char left[48] = "";
  struct tm now {};
  if (halClock.localTime(now) && now.tm_year > 100) {
    char clock[12] = "";
    halClock.formatTime(clock, sizeof(clock), SETTINGS.clockFormat == 1);
    snprintf(left, sizeof(left), "%s %d %s · %s", DAYS[now.tm_wday % 7], now.tm_mday, MONTHS[now.tm_mon % 12], clock);
  }
  renderer.drawText(SMALL_FONT_ID, SIDE, y, left);

  const int pct = powerManager.getBatteryPercentage();
  const std::string battery = std::to_string(pct) + "%";
  int x = width - SIDE - renderer.getTextWidth(SMALL_FONT_ID, battery.c_str());
  renderer.drawText(SMALL_FONT_ID, x, y, battery.c_str());
  constexpr int BW = 22, BH = 11;
  const int bx = x - BW - 8;
  const int by = y + std::max(0, (renderer.getLineHeight(SMALL_FONT_ID) - BH) / 2);
  renderer.drawRect(bx, by, BW, BH);
  renderer.fillRect(bx + BW, by + 3, 2, BH - 6);
  renderer.fillRect(bx + 2, by + 2, std::clamp(pct, 0, 100) * (BW - 4) / 100, BH - 4);
  x = bx;
  const char* wifi = einkhome::running() ? "sincronizando" : WiFi.status() == WL_CONNECTED ? "Wi-Fi" : "";
  if (wifi[0]) {
    x -= renderer.getTextWidth(SMALL_FONT_ID, wifi) + 12;
    renderer.drawText(SMALL_FONT_ID, x, y, wifi);
  }
  return y + renderer.getLineHeight(SMALL_FONT_ID) + 10;
}

int drawTitle(const GfxRenderer& renderer, const int x, const int y, const int width, const char* title,
              const char* right) {
  int rightW = 0;
  if (right && right[0]) {
    const std::string r = renderer.truncatedText(SMALL_FONT_ID, right, width / 2);
    rightW = renderer.getTextWidth(SMALL_FONT_ID, r.c_str());
    const int ry = y + renderer.getLineHeight(NOTOSANS_18_FONT_ID) - renderer.getLineHeight(SMALL_FONT_ID) - 4;
    renderer.drawText(SMALL_FONT_ID, x + width - rightW, ry, r.c_str());
    rightW += 12;
  }
  if (title && title[0]) {
    const std::string t = renderer.truncatedText(NOTOSANS_18_FONT_ID, title, width - rightW, EpdFontFamily::BOLD);
    renderer.drawText(NOTOSANS_18_FONT_ID, x, y, t.c_str(), true, EpdFontFamily::BOLD);
  }
  return y + renderer.getLineHeight(NOTOSANS_18_FONT_ID) + 4;
}
}  // namespace hubstyle

void HubTheme::drawHeader(const GfxRenderer& renderer, const Rect rect, const char* title, const char* subtitle,
                          const bool backButton) const {
  renderer.fillRect(rect.x, rect.y, rect.width, rect.height, false);
  const int width = renderer.getScreenWidth();
  const int titleY = hubstyle::drawStatusLine(renderer, rect.y + 5, width);
  if (title == nullptr) {
    HeaderBackTapTarget::clear();
    return;
  }
  int x = hubstyle::SIDE;
  if (backButton && gpio.hasTouch()) {
    // "‹" chevron before the title; taps on it are Back (HeaderBackTapTarget).
    const int lh = renderer.getLineHeight(NOTOSANS_18_FONT_ID);
    const int cy = titleY + lh / 2;
    renderer.drawLine(x + 10, cy - 9, x + 2, cy, 3, true);
    renderer.drawLine(x + 2, cy, x + 10, cy + 9, 3, true);
    HeaderBackTapTarget::set(0, titleY - 6, x + 26, lh + 12);
    x += 24;
  } else {
    HeaderBackTapTarget::clear();
  }
  hubstyle::drawTitle(renderer, x, titleY, width - x - hubstyle::SIDE, title, subtitle);
}

#endif  // NEGX_HUB_UI
