#include "OverrideGSR.h"
#include "UiStateMachine.h"
#include <NimBLEDevice.h>
#include <NimBLEHIDDevice.h>

struct NTPUse final {
    uint8_t State;
    uint8_t Wait;
    uint8_t Pause;
    unsigned long tWait;
    time_t Last;
    bool TimeZone;
    bool UpdateUTC;
    bool AutoSync;
    uint8_t SyncHour;
    uint8_t SyncMins;
    uint8_t SyncDays;
    time_t TravelTemp;
    char fromWeb[64];
};
extern RTC_DATA_ATTR struct NTPUse NTPData;

RTC_DATA_ATTR bool callingForHelp = false;
RTC_DATA_ATTR bool helpRequested = false;
RTC_DATA_ATTR bool wifiFailed = false;
RTC_DATA_ATTR bool showingMedInfo = false;
RTC_DATA_ATTR bool isSuspended = false;
RTC_DATA_ATTR bool showingButtons = false;
RTC_DATA_ATTR bool showingWeather = false;
RTC_DATA_ATTR int8_t lastDrawnMinute = -1;
bool showingBleRemote = false;
bool bleMirrorMode = false;
volatile uint8_t pendingBleMode = 0;
RTC_DATA_ATTR time_t suspendTime = 0;
RTC_DATA_ATTR time_t weatherReceivedTime = 0;

using GxDisplayType = GxEPD2_BW<GxEPD2_154_D67, GxEPD2_154_D67::HEIGHT>;
using GxBufType = uint8_t(GxDisplayType::*)[5000];
template<GxBufType M>
struct GxBufferAccess {
    friend const uint8_t* getGxDisplayBuffer(const GxDisplayType& d) {
        return d.*M;
    }
};
template struct GxBufferAccess<&GxDisplayType::_buffer>;
const uint8_t* getGxDisplayBuffer(const GxDisplayType& d);

static bool bleInitialized = false;
static bool bleConnected = false;
static bool screenReadMode = false;
static bool bleWeatherPending = false;
static uint8_t bleWeatherReqType = 0; // 0 = none, 1 = SW3 refresh weather, 2 = SW4 update location + weather
static unsigned long bleWeatherReqTime = 0;
static unsigned long lastBleWeatherNotifyTime = 0;
static unsigned long weatherCompleteTime = 0;
static unsigned long bleKeepAliveUntil = 0;
static uint32_t screenFrameSeq = 1;
RTC_DATA_ATTR uint32_t bleWeatherReqSeq = 0;
RTC_DATA_ATTR char weatherLocationName[48] = "";
static volatile uint32_t weatherDataVersion = 0;
static uint32_t lastDrawnWeatherVersion = 0;
static unsigned long bleStartTime = 0;
static String bleLastAction = "Ready";
static volatile int8_t bleVolumePct = -1;
static int8_t lastDrawnBleVolumePct = -2;
static NimBLEServer* bleServer = nullptr;
static NimBLEHIDDevice* bleHid = nullptr;
static NimBLECharacteristic* bleInputMedia = nullptr;
static NimBLECharacteristic* bleTwinTimeChar = nullptr;
static NimBLECharacteristic* bleTwinLocChar = nullptr;
static NimBLECharacteristic* bleTwinWeatChar = nullptr;
static NimBLECharacteristic* bleTwinStatusChar = nullptr;

// Watchy4Granny Digital Twin GATT Service & Characteristic UUIDs
static constexpr const char* TWIN_SERVICE_UUID     = "19b10000-e8f2-537e-4f6c-d104768a1214";
static constexpr const char* TWIN_CHAR_TIME_UUID   = "19b10001-e8f2-537e-4f6c-d104768a1214";
static constexpr const char* TWIN_CHAR_LOC_UUID    = "19b10002-e8f2-537e-4f6c-d104768a1214";
static constexpr const char* TWIN_CHAR_WEAT_UUID   = "19b10003-e8f2-537e-4f6c-d104768a1214";
static constexpr const char* TWIN_CHAR_STATUS_UUID = "19b10004-e8f2-537e-4f6c-d104768a1214";

static String formatTwinTime() {
    char buf[48];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d,%ld",
             WatchTime.Local.Year + 1900,
             WatchTime.Local.Month + 1,
             WatchTime.Local.Day,
             WatchTime.Local.Hour,
             WatchTime.Local.Minute,
             WatchTime.Local.Second,
             (long)WatchTime.UTC_RAW);
    return String(buf);
}

static constexpr const char* NVS_KEY_LOC_NAME = "GSR-LocName";

static String sanitizeAsciiName(const String& raw) {
    String out = "";
    bool prevSpace = false;
    for (size_t i = 0; i < raw.length(); i++) {
        unsigned char c = (unsigned char)raw[i];
        if (c == ',' || c == '"' || c == '\\') continue;
        if (c >= 0x20 && c <= 0x7E) {
            if (c == ' ') {
                if (out.length() == 0 || prevSpace) continue;
                prevSpace = true;
            } else {
                prevSpace = false;
            }
            out += (char)c;
            if (out.length() >= sizeof(weatherLocationName) - 1) break;
        }
    }
    out.trim();
    return out;
}

static void saveWeatherLocationName(const String& rawName, bool persistNvs = true) {
    String clean = sanitizeAsciiName(rawName);
    if (clean.length() == 0) return;
    if (strncmp(weatherLocationName, clean.c_str(), sizeof(weatherLocationName)) != 0) {
        strncpy(weatherLocationName, clean.c_str(), sizeof(weatherLocationName) - 1);
        weatherLocationName[sizeof(weatherLocationName) - 1] = '\0';
        if (persistNvs) {
            NVS.setString(NVS_KEY_LOC_NAME, clean);
            NVS.commit();
        }
    }
}

static String extractFieldAfterNthComma(const String& s, int n) {
    int pos = -1;
    for (int i = 0; i < n; i++) {
        pos = s.indexOf(',', pos + 1);
        if (pos < 0) return "";
    }
    return s.substring(pos + 1);
}

static String formatWeatherDisplayLocation(const String& rawLoc) {
    int slashIdx = rawLoc.indexOf('/');
    if (slashIdx <= 0 || slashIdx >= (int)rawLoc.length() - 1) {
        return rawLoc;
    }
    String locPart = rawLoc.substring(0, slashIdx);
    String staPart = rawLoc.substring(slashIdx + 1);
    String locLower = locPart;
    String staLower = staPart;
    locLower.toLowerCase();
    staLower.toLowerCase();
    if (staLower.startsWith(locLower)) {
        size_t locLen = locPart.length();
        if (staPart.length() == locLen) {
            return locPart + "/...";
        }
        char nextCh = staPart[locLen];
        if (nextCh == '-' || nextCh == ' ' || nextCh == '_' || nextCh == '.' || nextCh == ',') {
            return locPart + "/..." + staPart.substring(locLen);
        }
    }
    return rawLoc;
}

