#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <LittleFS.h>
#include <time.h>
#include <GxEPD2_7C.h>
#include <U8g2_for_Adafruit_GFX.h>
#include "u8g2_font_unifont_h_chinese4.h"  // 繁簡通用常用字（7199字）
#include <Fonts/FreeSansBold24pt7b.h>
#include <Fonts/FreeSans18pt7b.h>
#include <Fonts/FreeSans12pt7b.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Wire.h>
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>

#define EPD_DC 8
#define EPD_CS 9
#define EPD_SCK 10
#define EPD_MOSI 11
#define EPD_RST 12
#define EPD_BUSY 13
#define PHOTO_W 316
#define PHOTO_H 276

GxEPD2_7C<GxEPD2_730c_GDEP073E01, GxEPD2_730c_GDEP073E01::HEIGHT>
  display(GxEPD2_730c_GDEP073E01(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));
U8G2_FOR_ADAFRUIT_GFX u8g2Fonts;
XPowersPMU power;
Preferences prefs;
WebServer server(80);
const char *alpn_protos[] = {"http/1.1", NULL};
uint8_t *photoBuf = nullptr;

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
String weatherDesc(int code) {
  if (code == 0) return "Clear";
  if (code == 1) return "Mostly clear";
  if (code == 2) return "Partly cloudy";
  if (code == 3) return "Cloudy";
  if (code == 45 || code == 48) return "Foggy";
  if (code >= 51 && code <= 55) return "Drizzle";
  if (code == 61 || code == 63) return "Rain";
  if (code == 65) return "Heavy rain";
  if (code >= 71 && code <= 75) return "Snow";
  if (code == 80 || code == 81) return "Showers";
  if (code == 82) return "Heavy showers";
  if (code >= 95) return "Thunderstorm";
  return "";
}

void startSetupPortal() {
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP("BruceClock-Setup");
  server.on("/", []() {
    int n = WiFi.scanNetworks();
    String html = "<html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'></head><body style='font-family:sans-serif;padding:20px'>";
    html += "<h2>智能鐘設定</h2><form action='/save' method='post'>";
    html += "<p>揀你屋企 Wi-Fi：<br><select name='ssid' style='font-size:18px;width:100%'>";
    for (int i = 0; i < n; i++) html += "<option>" + WiFi.SSID(i) + "</option>";
    html += "</select></p><p>Wi-Fi 密碼：<br><input name='pass' type='password' style='font-size:18px;width:100%'></p>";
    html += "<p>Google Calendar iCal 私人連結（可選）：<br><input name='ical' style='font-size:14px;width:100%'></p>";
    html += "<p><button style='font-size:20px;padding:10px 30px'>儲存</button></p></form>";
    html += "<hr><h2>上載相片</h2><p><input type='file' id='f' accept='image/*' style='font-size:18px'></p>";
    html += "<p><button onclick='up()' style='font-size:20px;padding:10px 30px'>上載相片</button></p><p id='msg'></p>";
    html += "<canvas id='c' width='316' height='276' style='display:none'></canvas>";
    html += "<script>"
      "async function up(){"
      "const file=document.getElementById('f').files[0];"
      "if(!file){alert('先揀相');return;}"
      "document.getElementById('msg').textContent='處理中...';"
      "const img=new Image();"
      "img.src=URL.createObjectURL(file);"
      "await img.decode();"
      "const cv=document.getElementById('c');"
      "const ctx=cv.getContext('2d');"
      "const scale=Math.max(316/img.width,276/img.height);"
      "const w=img.width*scale,h=img.height*scale;"
      "ctx.drawImage(img,(316-w)/2,(276-h)/2,w,h);"
      "const d=ctx.getImageData(0,0,316,276);"
      "const px=d.data;"
      "const pal=[[0,0,0],[255,255,255],[255,0,0],[255,255,0],[0,0,255],[0,180,0]];"
      "const out=new Uint8Array(316*276);"
      "for(let y=0;y<276;y++){for(let x=0;x<316;x++){"
      "const i=(y*316+x)*4;"
      "let best=0,bd=1e12;"
      "for(let p=0;p<6;p++){"
      "const dr=px[i]-pal[p][0],dg=px[i+1]-pal[p][1],db=px[i+2]-pal[p][2];"
      "const dist=dr*dr+dg*dg+db*db;"
      "if(dist<bd){bd=dist;best=p;}}"
      "out[y*316+x]=best;"
      "const er=px[i]-pal[best][0],eg=px[i+1]-pal[best][1],eb=px[i+2]-pal[best][2];"
      "const spread=(dx,dy,f)=>{"
      "const nx=x+dx,ny=y+dy;"
      "if(nx<0||nx>=316||ny>=276)return;"
      "const j=(ny*316+nx)*4;"
      "px[j]+=er*f;px[j+1]+=eg*f;px[j+2]+=eb*f;};"
      "spread(1,0,7/16);spread(-1,1,3/16);spread(0,1,5/16);spread(1,1,1/16);"
      "}}"
      "document.getElementById('msg').textContent='上載中...';"
      "const fd=new FormData();fd.append('photo',new Blob([out]));"
      "const r=await fetch('/photo',{method:'POST',body:fd});"
      "document.getElementById('msg').textContent=r.ok?'上載成功，相框會重新開機':'上載失敗';"
      "}"
      "</script></body></html>";
    server.send(200, "text/html", html);
  });
  server.on("/save", HTTP_POST, []() {
    prefs.begin("clock", false);
    prefs.putString("ssid", server.arg("ssid"));
    prefs.putString("pass", server.arg("pass"));
    if (server.arg("ical").length() > 0) prefs.putString("ical", server.arg("ical"));
    prefs.end();
    server.send(200, "text/html", "<html><head><meta charset='utf-8'></head><body style='font-family:sans-serif;padding:20px'><h2>儲存成功</h2><p>相框會重新開機。</p></body></html>");
    delay(2000);
    ESP.restart();
  });
  server.on("/photo", HTTP_POST, []() {
    server.send(200, "text/plain", "ok");
    delay(1000);
    ESP.restart();
  }, []() {
    static File f;
    HTTPUpload &up = server.upload();
    if (up.status == UPLOAD_FILE_START) {
      f = LittleFS.open("/photo.bin", "w");
    } else if (up.status == UPLOAD_FILE_WRITE) {
      if (f) f.write(up.buf, up.currentSize);
    } else if (up.status == UPLOAD_FILE_END) {
      if (f) f.close();
      Serial.printf("Photo received %d bytes\n", up.totalSize);
    }
  });
  server.begin();
  while (true) {
    server.handleClient();
    delay(10);
  }
}

