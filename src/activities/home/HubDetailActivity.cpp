#if NEGX_HUB_UI
#include "HubDetailActivity.h"

#include <GfxRenderer.h>
#include <HalDisplay.h>

#include <algorithm>

#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "components/themes/hub/HubTheme.h"
#include "fontIds.h"

namespace {
constexpr int F_TITLE = UI_12_FONT_ID;
constexpr int F_BODY = UI_10_FONT_ID;
constexpr int F_SMALL = SMALL_FONT_ID;
constexpr int SIDE = hubstyle::SIDE;
}  // namespace

const char* HubDetailActivity::headerTitle() const {
  if (kind == "ticket") return "Ticket";
  if (kind == "task") return "Tarea";
  return "Evento";
}

void HubDetailActivity::onEnter() {
  Activity::onEnter();
  start();
  requestUpdate();
}

void HubDetailActivity::start() {
  // The hub's background refresh may hold the radio; wait for it in loop().
  if (einkhome::running()) {
    state = State::Waiting;
    return;
  }
  if (einkhome::startItem(kind, id)) {
    state = State::Loading;
  } else {
    state = State::Failed;
    error = einkhome::paired() ? "Sin red Wi-Fi guardada o el Wi-Fi está ocupado." : "Empareja el lector en Más.";
  }
}

