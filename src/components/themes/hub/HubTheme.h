#pragma once
#if NEGX_HUB_UI

#include <string>

#include "components/themes/roundedraff/RoundedRaffTheme.h"

class GfxRenderer;

// Hub look for every screen of the X4 Pro hub build (-DNEGX_HUB_UI=1): the
// same status line, big left-aligned title, 1 px rounded cards and list rows
// as the hub tabs (HubActivity). Rounded button hints and text fields come
// from RoundedRaff.
namespace HubMetrics {
constexpr ThemeMetrics values = {.batteryWidth = 15,
                                 .batteryHeight = 12,
                                 .topPadding = 5,
                                 .batteryBarHeight = 24,
                                 .headerHeight = 84,
                                 .verticalSpacing = 10,
                                 .previewPadding = 12,
                                 .previewHeightPercent = 30,
                                 .contentSidePadding = 20,
                                 .listRowHeight = 46,
                                 .listWithSubtitleRowHeight = 64,
                                 .listRowGap = 2,
                                 .listRowRadius = 8,
                                 .listInset = 12,
                                 .listSidePadding = 14,
                                 .listSelectionStyle = 0,  // invert fill (black card)
                                 .listScrollWidth = 4,
                                 .listScrollSide = 0,
                                 .listTitleBold = false,
                                 .headerSidePadding = 20,
                                 .headerUnderlineSize = 0,
                                 .headerTitleAlign = 0,  // left
                                 .headerBatterySide = 0,
                                 .headerShowsClock = false,
                                 .menuRowHeight = 46,  // not authoritative: getMenuRowHeight() derives the drawn height
                                 .menuSpacing = 4,
                                 .tabSpacing = 10,
                                 .tabBarHeight = 50,
                                 .tabPillFullSlot = true,
                                 .scrollBarWidth = 4,
                                 .scrollBarRightOffset = 5,
                                 .homeTopPadding = 64,
                                 .homeCoverHeight = 300,
                                 .homeCoverTileHeight = 341,
                                 .homeRecentBooksCount = 1,
                                 .homeContinueReadingInMenu = true,
                                 .homeMenuTopOffset = 20,
                                 .buttonHintsHeight = 40,
                                 .sideButtonHintsWidth = 30,
                                 .progressBarHeight = 16,
                                 .progressBarMarginTop = 1,
                                 .statusBarHorizontalMargin = 5,
                                 .statusBarVerticalMargin = 19,
                                 .keyboardKeyHeight = 56,
                                 .keyboardKeySpacing = 10,
                                 .keyboardCenteredText = false,
                                 .keyboardVerticalOffset = 0,
                                 .keyboardTextFieldWidthPercent = 85,
                                 .keyboardWidthPercent = 94,
                                 .popupTopOffsetRatio = 0.12f,
                                 .popupMarginX = 20,
                                 .popupMarginY = 14,
                                 .popupFrameThickness = 2,
                                 .popupCornerRadius = 10,
                                 .popupTextBold = true,
                                 .popupTextInverted = false,
                                 .popupTextBaselineOffsetY = -2,
                                 .popupProgressBarHeight = 4,
                                 .popupProgressDrawOutline = true,
                                 .popupProgressClampPercent = true,
                                 .popupProgressFillInverted = false,
                                 .popupProgressOutlineInverted = false,
                                 .optionPopupItemSpacing = 6,
                                 .optionPopupInnerPadding = 20,
                                 .optionPopupSelectionVPadding = 10,
                                 .optionPopupDialogSideMargin = 20,
                                 .textFieldHorizontalPadding = 8,
                                 .textFieldNormalThickness = 1,
                                 .textFieldCursorThickness = 3,
                                 .textFieldLineEndOffset = -1,
                                 .controlRadius = 10,
                                 .sheetRadius = 10,
                                 .capsuleRadius = 255};
}

namespace hubstyle {
constexpr int SIDE = 20;
// Status line at y: "vie 5 dic · 08:15" left, Wi-Fi + battery right. Returns the y below it.
int drawStatusLine(const GfxRenderer& renderer, int y, int width);
// Big bold title at y with an optional small right label; returns the y below it.
int drawTitle(const GfxRenderer& renderer, int x, int y, int width, const char* title, const char* right);
}  // namespace hubstyle

class HubTheme : public RoundedRaffTheme {
 public:
  void drawHeader(const GfxRenderer& renderer, Rect rect, const char* title, const char* subtitle = nullptr,
                  bool backButton = true) const override;
};

#endif  // NEGX_HUB_UI