int fetchEvents(String icalUrl, long offset, String out[3]) {
  icalUrl.trim();
  if (icalUrl.length() == 0) { out[0] = "iCal not set"; return 1; }
  time_t nowUtc = time(nullptr);
  struct tm nowTm;
  gmtime_r(&nowUtc, &nowTm);
  char nowBuf[20];
  strftime(nowBuf, sizeof(nowBuf), "%Y%m%dT%H%M%S", &nowTm);
  String nowStr = nowBuf;
  time_t nowLocal = nowUtc + offset;
  struct tm localTm;
  gmtime_r(&nowLocal, &localTm);
  char localBuf[20];
  strftime(localBuf, sizeof(localBuf), "%Y%m%dT%H%M%S", &localTm);
  String localStr = localBuf;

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
    int code = http.GET();
    if (code != 200) { http.end(); delay(2000); continue; }
    WiFiClient *stream = http.getStreamPtr();
    String bestStart[3] = {"99999999T999999", "99999999T999999", "99999999T999999"};
    String bestTitle[3] = {"", "", ""};
    String curStart = "", curTitle = "";
    bool curIsUtc = true;
    unsigned long lastData = millis();
    while (http.connected() || stream->available()) {
      if (!stream->available()) {
        if (millis() - lastData > 10000) break;
        delay(10);
        continue;
      }
      String line = stream->readStringUntil('\n');
      lastData = millis();
      line.trim();
      if (line.startsWith("DTSTART")) {
        int c = line.indexOf(':');
        curStart = line.substring(c + 1);
        curIsUtc = curStart.endsWith("Z");
        if (curIsUtc) curStart = curStart.substring(0, curStart.length() - 1);
      } else if (line.startsWith("SUMMARY:")) {
        curTitle = line.substring(8);
      } else if (line == "END:VEVENT") {
        String cmpNow = curIsUtc ? nowStr : localStr;
        if (curStart.length() >= 15 && curStart >= cmpNow) {
          String utcStart = curStart;
          if (!curIsUtc) {
            struct tm et = {};
            et.tm_year = curStart.substring(0, 4).toInt() - 1900;
            et.tm_mon = curStart.substring(4, 6).toInt() - 1;
            et.tm_mday = curStart.substring(6, 8).toInt();
            et.tm_hour = curStart.substring(9, 11).toInt();
            et.tm_min = curStart.substring(11, 13).toInt();
            setenv("TZ", "UTC0", 1); tzset();
            time_t epoch = mktime(&et) - offset;
            struct tm ut;
            gmtime_r(&epoch, &ut);
            char b[20];
            strftime(b, sizeof(b), "%Y%m%dT%H%M%S", &ut);
            utcStart = b;
          }
          for (int i = 0; i < 3; i++) {
            if (utcStart < bestStart[i]) {
              for (int j = 2; j > i; j--) {
                bestStart[j] = bestStart[j - 1];
                bestTitle[j] = bestTitle[j - 1];
              }
              bestStart[i] = utcStart;
              bestTitle[i] = curTitle;
              break;
            }
          }
        }
        curStart = ""; curTitle = "";
      }
    }
    http.end();
    int count = 0;
    for (int i = 0; i < 3; i++) {
      if (bestTitle[i].length() == 0) break;
      struct tm et = {};
      et.tm_year = bestStart[i].substring(0, 4).toInt() - 1900;
      et.tm_mon = bestStart[i].substring(4, 6).toInt() - 1;
      et.tm_mday = bestStart[i].substring(6, 8).toInt();
      et.tm_hour = bestStart[i].substring(9, 11).toInt();
      et.tm_min = bestStart[i].substring(11, 13).toInt();
      setenv("TZ", "UTC0", 1); tzset();
      time_t epoch = mktime(&et) + offset;
      struct tm lt;
      gmtime_r(&epoch, &lt);
      char buf[20];
      strftime(buf, sizeof(buf), "%m/%d %H:%M", &lt);
      out[count++] = String(buf) + "  " + bestTitle[i];
    }
    if (count == 0) { out[0] = "No upcoming event"; return 1; }
    return count;
  }
  out[0] = "iCal fetch failed";
  return 1;
}

