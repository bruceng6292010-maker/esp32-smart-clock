#include <WiFi.h>
#include <HTTPClient.h>
#include <time.h>
#include <GxEPD2_7C.h>
#include <Fonts/FreeSansBold24pt7b.h>
#include <Fonts/FreeSans18pt7b.h>
#include <Wire.h>
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>
#include "secrets.h"

#define EPD_DC 8
#define EPD_CS 9
#define EPD_SCK 10
#define EPD_MOSI 11
#define EPD_RST 12
#define EPD_BUSY 13

GxEPD2_7C<GxEPD2_730c_GDEP073E01, GxEPD2_730c_GDEP073E01::HEIGHT>
  display(GxEPD2_730c_GDEP073E01(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));
XPowersPMU power;

String jsonStr(String s, String key) {
  int i = s.indexOf("\"" + key + "\":\"");
  if (i < 0) return "";
  i += key.length() + 4;
  int j = s.indexOf("\"", i);
  return s.substring(i, j);
}
float jsonNum(String s, String key) {
  int i = s.indexOf("\"" + key + "\":");
  if (i < 0) return 0;
  i += key.length() + 3;
  int j = i;
  while (j < (int)s.length() && (isdigit(s[j]) || s[j] == '.' || s[j] == '-')) j++;
  return s.substring(i, j).toFloat();
}
String httpGetRetry(String url) {
  for (int attempt = 1; attempt <= 3; attempt++) {
    HTTPClient http;
    http.begin(url);
    int code = http.GET();
    Serial.printf("GET attempt %d code %d\n", attempt, code);
    if (code == 200) {
      String s = http.getString();
      http.end();
      return s;
    }
    http.end();
    delay(1000);
  }
  return "";
}

void setup() {
  Serial.begin(115200);
  Wire.begin(47, 48);
  if (power.begin(Wire, AXP2101_SLAVE_ADDRESS, 47, 48)) {
    power.setALDO4Voltage(3300);
    power.enableALDO4();
  }
  delay(100);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) delay(500);
  Serial.println("WiFi connected");

  String city = "Unknown";
  float lat = 0, lon = 0;
  long offset = 8 * 3600;
  String loc = httpGetRetry("http://ip-api.com/json/?fields=status,city,lat,lon,offset");
  if (loc.length() > 0) {
    city = jsonStr(loc, "city");
    lat = jsonNum(loc, "lat");
    lon = jsonNum(loc, "lon");
    offset = (long)jsonNum(loc, "offset");
  }
  Serial.printf("City %s lat %.2f lon %.2f offset %ld\n", city.c_str(), lat, lon, offset);

  configTime(offset, 0, "pool.ntp.org", "time.google.com");
  struct tm tmInfo;
  String dateStr = "", timeStr = "";
  if (getLocalTime(&tmInfo, 10000)) {
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d", &tmInfo);
    dateStr = buf;
    strftime(buf, sizeof(buf), "%H:%M", &tmInfo);
    timeStr = buf;
  }

  float temp = 0;
  String url = "http://api.open-meteo.com/v1/forecast?latitude=" + String(lat, 2) +
               "&longitude=" + String(lon, 2) +
               "&current=temperature_2m&timezone=auto";
  String w = httpGetRetry(url);
  if (w.length() > 0) {
    int ci = w.indexOf("\"current\":{");
    if (ci >= 0) w = w.substring(ci);
    temp = jsonNum(w, "temperature_2m");
  }
  Serial.printf("%s %s %.1fC\n", dateStr.c_str(), timeStr.c_str(), temp);

  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  display.init(115200);
  display.setRotation(0);
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSans18pt7b);
    display.setCursor(60, 80);
    display.print(dateStr);
    display.setFont(&FreeSansBold24pt7b);
    display.setCursor(60, 170);
    display.print(timeStr);
    display.setFont(&FreeSans18pt7b);
    display.setCursor(60, 250);
    display.printf("%s  %.1f C", city.c_str(), temp);
  } while (display.nextPage());
  display.hibernate();
  Serial.println("Done, sleep 60s");

  power.disableALDO4();
  esp_sleep_enable_timer_wakeup(60ULL * 1000000ULL);
  esp_deep_sleep_start();
}

void loop() { delay(10000); }