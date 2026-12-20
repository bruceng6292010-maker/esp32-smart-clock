#include <GxEPD2_7C.h>
#include <Fonts/FreeSansBold24pt7b.h>
#include <Wire.h>
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>

#define EPD_DC   8
#define EPD_CS   9
#define EPD_SCK  10
#define EPD_MOSI 11
#define EPD_RST  12
#define EPD_BUSY 13

GxEPD2_7C<GxEPD2_730c_GDEP073E01, GxEPD2_730c_GDEP073E01::HEIGHT>
  display(GxEPD2_730c_GDEP073E01(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));

XPowersPMU power;

void setup() {
  Serial.begin(115200);
  Wire.begin(47, 48);
  if (power.begin(Wire, AXP2101_SLAVE_ADDRESS, 47, 48)) {
    power.setALDO4Voltage(3300);
    power.enableALDO4();
    Serial.println("Display power on");
  } else {
    Serial.println("PMU not found");
  }
  delay(100);

  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  display.init(115200);
  display.setRotation(0);
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setFont(&FreeSansBold24pt7b);
    display.setTextColor(GxEPD_BLACK);
    display.setCursor(60, 120);
    display.print("Bruce Smart Clock");
    display.setTextColor(GxEPD_RED);
    display.setCursor(60, 200);
    display.print("First firmware!");
  } while (display.nextPage());
  Serial.println("Display done");
  display.hibernate();
}

void loop() {
  delay(10000);
}