void HubDetailActivity::loop() {
  if (state == State::Waiting && !einkhome::running()) {
    start();
    requestUpdate();
  }
  if (state == State::Loading) {
    std::string body;
    const int code = einkhome::takeItem(body);
    if (code != 0) {
      RenderLock lock(*this);
      if (code == 200 && einkhome::parseItem(body, item)) {
        state = State::Ready;
        lines.clear();
        page = 0;
      } else {
        state = State::Failed;
        error = code == 404   ? "Ya no existe o no es de tus tenants."
                : code == -4  ? "No se pudo conectar al Wi-Fi."
                : code == -3  ? "No se pudo poner la hora (sin internet)."
                : code < 0    ? "Sin conexión con eink.negentropix.app."
                              : "El servidor respondió " + std::to_string(code) + ".";
      }
      requestUpdate();
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    finish();
    return;
  }
  if (state == State::Failed && mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    start();
    requestUpdate();
    return;
  }
  const auto swipe = mappedInput.wasSwipe();
  const bool down = mappedInput.wasPressed(MappedInputManager::Button::Down) ||
                    mappedInput.wasPressed(MappedInputManager::Button::PageForward) ||
                    mappedInput.wasPressed(MappedInputManager::Button::Right) || swipe == MappedInputManager::SwipeDir::Up ||
                    swipe == MappedInputManager::SwipeDir::Left;
  const bool up = mappedInput.wasPressed(MappedInputManager::Button::Up) ||
                  mappedInput.wasPressed(MappedInputManager::Button::PageBack) ||
                  mappedInput.wasPressed(MappedInputManager::Button::Left) || swipe == MappedInputManager::SwipeDir::Down ||
                  swipe == MappedInputManager::SwipeDir::Right;
  if (down || up) {
    RenderLock lock(*this);
    const int n = static_cast<int>(pageStarts.size());
    const int next = std::clamp(page + (down ? 1 : -1), 0, std::max(n - 1, 0));
    if (next != page) {
      page = next;
      requestUpdate();
    }
  }
}

void HubDetailActivity::layout(const int width) {
  lines.clear();
  const int w = width - 2 * SIDE;
  bool first = true;
  for (const auto& l : renderer.wrappedText(F_TITLE, item.title.c_str(), w, 4, EpdFontFamily::BOLD)) {
    lines.push_back({F_TITLE, true, 0, first ? 4 : 0, l, ""});
    first = false;
  }
  if (!item.subtitle.empty()) lines.push_back({F_SMALL, false, 0, 2, item.subtitle, ""});
  first = true;
  for (const auto& f : item.fields) {
    lines.push_back({F_BODY, false, 0, first ? 14 : 4, f.first, f.second});
    first = false;
  }
  for (const auto& s : item.sections) {
    lines.push_back({F_BODY, true, 0, 18, s.first, ""});
    size_t pos = 0;
    int gap = 6;
    while (pos <= s.second.size()) {
      const size_t nl = s.second.find('\n', pos);
      const std::string para = s.second.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
      pos = nl == std::string::npos ? s.second.size() + 1 : nl + 1;
      if (para.empty()) {
        gap = 10;
        continue;
      }
      // Bullets hang: the wrapped lines line up after the "• ".
      const bool bullet = para.rfind("• ", 0) == 0 || para.rfind("☐ ", 0) == 0 || para.rfind("☑ ", 0) == 0;
      const int indent = bullet ? renderer.getTextWidth(F_BODY, "• ") : 0;
      bool firstLine = true;
      for (const auto& l : renderer.wrappedText(F_BODY, para.c_str(), w - indent, 60)) {
        lines.push_back({F_BODY, false, firstLine ? 0 : indent, firstLine ? gap : 0, l, ""});
        firstLine = false;
      }
      gap = 2;
    }
  }
}

void HubDetailActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int width = renderer.getScreenWidth();
  const int height = renderer.getScreenHeight();
  renderer.clearScreen();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, width, metrics.headerHeight}, headerTitle());
  const int top = metrics.topPadding + metrics.headerHeight + 6;
  const int lhS = renderer.getLineHeight(F_SMALL);
  const int bottom = height - lhS - 20;

  if (state != State::Ready) {
    const char* l1 = state == State::Failed ? "No se pudo cargar" : "Cargando…";
    const std::string l2 = state == State::Failed ? error : "Conectando con eink.negentropix.app";
    renderer.drawText(F_TITLE, SIDE, top + 20, l1, true, EpdFontFamily::BOLD);
    int y = top + 20 + renderer.getLineHeight(F_TITLE) + 8;
    for (const auto& l : renderer.wrappedText(F_BODY, l2.c_str(), width - 2 * SIDE, 4)) {
      renderer.drawText(F_BODY, SIDE, y, l.c_str());
      y += renderer.getLineHeight(F_BODY);
    }
    if (state == State::Failed) renderer.drawText(F_SMALL, SIDE, y + 12, "Confirmar para reintentar · Atrás para volver");
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    return;
  }

  if (lines.empty()) layout(width);
  // Pages: as many whole lines as fit.
  pageStarts.clear();
  {
    int y = top;
    pageStarts.push_back(0);
    for (int i = 0; i < static_cast<int>(lines.size()); i++) {
      const int h = lines[i].gapBefore + renderer.getLineHeight(lines[i].font);
      if (y + h > bottom && i > pageStarts.back()) {
        pageStarts.push_back(i);
        y = top;
      }
      y += (i == pageStarts.back() ? 0 : lines[i].gapBefore) + renderer.getLineHeight(lines[i].font);
    }
  }
  page = std::min(page, static_cast<int>(pageStarts.size()) - 1);
  const int from = pageStarts[page];
  const int to = page + 1 < static_cast<int>(pageStarts.size()) ? pageStarts[page + 1] : static_cast<int>(lines.size());
  int y = top;
  for (int i = from; i < to; i++) {
    const auto& l = lines[i];
    if (i != from) y += l.gapBefore;
    const auto style = l.bold ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
    if (!l.value.empty()) {
      // Field row: label left, value right, a hairline under it.
      const int vw = renderer.getTextWidth(F_BODY, l.value.c_str(), EpdFontFamily::BOLD);
      renderer.drawText(F_SMALL, SIDE, y + 2, l.text.c_str());
      renderer.drawText(F_BODY, width - SIDE - vw, y, l.value.c_str(), true, EpdFontFamily::BOLD);
      renderer.fillRect(SIDE, y + renderer.getLineHeight(F_BODY) + 1, width - 2 * SIDE, 1, true);
    } else {
      renderer.drawText(l.font, SIDE + l.indent, y, l.text.c_str(), true, style);
    }
    y += renderer.getLineHeight(l.font);
  }
  if (pageStarts.size() > 1) {
    const std::string p = std::to_string(page + 1) + "/" + std::to_string(pageStarts.size());
    renderer.drawText(F_SMALL, width - SIDE - renderer.getTextWidth(F_SMALL, p.c_str()), height - lhS - 10, p.c_str());
    if (page + 1 < static_cast<int>(pageStarts.size())) renderer.drawText(F_SMALL, SIDE, height - lhS - 10, "Desliza hacia arriba para seguir");
  }
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

#endif  // NEGX_HUB_UI