static String formatTwinLocation() {
    if (!uiSM.watchy) return "59.446008,24.737912";
    double lat = uiSM.watchy->getWeatherLatitude(true);
    if (lat == NOLOC || lat == 0.0) lat = uiSM.watchy->getWeatherLatitude(false);
    double lon = uiSM.watchy->getWeatherLongitude(true);
    if (lon == NOLOC || lon == 0.0) lon = uiSM.watchy->getWeatherLongitude(false);
    if (!uiSM.watchy->filterGeo(lat, true) || !uiSM.watchy->filterGeo(lon, false) || lat == NOLOC || lon == NOLOC || (lat == 0.0 && lon == 0.0)) {
        lat = 59.446008;
        lon = 24.737912;
    }
    char buf[96];
    if (weatherLocationName[0] != '\0') {
        snprintf(buf, sizeof(buf), "%.6f,%.6f,%s", lat, lon, weatherLocationName);
    } else {
        snprintf(buf, sizeof(buf), "%.6f,%.6f", lat, lon);
    }
    return String(buf);
}

static String formatTwinWeather() {
    if (!uiSM.watchy) return "0,0,0,0,0.0,0,0";
    bool ready = uiSM.watchy->IsWeatherReady();
    int temp = ready ? uiSM.watchy->GetWeatherTemperature() : 0;
    int feels = ready ? uiSM.watchy->GetWeatherTemperatureFeelsLike() : 0;
    uint16_t cond = ready ? uiSM.watchy->GetWeatherID() : 0;
    uint8_t hum = ready ? uiSM.watchy->GetWeatherHumidity() : 0;
    float windMs = ready ? (uiSM.watchy->GetWeatherWindSpeed() / 3.6f) : 0.0f;
    uint16_t pres = ready ? uiSM.watchy->GetWeatherPressure() : 0;
    char buf[64];
    snprintf(buf, sizeof(buf), "%d,%d,%u,%u,%.1f,%u,%d",
             temp, feels, cond, hum, windMs, pres, ready ? 1 : 0);
    return String(buf);
}

static String formatTwinStatus() {
    if (!uiSM.watchy) return "0,0.00,0,0,0,0,0,0";
    float v = WatchyGSR::getBatteryVoltage();
    int pct = 0;
    if (v >= 4.20f) pct = 100;
    else if (v <= 3.30f) pct = 0;
    else pct = (int)((v - 3.30f) / (4.20f - 3.30f) * 100.0f);
    uint32_t steps = uiSM.watchy->CurrentStepCount();
    int chg = (uiSM.watchy->GetBatteryState() == 3) ? 1 : 0;
    int mode = showingBleRemote ? 1 : (showingWeather ? 2 : 0);
    char buf[80];
    snprintf(buf, sizeof(buf), "%d,%.2f,%lu,%d,%lu,%d,%lu,%u",
             pct, v, (unsigned long)steps, chg, (unsigned long)screenFrameSeq, mode,
             (unsigned long)(bleWeatherPending ? bleWeatherReqSeq : 0),
             (unsigned int)(bleWeatherPending ? bleWeatherReqType : 0));
    return String(buf);
}

static void setCharString(NimBLECharacteristic* pChar, const String& s) {
    if (pChar) {
        pChar->setValue((const uint8_t*)s.c_str(), s.length());
    }
}

class WatchyTwinCharCallbacks : public NimBLECharacteristicCallbacks {
    void onRead(NimBLECharacteristic* pChar) {
        std::string uuid = pChar->getUUID().toString();
        if (uuid == TWIN_CHAR_TIME_UUID) {
            if (!screenReadMode) {
                setCharString(pChar, formatTwinTime());
            }
        } else if (uuid == TWIN_CHAR_LOC_UUID) {
            setCharString(pChar, formatTwinLocation());
        } else if (uuid == TWIN_CHAR_WEAT_UUID) {
            setCharString(pChar, formatTwinWeather());
        } else if (uuid == TWIN_CHAR_STATUS_UUID) {
            setCharString(pChar, formatTwinStatus());
        }
    }

