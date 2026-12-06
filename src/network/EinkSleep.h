#pragma once

#include <cstdint>
#include <string>

class GfxRenderer;

/**
 * Sleep screen from eink.negentropix.app.
 *
 * When the owner turns it on in the web, the reader sleeps showing a 1-bit
 * picture of the chosen screens (the panel keeps it without power). A timer
 * wakes the chip every few minutes; runTimerWake() then joins the last WiFi,
 * asks for the picture with If-None-Match, redraws only if it changed and goes
 * back to sleep, without starting the UI. The power button wakes normally.
 *
 * State: NVS namespace "eink" (token, sleepOn, sleepSecs, etag) and the last
 * picture on the SD card; retry backoff and the WiFi channel live in RTC memory.
 */
namespace einksleep {

// The feed says whether the sleep screen is on and how often to refresh it.
void saveFromFeed(bool enabled, uint32_t refreshSeconds);

// Paired, on, and a picture cached: the next sleep shows it.
bool showsSleepScreen();

// Sleep entry: draws the cached picture. False when off or nothing cached yet.
bool drawCached(GfxRenderer& renderer);

// Just before deep sleep: arms the timer wake when paired. `fromButton` resets
// the retry backoff and schedules an early refresh if the picture is stale.
void armTimer(bool fromButton);

// True when this boot is a timer wake meant for us.
bool isTimerWake();

// The whole timer-wake cycle; ends in deep sleep. `beginDisplay` brings the
// panel up (only called when there is something new to draw).
[[noreturn]] void runTimerWake(GfxRenderer& renderer, void (*beginDisplay)());

// Joins the last network that worked, else the strongest saved one. Call with
// loadStore=false from a worker task after WIFI_STORE was loaded on the main task.
bool joinSavedWifi(bool loadStore = true);

// Bench only (serial): pretend no saved network is in range until reboot.
extern bool benchNoWifi;
extern bool benchNoBt;

// The phone's sleep payload over Bluetooth (hub UI): {"on","refresh","etag","z"},
// z = base64 of the zlib-compressed picture, absent when unchanged. Saves it
// like a WiFi fetch; `bits` (optional) gets the new picture when it changed.
bool applyPhoneSleep(const std::string& json, std::string* bits);

// Bench test: the same refresh, awake, without sleeping (CMD:ESLPTEST).
void refreshNow(GfxRenderer& renderer);

}  // namespace einksleep
