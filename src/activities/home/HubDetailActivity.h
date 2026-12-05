#pragma once
#if NEGX_HUB_UI

#include <string>
#include <vector>

#include "activities/Activity.h"
#include "network/EinkHome.h"

/**
 * Detail of one Trabajo item (hub UI): a ticket with its GCI, a task or an
 * event, fetched on open from eink.negentropix.app (GET /api/device/item/...)
 * on the hub's background worker. Text pages with swipe or the side buttons;
 * Back (or the header chevron) returns to the hub as it was.
 */
class HubDetailActivity final : public Activity {
 public:
  HubDetailActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string kind, std::string id)
      : Activity("HubDetail", renderer, mappedInput), kind(std::move(kind)), id(std::move(id)) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class State : uint8_t { Waiting, Loading, Ready, Failed };
  struct Line {
    int font;
    bool bold;
    int indent;
    int gapBefore;
    std::string text;
    std::string value;  // right-aligned (field rows)
  };

  const std::string kind;
  const std::string id;
  State state = State::Waiting;
  std::string error;
  einkhome::Item item;
  std::vector<Line> lines;  // built by render once the item is in
  std::vector<int> pageStarts;
  int page = 0;

  void start();
  void layout(int width);
  const char* headerTitle() const;
};

#endif  // NEGX_HUB_UI