    void onWrite(NimBLECharacteristic* pChar) {
        if (!uiSM.watchy) return;
        std::string uuid = pChar->getUUID().toString();
        std::string raw = std::string(pChar->getValue());
        String val = String(raw.c_str());
        val.trim();
        if (val.length() == 0) return;

        if (uuid == TWIN_CHAR_TIME_UUID) {
            if (val.startsWith("SCR:")) {
                if (val == "SCR:END") {
                    screenReadMode = false;
                    setCharString(pChar, formatTwinTime());
                } else {
                    int offset = 0, len = 500;
                    if (sscanf(val.c_str() + 4, "%d,%d", &offset, &len) >= 1) {
                        if (offset >= 0 && offset < 5000) {
                            if (len <= 0 || len > 500) len = 500;
                            if (offset + len > 5000) len = 5000 - offset;
                            const uint8_t* fb = getGxDisplayBuffer(WatchyGSR::display);
                            screenReadMode = true;
                            pChar->setValue(fb + offset, len);
                        }
                    }
                }
                return;
            }
            uiSM.watchy->refreshBleActivity();
            screenReadMode = false;
            if (val == "MODE:WATCH") {
                pendingBleMode = 1;
                return;
            } else if (val == "MODE:BLE") {
                pendingBleMode = 2;
                return;
            } else if (val == "MODE:OFF") {
                pendingBleMode = 3;
                return;
            } else if (val.startsWith("VOL:")) {
                int v = -1;
                if (sscanf(val.c_str() + 4, "%d", &v) == 1 && v >= 0 && v <= 100) {
                    bleVolumePct = (int8_t)v;
                    if (showingBleRemote) {
                        uiSM.watchy->UpdateScreen();
                    }
                }
                return;
            } else if (val.startsWith("BTN:")) {
                int btn = atoi(val.c_str() + 4);
                if (btn >= 1 && btn <= 4) {
                    if (showingBleRemote && btn == 2) {
                        pendingBleMode = 1;
                    } else {
                        Button = (uint8_t)btn;
                    }
                }
                return;
            }

            int Y = 0, M = 0, D = 0, h = 0, m = 0, s = 0;
            if (val.indexOf('-') > 0 && sscanf(val.c_str(), "%d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &m, &s) >= 5) {
                uiSM.watchy->SetLocalTimeFromBLE(Y, M, D, h, m, s);
            } else {
                int commaIdx = val.indexOf(',');
                String epochStr = (commaIdx > 0) ? val.substring(0, commaIdx) : val;
                String tzStr = (commaIdx > 0) ? val.substring(commaIdx + 1) : "";
                tzStr.trim();
                long long rawEpoch = atoll(epochStr.c_str());
                if (rawEpoch > 100000000000LL) {
                    rawEpoch /= 1000LL; // Convert milliseconds to seconds
                }
                if (rawEpoch > 1700000000LL) {
                    if (weatherReceivedTime < 1700000000LL && weatherReceivedTime > 0) {
                        weatherReceivedTime = (time_t)rawEpoch;
                    }
                    uiSM.watchy->SetTimeFromBLE((time_t)rawEpoch, tzStr);
                }
            }
            setCharString(pChar, formatTwinTime());
            bleLastAction = "Time Synced";
            if (!(showingWeather && bleWeatherPending)) {
                uiSM.watchy->UpdateScreen();
            }
        } else if (uuid == TWIN_CHAR_LOC_UUID) {
            uiSM.watchy->refreshBleActivity();
            int commaIdx = val.indexOf(',');
            if (commaIdx > 0) {
                int comma2 = val.indexOf(',', commaIdx + 1);
                double lat = val.substring(0, commaIdx).toDouble();
                double lon = (comma2 > 0)
                    ? val.substring(commaIdx + 1, comma2).toDouble()
                    : val.substring(commaIdx + 1).toDouble();
                uiSM.watchy->SetWeatherLocationFromBLE(lat, lon);
                if (comma2 > 0) {
                    String locName = val.substring(comma2 + 1);
                    locName.trim();
                    if (locName.length() > 0) {
                        saveWeatherLocationName(locName);
                    }
                }
                setCharString(pChar, formatTwinLocation());
                bleLastAction = "Loc Updated";
                if (showingWeather && !bleWeatherPending) {
                    weatherDataVersion++;
                    uiSM.watchy->UpdateScreen(true);
                }
            }
        } else if (uuid == TWIN_CHAR_WEAT_UUID) {
            uiSM.watchy->refreshBleActivity();
            float tempC = 0, feelsC = 0, windMs = 0;
            unsigned int cond = 0, hum = 0, pres = 1013;
            float elev = 0;
            if (sscanf(val.c_str(), "%f,%f,%u,%u,%f,%u,%f", &tempC, &feelsC, &cond, &hum, &windMs, &pres, &elev) >= 5) {
                String locName = extractFieldAfterNthComma(val, 7);
                locName.trim();
                if (locName.length() > 0) {
                    saveWeatherLocationName(locName);
                    if (bleTwinLocChar) {
                        setCharString(bleTwinLocChar, formatTwinLocation());
                    }
                }
                bleWeatherPending = false;
                bleWeatherReqType = 0;
                bleWeatherReqTime = 0;
                lastBleWeatherNotifyTime = 0;
                weatherReceivedTime = (WatchTime.UTC_RAW > 0) ? WatchTime.UTC_RAW : time(nullptr);
                uiSM.watchy->CancelWeather();
                uiSM.watchy->SetWeatherFromBLE(tempC, feelsC, (uint16_t)cond, (uint8_t)hum, windMs * 3.6f, (uint16_t)pres, elev);
                setCharString(pChar, formatTwinWeather());
                if (bleTwinStatusChar) {
                    setCharString(bleTwinStatusChar, formatTwinStatus());
                    if (bleConnected) {
                        bleTwinStatusChar->notify();
                    }
                }
                bleLastAction = "Weather Sync";
                weatherDataVersion++;
                uiSM.watchy->clearWeatherCompleteTime();
                uiSM.watchy->UpdateScreen(true);
            }
        }
    }

    void onSubscribe(NimBLECharacteristic* pChar, ble_gap_conn_desc* desc, uint16_t subValue) {
        if (subValue != 0 && pChar->getUUID().toString() == TWIN_CHAR_STATUS_UUID) {
            setCharString(pChar, formatTwinStatus());
            if (bleWeatherPending) {
                lastBleWeatherNotifyTime = millis();
                pChar->notify();
            }
        }
    }
};

// Standard USB HID Consumer Control Report Descriptor (Report ID 1: 4 media keys + 4 padding bits)
static const uint8_t hidMediaReportDescriptor[] = {
    0x05, 0x0C,        // Usage Page (Consumer)
    0x09, 0x01,        // Usage (Consumer Control)
    0xA1, 0x01,        // Collection (Application)
    0x85, 0x01,        //   Report ID (1)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x01,        //   Logical Maximum (1)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x04,        //   Report Count (4)
    0x09, 0xE9,        //   Usage (Volume Increment - bit 0 = 0x01)
    0x09, 0xEA,        //   Usage (Volume Decrement - bit 1 = 0x02)
    0x09, 0xCD,        //   Usage (Play/Pause       - bit 2 = 0x04)
    0x09, 0xE2,        //   Usage (Mute             - bit 3 = 0x08)
    0x81, 0x02,        //   Input (Data,Var,Abs)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x04,        //   Report Count (4)
    0x81, 0x03,        //   Input (Const,Var,Abs)
    0xC0               // End Collection
};

class WatchyBleServerCallbacks : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer* pServer) {
        bleConnected = true;
        bleLastAction = "Connected";
        if (uiSM.watchy) uiSM.watchy->refreshBleActivity();
        if (bleWeatherPending) {
            bleWeatherReqTime = millis();
            lastBleWeatherNotifyTime = millis();
            if (bleTwinStatusChar) {
                setCharString(bleTwinStatusChar, formatTwinStatus());
            }
        }
        if ((showingBleRemote || bleMirrorMode || showingWeather) && pServer->getConnectedCount() < 3) {
            NimBLEDevice::startAdvertising();
        }
        if (uiSM.watchy && !(showingWeather && uiSM.watchy->IsWeatherReady())) {
            uiSM.watchy->UpdateScreen();
        }
    }
    void onDisconnect(NimBLEServer* pServer) {
        bleConnected = (pServer->getConnectedCount() > 0);
        bleLastAction = bleConnected ? "Connected" : "Disconnected";
        if (!bleConnected) {
            if (bleMirrorMode) bleMirrorMode = false;
            bleKeepAliveUntil = 0;
            screenReadMode = false;
            bleVolumePct = -1;
            if (uiSM.watchy) uiSM.watchy->refreshBleActivity();
        }
        if (showingBleRemote || showingWeather) {
            NimBLEDevice::startAdvertising();
        }
        if (uiSM.watchy) uiSM.watchy->UpdateScreen();
    }
};

void OverrideGSR::InsertDefaults() {
    SetWeatherScale(true); // Default to Metric (Celsius, m/s)
    NTPData.AutoSync = true; // Default auto-sync enabled (using BLE with phone app)
    SetWeatherInterval(0);
    CancelWeather();
}

void OverrideGSR::InsertPost() {
    SetWeatherInterval(0); // Disable automatic background WiFi weather polling
    CancelWeather();
    if (weatherLocationName[0] == '\0') {
        String savedLoc = NVS.getString(NVS_KEY_LOC_NAME);
        if (savedLoc.length() > 0) {
            saveWeatherLocationName(savedLoc, false);
        }
    }
}

void OverrideGSR::InsertInitWatchStyle(uint8_t StyleID) {
    WantWeather(true);
    CancelWeather();
    SetWeatherInterval(0);
    Design.Status.BATTy = 193;
}

void OverrideGSR::InsertWiFi() {
  if (callingForHelp) {
    // Send a webhook request here
    WiFiClientSecure client;
    client.setInsecure(); // Disable SSL certificate verification for simplicity
    HTTPClient http;
    String url = "https://maker.ifttt.com/trigger/find_phone/with/key/dwVClfXDdWL9FfUEWEvdlw";
    
    http.begin(client, url);
    int httpResponseCode = http.GET();
    http.end();
    
    callingForHelp = false;
    helpRequested = true;
    UpdateScreen(); // Force screen redraw to show the next message
    endWiFi(); // Release WiFi
  }
}

void OverrideGSR::InsertWiFiEnding() {
  if (callingForHelp) {
    // This is called if WiFi fails to connect
    callingForHelp = false;
    wifiFailed = true;
    UpdateScreen(); // Force screen redraw to show error
  }
}

