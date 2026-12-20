#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <time.h>
#include <GxEPD2_7C.h>
#include <Fonts/FreeSansBold24pt7b.h>
#include <Fonts/FreeSans18pt7b.h>
#include <Fonts/FreeSans12pt7b.h>
#include <Wire.h>
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>

#define EPD_DC 8
#define EPD_CS 9
#define EPD_SCK 10
#define EPD_MOSI 11
#define EPD_RST 12
#define EPD_BUSY 13
#define BOOT_PIN 0

GxEPD2_7C<GxEPD2_730c_GDEP073E01, GxEPD2_730c_GDEP073E01::HEIGHT>
  display(GxEPD2_730c_GDEP073E01(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));
XPowersPMU power;
Preferences prefs;
WebServer server(80);
const char *alpn_protos[] = {"http/1.1", NULL};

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

void showSetupScreen() {
  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  display.init(115200);
  display.setRotation(0);
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSansBold24pt7b);
    display.setCursor(60, 100);
    display.print("WiFi Setup");
    display.setFont(&FreeSans18pt7b);
    display.setCursor(60, 180);
    display.print("1. Connect phone to WiFi:");
    display.setTextColor(GxEPD_RED);
    display.setCursor(60, 240);
    display.print("BruceClock-Setup");
    display.setTextColor(GxEPD_BLACK);
    display.setCursor(60, 320);
    display.print("2. Open browser:");
    display.setTextColor(GxEPD_RED);
    display.setCursor(60, 380);
    display.print("192.168.4.1");
  } while (display.nextPage());
  display.hibernate();
}

void startSetupPortal() {
  showSetupScreen();
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP("BruceClock-Setup");
  server.on("/", []() {
    int n = WiFi.scanNetworks();
    String html = "<html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'></head><body style='font-family:sans-serif;padding:20px'>";
    html += "<h2>智能鐘設定</h2><form action='/save' method='post'>";
    html += "<p>揀你屋企 Wi-Fi：<br><select name='ssid' style='font-size:18px;width:100%'>";
    for (int i = 0; i < n; i++) {
      html += "<option>" + WiFi.SSID(i) + "</option>";
    }
    html += "</select></p><p>Wi-Fi 密碼：<br><input name='pass' type='password' style='font-size:18px;width:100%'></p>";
    html += "<p>Google Calendar iCal 私人連結（可選）：<br><input name='ical' style='font-size:14px;width:100%'></p>";
    html += "<p><button style='font-size:20px;padding:10px 30px'>儲存</button></p></form></body></html>";
    server.send(200, "text/html", html);
  });
  server.on("/save", HTTP_POST, []() {
    prefs.begin("clock", false);
    prefs.putString("ssid", server.arg("ssid"));
    prefs.putString("pass", server.arg("pass"));
    prefs.putString("ical", server.arg("ical"));
    prefs.end();
    server.send(200, "text/html", "<html><head><meta charset='utf-8'></head><body style='font-family:sans-serif;padding:20px'><h2>儲存成功</h2><p>相框會重新開機。</p></body></html>");
    delay(2000);
    ESP.restart();
  });
  server.begin();
  while (true) {
    server.handleClient();
    delay(10);
  }
}

String fetchNextEvent(String icalUrl, long offset) {
  icalUrl.trim();
  if (icalUrl.length() == 0) return "iCal not set";
  String body = "";
  int code = 0;
  String tlsErr = "";
  for (int attempt = 1; attempt <= 3; attempt++) {
    WiFiClientSecure client;
    client.setInsecure();
    client.setHandshakeTimeout(30);
    client.setAlpnProtocols(alpn_protos);
    HTTPClient http;
    http.setTimeout(20000);
    http.useHTTP10(true);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    http.begin(client, icalUrl);
    code = http.GET();
    if (code == 200) {
      body = http.getString();
      http.end();
      break;
    }
    char err[100];
    client.lastError(err, sizeof(err));
    tlsErr = err;
    http.end();
    delay(2000);
  }
  if (code != 200) return "HTTP " + String(code) + " " + tlsErr;
  if (body.length() == 0) return "iCal empty body";

  time_t nowUtc = time(nullptr);
  struct tm nowTm;
  gmtime_r(&nowUtc, &nowTm);
  char nowBuf[20];
  strftime(nowBuf, sizeof(nowBuf), "%Y%m%dT%H%M%S", &nowTm);
  String nowStr = nowBuf;

  String bestStart = "99999999T999999";
  String bestTitle = "";
  int pos = 0;
  String curStart = "", curTitle = "";
  while (pos < (int)body.length()) {
    int nl = body.indexOf('\n', pos);
    if (nl < 0) nl = body.length();
    String line = body.substring(pos, nl);
    line.trim();
    pos = nl + 1;
    if (line.startsWith("DTSTART")) {
      int c = line.indexOf(':');
      curStart = line.substring(c + 1);
    } else if (line.startsWith("SUMMARY:")) {
      curTitle = line.substring(8);
    } else if (line == "END:VEVENT") {
      if (curStart.length() >= 15 && curStart >= nowStr && curStart < bestStart) {
        bestStart = curStart;
        bestTitle = curTitle;
      }
      curStart = ""; curTitle = "";
    }
  }
  if (bestTitle.length() == 0) return "No upcoming event";
  struct tm et = {};
  et.tm_year = bestStart.substring(0, 4).toInt() - 1900;
  et.tm_mon = bestStart.substring(4, 6).toInt() - 1;
  et.tm_mday = bestStart.substring(6, 8).toInt();
  et.tm_hour = bestStart.substring(9, 11).toInt();
  et.tm_min = bestStart.substring(11, 13).toInt();
  setenv("TZ", "UTC0", 1); tzset();
  time_t epoch = mktime(&et) + offset;
  struct tm lt;
  gmtime_r(&epoch, &lt);
  char buf[20];
  strftime(buf, sizeof(buf), "%m/%d %H:%M", &lt);
  return String(buf) + " " + bestTitle;
}

void setup() {
  Serial.begin(115200);
  pinMode(BOOT_PIN, INPUT_PULLUP);
  Wire.begin(47, 48);
  if (power.begin(Wire, AXP2101_SLAVE_ADDRESS, 47, 48)) {
    power.setALDO4Voltage(3300);
    power.enableALDO4();
  }
  delay(100);

  if (digitalRead(BOOT_PIN) == LOW) startSetupPortal();

  prefs.begin("clock", true);
  String ssid = prefs.getString("ssid", "");
  String pass = prefs.getString("pass", "");
  String ical = prefs.getString("ical", "");
  prefs.end();

  if (ssid.length() == 0) startSetupPortal();

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), pass.c_str());
  int waited = 0;
  while (WiFi.status() != WL_CONNECTED && waited < 30) {
    delay(500);
    waited++;
  }
  if (WiFi.status() != WL_CONNECTED) startSetupPortal();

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

  String nextEvent = fetchNextEvent(ical, offset);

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
    display.setFont(&FreeSans12pt7b);
    display.setTextColor(GxEPD_BLUE);
    display.setCursor(60, 330);
    display.print("Next: " + nextEvent);
  } while (display.nextPage());
  display.hibernate();

  power.disableALDO4();
  esp_sleep_enable_timer_wakeup(60ULL * 1000000ULL);
  esp_deep_sleep_start();
}

void loop() { delay(10000); }