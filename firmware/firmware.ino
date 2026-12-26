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
#include <esp_system.h>  // esp_reset_reason() 分辨冷開機
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>

#define EPD_DC 8
#define EPD_CS 9
#define EPD_SCK 10
#define EPD_MOSI 11
#define EPD_RST 12
#define EPD_BUSY 13
#define KEY_PIN 4  // KEY掣 GPIO4，低電平，官方config.h核實
#define AXP_IRQ_PIN 21  // AXP2101 IRQ -> GPIO21（官方 v2.0 原理圖 GP21 AXP_IRQ），低電平
int page = 0;        // 0=月曆日程 1=九天預報 2=全屏相片 3=中文通勝（存 NVS，restart/斷電都保留）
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
unsigned long setupLastActivity = 0;  // 設定頁最後操作時間，閒置5分鐘自動入正常版面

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
  if (page < 0 || page > 3) page = 0;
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

// ===== 熄機清屏 =====
// 用法：開機按 PWR 一下（ONLEVEL 128ms）；關機長按 PWR 五秒，
// 清屏顯示「已關機」再軟件 shutdown。短按唔熄機。
// 舊版靠主流程 poll IRQ：下載天氣/iCal、NTP、刷新嗰陣主流程阻塞，
// poll 覆蓋唔到全部狀態，又無條件 clearIrqStatus，撳掣有機會俾清走，
// 所以有時熄到有時熄唔到。
// 新版用獨立 task 監察 AXP_IRQ pin（GPIO21，官方 v2.0 原理圖）：
// PWR 按下同放開各出一個 edge IRQ（status reg 0x49 bit0/bit1），
// task 計時，夠五秒未放開就清屏熄機，唔受主流程阻塞影響。
// Deep sleep 期間用 ext1（KEY GPIO4 + AXP_IRQ GPIO21，ANY_LOW）即刻醒，
// 唔使等每分鐘 timer。硬件長按斷電（OFFLEVEL）調到10秒做 failsafe，
// 清屏刷新約25秒，期間暫停硬件斷電（REG 0x22 bit1 btn_pwroff_en），
// 唔係會中途斷電刷新唔完。
bool pmuConfigured = false;
volatile bool pwrHolding = false;  // PWR 撳住未放（task 更新）
TaskHandle_t mainTaskHandle = nullptr;
SemaphoreHandle_t i2cMutex = nullptr;
void ensureI2cMutex() { if (!i2cMutex) i2cMutex = xSemaphoreCreateMutex(); }
void i2cLock() { ensureI2cMutex(); xSemaphoreTake(i2cMutex, portMAX_DELAY); }
void i2cUnlock() { if (i2cMutex) xSemaphoreGive(i2cMutex); }
// 熄機路徑用：主流程可能俾 suspend 嗰陣揸住 mutex，等唔到就照行，唔好死鎖
bool i2cLockTimeout() {
  ensureI2cMutex();
  return xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(500)) == pdTRUE;
}

// 以下 I2C helper 假設 caller 已 i2cLock()
void axpWriteReg(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(AXP2101_SLAVE_ADDRESS);
  Wire.write(reg);
  Wire.write(val);
  Wire.endTransmission();
}
uint8_t axpReadReg(uint8_t reg) {
  Wire.beginTransmission(AXP2101_SLAVE_ADDRESS);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return 0;
  if (Wire.requestFrom(AXP2101_SLAVE_ADDRESS, 1) != 1) return 0;
  return Wire.read();
}
void setBtnPowerOff(bool en) {
  // I2C read-modify-write REG 0x22 bit1 btn_pwroff_en
  uint8_t v = axpReadReg(0x22);
  axpWriteReg(0x22, en ? (v | 0x02) : (v & ~0x02));
}
void clearAxpIrqLocked() {
  axpWriteReg(0x48, 0xFF);
  axpWriteReg(0x49, 0xFF);
  axpWriteReg(0x4A, 0xFF);
}