static bool isBleSyncToday() {
    return !WatchyGSR::SRTC.checkingDrift(WatchTime.ESPRTC) && NTPData.AutoSync && (NTPData.SyncDays & (1 << WatchTime.Local.Wday));
}

void OverrideGSR::InsertOnMinute() {
  float voltage = WatchyGSR::getBatteryVoltage();
  int percentage = 0;
  if (voltage >= 4.20) percentage = 100;
  else if (voltage <= 3.30) percentage = 0;
  else percentage = (int)((voltage - 3.30) / (4.20 - 3.30) * 100.0);

  if (percentage <= GetSuspendLevel() && GetBatteryState() != 3 && !isSuspended) {
      suspendTime = WatchTime.UTC_RAW;
      uiSM.setState(&suspendState);
  }

  // Daily Auto-Sync via BLE with Companion Phone App (replaces WiFi NTP)
  if (isBleSyncToday() && WatchTime.Local.Hour == NTPData.SyncHour && WatchTime.Local.Minute == NTPData.SyncMins && WatchTime.UTC_RAW - NTPData.Last > 59) {
      NTPData.State = 0;
      NTPData.Last = WatchTime.UTC_RAW;
      endWiFi();
      startBleHid();
      extendBleKeepAlive(45000); // 45-second advertising window for phone app
      requestBleWeather();       // Request both fresh time & weather push
      UpdateScreen();
  }

  // Clear transient alerts when the minute changes (WeatherState uses UiStateMachine's own timeout)
  if (helpRequested || wifiFailed || showingMedInfo || showingButtons) {
     helpRequested = false;
     wifiFailed = false;
     showingMedInfo = false;
     showingButtons = false;
     if (uiSM.getCurrentState() != &watchfaceState && !isSuspended) {
         uiSM.setState(&watchfaceState);
     }
     UpdateScreen();
  }
}

bool OverrideGSR::InsertNeedAwake(bool GoingAsleep) {
    if (showingButtons) return true;
    if (showingBleRemote || bleMirrorMode || showingWeather || isBleConnected()) {
        KeepDisplayAwake();
        return true;
    }
    if (screenReadMode) {
        KeepDisplayAwake();
        return true;
    }
    if (millis() < bleKeepAliveUntil) {
        KeepDisplayAwake();
        return true;
    }
    // Intercept manual NTP sync requests from menu (Menu -> Options -> Sync Watchy)
    if (NTPData.State > 0 && !callingForHelp) {
        NTPData.State = 0;
        NTPData.Last = WatchTime.UTC_RAW;
        endWiFi();
        startBleHid();
        extendBleKeepAlive(45000);
        requestBleWeather();
        UpdateScreen();
        return true;
    }
    // Suppress background WiFi weather polling
    if (IsWeatherLoading() && !callingForHelp) {
        CancelWeather();
        SetWeatherInterval(0);
        UpdateScreen();
        return false;
    }
    if (isSuspended && GetBatteryState() == 3) {
        return true; // Keep awake when charging to animate blinking character
    }
    // Ensure display is drawn if the minute rolled over before sleeping
    if (NoMenu() && !isSuspended && (lastDrawnMinute < 0 || WatchTime.Local.Minute != lastDrawnMinute)) {
        return true;
    }
    return false;
}

