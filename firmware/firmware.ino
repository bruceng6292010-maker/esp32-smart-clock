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
#include <Fonts/FreeSansBold18pt7b.h>
#include <Fonts/FreeSans18pt7b.h>
#include <Fonts/FreeSans12pt7b.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Wire.h>
#include "driver/rtc_io.h"
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>

#define EPD_DC 8
#define EPD_CS 9
#define EPD_SCK 10
#define EPD_MOSI 11
#define EPD_RST 12
#define EPD_BUSY 13
#define KEY_PIN 4  // KEY掣 GPIO4，低電平，官方config.h核實
int page = 0;        // 0=月曆日程 1=九天預報（存 NVS，restart/斷電都保留）
uint32_t lastSwitchEpoch = 0;  // 上次切版面嘅 NTP 時間（存 NVS）
bool manualSwitchPending = false;  // 撳KEY切咗，等 NTP 同步後更新 lastSwitchEpoch
volatile bool keyPressedFlag = false;  // 醒住嗰陣撳 KEY 嘅中斷旗標
void IRAM_ATTR keyISR() { keyPressedFlag = true; }

GxEPD2_7C<GxEPD2_730c_GDEP073E01, GxEPD2_730c_GDEP073E01::HEIGHT>
  display(GxEPD2_730c_GDEP073E01(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));
U8G2_FOR_ADAFRUIT_GFX u8g2Fonts;
XPowersPMU power;
Preferences prefs;
WebServer server(80);

// RTC_DATA_ATTR 喺呢塊板 ESP.restart() 後冇保留（Serial 證據：switch to page 1
// 之後 restart 變返 Page 0），所以版面狀態改存 NVS Preferences。
void savePageState() {
  Preferences ps;
  ps.begin("pagestate", false);
  ps.putInt("page", page);
  ps.putUInt("lastsw", lastSwitchEpoch);
  ps.end();
}
void loadPageState() {
  Preferences ps;
  ps.begin("pagestate", true);
  page = ps.getInt("page", 0);
  lastSwitchEpoch = ps.getUInt("lastsw", 0);
  ps.end();
  if (page != 0 && page != 1) page = 0;
}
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