void setup() {
  Serial.begin(115200);
  Wire.begin(47, 48);
  if (power.begin(Wire, AXP2101_SLAVE_ADDRESS, 47, 48)) {
    power.setALDO4Voltage(3300);
    power.enableALDO4();
    power.enableVbusVoltageMeasure();  // 俾下面偵測 USB 插入用
    Serial.println("Display power on");
  } else {
    Serial.println("PMU not found");
  }
  delay(500);
  Serial.println("Before LittleFS");
  LittleFS.begin(true);
  Serial.println("After LittleFS");

  prefs.begin("clock", true);
  String ssid = prefs.getString("ssid", "");
  String pass = prefs.getString("pass", "");
  String ical = prefs.getString("ical", "");
  String city = prefs.getString("city", "Unknown");
  float lat = prefs.getFloat("lat", 0);
  float lon = prefs.getFloat("lon", 0);
  long offset = prefs.getLong("offset", 8 * 3600);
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

  String loc = httpGetRetry("http://ip-api.com/json/?fields=status,city,lat,lon,offset");
  if (loc.length() > 0 && jsonStr(loc, "city").length() > 0) {
    city = jsonStr(loc, "city");
    lat = jsonNum(loc, "lat");
    lon = jsonNum(loc, "lon");
    offset = (long)jsonNum(loc, "offset");
    prefs.begin("clock", false);
    prefs.putString("city", city);
    prefs.putFloat("lat", lat);
    prefs.putFloat("lon", lon);
    prefs.putLong("offset", offset);
    prefs.end();
  }

  configTime(offset, 0, "pool.ntp.org", "time.google.com");
  struct tm tmInfo;
  String dateStr = "", timeStr = "", weekStr = "";
  if (getLocalTime(&tmInfo, 10000)) {
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d", &tmInfo);
    dateStr = buf;
    strftime(buf, sizeof(buf), "%H:%M", &tmInfo);
    timeStr = buf;
    const char *weeks[] = {"Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday"};
    weekStr = weeks[tmInfo.tm_wday];
  }

  float temp = 0, feels = 0, wind = 0;
  int humidity = 0, wcode = -1;
  String url = "http://api.open-meteo.com/v1/forecast?latitude=" + String(lat, 2) +
               "&longitude=" + String(lon, 2) +
               "&current=temperature_2m,apparent_temperature,relative_humidity_2m,weather_code,wind_speed_10m&timezone=auto";
  String w = httpGetRetry(url);
  if (w.length() > 0) {
    int ci = w.indexOf("\"current\":{");
    if (ci >= 0) w = w.substring(ci);
    temp = jsonNum(w, "temperature_2m");
    feels = jsonNum(w, "apparent_temperature");
    humidity = (int)jsonNum(w, "relative_humidity_2m");
    wcode = (int)jsonNum(w, "weather_code");
    wind = jsonNum(w, "wind_speed_10m");
  }

  String events[3];
  int eventCount = fetchEvents(ical, offset, events);

  if (LittleFS.exists("/photo.bin")) {
    File f = LittleFS.open("/photo.bin", "r");
    if (f && f.size() == PHOTO_W * PHOTO_H) {
      photoBuf = (uint8_t *)ps_malloc(PHOTO_W * PHOTO_H);
      if (photoBuf) f.read(photoBuf, PHOTO_W * PHOTO_H);
    }
    if (f) f.close();
  }
  const uint16_t pal565[6] = {GxEPD_BLACK, GxEPD_WHITE, GxEPD_RED, GxEPD_YELLOW, GxEPD_BLUE, GxEPD_GREEN};

  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  display.init(115200);
  u8g2Fonts.begin(display);
  u8g2Fonts.setFontMode(1);
  u8g2Fonts.setFontDirection(0);
  u8g2Fonts.setForegroundColor(GxEPD_BLACK);
  u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
  display.setRotation(0);
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.fillRect(0, 0, 800, 44, GxEPD_BLACK);
    display.setTextColor(GxEPD_WHITE);
    display.setFont(&FreeSans12pt7b);
    display.setCursor(24, 30);
    display.print("BRUCE - ESP32 SMART CLOCK");

    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSans18pt7b);
    display.setCursor(36, 100);
    display.print(dateStr);
    display.setCursor(36, 145);
    display.print(weekStr);
    display.setFont(&FreeSansBold24pt7b);
    display.setCursor(36, 220);
    display.print(timeStr);
    display.setFont(&FreeSans18pt7b);
    display.setTextColor(GxEPD_RED);
    display.setCursor(36, 275);
    display.printf("%s  %.1f C", city.c_str(), temp);
    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSans12pt7b);
    display.setCursor(36, 315);
    display.printf("%s  Feels %.1f C", weatherDesc(wcode).c_str(), feels);
    display.setCursor(36, 350);
    display.printf("Humidity %d%%  Wind %.0f km/h", humidity, wind);

    if (photoBuf) {
      for (int y = 0; y < PHOTO_H; y++)
        for (int x = 0; x < PHOTO_W; x++)
          display.drawPixel(460 + x, 64 + y, pal565[photoBuf[y * PHOTO_W + x] % 6]);
    } else {
      display.drawRect(460, 64, 316, 276, GxEPD_BLACK);
      display.fillCircle(720, 120, 26, GxEPD_YELLOW);
      display.fillTriangle(480, 340, 600, 200, 700, 340, GxEPD_GREEN);
      display.fillTriangle(600, 340, 700, 240, 776, 340, GxEPD_BLUE);
      display.setTextColor(GxEPD_BLACK);
      display.setFont(&FreeSans9pt7b);
      display.setCursor(560, 362);
      display.print("PHOTO");
    }

    display.drawFastHLine(0, 372, 800, GxEPD_BLACK);
    display.setFont(&FreeSans9pt7b);
    u8g2Fonts.setFont(u8g2_font_unifont_h_chinese4);
    for (int i = 0; i < eventCount; i++) {
      display.setTextColor(GxEPD_BLUE);
      display.setCursor(24, 400 + i * 28);
      display.printf("%d.", i + 1);
      u8g2Fonts.setCursor(60, 400 + i * 28);
      u8g2Fonts.print(events[i]);
    }
  } while (display.nextPage());
  display.hibernate();

  // 插住 USB 嗰陣唔好即刻深層睡眠，否則 USB port 消失、upload 唔到。
  // 有 USB：熄 Wi-Fi 省電，留醒最多 5 分鐘俾 upload，拔線就即刻瞓；
  // 5 分鐘後照瞓 60 秒，醒返刷新畫面，再俾下一個 5 分鐘 upload 窗口，
  // 咁插住 USB 用嗰陣個鐘都唔會停喺舊時間。
  // 冇 USB（電池）：照舊瞓 60 秒。
  if (power.isVbusIn() || power.getVbusVoltage() > 4000) {
    Serial.println("USB connected, staying awake for upload (max 5 min)");
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    unsigned long start = millis();
    while (millis() - start < 5UL * 60UL * 1000UL) {
      if (!power.isVbusIn() && power.getVbusVoltage() <= 4000) break;
      delay(1000);
    }
    Serial.println("USB awake window ended, deep sleep 60s");
  }

  esp_sleep_enable_timer_wakeup(60ULL * 1000000ULL);
  esp_deep_sleep_start();
}

void loop() { delay(10000); }