void OverrideGSR::drawWatchFace() {
    if (isSuspended) {
        display.fillScreen(BackColor());
        display.setFont(&aAntiCorona16pt7b);
        display.setTextColor(ForeColor());
        
        if (GetBatteryState() == 3) {
            // Charging
            display.setCursor(5, 30);
            display.print("CHARGING...");
            display.setFont(&aAntiCorona10pt7b);
            display.setCursor(5, 60);
            struct tm * t = localtime(&suspendTime);
            char buf[32];
            strftime(buf, sizeof(buf), "Suspended at %H:%M", t);
            display.print(buf);
            
            display.setCursor(5, 90);
            display.print("Steps: " + String(CurrentStepCount()));
            display.setCursor(5, 120);
            display.print(CountdownTimerActive() ? "Timers: Active" : "Timers: Saved");
            
            display.setFont(&aAntiCorona16pt7b);
            display.setCursor(5, 160);
            display.print("WAKE UP?");
            
            // Blinking character next to SW3 (Top Right button is button 3)
            if (WatchTime.Local.Second % 2 == 0) {
                display.setCursor(180, 50); // Near top right button
                display.print("*");
            }
        } else {
            // Suspended, not charging
            display.setCursor(20, 100);
            display.print("SUSPENDED");
            display.setFont(&aAntiCorona10pt7b);
            display.setCursor(10, 130);
            display.print("Battery critically low");
        }
        screenFrameSeq++;
        return;
    }

    // First, call the base drawing logic so the watch renders normally underneath
    WatchyGSR::drawWatchFace();
    
    // Overlay our custom screens based on state
    if (showingButtons) {
        display.fillScreen(BackColor());
        display.setFont(&aAntiCorona10pt7b);
        display.setTextColor(ForeColor());

        auto getLogicalName = [](uint8_t logicalId) -> String {
            if (logicalId == 1) return "Menu";
            if (logicalId == 2) return "Back";
            if (logicalId == 3) return "Weather";
            if (logicalId == 4) return "BLE";
            return "";
        };

        auto printTruncated = [&](String text, int16_t x, int16_t y, int16_t maxWidth) {
            int16_t x1, y1;
            uint16_t w, h;
            display.getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
            if (w > maxWidth) {
                while (text.length() > 0) {
                    text.remove(text.length() - 1);
                    String temp = text + "..";
                    display.getTextBounds(temp, 0, 0, &x1, &y1, &w, &h);
                    if (w <= maxWidth) {
                        text = temp;
                        break;
                    }
                }
            }
            display.setCursor(x, y);
            display.print(text);
        };

        // Bottom Left corner (Physical SW1)
        printTruncated("SW1: " + getLogicalName(WatchyGSR::getSWValue(1, 0, 0, 0)), 5, 180, 95);
        // Top Left corner (Physical SW2)
        printTruncated("SW2: " + getLogicalName(WatchyGSR::getSWValue(0, 1, 0, 0)), 5, 40, 95);
        // Top Right corner (Physical SW3)
        printTruncated("SW3: " + getLogicalName(WatchyGSR::getSWValue(0, 0, 1, 0)), 105, 40, 95);
        // Bottom Right corner (Physical SW4)
        printTruncated("SW4: " + getLogicalName(WatchyGSR::getSWValue(0, 0, 0, 1)), 105, 180, 95);

    } else if (showingMedInfo) {
        display.fillScreen(BackColor());
        display.setFont(&aAntiCorona16pt7b);
        display.setTextColor(ForeColor());
        
        String title = "MEDICAL INFO";
        int16_t x1, y1;
        uint16_t w, h;
        
        // Center the title
        display.getTextBounds(title, 0, 0, &x1, &y1, &w, &h);
        display.setCursor((200 - w) / 2, 30);
        display.print(title);
        
        String line1 = "Name: Endre Domiczi";
        String line2 = "ID: 35307050015";
        String line3 = "Allergies: None";
        String line4 = "Birth: 1953.07.05";

        // Detect if the longest string fits, otherwise adjust to a smaller font
        display.setFont(&aAntiCorona11pt7b);
        display.getTextBounds(line1, 0, 0, &x1, &y1, &w, &h);
        if (w > 180) {
            display.setFont(&aAntiCorona10pt7b); // Downgrade font size
        }
        
        display.setCursor(5, 70);
        display.print(line1);
        display.setCursor(5, 100);
        display.print(line2);
        display.setCursor(5, 130);
        display.print(line3);
        display.setCursor(5, 160);
        display.print(line4);
    } else if (showingWeather) {
        lastDrawnWeatherVersion = weatherDataVersion;
        display.fillScreen(BackColor());
        display.setTextColor(ForeColor());

        if (!IsWeatherReady()) {
            display.setFont(&aAntiCorona15pt7b);
            String title = bleWeatherPending ? "WEATHER *" : "WEATHER";
            int16_t x1, y1;
            uint16_t w, h;
            display.getTextBounds(title, 0, 0, &x1, &y1, &w, &h);
            display.setCursor((200 - w) / 2, 28);
            display.print(title);

            display.setFont(&aAntiCorona12pt7b);
            if (bleWeatherPending) {
                display.setCursor(15, 76);
                display.print(bleConnected ? "SYNCING BLE..." : "BLE WAITING...");
                display.setFont(&aAntiCorona10pt7b);
                display.setCursor(10, 108);
                display.print(bleConnected
                    ? (bleWeatherReqType == 2 ? "Updating Loc+Weat" : "Fetching on Twin")
                    : "Open Digital Twin");
                display.setCursor(10, 134);
                display.print("SW3: Refresh Weat");
                display.setCursor(10, 160);
                display.print("SW4: Update Loc");
                display.setCursor(10, 186);
                display.print("SW2: Back / Exit");
            } else {
                display.setCursor(20, 76);
                display.print("NO DATA YET");
                display.setFont(&aAntiCorona10pt7b);
                display.setCursor(10, 108);
                display.print("Open Twin App or");
                display.setCursor(10, 134);
                display.print("SW3: Fetch Weather");
                display.setCursor(10, 160);
                display.print("SW4: Update Loc");
                display.setCursor(10, 186);
                display.print("SW2: Back / Exit");
            }
        } else {
            uint16_t cond = GetWeatherID();
            const unsigned char* icon = getWeatherIcon(cond, false);
            if (icon != nullptr) {
                display.drawBitmap(6, 4, icon, 48, 32, ForeColor(), BackColor());
            }

            display.setFont(&aAntiCorona16pt7b);
            String tempStr = String(GetWeatherTemperature()) + (IsMetric() ? " C" : " F");
            display.setCursor(58, 28);
            display.print(tempStr);

            display.setFont(&aAntiCorona10pt7b);
            display.setCursor(display.getCursorX() + 4, 28);
            String feelsStr = "(" + String(GetWeatherTemperatureFeelsLike()) + (IsMetric() ? " C)" : " F)");
            if (bleWeatherPending) {
                feelsStr += " *";
            }
            display.print(feelsStr);

            // Icon / condition name (e.g. "Overcast")
            display.setCursor(5, 52);
            display.print(String(getWeatherIconName(cond)));

            double lat = getWeatherLatitude(true);
            if (lat == NOLOC || lat == 0.0) lat = getWeatherLatitude(false);
            double lon = getWeatherLongitude(true);
            if (lon == NOLOC || lon == 0.0) lon = getWeatherLongitude(false);

            display.setCursor(5, 75);
            String coordStr = "Lat/Lng ";
            if (filterGeo(lat, true) && filterGeo(lon, false) && lat != NOLOC && lon != NOLOC) {
                coordStr += String(lat, 3) + "/" + String(lon, 3);
            } else {
                coordStr += "--/--";
            }
            display.print(coordStr);

            // Location name / Weather station name (e.g. "Tallinn/...-Harku")
            display.setCursor(5, 98);
            bool locSyncing = (bleWeatherPending && bleWeatherReqType == 2);
            String locLine = locSyncing ? "-- *" : "--";
            if (weatherLocationName[0] != '\0') {
                String rawLoc = formatWeatherDisplayLocation(String(weatherLocationName));
                String plain = locSyncing ? (rawLoc + " *") : rawLoc;
                int16_t lx1, ly1;
                uint16_t lw, lh;
                display.getTextBounds(plain, 0, 0, &lx1, &ly1, &lw, &lh);
                if (lw <= 193) {
                    locLine = plain;
                } else {
                    String trimmed = rawLoc;
                    String suffix = locSyncing ? ".. *" : "..";
                    while (trimmed.length() > 1) {
                        trimmed.remove(trimmed.length() - 1);
                        String candidate = trimmed + suffix;
                        display.getTextBounds(candidate, 0, 0, &lx1, &ly1, &lw, &lh);
                        if (lw <= 193) {
                            locLine = candidate;
                            break;
                        }
                    }
                }
            }
            display.print(locLine);

            display.setCursor(5, 121);
            display.print("Humidity " + String(GetWeatherHumidity()) + "%");

            display.setCursor(5, 144);
            if (IsMetric()) {
                display.print("Wind " + String(GetWeatherWindSpeed() / 3.6f, 1) + " m/s");
            } else {
                display.print("Wind " + String((int)GetWeatherWindSpeed()) + " mph");
            }

            display.setCursor(5, 167);
            display.print("Pressure " + String(GetWeatherPressure()) + " hPa");

            display.setCursor(5, 190);
            time_t now = (WatchTime.UTC_RAW > 0) ? WatchTime.UTC_RAW : time(nullptr);
            if (weatherReceivedTime > 0) {
                long elapsedMinutes = 0;
                if (now >= weatherReceivedTime) {
                    elapsedMinutes = (now - weatherReceivedTime) / 60;
                }
                display.print("upd " + String(elapsedMinutes) + " min");
            } else {
                display.print("upd --");
            }
        }
    } else if (showingBleRemote) {
        display.fillScreen(BackColor());
        display.setFont(&aAntiCorona15pt7b);
        display.setTextColor(ForeColor());

        String title = "BLE REMOTE";
        int16_t x1, y1;
        uint16_t w, h;
        display.getTextBounds(title, 0, 0, &x1, &y1, &w, &h);
        display.setCursor((200 - w) / 2, 24);
        display.print(title);

        display.setFont(&aAntiCorona10pt7b);
        display.setCursor(5, 52);
        display.print("ID: Watchy4Granny");

        display.setCursor(5, 78);
        display.print(String("BLE: ") + (bleConnected ? "CONNECTED" : "PAIR / WAIT"));

        int8_t volPct = bleVolumePct;
        lastDrawnBleVolumePct = volPct;
        char volBuf[24];
        if (volPct >= 0) {
            snprintf(volBuf, sizeof(volBuf), "Vol: %d%%", (int)volPct);
        } else {
            snprintf(volBuf, sizeof(volBuf), "Vol: --%%");
        }
        display.setCursor(5, 104);
        display.print(volBuf);

        display.setCursor(5, 130);
        display.print("Act: " + bleLastAction);

        // Top-Left (SW2) & Top-Right (SW3)
        display.setCursor(5, 162);
        display.print("SW2: Exit");
        display.setCursor(105, 162);
        display.print("SW3: Vol+");
        // Bottom-Left (SW1) & Bottom-Right (SW4)
        display.setCursor(5, 188);
        display.print("SW1: Play");
        display.setCursor(105, 188);
        display.print("SW4: Vol-");
    } else if (callingForHelp) {
        display.fillScreen(BackColor());
        display.setFont(&aAntiCorona16pt7b);
        display.setTextColor(ForeColor());
        display.setCursor(5, 100);
        display.print("FINDING PHONE");
        display.setCursor(20, 130);
        display.print("PLEASE WAIT...");
    } else if (helpRequested) {
        display.fillScreen(BackColor());
        display.setFont(&aAntiCorona16pt7b);
        display.setTextColor(ForeColor());
        display.setCursor(20, 100);
        display.print("PHONE PINGED!");
        display.setCursor(40, 130);
        display.print("(Check it)");
    } else if (wifiFailed) {
        display.fillScreen(BackColor());
        display.setFont(&aAntiCorona16pt7b);
        display.setTextColor(ForeColor());
        display.setCursor(20, 100);
        display.print("WIFI FAILED!");
        display.setCursor(10, 130);
        display.print("(Check settings)");
    } else if (NoMenu()) {
        // Top-level Watch Face: draw BLE connection indicator in lower-left corner (x=5, y=180, w=26, h=15)
        if (bleConnected) {
            // Connected: Solid filled pill with Bluetooth rune + checkmark
            display.fillRoundRect(5, 180, 26, 15, 3, ForeColor());
            uint16_t fg = BackColor();
            display.drawLine(12, 182, 12, 192, fg);
            display.drawLine(12, 182, 16, 185, fg);
            display.drawLine(16, 185, 9, 190, fg);
            display.drawLine(12, 192, 16, 189, fg);
            display.drawLine(16, 189, 9, 184, fg);
            // Checkmark
            display.drawLine(19, 188, 22, 191, fg);
            display.drawLine(22, 191, 27, 184, fg);
            display.drawLine(19, 187, 22, 190, fg);
            display.drawLine(22, 190, 27, 183, fg);
        } else {
            // Disconnected: Outlined pill with Bluetooth rune + 'x'
            display.fillRoundRect(5, 180, 26, 15, 3, BackColor());
            display.drawRoundRect(5, 180, 26, 15, 3, ForeColor());
            uint16_t fg = ForeColor();
            display.drawLine(12, 182, 12, 192, fg);
            display.drawLine(12, 182, 16, 185, fg);
            display.drawLine(16, 185, 9, 190, fg);
            display.drawLine(12, 192, 16, 189, fg);
            display.drawLine(16, 189, 9, 184, fg);
            // Small 'x'
            display.drawLine(20, 184, 26, 190, fg);
            display.drawLine(26, 184, 20, 190, fg);
        }
    }
}