String httpsGetRetry(String url) {
  for (int attempt = 1; attempt <= 3; attempt++) {
    WiFiClientSecure client;
    client.setInsecure();
    client.setHandshakeTimeout(30);
    HTTPClient http;
    http.setTimeout(15000);
    http.begin(client, url);
    int code = http.GET();
    if (code == 200) { String r = http.getString(); http.end(); return r; }
    http.end(); delay(1000);
  }
  return "";
}
// 天文台警告信號 -> 短中文（頂行紅色顯示）
String warningText(String w) {
  String out = "";
  auto add = [&](String t){ if(out.length()) out += " "; out += t; };
  if (w.indexOf("\"WTCSGNL\"") >= 0) {
    if (w.indexOf("\"TC10\"") >= 0) add("十號風球");
    else if (w.indexOf("\"TC9\"") >= 0) add("九號風球");
    else if (w.indexOf("\"TC8") >= 0) add("八號風球");
    else if (w.indexOf("\"TC3\"") >= 0) add("三號風球");
    else if (w.indexOf("\"TC1\"") >= 0) add("一號風球");
  }
  if (w.indexOf("WRAINB") >= 0) add("黑色暴雨");
  else if (w.indexOf("WRAINR") >= 0) add("紅色暴雨");
  else if (w.indexOf("WRAINA") >= 0) add("黃色暴雨");
  if (w.indexOf("\"WTS\"") >= 0) add("雷暴警告");
  if (w.indexOf("\"WHOT\"") >= 0) add("酷熱警告");
  if (w.indexOf("\"WCOLD\"") >= 0) add("寒冷警告");
  if (w.indexOf("\"WMSGNL\"") >= 0) add("強烈季候風");
  if (w.indexOf("WFIRER") >= 0) add("紅色火災");
  else if (w.indexOf("WFIREY") >= 0) add("黃色火災");
  if (w.indexOf("\"WL\"") >= 0) add("山泥傾瀉");
  if (w.indexOf("\"WFNTSA\"") >= 0) add("新界北部水浸");
  return out;
}
// 天氣圖示（六色繪圖）cx,cy 中心，約 36x28
// HKO icon: 50晴 51/52多雲 53/54驟雨 60多雲 61陰 62小雨 63雨 64大雨 65雷暴
// 70-77夜晴 80大風 81乾燥 82潮濕 83霧 84薄霧 85煙霞 90酷熱 91和暖 92清涼 93寒冷
void drawWeatherIcon(int cx, int cy, int icon, bool onWhite = false) {
  uint16_t cloudCol = onWhite ? GxEPD_BLUE : GxEPD_WHITE;
  auto sun = [&](int x,int y,int r){
    display.fillCircle(x,y,r,GxEPD_YELLOW);
    for(int a=0;a<8;a++){ float t=a*PI/4;
      display.drawLine(x+cos(t)*(r+2), y+sin(t)*(r+2), x+cos(t)*(r+6), y+sin(t)*(r+6), GxEPD_YELLOW); }
  };
  auto cloud = [&](int x,int y,uint16_t col){
    display.fillCircle(x-9,y+2,8,col); display.fillCircle(x,y-3,11,col);
    display.fillCircle(x+10,y+2,8,col); display.fillRect(x-16,y,32,9,col);
  };
  auto rain = [&](int x,int y,int n){
    for(int i=0;i<n;i++){ int dx=x-12+i*(24/(n>1?n-1:1));
      display.drawLine(dx,y,dx-3,y+8,GxEPD_BLUE); display.drawLine(dx+1,y,dx-2,y+8,GxEPD_BLUE); }
  };
  if (icon==50 || (icon>=70 && icon<=77)) { sun(cx,cy,10); }
  else if (icon==51 || icon==52) { sun(cx-9,cy-6,8); cloud(cx+4,cy+5,cloudCol); }
  else if (icon==53 || icon==54) { sun(cx-10,cy-7,7); cloud(cx+3,cy+2,cloudCol); rain(cx+3,cy+12,3); }
  else if (icon==60) { cloud(cx,cy,cloudCol); }
  else if (icon==61) { cloud(cx-4,cy-4,cloudCol); cloud(cx+5,cy+6,GxEPD_BLUE); }
  else if (icon==62) { cloud(cx,cy-5,cloudCol); rain(cx,cy+6,3); }
  else if (icon==63) { cloud(cx,cy-5,cloudCol); rain(cx,cy+6,4); }
  else if (icon==64) { cloud(cx,cy-6,GxEPD_BLUE); rain(cx,cy+5,5); }
  else if (icon==65) { cloud(cx,cy-6,GxEPD_BLUE);
    display.fillTriangle(cx+2,cy+4,cx-6,cy+16,cx+1,cy+16,GxEPD_YELLOW);
    display.fillTriangle(cx+1,cy+12,cx-4,cy+22,cx+6,cy+10,GxEPD_YELLOW); }
  else if (icon==83 || icon==84 || icon==85) {
    for(int i=0;i<3;i++) display.drawFastHLine(cx-16,cy-6+i*7,32,cloudCol); }
  else if (icon==80) {
    for(int i=0;i<3;i++){ display.drawFastHLine(cx-16,cy-7+i*7,24,cloudCol);
      display.drawCircle(cx+11,cy-7+i*7,4,cloudCol); } }
  else if (icon>=90 && icon<=93) { sun(cx,cy,9); }
  else { cloud(cx,cy,cloudCol); }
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

int fetchEvents(String icalUrl, long offset, String out[8]) {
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
    String bestStart[8];
    for (int i = 0; i < 8; i++) bestStart[i] = "99999999T999999";
    String bestTitle[8] = {"", "", "", "", "", "", "", ""};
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
          for (int i = 0; i < 8; i++) {
            if (utcStart < bestStart[i]) {
              for (int j = 7; j > i; j--) {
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
    for (int i = 0; i < 8; i++) {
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

// SHTC3 室內溫濕度：I2C 直讀，唔使裝 library
// 地址 0x70，同 PMU 共用 SDA47/SCL48
uint8_t shtc3Crc(uint8_t msb, uint8_t lsb) {
  uint8_t crc = 0xFF;
  uint8_t data[2] = {msb, lsb};
  for (int i = 0; i < 2; i++) {
    crc ^= data[i];
    for (int b = 0; b < 8; b++) {
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
    }
  }
  return crc;
}
bool shtc3Cmd(uint16_t cmd) {
  Wire.beginTransmission(0x70);
  Wire.write((uint8_t)(cmd >> 8));
  Wire.write((uint8_t)(cmd & 0xFF));
  return Wire.endTransmission() == 0;
}
bool readSHTC3(float &tempC, float &rh) {
  for (int attempt = 0; attempt < 3; attempt++) {
    if (!shtc3Cmd(0x3517)) { delay(5); continue; }  // wakeup
    delay(1);
    if (!shtc3Cmd(0x7866)) { shtc3Cmd(0xB098); delay(5); continue; }  // measure, temp first, no clock stretch
    delay(15);  // normal mode max 12.1ms
    uint8_t n = Wire.requestFrom(0x70, 6);
    if (n != 6) { shtc3Cmd(0xB098); delay(5); continue; }
    uint8_t b[6];
    for (int i = 0; i < 6; i++) b[i] = Wire.read();
    shtc3Cmd(0xB098);  // sleep
    if (shtc3Crc(b[0], b[1]) != b[2] || shtc3Crc(b[3], b[4]) != b[5]) continue;
    uint16_t rawT = ((uint16_t)b[0] << 8) | b[1];
    uint16_t rawH = ((uint16_t)b[3] << 8) | b[4];
    tempC = -45.0f + 175.0f * rawT / 65536.0f;
    rh = 100.0f * rawH / 65536.0f;
    return true;
  }
  return false;
}

void setup() {
  Serial.begin(115200);
  pinMode(KEY_PIN, INPUT_PULLUP);
  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  loadPageState();  // 由 NVS 讀返版面，restart 後唔會變返第一版
  if (cause == ESP_SLEEP_WAKEUP_EXT0) {  // 瞓緊撳KEY即刻切版面
    page = 1 - page;
    manualSwitchPending = true;  // NTP 同步後先更新計時起點
    Serial.printf("KEY pressed, switch to page %d\n", page);
    savePageState();
  }
  // 自動切換唔再靠 wake cause 計數：呢塊板 restart 連 RTC 記憶都唔保留，
  // wake cause 可能唔係 TIMER，wakeCount 永遠去唔到3，版面就唔切。
  // 改用真實時間：NTP 同步後比較 lastSwitchEpoch，夠180秒就切（見下面）。
  Serial.printf("Page %d lastSwitch %lu cause %d\n", page,
                (unsigned long)lastSwitchEpoch, (int)cause);
  // 等 KEY 放開先開中斷，避免 ext0 嗰下撳掣觸發多次
  unsigned long keyWait = millis();
  while (digitalRead(KEY_PIN) == LOW && millis() - keyWait < 3000) delay(10);
  keyPressedFlag = false;
  attachInterrupt(digitalPinToInterrupt(KEY_PIN), keyISR, FALLING);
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
  float indoorTemp = 0, indoorRH = 0;
  bool indoorOk = readSHTC3(indoorTemp, indoorRH);
  if (indoorOk) Serial.printf("Indoor %.1f C %.0f%% RH\n", indoorTemp, indoorRH);
  else Serial.println("SHTC3 read failed");
  Serial.println("Before LittleFS");
  LittleFS.begin(true);
  Serial.println("After LittleFS");

  prefs.begin("clock", true);
  String ssid = prefs.getString("ssid", "");
  String pass = prefs.getString("pass", "");
  String ical = prefs.getString("ical", "");
  long offset = 8 * 3600;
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


  configTime(offset, 0, "pool.ntp.org", "time.google.com");
  struct tm tmInfo;
  String dateStr = "", weekStr = "";
  if (getLocalTime(&tmInfo, 10000)) {
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d", &tmInfo);
    dateStr = buf;
    const char *weeks[] = {"Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday"};
    weekStr = weeks[tmInfo.tm_wday];
  }
  // 每3分鐘自動切換：用 NTP 真實時間判斷，唔靠 wake cause / 瞓醒次數。
  // 電池模式每分鐘醒一次刷新，夠180秒嗰次開機就切；USB 模式下面 loop 另有計時。
  {
    time_t nowEpoch = time(nullptr);
    if (nowEpoch > 1700000000) {  // NTP 同步成功先計
      if (manualSwitchPending || lastSwitchEpoch == 0) {
        lastSwitchEpoch = (uint32_t)nowEpoch;
        manualSwitchPending = false;
        savePageState();
      } else if (nowEpoch - (time_t)lastSwitchEpoch >= 180) {
        page = 1 - page;
        lastSwitchEpoch = (uint32_t)nowEpoch;
        Serial.printf("Auto switch (180s) to page %d\n", page);
        savePageState();
      }
    }
  }

  // 香港天文台開放數據：室外溫度濕度＋天氣圖示＋警告信號
  float outTemp = 0; int outRH = 0, hkoIcon = -1; bool outOk = false;
  String rhr = httpsGetRetry("https://data.weather.gov.hk/weatherAPI/opendata/weather.php?dataType=rhrread&lang=tc");
  if (rhr.length() > 0) {
    int ii = rhr.indexOf("\"icon\":[");
    if (ii >= 0) hkoIcon = rhr.substring(ii + 8).toInt();
    int ti = rhr.indexOf("\"place\":\"香港天文台\",\"value\":");
    if (ti >= 0) { outTemp = rhr.substring(ti + 34).toFloat(); outOk = true; }
    int hi = rhr.indexOf("\"humidity\"");
    if (hi >= 0) outRH = (int)jsonNum(rhr.substring(hi), "value");
  }
  String warn = warningText(httpsGetRetry("https://data.weather.gov.hk/weatherAPI/opendata/weather.php?dataType=warnsum&lang=tc"));
  Serial.printf("HKO out %.0fC %d%% icon %d warn %s\n", outTemp, outRH, hkoIcon, warn.c_str());

  String events[8];
  int eventCount = 0;
  struct Fc { String date, week; int hi, lo, maxrh, minrh, icon; };
  Fc fc[9]; int fcCount = 0;
  if (page == 0) {
    eventCount = fetchEvents(ical, offset, events);
  } else {
    String fnd = httpsGetRetry("https://data.weather.gov.hk/weatherAPI/opendata/weather.php?dataType=fnd&lang=tc");
    int pos = 0;
    while (fcCount < 9) {
      int i = fnd.indexOf("\"forecastDate\"", pos);
      if (i < 0) break;
      String seg = fnd.substring(i, i + 700);
      fc[fcCount].date = jsonStr(seg, "forecastDate");
      fc[fcCount].week = jsonStr(seg, "week");
      int a = seg.indexOf("\"forecastMaxtemp\"");
      fc[fcCount].hi = a >= 0 ? (int)jsonNum(seg.substring(a), "value") : 0;
      a = seg.indexOf("\"forecastMintemp\"");
      fc[fcCount].lo = a >= 0 ? (int)jsonNum(seg.substring(a), "value") : 0;
      a = seg.indexOf("\"forecastMaxrh\"");
      fc[fcCount].maxrh = a >= 0 ? (int)jsonNum(seg.substring(a), "value") : 0;
      a = seg.indexOf("\"forecastMinrh\"");
      fc[fcCount].minrh = a >= 0 ? (int)jsonNum(seg.substring(a), "value") : 0;
      fc[fcCount].icon = (int)jsonNum(seg, "ForecastIcon");
      fcCount++;
      pos = i + 10;
    }
    Serial.printf("Forecast days %d\n", fcCount);
  }

  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  display.init(115200);
  u8g2Fonts.begin(display);
  u8g2Fonts.setFontMode(1);
  u8g2Fonts.setFontDirection(0);
  u8g2Fonts.setForegroundColor(GxEPD_BLACK);
  u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
  display.setRotation(2);  // 相框倒轉擺，顯示旋轉180度
  display.setFullWindow();
  const char *monthNames[] = {"January","February","March","April","May","June",
                              "July","August","September","October","November","December"};
  // 月曆計算：星期一做第一欄
  int year = tmInfo.tm_year + 1900;
  int month = tmInfo.tm_mon;  // 0-11
  int today = tmInfo.tm_mday;
  struct tm firstTm = {};
  firstTm.tm_year = tmInfo.tm_year;
  firstTm.tm_mon = month;
  firstTm.tm_mday = 1;
  firstTm.tm_hour = 12;
  mktime(&firstTm);
  int firstCol = (firstTm.tm_wday + 6) % 7;  // Mon=0 ... Sun=6
  const int dimTable[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
  int daysInMonth = dimTable[month];
  if (month == 1 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) daysInMonth = 29;
  int prevMonth = (month + 11) % 12;
  int prevYear = (month == 0) ? year - 1 : year;
  int daysInPrev = dimTable[prevMonth];
  if (prevMonth == 1 && ((prevYear % 4 == 0 && prevYear % 100 != 0) || prevYear % 400 == 0)) daysInPrev = 29;

  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);

    // 頂行綠底白字：天氣圖示＋室外/室內溫濕，有警告加紅色
    display.fillRect(0, 0, 800, 44, GxEPD_GREEN);
    drawWeatherIcon(34, 22, hkoIcon);
    u8g2Fonts.setFont(u8g2_font_unifont_h_chinese4);
    u8g2Fonts.setForegroundColor(GxEPD_WHITE);
    u8g2Fonts.setBackgroundColor(GxEPD_GREEN);
    // 氣溫濕度數字放大一級（FreeSansBold18）：溫度黃色、濕度藍色
    // 藍字喺綠底對比太低，濕度加白色圓角底，藍字先睇得清
    int16_t tx, ty; uint16_t tw, th;
    int topX = 70;
    auto topSegment = [&](const char *label, bool ok, float temp, int rh) {
      u8g2Fonts.setForegroundColor(GxEPD_WHITE);
      u8g2Fonts.setBackgroundColor(GxEPD_GREEN);
      u8g2Fonts.setCursor(topX, 30);
      u8g2Fonts.print(label);
      topX += 36;
      String tStr = ok ? String(temp, 1) : "--";
      display.setFont(&FreeSansBold18pt7b);
      display.setTextColor(GxEPD_YELLOW);
      display.getTextBounds(tStr, 0, 0, &tx, &ty, &tw, &th);
      display.setCursor(topX, 34);
      display.print(tStr);
      // ° 符號字體冇，畫個小圓圈代替
      display.drawCircle(topX + tw + 6, 16, 4, GxEPD_YELLOW);
      display.drawCircle(topX + tw + 6, 16, 3, GxEPD_YELLOW);
      topX += tw + 18;
      String hStr = ok ? String(rh) + "%" : "--%";
      display.getTextBounds(hStr, 0, 0, &tx, &ty, &tw, &th);
      display.fillRoundRect(topX, 7, tw + 14, 31, 7, GxEPD_WHITE);
      display.setTextColor(GxEPD_BLUE);
      display.setCursor(topX + 7, 34);
      display.print(hStr);
      topX += tw + 30;
    };
    topSegment("室外", outOk, outTemp, outRH);
    topSegment("室內", indoorOk, indoorTemp, (int)(indoorRH + 0.5f));
    if (warn.length() > 0) {
      int wlen = 0; for (int k = 0; k < (int)warn.length(); k++) if ((warn[k] & 0xC0) != 0x80) wlen++;
      int wx = 788 - wlen * 16 - 16;
      display.fillRect(wx - 8, 6, wlen * 16 + 24, 32, GxEPD_RED);
      u8g2Fonts.setForegroundColor(GxEPD_WHITE);
      u8g2Fonts.setBackgroundColor(GxEPD_RED);
      u8g2Fonts.setCursor(wx, 30);
      u8g2Fonts.print(warn);
    }
    u8g2Fonts.setBackgroundColor(GxEPD_WHITE);

    if (page == 0) {
    // 左右各佔一半
    display.drawFastVLine(400, 44, 436, GxEPD_BLACK);

    // 左邊（400px）：年月＋星期
    int16_t bx, by; uint16_t bw, bh;
    display.setFont(&FreeSans18pt7b);
    display.setTextColor(GxEPD_BLACK);
    const char *monthAbbr[] = {"Jan","Feb","Mar","Apr","May","Jun",
                               "Jul","Aug","Sep","Oct","Nov","Dec"};
    String monthYear = String(today) + " " + monthAbbr[month] + " " + String(year);
    display.getTextBounds(monthYear, 0, 0, &bx, &by, &bw, &bh);
    display.setCursor((400 - bw) / 2, 92);
    display.print(monthYear);
    display.setFont(&FreeSans12pt7b);
    display.setTextColor(GxEPD_BLUE);
    display.getTextBounds(weekStr, 0, 0, &bx, &by, &bw, &bh);
    display.setCursor((400 - bw) / 2, 126);
    display.print(weekStr);

    // 左邊：月曆格 MON-SUN
    const char *dowNames[7] = {"MON","TUE","WED","THU","FRI","SAT","SUN"};
    const int calX = 14, calW = 372, colW = calW / 7;  // 每欄 53px
    const int dowY = 168, rowH = 48, firstRowY = 208;
    display.setFont(&FreeSans9pt7b);
    for (int c = 0; c < 7; c++) {
      display.setTextColor(c >= 5 ? GxEPD_RED : GxEPD_BLACK);
      display.getTextBounds(dowNames[c], 0, 0, &bx, &by, &bw, &bh);
      display.setCursor(calX + c * colW + (colW - bw) / 2, dowY);
      display.print(dowNames[c]);
    }
    display.setFont(&FreeSans12pt7b);
    for (int cell = 0; cell < 42; cell++) {
      int col = cell % 7;
      int row = cell / 7;
      int cx = calX + col * colW + colW / 2;
      int cy = firstRowY + row * rowH;
      int dayNum;
      bool inMonth = true;
      int rel = cell - firstCol + 1;
      if (rel < 1) { dayNum = daysInPrev + rel; inMonth = false; }
      else if (rel > daysInMonth) { dayNum = rel - daysInMonth; inMonth = false; }
      else dayNum = rel;
      bool isToday = inMonth && dayNum == today;
      if (isToday) display.fillCircle(cx, cy - 6, 19, GxEPD_GREEN);
      // 六色冇灰色：上下月日子用藍色代替
      display.setTextColor(isToday ? GxEPD_WHITE : (inMonth ? GxEPD_BLACK : GxEPD_BLUE));
      String d = String(dayNum);
      display.getTextBounds(d, 0, 0, &bx, &by, &bw, &bh);
      display.setCursor(cx - bw / 2, cy);
      display.print(d);
    }

    // 右邊：日程清單（唔顯示 Schedule 字）
    // 標題分兩行，用 getUTF8Width 量實際像素闊度用盡右邊（422..790）；
    // 英文按字轉行唔斬字，中文逐字可轉；最多顯示 6 項
    u8g2Fonts.setFont(u8g2_font_unifont_h_chinese4);
    int shown = eventCount > 6 ? 6 : eventCount;
    for (int i = 0; i < shown; i++) {
      int y = 72 + i * 68;
      String ev = events[i];
      String when = ev.substring(0, 11);   // "MM/DD HH:MM"
      String title = ev.length() > 13 ? ev.substring(13) : ev;
      display.setTextColor(GxEPD_RED);
      display.setFont(&FreeSans9pt7b);
      display.setCursor(422, y);
      display.print(when);
      // 按像素闊度分行：英文成個字一組唔斬，中文逐字；UTF-8 安全
      const int maxW = 790 - 422;
      String lines[2] = {"", ""};
      int li = 0;
      bool truncated = false;
      int k = 0;
      while (k < (int)title.length()) {
        // 攞下一個單位：英文/數字成個字，否則一個 UTF-8 字元
        int start = k;
        unsigned char c = title[k];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
          while (k < (int)title.length()) {
            unsigned char d = title[k];
            if ((d >= 'A' && d <= 'Z') || (d >= 'a' && d <= 'z') || (d >= '0' && d <= '9')) k++;
            else break;
          }
        } else {
          k++;
          while (k < (int)title.length() && (title[k] & 0xC0) == 0x80) k++;
        }
        String unit = title.substring(start, k);
        if (unit == " " && lines[li].length() == 0) continue;  // 行首唔要空格
        String cand = lines[li] + unit;
        if (u8g2Fonts.getUTF8Width(cand.c_str()) <= maxW) {
          lines[li] = cand;
        } else if (li == 0) {
          li = 1;
          if (unit != " ") lines[li] = unit;
        } else {
          truncated = true;
          break;
        }
      }
      String line1 = lines[0], line2 = lines[1];
      if (truncated) {
        while (line2.length() > 0 &&
               u8g2Fonts.getUTF8Width((line2 + "..").c_str()) > maxW) {
          // 刪走最後一個 UTF-8 字元
          int end = line2.length() - 1;
          while (end > 0 && (line2[end] & 0xC0) == 0x80) end--;
          line2 = line2.substring(0, end);
        }
        line2 += "..";
      }
      u8g2Fonts.setForegroundColor(GxEPD_BLACK);
      u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
      u8g2Fonts.setCursor(422, y + 24);
      u8g2Fonts.print(line1);
      if (line2.length() > 0) {
        u8g2Fonts.setCursor(422, y + 44);
        u8g2Fonts.print(line2);
      }
    }
    } else {
      // 第二版面：九天天氣預報（中文）
      u8g2Fonts.setFont(u8g2_font_unifont_h_chinese4);
      u8g2Fonts.setForegroundColor(GxEPD_BLACK);
      u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
      const char *title = "九天天氣預報";
      int tw2 = u8g2Fonts.getUTF8Width(title);
      u8g2Fonts.setCursor((800 - tw2) / 2, 84);
      u8g2Fonts.print(title);
      if (fcCount == 0) {
        const char *msg = "天氣預報攞唔到";
        u8g2Fonts.setCursor((800 - u8g2Fonts.getUTF8Width(msg)) / 2, 240);
        u8g2Fonts.print(msg);
      }
      for (int i = 0; i < fcCount; i++) {
        int cx = 44 + i * 88;  // 九欄，每欄88px
        if (i > 0) display.drawFastVLine(cx - 44, 110, 340, GxEPD_BLUE);
        // 日期 MM/DD
        String d = fc[i].date.length() == 8 ? fc[i].date.substring(4,6) + "/" + fc[i].date.substring(6,8) : fc[i].date;
        display.setFont(&FreeSans12pt7b);
        display.setTextColor(GxEPD_BLACK);
        int16_t bx2, by2; uint16_t bw2, bh2;
        display.getTextBounds(d, 0, 0, &bx2, &by2, &bw2, &bh2);
        display.setCursor(cx - bw2/2, 132);
        display.print(d);
        // 星期中文
        u8g2Fonts.setForegroundColor(GxEPD_BLUE);
        int ww = u8g2Fonts.getUTF8Width(fc[i].week.c_str());
        u8g2Fonts.setCursor(cx - ww/2, 162);
        u8g2Fonts.print(fc[i].week);
        // 天氣圖示
        drawWeatherIcon(cx, 205, fc[i].icon, true);
        // 最高溫紅 / 最低溫藍
        display.setFont(&FreeSansBold18pt7b);
        display.setTextColor(GxEPD_RED);
        display.getTextBounds(String(fc[i].hi), 0, 0, &bx2, &by2, &bw2, &bh2);
        display.setCursor(cx - bw2/2 - 4, 278);
        display.print(fc[i].hi);
        display.drawCircle(cx + bw2/2 + 2, 258, 4, GxEPD_RED);
        display.setTextColor(GxEPD_BLUE);
        display.getTextBounds(String(fc[i].lo), 0, 0, &bx2, &by2, &bw2, &bh2);
        display.setCursor(cx - bw2/2 - 4, 322);
        display.print(fc[i].lo);
        display.drawCircle(cx + bw2/2 + 2, 302, 4, GxEPD_BLUE);
        // 濕度範圍
        display.setFont(&FreeSans9pt7b);
        display.setTextColor(GxEPD_BLACK);
        String rh = String(fc[i].minrh) + "-" + String(fc[i].maxrh) + "%";
        display.getTextBounds(rh, 0, 0, &bx2, &by2, &bw2, &bh2);
        display.setCursor(cx - bw2/2, 362);
        display.print(rh);
        // 濕字字體冇，唔顯示標籤
      }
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
      if (keyPressedFlag || digitalRead(KEY_PIN) == LOW) {  // 醒住嗰陣撳KEY即切版面
        delay(50);
        if (keyPressedFlag || digitalRead(KEY_PIN) == LOW) {
          page = 1 - page;
          lastSwitchEpoch = (uint32_t)time(nullptr);
          Serial.printf("KEY while awake, switch to page %d\n", page);
          savePageState();  // 先寫入 NVS，restart 後讀得返
          ESP.restart();
        }
      }
      if (millis() - start >= 3UL * 60UL * 1000UL) {
        // 插住 USB 都要每3分鐘自動切版面，唔好等夠3次瞓醒（要18分鐘）
        page = 1 - page;
        lastSwitchEpoch = (uint32_t)time(nullptr);
        Serial.printf("USB 3min auto switch to page %d\n", page);
        savePageState();
        ESP.restart();
      }
      delay(200);
    }
    Serial.println("USB awake window ended, deep sleep 60s");
  }

  // 畫面刷新期間撳咗 KEY（中斷記低咗）：瞓之前切版面再畫
  if (keyPressedFlag) {
    page = 1 - page;
    lastSwitchEpoch = (uint32_t)time(nullptr);
    Serial.printf("KEY during refresh, switch to page %d\n", page);
    savePageState();
    ESP.restart();
  }

  esp_sleep_enable_timer_wakeup(60ULL * 1000000ULL);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)KEY_PIN, 0);  // 撳KEY低電平喚醒切版面
  rtc_gpio_pullup_en((gpio_num_t)KEY_PIN);
  rtc_gpio_pulldown_dis((gpio_num_t)KEY_PIN);
  esp_deep_sleep_start();
}

void loop() { delay(10000); }
