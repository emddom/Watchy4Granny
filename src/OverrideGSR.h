#ifndef OVERRIDEGSR_H
#define OVERRIDEGSR_H

#include "Watchy_GSR.h"
#include <HTTPClient.h>
#include <WiFiClientSecure.h>

#if __has_include("GSRWatchFaceBallsy.h")
#include "GSRWatchFaceBallsy.h"
#endif
#if __has_include("GSRWatchFaceLCD.h")
#include "GSRWatchFaceLCD.h"
#endif
#if __has_include("WeatherIcons.h")
#include "WeatherIcons.h"
#if __has_include("WatchyClassicsAddOn.h")
#include "WatchyClassicsAddOn.h"
#endif
#endif

// Place all of your data and variables here.

extern RTC_DATA_ATTR bool callingForHelp;
extern RTC_DATA_ATTR bool helpRequested;
extern RTC_DATA_ATTR bool wifiFailed;
extern RTC_DATA_ATTR bool showingMedInfo;
extern RTC_DATA_ATTR bool isSuspended;
extern RTC_DATA_ATTR bool showingButtons;
extern RTC_DATA_ATTR bool showingWeather;
extern RTC_DATA_ATTR int8_t lastDrawnMinute;
extern bool showingBleRemote;
extern bool bleMirrorMode;
extern volatile uint8_t pendingBleMode;
extern RTC_DATA_ATTR time_t suspendTime;



class OverrideGSR : public WatchyGSR {
  public:
    OverrideGSR() : WatchyGSR() {}

    void InsertDefaults() override;
    void InsertPost() override;
    void InsertInitWatchStyle(uint8_t StyleID) override;
    void InsertWiFi() override;
    void InsertWiFiEnding() override;
    void InsertOnMinute() override;
    void drawWatchFace() override;
    void InsertPostDraw() override;
    bool InsertHandlePressed(uint8_t SwitchNumber, bool &Haptic, bool &Refresh) override;
    bool InsertNeedAwake(bool GoingAsleep) override;
    void InsertHandleShowButtons() override;
    void InsertHandleFindPhone() override;
    void InsertHandleMedInfo() override;
    void InsertHandleWeather() override;
    void InsertHandleBleRemote() override;
    void InsertAddWeb() override;

    void startBleHid();
    void stopBleHid();
    void requestBleWeather(bool updateLocation = false);
    void syncMinuteRollover();
    void syncBleRemoteVolume();
    void syncWeatherDisplay();
    void sendBleMediaKey(uint8_t mask, const char* label);
    bool isBleRunning();
    bool isBleConnected() const;
    void refreshBleActivity();
    void tickBleTimeout();

    void recordWifiActivity();
    unsigned long getWifiIdleSeconds() const;

    bool isBleWeatherPending() const;
    void notifyWeatherComplete();
    unsigned long getWeatherCompleteTime() const;
    void clearWeatherCompleteTime();
    void extendBleKeepAlive(unsigned long ms);
};

#endif // OVERRIDEGSR_H