void OverrideGSR::InsertPostDraw() {
    screenFrameSeq++;
    lastDrawnMinute = WatchTime.Local.Minute;
}

extern bool UpdateDisp;

void OverrideGSR::syncMinuteRollover() {
    ClockSeconds();
    if (!isBleConnected()) {
        SuppressWifiWeather();
    }
    if (lastDrawnMinute < 0 || WatchTime.Local.Minute != lastDrawnMinute) {
        WatchTime.NewMinute = true;
        InsertOnMinute();
        UpdateScreen(true);
        showWatchFace();
        WatchTime.NewMinute = false;
        UpdateDisp = false;
    }
}

bool OverrideGSR::InsertHandlePressed(uint8_t SwitchNumber, bool &Haptic, bool &Refresh) {
  if (isSuspended) {
      if (GetBatteryState() == 3 && SwitchNumber == 3) { // SW3 (Up)
          uiSM.setState(&watchfaceState);
          Haptic = true;
          Refresh = true;
      }
      return true; // Block other interactions while suspended
  }

  if (showingMedInfo || showingWeather || callingForHelp || helpRequested || wifiFailed) {
      if (SwitchNumber == 2) { // Back / SW2
          showingMedInfo = false;
          showingWeather = false;
          bleWeatherPending = false;
          bleWeatherReqType = 0;
          if (callingForHelp) {
              endWiFi();
          }
          callingForHelp = false;
          helpRequested = false;
          wifiFailed = false;
          uiSM.setState(&watchfaceState);
          Haptic = true;
          Refresh = true;
          return true; // We handled the button press
      }
      if (showingWeather && SwitchNumber == 3) { // Up / SW3 -> Refresh weather via BLE Twin
          clearWeatherCompleteTime();
          requestBleWeather(false);
          Haptic = true;
          Refresh = true;
          return true;
      }
      if (showingWeather && SwitchNumber == 4) { // Down / SW4 -> Update location + weather via BLE Twin
          clearWeatherCompleteTime();
          requestBleWeather(true);
          Haptic = true;
          Refresh = true;
          return true;
      }
  }
  
  return false;
}

void OverrideGSR::InsertHandleShowButtons() {
    uiSM.setState(&showButtonsState);
}

void OverrideGSR::InsertHandleFindPhone() {
    uiSM.setState(&findFoneState);
}

void OverrideGSR::InsertHandleMedInfo() {
    uiSM.setState(&medInfoState);
}

void OverrideGSR::InsertHandleWeather() {
    uiSM.setState(&weatherState);
}

void OverrideGSR::InsertHandleBleRemote() {
    uiSM.setState(&bleRemoteState);
}

void OverrideGSR::startBleHid() {
    endWiFi();
    bleLastAction = "Ready";
    bleStartTime = millis();
    if (!bleInitialized) {
        NimBLEDevice::init("Watchy4Granny");
        NimBLEDevice::setMTU(517);
        NimBLEDevice::setSecurityAuth(true, false, true);

        bleServer = NimBLEDevice::createServer();
        bleServer->advertiseOnDisconnect(false);
        bleServer->setCallbacks(new WatchyBleServerCallbacks());

        bleHid = new NimBLEHIDDevice(bleServer);
        bleInputMedia = bleHid->inputReport(1);

        bleHid->manufacturer()->setValue("Watchy4Granny");
        bleHid->pnp(0x02, 0xe502, 0xa111, 0x0210);
        bleHid->hidInfo(0x00, 0x01);
        bleHid->reportMap((uint8_t*)hidMediaReportDescriptor, sizeof(hidMediaReportDescriptor));
        bleHid->startServices();

        // Digital Twin GATT Service (Time, Location, Weather, Status)
        NimBLEService* twinService = bleServer->createService(TWIN_SERVICE_UUID);
        WatchyTwinCharCallbacks* twinCallbacks = new WatchyTwinCharCallbacks();

        bleTwinTimeChar = twinService->createCharacteristic(
            TWIN_CHAR_TIME_UUID,
            NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::NOTIFY
        );
        bleTwinTimeChar->setCallbacks(twinCallbacks);
        setCharString(bleTwinTimeChar, formatTwinTime());

        bleTwinLocChar = twinService->createCharacteristic(
            TWIN_CHAR_LOC_UUID,
            NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::NOTIFY
        );
        bleTwinLocChar->setCallbacks(twinCallbacks);
        setCharString(bleTwinLocChar, formatTwinLocation());

        bleTwinWeatChar = twinService->createCharacteristic(
            TWIN_CHAR_WEAT_UUID,
            NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::NOTIFY
        );
        bleTwinWeatChar->setCallbacks(twinCallbacks);
        setCharString(bleTwinWeatChar, formatTwinWeather());

        bleTwinStatusChar = twinService->createCharacteristic(
            TWIN_CHAR_STATUS_UUID,
            NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY
        );
        bleTwinStatusChar->setCallbacks(twinCallbacks);
        setCharString(bleTwinStatusChar, formatTwinStatus());

        twinService->start();

        NimBLEAdvertising* pAdvertising = NimBLEDevice::getAdvertising();
        pAdvertising->setAppearance(HID_KEYBOARD);
        pAdvertising->addServiceUUID(bleHid->hidService()->getUUID());
        pAdvertising->addServiceUUID(TWIN_SERVICE_UUID);
        pAdvertising->setScanResponse(true);
        pAdvertising->start();

        bleInitialized = true;
    } else {
        if (bleServer && bleServer->getConnectedCount() == 0) {
            bleConnected = false;
        }
        if (!bleConnected) {
            NimBLEDevice::startAdvertising();
        }
    }
}