void shutdownNow(const char *reason);  // forward
void powerKeyTask(void *arg) {
  pinMode(AXP_IRQ_PIN, INPUT_PULLUP);
  unsigned long pressStart = 0;
  while (true) {
    if (digitalRead(AXP_IRQ_PIN) == LOW) {
      i2cLock();
      uint8_t st = axpReadReg(0x49);
      if (st) axpWriteReg(0x49, st);  // write-1-to-clear，只清讀到嘅 bit
      i2cUnlock();
      bool edge = (st & 0x03) != 0;  // bit0/bit1 = PWR 按下/放開 edge
      if (edge && (st & 0x03) == 0x03 && !pwrHolding) {
        // 按下+放開一齊到（短按）：唔熄機
      } else if (edge && !pwrHolding) {
        pwrHolding = true;
        pressStart = millis();
        Serial.println("PWR pressed, hold 5s to shut down");
      } else if (edge && pwrHolding) {
        pwrHolding = false;
        Serial.println("PWR released, shutdown cancelled");
      }
      // long/short press bit 唔理，計時以 edge 為準
    }
    if (pwrHolding && millis() - pressStart >= 5000) {
      pwrHolding = false;
      // 主流程可能阻塞緊下載/刷新，先 suspend，唔好同清屏爭 SPI/I2C
      if (mainTaskHandle && mainTaskHandle != xTaskGetCurrentTaskHandle())
        vTaskSuspend(mainTaskHandle);
      shutdownNow("PWR held 5s");
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

void configurePowerKey() {
  ensureI2cMutex();
  i2cLock();
  setBtnPowerOff(true);  // 硬件長按斷電做 failsafe（清屏時先暫停）
  power.setPowerKeyPressOnTime(XPOWERS_POWERON_128MS);  // 按一下開機
  power.setPowerKeyPressOffTime(XPOWERS_POWEROFF_10S);  // 硬件斷電10秒，軟件5秒先行
  // IRQ enable 直接寫 register：只開 PWR edge/short/long（0x41 bit0-3），
  // 其他 IRQ 唔開，IRQ pin 先唔會俾無關事件拉低。
  axpWriteReg(0x40, 0x00);
  axpWriteReg(0x41, 0x0F);
  axpWriteReg(0x42, 0x00);
  clearAxpIrqLocked();
  i2cUnlock();
  pmuConfigured = true;
  static bool taskStarted = false;
  if (!taskStarted) {
    taskStarted = true;
    xTaskCreatePinnedToCore(powerKeyTask, "pwrkey", 4096, nullptr, 2, nullptr, 0);
  }
}

void drawShutdownScreen() {
  Wire.begin(47, 48);
  bool locked = i2cLockTimeout();
  if (power.begin(Wire, AXP2101_SLAVE_ADDRESS, 47, 48)) {
    power.setALDO4Voltage(3300);
    power.enableALDO4();
  }
  if (locked) i2cUnlock();
  delay(500);
  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  display.init(115200);
  u8g2Fonts.begin(display);
  u8g2Fonts.setFontMode(1);
  u8g2Fonts.setFontDirection(0);
  u8g2Fonts.setFont(u8g2_font_unifont_h_chinese4);
  display.setRotation(2);  // 相框倒轉擺，顯示旋轉180度
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    u8g2Fonts.setForegroundColor(GxEPD_BLACK);
    u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
    const char *msg = "已關機";
    int w = u8g2Fonts.getUTF8Width(msg);
    // 16px字體畫多次錯開扮粗大字
    for (int dx = 0; dx < 3; dx++)
      for (int dy = 0; dy < 3; dy++) {
        u8g2Fonts.setCursor((800 - w) / 2 + dx, 240 + dy);
        u8g2Fonts.print(msg);
      }
    const char *sub = "按 PWR 一下開機";
    u8g2Fonts.setForegroundColor(GxEPD_BLUE);
    u8g2Fonts.setCursor((800 - u8g2Fonts.getUTF8Width(sub)) / 2, 300);
    u8g2Fonts.print(sub);
  } while (display.nextPage());
  display.hibernate();
}
void shutdownNow(const char *reason) {
  Serial.printf("Shutdown request (%s), clearing screen\n", reason);
  ensureI2cMutex();
  // 主流程可能俾 suspend 嗰陣啱啱揸住 I2C mutex，等一陣攞唔到就照行
  bool locked = i2cLockTimeout();
  setBtnPowerOff(false);  // 清屏25秒期間唔好俾硬件長按斷電中途切斷
  clearAxpIrqLocked();
  if (locked) i2cUnlock();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  drawShutdownScreen();
  Serial.println("Screen cleared, power off");
  locked = i2cLockTimeout();
  power.shutdown();  // 軟件熄機（REG10H soft_pwroff）
  if (locked) i2cUnlock();
  delay(2000);
  // 如果 shutdown 冇切斷（例如插住 USB），入無限 deep sleep，
  // 畫面保持「已關機」，撳 KEY 先醒返。
  // 呢度唔用 AXP_IRQ wake：放開 PWR 嘅 edge 會即刻叫醒，循環。
  locked = i2cLockTimeout();
  clearAxpIrqLocked();
  if (locked) i2cUnlock();
  esp_sleep_enable_ext0_wakeup((gpio_num_t)KEY_PIN, 0);
  rtc_gpio_pullup_en((gpio_num_t)KEY_PIN);
  rtc_gpio_pulldown_dis((gpio_num_t)KEY_PIN);
  esp_deep_sleep_start();
}
// 舊版主流程 poll 已由 powerKeyTask 取代，保留空函數俾現有呼叫點
void pollPowerKey() {}

// 開機／設定頁使用說明畫面（中文，避開字體缺字如「濕」「撳」）
// 呼叫前要先開好熱點同 server，咁刷新嗰約25秒手機都連到 BruceClock-Setup，
// 唔會俾螢幕刷新阻塞開熱點；網頁回應可能要等刷新完，先至載入到。
void drawSetupInstructions() {
  Wire.begin(47, 48);
  i2cLock();
  bool pmuOk = power.begin(Wire, AXP2101_SLAVE_ADDRESS, 47, 48);
  if (pmuOk) {
    power.setALDO4Voltage(3300);
    power.enableALDO4();
    power.enableVbusVoltageMeasure();
  }
  i2cUnlock();
  if (pmuOk) configurePowerKey();  // 長按 PWR 五秒清屏熄機（獨立 task 監察）
  delay(500);
  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  display.init(115200);
  u8g2Fonts.begin(display);
  u8g2Fonts.setFontMode(1);
  u8g2Fonts.setFontDirection(0);
  u8g2Fonts.setFont(u8g2_font_unifont_h_chinese4);
  display.setRotation(2);  // 相框倒轉擺，顯示旋轉180度
  display.setFullWindow();
  const char *steps[5] = {
    "開機按 PWR 一下，關機長按 PWR 五秒等清屏",
    "手機連去 BruceClock-Setup",
    "瀏覽器開 192.168.4.1 設定 Wi-Fi 上載相片",
    "按「完成／開始使用」",
    "短按 KEY 切版面，每 3 分鐘自動切"
  };
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    // 綠色標題欄
    display.fillRect(0, 0, 800, 64, GxEPD_GREEN);
    u8g2Fonts.setForegroundColor(GxEPD_WHITE);
    u8g2Fonts.setBackgroundColor(GxEPD_GREEN);
    const char *title = "使用說明";
    int titleW = u8g2Fonts.getUTF8Width(title);
    // 字體得16px，畫兩次錯開1px扮粗體，標題醒目啲
    u8g2Fonts.setCursor((800 - titleW) / 2, 40);
    u8g2Fonts.print(title);
    u8g2Fonts.setCursor((800 - titleW) / 2 + 1, 40);
    u8g2Fonts.print(title);
    // 五個步驟：綠色圓圈數字＋中文說明
    for (int i = 0; i < 5; i++) {
      int cy = 112 + i * 68;
      display.fillCircle(84, cy - 6, 26, GxEPD_GREEN);
      display.setFont(&FreeSansBold18pt7b);
      display.setTextColor(GxEPD_WHITE);
      int16_t bx, by; uint16_t bw, bh;
      String num = String(i + 1);
      display.getTextBounds(num, 0, 0, &bx, &by, &bw, &bh);
      display.setCursor(84 - bw / 2, cy + 6);
      display.print(num);
      u8g2Fonts.setForegroundColor(GxEPD_BLACK);
      u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
      u8g2Fonts.setCursor(140, cy);
      u8g2Fonts.print(steps[i]);
      u8g2Fonts.setCursor(141, cy);  // 錯開1px扮粗體，易睇啲
      u8g2Fonts.print(steps[i]);
      if (i < 4) display.drawFastHLine(140, cy + 28, 600, GxEPD_BLUE);
    }
    // 頁腳提示
    const char *foot = "等 5 分鐘會自動開始使用";
    u8g2Fonts.setForegroundColor(GxEPD_BLUE);
    u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
    u8g2Fonts.setCursor((800 - u8g2Fonts.getUTF8Width(foot)) / 2, 462);
    u8g2Fonts.print(foot);
    server.handleClient();  // 刷新前處理一次請求，減少等待
  } while (display.nextPage());
  display.hibernate();
  setupLastActivity = millis();  // 刷新用咗時間，閒置5分鐘由畫面出好先計
}

void startSetupPortal() {
  setupLastActivity = millis();
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP("BruceClock-Setup");
  server.on("/", []() {
    setupLastActivity = millis();
    int n = WiFi.scanNetworks();
    String html = "<html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'></head><body style='font-family:sans-serif;padding:20px'>";
    html += "<h2>智能鐘設定</h2>";
    html += "<form action='/done' method='post'><p><button style='font-size:22px;padding:14px 30px;width:100%;background:#0a7d2c;color:#fff;border:0;border-radius:8px'>完成／開始使用</button></p></form>";
    html += "<p>唔使改設定就撳上面。5 分鐘冇操作會自動開始使用。</p><hr>";
    html += "<form action='/save' method='post'>";
    html += "<p>揀你屋企 Wi-Fi：<br><select name='ssid' style='font-size:18px;width:100%'>";
    for (int i = 0; i < n; i++) html += "<option>" + WiFi.SSID(i) + "</option>";
    html += "</select></p><p>Wi-Fi 密碼：<br><input name='pass' type='password' style='font-size:18px;width:100%'></p>";
    html += "<p>Google Calendar iCal 私人連結（可選）：<br><input name='ical' style='font-size:14px;width:100%'></p>";
    html += "<p><button style='font-size:20px;padding:10px 30px'>儲存</button></p></form>";
    html += "<hr><h2>上載相片</h2><p><input type='file' id='f' accept='image/*' style='font-size:18px'></p>";
    html += "<p><button onclick='up()' style='font-size:20px;padding:10px 30px'>上載相片</button></p><p id='msg'></p>";
    html += "<canvas id='c' width='800' height='480' style='width:100%' style='display:none'></canvas>";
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
      "const scale=Math.max(800/img.width,480/img.height);"
      "const w=img.width*scale,h=img.height*scale;"
      "ctx.drawImage(img,(800-w)/2,(480-h)/2,w,h);"
      "const d=ctx.getImageData(0,0,800,480);"
      "const px=d.data;"
      "const pal=[[0,0,0],[255,255,255],[255,0,0],[255,255,0],[0,0,255],[0,180,0]];"
      "const out=new Uint8Array(800*480);"
      "for(let y=0;y<480;y++){for(let x=0;x<800;x++){"
      "const i=(y*800+x)*4;"
      "let best=0,bd=1e12;"
      "for(let p=0;p<6;p++){"
      "const dr=px[i]-pal[p][0],dg=px[i+1]-pal[p][1],db=px[i+2]-pal[p][2];"
      "const dist=dr*dr+dg*dg+db*db;"
      "if(dist<bd){bd=dist;best=p;}}"
      "out[y*800+x]=best;"
      "const er=px[i]-pal[best][0],eg=px[i+1]-pal[best][1],eb=px[i+2]-pal[best][2];"
      "const spread=(dx,dy,f)=>{"
      "const nx=x+dx,ny=y+dy;"
      "if(nx<0||nx>=800||ny>=480)return;"
      "const j=(ny*800+nx)*4;"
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
  server.on("/done", HTTP_POST, []() {
    setupLastActivity = millis();
    server.send(200, "text/html", "<html><head><meta charset='utf-8'></head><body style='font-family:sans-serif;padding:20px'><h2>開始使用</h2><p>相框會重新開機，入返正常版面。</p></body></html>");
    delay(1000);
    ESP.restart();  // software restart，唔係冷開機，唔會再入設定頁
  });
  server.on("/save", HTTP_POST, []() {
    setupLastActivity = millis();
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
    setupLastActivity = millis();
    page = 2;  // 上載完即刻顯示相片版面
    savePageState();
    server.send(200, "text/plain", "ok");
    delay(1000);
    ESP.restart();
  }, []() {
    static File f;
    HTTPUpload &up = server.upload();
    if (up.status == UPLOAD_FILE_START) {
      f = LittleFS.open("/photo.bin", "w");
    } else if (up.status == UPLOAD_FILE_WRITE) {
      setupLastActivity = millis();
      if (f) f.write(up.buf, up.currentSize);
    } else if (up.status == UPLOAD_FILE_END) {
      if (f) f.close();
      Serial.printf("Photo received %d bytes\n", up.totalSize);
    }
  });
  server.begin();
  Serial.println("Setup portal: BruceClock-Setup / 192.168.4.1 (idle 5 min -> normal)");
  // 熱點同 server 開好先畫說明畫面，刷新期間手機照連到熱點
  drawSetupInstructions();
  while (true) {
    pollPowerKey();  // 設定頁長按 PWR 五秒清屏熄機（task 監察）
    server.handleClient();
    if (millis() - setupLastActivity >= 5UL * 60UL * 1000UL) {
      Serial.println("Setup portal idle 5 min, start normal pages");
      ESP.restart();  // software restart，唔會再入設定頁
    }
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
bool readSHTC3Locked(float &tempC, float &rh) {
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

bool readSHTC3(float &tempC, float &rh) {
  i2cLock();
  bool ok = readSHTC3Locked(tempC, rh);
  i2cUnlock();
  return ok;
}


// ===== 第四版面：中文通勝（12zodiacs API，每日攞一次 cache 落 LittleFS）=====
struct TungShing {
  bool ok = false;
  String lunar, pillar, yi, ji, clash, xi, cai, fu, nayin, color, shujiu;
  String rel[12];
};
TungShing tsData;

// JSON 入面 \uXXXX 解返做 UTF-8
String decodeUnicode(String s) {
  String out = "";
  for (int i = 0; i < (int)s.length(); i++) {
    if (s[i] == '\\' && i + 5 < (int)s.length() && s[i+1] == 'u') {
      long cp = strtol(s.substring(i+2, i+6).c_str(), nullptr, 16);
      if (cp < 0x80) out += (char)cp;
      else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
      else { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
      i += 5;
    } else if (s[i] == '\\' && i + 1 < (int)s.length()) {
      out += s[i+1]; i++;
    } else out += s[i];
  }
  return out;
}
String jsonStrU(String s, String key) { return decodeUnicode(jsonStr(s, key)); }
// API 回簡體，轉返繁體常用字
String tradConvert(String s) {
  const char *pairs[][2] = {{"东","東"},{"开","開"},{"满","滿"},{"执","執"},{"闭","閉"},
    {"冲","沖"},{"头","頭"},{"绿","綠"},{"蓝","藍"},{"黄","黃"},{"扫","掃"},{"书","書"},
    {"丧","喪"},{"葬","葬"},{"庆","慶"},{"业","業"},{"迁","遷"},{"账","賬"},{"债","債"}};
  for (auto &pr : pairs) s.replace(pr[0], pr[1]);
  return s;
}
// 宜忌英文譯中文：按關鍵詞對照（實測 API 常見詞），未知詞保留英文短版
String translateYiJi(String entry) {
  // 過濾 API 夾帶嘅來源宣傳字句，唔顯示
  const char *spam[] = {"12 zodiacs", "Source:", "数据来源", "AI assistant", "Full almanac"};
  for (auto *sp : spam) {
    int i = entry.indexOf(sp);
    if (i >= 0) entry = entry.substring(0, i);
  }
  entry.trim();
  if (entry.length() == 0) return "";
  static const char *table[][2] = {
    {"all major undertakings","諸事不宜"},{"any major undertaking","重大事項"},
    {"major announcements","重大宣布"},{"risky ventures","冒險"},
    {"blessing ceremonies","祈福"},{"gratitude rituals","感恩"},
    {"sacrifice","祭祀"},{"ancestor worship","祭祖"},{"ancestor veneration","祭祖"},
    {"tidying","掃舍"},{"sweeping","掃舍"},{"cleaning","清潔"},{"decluttering","整理"},
    {"bathing","沐浴"},{"haircut","剪髮"},{"grooming","修容"},
    {"study","讀書"},{"planning","籌劃"},{"quiet routines","靜養"},
    {"routine tasks","日常事務"},{"repairs","維修"},
    {"harvesting","收成"},{"collecting debts","收債"},{"accounting","結賬"},
    {"weddings","嫁娶"},{"wedding","嫁娶"},{"marriage","嫁娶"},
    {"signing contracts","簽約"},{"signing deals","簽約"},{"contracts","簽約"},
    {"housewarming","入伙"},{"open business","開業"},{"business openings","開業"},
    {"openings","開業"},{"opening","開業"},{"move house","搬屋"},{"moving","搬遷"},
    {"travel","出行"},{"ceremonies","慶典"},{"engagement","訂婚"},
    {"bed installation","安床"},{"caution in all things","諸事小心"},
    {"worship","祭祀"},{"consecration","開光"},{"prayer","祈禱"},
    {"start new ventures","開創新業"},{"seizing opportunities","把握機會"},
    {"bold initiatives","大膽行動"},{"groundbreaking","破土"},
    {"funerals","喪葬"},{"funeral","喪葬"},{"burials","安葬"},
    {"major purchases","大額購物"},{"major ceremonies","大型慶典"},
    {"legal disputes","訴訟"},{"legal matters","訴訟"},{"disputes","爭執"},
    {"resolving disputes","解紛"},{"settling disagreements","和解"},
    {"construction","動土"},{"renovation","裝修"},{"demolition","拆卸"},
    {"planting","種植"},{"trading","交易"},{"investment","投資"},
    {"medical","求醫"},{"litigation","訴訟"},{"purchase","購物"},
    {"announcement","宣布"},{"veto day","諸事不宜"}
  };
  String out = "";
  String low = entry; low.toLowerCase();
  // 按逗號同 · 分段逐段譯
  int start = 0;
  while (start <= (int)entry.length()) {
    int c1 = entry.indexOf(',', start);
    int c2 = entry.indexOf("\xC2\xB7", start);  // ·
    int end = (int)entry.length();
    if (c1 >= 0) end = min(end, c1);
    if (c2 >= 0) end = min(end, c2);
    String seg = low.substring(start, end);
    seg.trim();
    if (seg.length() > 0) {
      String zh = "";
      for (auto &pr : table) if (seg.indexOf(pr[0]) >= 0) { zh = pr[1]; break; }
      if (zh.length() == 0 && seg.length() <= 18) zh = entry.substring(start, end);
      zh.trim();
      if (zh.length() > 0 && out.indexOf(zh) < 0) {
        if (out.length()) out += " ";
        out += zh;
      }
    }
    if (end >= (int)entry.length()) break;
    start = end + ((c2 == end) ? 2 : 1);
  }
  return out;
}
String parseYiJi(String json, String key) {
  int i = json.indexOf("\"" + key + "\":[");
  if (i < 0) return "";
  int j = json.indexOf("]", i);
  String arr = json.substring(i, j);
  String out = "";
  int pos = 0;
  while (true) {
    int a = arr.indexOf('"', pos);
    if (a < 0) break;
    // 跳過 key 本身嗰對引號
    if (pos == 0) { pos = arr.indexOf('"', a + 1) + 1; continue; }
    int b = a + 1;
    while (b < (int)arr.length() && arr[b] != '"') { if (arr[b] == '\\') b++; b++; }
    String item = decodeUnicode(arr.substring(a + 1, b));
    String zh = translateYiJi(item);
    if (zh.length() > 0) { if (out.length()) out += " "; out += zh; }
    pos = b + 1;
  }
  return out;
}
String lunarDayCn(int d) {
  const char *ones[] = {"","一","二","三","四","五","六","七","八","九","十"};
  if (d <= 10) return String("初") + ones[d];
  if (d < 20) return String("十") + ones[d - 10];
  if (d == 20) return "二十";
  if (d < 30) return String("廿") + ones[d - 20];
  return "三十";
}
bool parseTungShing(String json) {
  if (json.indexOf("\"lunar\"") < 0) return false;
  int li = json.indexOf("\"lunar\"");
  String lunarSeg = json.substring(li, li + 300);
  int lm = (int)jsonNum(lunarSeg, "month");
  int ld = (int)jsonNum(lunarSeg, "day");
  const char *months[] = {"","正","二","三","四","五","六","七","八","九","十","冬","臘"};
  tsData.lunar = String("農曆") + (lm >= 1 && lm <= 12 ? months[lm] : "?") + "月" + lunarDayCn(ld);
  String yearGz = tradConvert(jsonStrU(lunarSeg, "year_gz_cn"));
  int pi = json.indexOf("\"day_pillar\"");
  String pillarSeg = pi >= 0 ? json.substring(pi, pi + 300) : "";
  String dayGz = tradConvert(jsonStrU(pillarSeg, "stem_cn") + jsonStrU(pillarSeg, "branch_cn"));
  int oi = json.indexOf("\"day_officer");
  String officer = oi >= 0 ? tradConvert(jsonStrU(json.substring(oi, oi + 200), "cn")) : "";
  tsData.pillar = yearGz + "年  " + dayGz + "日  " + officer + "日";
  tsData.yi = parseYiJi(json, "auspicious_for_yi");
  tsData.ji = parseYiJi(json, "avoid_ji");
  if (tsData.yi.length() == 0) tsData.yi = "諸事平常";
  if (tsData.ji.length() == 0) tsData.ji = "—";
  int ci = json.indexOf("\"clash\"");
  String clashSeg = ci >= 0 ? json.substring(ci, ci + 300) : "";
  String animalEn = jsonStr(clashSeg, "animal");
  const char *animalsEn[] = {"Rat","Ox","Tiger","Rabbit","Dragon","Snake","Horse","Goat","Monkey","Rooster","Dog","Pig"};
  const char *animalsCn[] = {"鼠","牛","虎","兔","龍","蛇","馬","羊","猴","雞","狗","豬"};
  String animalCn = animalEn;
  for (int k = 0; k < 12; k++) if (animalEn == animalsEn[k]) animalCn = animalsCn[k];
  String shaEn = jsonStr(json, "sha_direction");
  String shaCn = shaEn == "North" ? "北" : shaEn == "South" ? "南" :
                 shaEn == "East" ? "東" : shaEn == "West" ? "西" : shaEn;
  tsData.clash = "沖" + animalCn + "（" + tradConvert(jsonStrU(clashSeg, "branch_cn")) + "）  煞" + shaCn;
  int gi = json.indexOf("\"gods_direction\"");
  String godSeg = gi >= 0 ? json.substring(gi, gi + 300) : "";
  tsData.xi = tradConvert(jsonStrU(godSeg, "xi_cn"));
  tsData.cai = tradConvert(jsonStrU(godSeg, "cai_cn"));
  tsData.fu = tradConvert(jsonStrU(godSeg, "fu_cn"));
  int ni = json.indexOf("\"nayin\":[\"");
  tsData.nayin = ni >= 0 ? tradConvert(decodeUnicode(json.substring(ni + 10, json.indexOf('"', ni + 10)))) : "—";
  int ki = json.indexOf("\"lucky_colors\"");
  String color = ki >= 0 ? tradConvert(jsonStrU(json.substring(ki, ki + 300), "primary")) : "";
  int sp = color.indexOf(' ');
  if (sp > 0) color = color.substring(0, sp);
  tsData.color = color.length() ? color : "—";
  int si = json.indexOf("\"shujiu\":{");
  if (si >= 0) {
    String seg = json.substring(si, si + 200);
    const char *nums[] = {"","一","二","三","四","五","六","七","八","九"};
    int jiu = (int)jsonNum(seg, "jiu");
    tsData.shujiu = String(jiu >= 1 && jiu <= 9 ? nums[jiu] : "?") + "九第" +
                    String((int)jsonNum(seg, "day_n")) + "天";
  } else tsData.shujiu = "—";
  int mi = json.indexOf("\"map\":[");
  int pos = mi;
  for (int k = 0; k < 12; k++) {
    int r = json.indexOf("\"rel_cn\":\"", pos);
    if (r < 0) { tsData.rel[k] = "平"; continue; }
    int a = r + 10;
    int b = json.indexOf('"', a);
    tsData.rel[k] = tradConvert(decodeUnicode(json.substring(a, b)));
    pos = b;
  }
  tsData.ok = true;
  return true;
}
// 每日攞一次：同日 cache 直接用，唔重複 call API
void fetchTungShing(String dateStr) {
  if (dateStr.length() == 0) return;
  Preferences tp;
  tp.begin("tungshing", true);
  String cachedDate = tp.getString("date", "");
  tp.end();
  if (cachedDate == dateStr) {
    File f = LittleFS.open("/tungshing.json", "r");
    if (f) {
      String json = f.readString();
      f.close();
      if (parseTungShing(json)) { Serial.println("TungShing from cache"); return; }
    }
  }
  String json = httpsGetRetry("https://12zodiacs.com/wp-json/12z/v1/almanac/day?date=" + dateStr);
  if (json.length() > 0 && parseTungShing(json)) {
    File f = LittleFS.open("/tungshing.json", "w");
    if (f) { f.print(json); f.close(); }
    tp.begin("tungshing", false);
    tp.putString("date", dateStr);
    tp.end();
    Serial.println("TungShing fetched and cached");
  } else {
    Serial.println("TungShing fetch failed");
    tsData.ok = false;  // 畫面顯示提示，唔好空白
  }
}

void setup() {
  Serial.begin(115200);
  mainTaskHandle = xTaskGetCurrentTaskHandle();
  ensureI2cMutex();
  pinMode(KEY_PIN, INPUT_PULLUP);
  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  loadPageState();  // 由 NVS 讀返版面，restart 後唔會變返第一版
  esp_reset_reason_t resetReason = esp_reset_reason();
  Serial.printf("Reset reason %d wake cause %d\n", (int)resetReason, (int)cause);
  // 冷開機（PWR 開機／斷電重開）直接入設定頁，唔使長撳 KEY 同刷新鬥快。
  // Deep sleep 喚醒係 ESP_RST_DEEPSLEEP（timer 每分鐘醒、KEY ext0 醒都係），
  // ESP.restart() 係 ESP_RST_SW，兩者都唔入設定頁，照正常四版循環。
  if (resetReason == ESP_RST_POWERON) {
    Serial.println("Cold boot, setup portal");
    LittleFS.begin(true);
    startSetupPortal();  // 撳「完成／開始使用」或閒置5分鐘，restart 入正常版面
  }
  uint64_t ext1Mask = (cause == ESP_SLEEP_WAKEUP_EXT1) ? esp_sleep_get_ext1_wakeup_status() : 0;
  if (cause == ESP_SLEEP_WAKEUP_EXT1 && (ext1Mask & (1ULL << AXP_IRQ_PIN)) &&
      !(ext1Mask & (1ULL << KEY_PIN))) {
    // 瞓緊撳 PWR：ext1 即刻醒，唔等 timer。繼續計長按五秒：
    // 放開就取消（短按唔熄機，照正常刷新），夠五秒就清屏熄機。
    Serial.println("PWR wake from sleep, hold 5s to shut down");
    Wire.begin(47, 48);
    i2cLock();
    power.begin(Wire, AXP2101_SLAVE_ADDRESS, 47, 48);
    uint8_t st = axpReadReg(0x49);
    clearAxpIrqLocked();
    i2cUnlock();
    if ((st & 0x03) != 0x03) {  // 兩個 edge 一齊到 = 已放開，短按取消
      pinMode(AXP_IRQ_PIN, INPUT_PULLUP);
      unsigned long holdStart = millis();
      bool released = false;
      while (millis() - holdStart < 5000) {
        if (digitalRead(AXP_IRQ_PIN) == LOW) {
          i2cLock();
          uint8_t st2 = axpReadReg(0x49);
          if (st2) axpWriteReg(0x49, st2);
          i2cUnlock();
          if (st2 & 0x03) { released = true; break; }
        }
        delay(20);
      }
      if (!released) shutdownNow("PWR held 5s from sleep");
      Serial.println("PWR released, shutdown cancelled");
    }
  }
  if (cause == ESP_SLEEP_WAKEUP_EXT1 && (ext1Mask & (1ULL << KEY_PIN))) {  // 瞓緊撳KEY即刻切版面；長撳3秒入設定頁上載相片
    unsigned long holdStart = millis();
    while (digitalRead(KEY_PIN) == LOW && millis() - holdStart < 3000) delay(10);
    if (digitalRead(KEY_PIN) == LOW) {  // 長撳：入設定頁（BruceClock-Setup）
      Serial.println("KEY long press, setup portal");
      LittleFS.begin(true);
      startSetupPortal();
    }
    page = (page + 1) % 4;  // 四版循環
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
  i2cLock();
  bool pmuOk = power.begin(Wire, AXP2101_SLAVE_ADDRESS, 47, 48);
  if (pmuOk) {
    power.setALDO4Voltage(3300);
    power.enableALDO4();
    power.enableVbusVoltageMeasure();  // 俾下面偵測 USB 插入用
  }
  i2cUnlock();
  if (pmuOk) {
    configurePowerKey();  // 長按 PWR 五秒清屏熄機（獨立 task 監察）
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
    pollPowerKey();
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
        page = (page + 1) % 4;  // 四版循環
        lastSwitchEpoch = (uint32_t)nowEpoch;
        Serial.printf("Auto switch (180s) to page %d\n", page);
        savePageState();
      }
    }
  }

  if (page == 3) fetchTungShing(dateStr);

  // 香港天文台開放數據：室外溫度濕度＋天氣圖示＋警告信號
  float outTemp = 0; int outRH = 0, hkoIcon = -1; bool outOk = false;
  String rhr = (page >= 2) ? String("") : httpsGetRetry("https://data.weather.gov.hk/weatherAPI/opendata/weather.php?dataType=rhrread&lang=tc");
  if (rhr.length() > 0) {
    int ii = rhr.indexOf("\"icon\":[");
    if (ii >= 0) hkoIcon = rhr.substring(ii + 8).toInt();
    int ti = rhr.indexOf("\"place\":\"香港天文台\",\"value\":");
    if (ti >= 0) { outTemp = rhr.substring(ti + 34).toFloat(); outOk = true; }
    int hi = rhr.indexOf("\"humidity\"");
    if (hi >= 0) outRH = (int)jsonNum(rhr.substring(hi), "value");
  }
  String warn = (page >= 2) ? String("") : warningText(httpsGetRetry("https://data.weather.gov.hk/weatherAPI/opendata/weather.php?dataType=warnsum&lang=tc"));
  Serial.printf("HKO out %.0fC %d%% icon %d warn %s\n", outTemp, outRH, hkoIcon, warn.c_str());

  String events[8];
  int eventCount = 0;
  struct Fc { String date, week; int hi, lo, maxrh, minrh, icon; };
  Fc fc[9]; int fcCount = 0;
  if (page == 0) {
    eventCount = fetchEvents(ical, offset, events);
  } else if (page == 1) {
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

  // 第三版面：全屏相片由 LittleFS 讀入 PSRAM（800x480，一像素一byte，192000 bytes；
  // 分區 1.5MB SPIFFS/LittleFS，足夠存放）
  uint8_t *photoBuf = nullptr;
  if (page == 2) {
    File pf = LittleFS.open("/photo.bin", "r");
    if (pf && pf.size() == 800 * 480) {
      photoBuf = (uint8_t *)ps_malloc(800 * 480);
      if (photoBuf) pf.read(photoBuf, 800 * 480);
    }
    if (pf) pf.close();
    Serial.printf("Photo page, buf %s\n", photoBuf ? "ok" : "none");
  }

  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);

    if (page == 2) {
      // 第三版面：成版相片，冇頂行
      if (photoBuf) {
        const uint16_t pal[6] = {GxEPD_BLACK, GxEPD_WHITE, GxEPD_RED,
                                 GxEPD_YELLOW, GxEPD_BLUE, GxEPD_GREEN};
        for (int y = 0; y < 480; y++) {
          int x = 0;
          while (x < 800) {  // 橫向 run-length，減少 drawPixel 次數
            uint8_t c = photoBuf[y * 800 + x];
            int x2 = x + 1;
            while (x2 < 800 && photoBuf[y * 800 + x2] == c) x2++;
            if (c < 6 && c != 1) display.fillRect(x, y, x2 - x, 1, pal[c]);
            x = x2;
          }
        }
      } else {
        u8g2Fonts.setFont(u8g2_font_unifont_h_chinese4);
        u8g2Fonts.setForegroundColor(GxEPD_BLACK);
        u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
        const char *lines[] = {"未有相片", "長撳 KEY 三秒入設定頁",
                               "手機連去 BruceClock-Setup", "上載相片"};
        for (int i = 0; i < 4; i++) {
          int w = u8g2Fonts.getUTF8Width(lines[i]);
          u8g2Fonts.setCursor((800 - w) / 2, 200 + i * 36);
          u8g2Fonts.print(lines[i]);
        }
      }
    } else if (page == 3) {
      // 第四版面：中文通勝
      display.fillRect(0, 0, 800, 56, GxEPD_GREEN);
      u8g2Fonts.setFont(u8g2_font_unifont_h_chinese4);
      u8g2Fonts.setForegroundColor(GxEPD_WHITE);
      u8g2Fonts.setBackgroundColor(GxEPD_GREEN);
      u8g2Fonts.setCursor(24, 38); u8g2Fonts.print("中文通勝");
      u8g2Fonts.setCursor(25, 38); u8g2Fonts.print("中文通勝");
      const char *monthAbbr2[] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
      const char *weekCn[] = {"星期日","星期一","星期二","星期三","星期四","星期五","星期六"};
      String dateLine = String(today) + " " + monthAbbr2[month] + " " + String(year) + " " + weekCn[tmInfo.tm_wday];
      u8g2Fonts.setForegroundColor(GxEPD_YELLOW);
      u8g2Fonts.setCursor(776 - u8g2Fonts.getUTF8Width(dateLine.c_str()), 38);
      u8g2Fonts.print(dateLine);
      if (!tsData.ok) {
        u8g2Fonts.setForegroundColor(GxEPD_BLACK);
        u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
        const char *lines[] = {"通勝攞唔到", "可能未連到網絡", "下次自動再試，按 KEY 切版面"};
        for (int i = 0; i < 3; i++) {
          int w = u8g2Fonts.getUTF8Width(lines[i]);
          u8g2Fonts.setCursor((800 - w) / 2, 210 + i * 40);
          u8g2Fonts.print(lines[i]);
        }
      } else {
        // 農曆大字（16px字體錯開畫扮粗）
        u8g2Fonts.setForegroundColor(GxEPD_BLACK);
        u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
        for (int dx = 0; dx < 3; dx++) {
          u8g2Fonts.setCursor(24 + dx, 112);
          u8g2Fonts.print(tsData.lunar);
        }
        u8g2Fonts.setForegroundColor(GxEPD_BLUE);
        u8g2Fonts.setCursor(24, 146); u8g2Fonts.print(tsData.pillar);
        u8g2Fonts.setCursor(25, 146); u8g2Fonts.print(tsData.pillar);
        display.drawFastHLine(24, 162, 460, GxEPD_BLACK);
        // 宜忌（最多兩行）
        auto drawYiJi = [&](int y, uint16_t col, const char *label, String text) {
          display.fillRect(24, y - 20, 36, 36, col);
          u8g2Fonts.setForegroundColor(GxEPD_WHITE);
          u8g2Fonts.setBackgroundColor(col);
          u8g2Fonts.setCursor(34, y + 4); u8g2Fonts.print(label);
          u8g2Fonts.setForegroundColor(GxEPD_BLACK);
          u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
          String rest = text;
          for (int ln = 0; ln < 2 && rest.length() > 0; ln++) {
            String line = rest;
            while (line.length() > 0 && u8g2Fonts.getUTF8Width(line.c_str()) > 410) {
              int cut = line.lastIndexOf(' ');
              if (cut <= 0) break;
              line = line.substring(0, cut);
            }
            u8g2Fonts.setCursor(76, y + 4 + ln * 26);
            u8g2Fonts.print(line);
            u8g2Fonts.setCursor(77, y + 4 + ln * 26);
            u8g2Fonts.print(line);
            rest = (line.length() < (int)rest.length()) ? rest.substring(line.length() + 1) : "";
          }
        };
        drawYiJi(196, GxEPD_GREEN, "宜", tsData.yi);
        drawYiJi(262, GxEPD_RED, "忌", tsData.ji);
        u8g2Fonts.setForegroundColor(GxEPD_RED);
        u8g2Fonts.setCursor(24, 330); u8g2Fonts.print(tsData.clash);
        u8g2Fonts.setCursor(25, 330); u8g2Fonts.print(tsData.clash);
        // 右邊今日吉方
        display.fillRect(520, 76, 256, 34, GxEPD_BLUE);
        u8g2Fonts.setForegroundColor(GxEPD_WHITE);
        u8g2Fonts.setBackgroundColor(GxEPD_BLUE);
        u8g2Fonts.setCursor(536, 100); u8g2Fonts.print("今日吉方");
        display.drawRect(520, 76, 256, 34 + 6 * 36, GxEPD_BLACK);
        String labels[6] = {"喜神","財神","福神","納音","幸運色","數九"};
        String values[6] = {tsData.xi, tsData.cai, tsData.fu, tsData.nayin, tsData.color, tsData.shujiu};
        for (int i = 0; i < 6; i++) {
          int y = 138 + i * 36;
          u8g2Fonts.setForegroundColor(GxEPD_BLACK);
          u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
          u8g2Fonts.setCursor(536, y); u8g2Fonts.print(labels[i]);
          u8g2Fonts.setForegroundColor(i % 2 ? GxEPD_RED : GxEPD_BLUE);
          u8g2Fonts.setCursor(640, y); u8g2Fonts.print(values[i]);
          u8g2Fonts.setCursor(641, y); u8g2Fonts.print(values[i]);
        }
        u8g2Fonts.setForegroundColor(GxEPD_BLUE);
        const char *credit = "資料 12zodiacs.com";
        u8g2Fonts.setCursor(776 - u8g2Fonts.getUTF8Width(credit), 346);
        u8g2Fonts.print(credit);
        // 生肖運程 6x2
        u8g2Fonts.setForegroundColor(GxEPD_BLACK);
        u8g2Fonts.setCursor(24, 372); u8g2Fonts.print("生肖運程");
        const char *animalsCn2[] = {"鼠","牛","虎","兔","龍","蛇","馬","羊","猴","雞","狗","豬"};
        for (int k = 0; k < 12; k++) {
          int x = 24 + (k % 6) * 128;
          int y = 384 + (k / 6) * 46;
          String rel = tsData.rel[k];
          bool good = (rel == "三合" || rel == "六合");
          bool bad = (rel == "沖");
          bool harm = (rel == "害");
          if (good) display.fillRect(x, y, 120, 40, GxEPD_GREEN);
          else if (bad) display.fillRect(x, y, 120, 40, GxEPD_RED);
          else if (harm) display.fillRect(x, y, 120, 40, GxEPD_YELLOW);
          else display.drawRect(x, y, 120, 40, GxEPD_BLACK);
          uint16_t bg = good ? GxEPD_GREEN : bad ? GxEPD_RED : harm ? GxEPD_YELLOW : GxEPD_WHITE;
          u8g2Fonts.setForegroundColor((good || bad) ? GxEPD_WHITE : GxEPD_BLACK);
          u8g2Fonts.setBackgroundColor(bg);
          String cell = String(animalsCn2[k]) + "  " + rel;
          u8g2Fonts.setCursor(x + 14, y + 27); u8g2Fonts.print(cell);
          u8g2Fonts.setCursor(x + 15, y + 27); u8g2Fonts.print(cell);
        }
      }
    } else {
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
    }  // page 0/1（有頂行）

  } while (display.nextPage());
  display.hibernate();

  // 插住 USB 嗰陣唔好即刻深層睡眠，否則 USB port 消失、upload 唔到。
  // 有 USB：熄 Wi-Fi 省電，留醒最多 5 分鐘俾 upload，拔線就即刻瞓；
  // 5 分鐘後照瞓 60 秒，醒返刷新畫面，再俾下一個 5 分鐘 upload 窗口，
  // 咁插住 USB 用嗰陣個鐘都唔會停喺舊時間。
  // 冇 USB（電池）：照舊瞓 60 秒。
  auto usbPresent = []() {
    i2cLock();
    bool v = power.isVbusIn() || power.getVbusVoltage() > 4000;
    i2cUnlock();
    return v;
  };
  if (usbPresent()) {
    Serial.println("USB connected, staying awake for upload (max 5 min)");
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    unsigned long start = millis();
    while (millis() - start < 5UL * 60UL * 1000UL) {
      pollPowerKey();  // USB 留醒期間長按 PWR 五秒清屏熄機（task 監察）
      if (!usbPresent()) break;
      if (digitalRead(KEY_PIN) == LOW) {  // 醒住嗰陣：短撳KEY切版面，長撳3秒入設定頁
        unsigned long holdStart = millis();
        while (digitalRead(KEY_PIN) == LOW && millis() - holdStart < 3000) delay(10);
        if (digitalRead(KEY_PIN) == LOW) {
          Serial.println("KEY long press, setup portal");
          startSetupPortal();
        }
        page = (page + 1) % 4;  // 四版循環
        lastSwitchEpoch = (uint32_t)time(nullptr);
        Serial.printf("KEY while awake, switch to page %d\n", page);
        savePageState();  // 先寫入 NVS，restart 後讀得返
        ESP.restart();
      }
      keyPressedFlag = false;
      if (millis() - start >= 3UL * 60UL * 1000UL) {
        // 插住 USB 都要每3分鐘自動切版面，唔好等夠3次瞓醒（要18分鐘）
        page = (page + 1) % 4;  // 四版循環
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
    page = (page + 1) % 4;  // 四版循環
    lastSwitchEpoch = (uint32_t)time(nullptr);
    Serial.printf("KEY during refresh, switch to page %d\n", page);
    savePageState();
    ESP.restart();
  }

  // PWR 撳住嗰陣唔好瞓：等放開，或者夠五秒俾 task 清屏熄機
  while (pwrHolding) delay(50);
  esp_sleep_enable_timer_wakeup(60ULL * 1000000ULL);
  // KEY 切版面 + AXP_IRQ（PWR 長按熄機）都即刻喚醒，唔等 timer
  esp_sleep_enable_ext1_wakeup((1ULL << KEY_PIN) | (1ULL << AXP_IRQ_PIN),
                               ESP_EXT1_WAKEUP_ANY_LOW);
  rtc_gpio_pullup_en((gpio_num_t)KEY_PIN);
  rtc_gpio_pulldown_dis((gpio_num_t)KEY_PIN);
  rtc_gpio_pullup_en((gpio_num_t)AXP_IRQ_PIN);
  rtc_gpio_pulldown_dis((gpio_num_t)AXP_IRQ_PIN);
  esp_deep_sleep_start();
}

void loop() { delay(10000); }