void OverrideGSR::stopBleHid() {
    bleMirrorMode = false;
    bleWeatherPending = false;
    bleWeatherReqType = 0;
    bleWeatherReqTime = 0;
    lastBleWeatherNotifyTime = 0;
    screenReadMode = false;
    bleStartTime = 0;
    bleKeepAliveUntil = 0;
    weatherCompleteTime = 0;
    bleVolumePct = -1;
    lastDrawnBleVolumePct = -2;
    if (bleInitialized) {
        NimBLEDevice::stopAdvertising();
        if (bleServer && bleServer->getConnectedCount() > 0) {
            std::vector<uint16_t> peers = bleServer->getPeerDevices();
            for (uint16_t connId : peers) {
                bleServer->disconnect(connId);
            }
        }
        bleConnected = false;
    }
}

bool OverrideGSR::isBleRunning() {
    return bleStartTime > 0 && (showingBleRemote || bleMirrorMode || showingWeather || bleConnected);
}

bool OverrideGSR::isBleConnected() const {
    return bleConnected;
}

void OverrideGSR::refreshBleActivity() {
    bleStartTime = millis();
}

void OverrideGSR::tickBleTimeout() {
    if (bleStartTime == 0) return;

    if (bleWeatherPending && bleWeatherReqTime > 0 && millis() - bleWeatherReqTime >= 40000) {
        bleWeatherPending = false;
        bleWeatherReqType = 0;
        bleWeatherReqTime = 0;
        lastBleWeatherNotifyTime = 0;
        if (bleTwinStatusChar) {
            setCharString(bleTwinStatusChar, formatTwinStatus());
        }
        UpdateScreen(true);
    }

    if (bleConnected && bleWeatherPending && bleTwinStatusChar && (millis() - lastBleWeatherNotifyTime >= 4000)) {
        lastBleWeatherNotifyTime = millis();
        setCharString(bleTwinStatusChar, formatTwinStatus());
        bleTwinStatusChar->notify();
    }

    if (bleConnected) {
        // When connected, disconnect after 2 minutes of genuine user inactivity so Watchy returns to deep sleep
        if (!screenReadMode && (millis() - bleStartTime >= 120000)) {
            stopBleHid();
            UpdateScreen();
        }
    } else {
        // Not connected (advertising): timeout after 30 seconds of no connection
        if (millis() - bleStartTime >= 30000) {
            stopBleHid();
            UpdateScreen();
        }
    }
}

void OverrideGSR::requestBleWeather(bool updateLocation) {
    refreshBleActivity();
    bleWeatherPending = true;
    bleWeatherReqType = updateLocation ? 2 : 1;
    bleWeatherReqTime = millis();
    lastBleWeatherNotifyTime = millis();
    bleWeatherReqSeq++;
    startBleHid();
    if (bleTwinStatusChar) {
        setCharString(bleTwinStatusChar, formatTwinStatus());
        if (bleConnected) {
            bleTwinStatusChar->notify();
        }
    }
}

void OverrideGSR::syncBleRemoteVolume() {
    if (showingBleRemote && bleVolumePct != lastDrawnBleVolumePct) {
        UpdateScreen();
    }
}

void OverrideGSR::syncWeatherDisplay() {
    if (showingWeather && weatherDataVersion != lastDrawnWeatherVersion) {
        UpdateScreen(true);
    }
}

void OverrideGSR::sendBleMediaKey(uint8_t mask, const char* label) {
    refreshBleActivity();
    if (!bleConnected || bleInputMedia == nullptr) {
        bleLastAction = "Not Connected";
        UpdateScreen();
        return;
    }
    uint8_t report = mask;
    bleInputMedia->setValue(&report, 1);
    bleInputMedia->notify();
    delay(30);
    report = 0x00;
    bleInputMedia->setValue(&report, 1);
    bleInputMedia->notify();

    bleLastAction = String(label);
    UpdateScreen();
}

static unsigned long lastWifiActivityTime = 0;

void OverrideGSR::recordWifiActivity() {
    lastWifiActivityTime = millis();
}

unsigned long OverrideGSR::getWifiIdleSeconds() const {
    if (lastWifiActivityTime == 0) return 0;
    return (millis() - lastWifiActivityTime) / 1000;
}

bool OverrideGSR::isBleWeatherPending() const {
    return bleWeatherPending;
}

void OverrideGSR::notifyWeatherComplete() {
    weatherCompleteTime = millis();
}

unsigned long OverrideGSR::getWeatherCompleteTime() const {
    return weatherCompleteTime;
}

void OverrideGSR::clearWeatherCompleteTime() {
    weatherCompleteTime = 0;
}

void OverrideGSR::extendBleKeepAlive(unsigned long ms) {
    unsigned long target = millis() + ms;
    if (target > bleKeepAliveUntil) {
        bleKeepAliveUntil = target;
    }
}

extern WebServer server;

void OverrideGSR::InsertAddWeb() {
    recordWifiActivity();

    // 1. GET /api/status - JSON Telemetry (battery, voltage, charging, steps, time, mode)
    server.on("/api/status", HTTP_GET, [this]() {
        recordWifiActivity();
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        server.sendHeader("Access-Control-Allow-Headers", "*");
        server.sendHeader("Connection", "close");
        ResetOTA();

        float voltage = getBatteryVoltage();
        int percentage = 0;
        if (voltage >= 4.20) percentage = 100;
        else if (voltage <= 3.30) percentage = 0;
        else percentage = (int)((voltage - 3.30) / (4.20 - 3.30) * 100.0);

        uint8_t currentMode = 0;
        if (showingBleRemote) currentMode = 1;
        else if (showingWeather) currentMode = 2;

        char buf[320];
        snprintf(buf, sizeof(buf),
            "{\"battery\":%d,\"voltage\":%.2f,\"charging\":%s,\"steps\":%lu,\"time\":\"%s\",\"frameSeq\":%lu,\"mode\":%u,\"weatherReqSeq\":%lu,\"weatherReqType\":%u,\"location\":\"%s\"}",
            percentage,
            voltage,
            GetBatteryState() == 3 ? "true" : "false",
            (unsigned long)CurrentStepCount(),
            formatTwinTime().c_str(),
            (unsigned long)screenFrameSeq,
            currentMode,
            (unsigned long)(bleWeatherPending ? bleWeatherReqSeq : 0),
            (unsigned int)(bleWeatherPending ? bleWeatherReqType : 0),
            weatherLocationName
        );
        server.send(200, "application/json", buf);
    });

    // 2. GET /api/screen - Raw 5000-byte 200x200 1bpp framebuffer
    server.on("/api/screen", HTTP_GET, [this]() {
        recordWifiActivity();
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        server.sendHeader("Access-Control-Allow-Headers", "*");
        server.sendHeader("Connection", "close");
        ResetOTA();

        const uint8_t* fb = getGxDisplayBuffer(display);
        server.send_P(200, "application/octet-stream", (const char*)fb, 5000);
    });

    // 3. POST /api/button?btn=1..4 (or body btn=X) - Virtual SW1-SW4 Button Press
    server.on("/api/button", HTTP_ANY, [this]() {
        recordWifiActivity();
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        server.sendHeader("Access-Control-Allow-Headers", "*");
        if (server.method() == HTTP_OPTIONS) {
            server.send(204);
            return;
        }
        server.sendHeader("Connection", "close");
        ResetOTA();

        int btn = 0;
        if (server.hasArg("btn")) {
            btn = server.arg("btn").toInt();
        } else if (server.hasArg("plain")) {
            String p = server.arg("plain");
            int idx = p.indexOf("btn=");
            if (idx >= 0) btn = p.substring(idx + 4).toInt();
            else btn = p.toInt();
        }

        if (btn >= 1 && btn <= 4) {
            Button = (uint8_t)btn;
            UpdateScreen(true);
            server.send(200, "application/json", "{\"ok\":true,\"button\":" + String(btn) + "}");
        } else {
            server.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid btn (1-4)\"}");
        }
    });

    // 4. POST /api/weather - Push weather payload: temp,feels,code,hum,wind,pres[,elev[,locName]]
    server.on("/api/weather", HTTP_ANY, [this]() {
        recordWifiActivity();
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        server.sendHeader("Access-Control-Allow-Headers", "*");
        if (server.method() == HTTP_OPTIONS) {
            server.send(204);
            return;
        }
        server.sendHeader("Connection", "close");
        ResetOTA();

        String body = server.arg("plain");
        if (body.length() == 0 && server.hasArg("data")) {
            body = server.arg("data");
        }

        float tempC = 0, feelsC = 0, windMs = 0;
        unsigned int cond = 0, hum = 0, pres = 1013;
        float elev = 0;
        if (sscanf(body.c_str(), "%f,%f,%u,%u,%f,%u,%f", &tempC, &feelsC, &cond, &hum, &windMs, &pres, &elev) >= 5) {
            String locName = extractFieldAfterNthComma(body, 7);
            locName.trim();
            if (locName.length() > 0) {
                saveWeatherLocationName(locName);
            }
            bleWeatherPending = false;
            bleWeatherReqType = 0;
            bleWeatherReqTime = 0;
            weatherReceivedTime = (WatchTime.UTC_RAW > 0) ? WatchTime.UTC_RAW : time(nullptr);
            CancelWeather();
            SetWeatherFromBLE(tempC, feelsC, (uint16_t)cond, (uint8_t)hum, windMs * 3.6f, (uint16_t)pres, elev);
            weatherDataVersion++;
            notifyWeatherComplete();
            UpdateScreen(true);
            server.send(200, "application/json", "{\"ok\":true}");
        } else {
            server.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid format. Expected: temp,feels,code,hum,wind,pres[,elev[,locName]]\"}");
        }
    });

    // 4b. POST /api/location - Update weather coordinates and optional location name: lat,lon[,locName]
    server.on("/api/location", HTTP_ANY, [this]() {
        recordWifiActivity();
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        server.sendHeader("Access-Control-Allow-Headers", "*");
        if (server.method() == HTTP_OPTIONS) {
            server.send(204);
            return;
        }
        server.sendHeader("Connection", "close");
        ResetOTA();

        String body = server.arg("plain");
        if (body.length() == 0 && server.hasArg("data")) {
            body = server.arg("data");
        }
        body.trim();
        int comma1 = body.indexOf(',');
        if (comma1 > 0) {
            int comma2 = body.indexOf(',', comma1 + 1);
            double lat = body.substring(0, comma1).toDouble();
            double lon = (comma2 > 0)
                ? body.substring(comma1 + 1, comma2).toDouble()
                : body.substring(comma1 + 1).toDouble();
            SetWeatherLocationFromBLE(lat, lon);
            if (comma2 > 0) {
                String locName = body.substring(comma2 + 1);
                locName.trim();
                if (locName.length() > 0) {
                    saveWeatherLocationName(locName);
                }
            }
            UpdateScreen(true);
            server.send(200, "application/json", "{\"ok\":true}");
        } else {
            server.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid location format. Expected: lat,lon[,locName]\"}");
        }
    });

    // 5. POST /api/time - Sync phone time: epoch[,timezone]
    server.on("/api/time", HTTP_ANY, [this]() {
        recordWifiActivity();
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        server.sendHeader("Access-Control-Allow-Headers", "*");
        if (server.method() == HTTP_OPTIONS) {
            server.send(204);
            return;
        }
        server.sendHeader("Connection", "close");
        ResetOTA();

        String body = server.arg("plain");
        if (body.length() == 0 && server.hasArg("data")) {
            body = server.arg("data");
        }

        long epoch = 0;
        char tzBuf[48] = {0};
        if (sscanf(body.c_str(), "%ld,%47s", &epoch, tzBuf) >= 1 && epoch > 1700000000) {
            if (weatherReceivedTime < 1700000000LL && weatherReceivedTime > 0) {
                weatherReceivedTime = (time_t)epoch;
            }
            SetTimeFromBLE((time_t)epoch, String(tzBuf));
            UpdateScreen(true);
            server.send(200, "application/json", "{\"ok\":true}");
        } else {
            server.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid time format\"}");
        }
    });

    // 6. POST/GET /api/exit - Exit WiFi AP mode immediately
    server.on("/api/exit", HTTP_ANY, [this]() {
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        server.sendHeader("Access-Control-Allow-Headers", "*");
        if (server.method() == HTTP_OPTIONS) {
            server.send(204);
            return;
        }
        server.sendHeader("Connection", "close");
        server.send(200, "application/json", "{\"ok\":true,\"message\":\"WiFi AP stopping\"}");
        server.client().flush();
        stopWatchyAP();
        CloseMenu();
        UpdateScreen(true);
    });

    // 7. GET /exit - Compatibility exit endpoint
    server.on("/exit", HTTP_ANY, [this]() {
        server.sendHeader("Access-Control-Allow-Origin", "*");
        server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        server.sendHeader("Access-Control-Allow-Headers", "*");
        if (server.method() == HTTP_OPTIONS) {
            server.send(204);
            return;
        }
        server.sendHeader("Connection", "close");
        server.send(200, "text/plain", "OK");
        server.client().flush();
        stopWatchyAP();
        CloseMenu();
        UpdateScreen(true);
    });
}



