#!/usr/bin/env python3
"""
ESP32 智能鐘 — 第一階段：喺電腦生成 800x480 鐘面圖

點行（Mac）：
    python3 clock_face.py

行完會喺同一個資料夾整出 clock-face.png。
之後部 Waveshare 相框到咗，就係將呢張圖俾佢顯示。

天氣係真數據：程式先用 IP 估計所在城市（城市級），
再去 Open-Meteo 攞嗰個城市嘅即時天氣。咁相框送俾朋友，
插電連 Wi-Fi 就自動顯示朋友嗰邊嘅天氣，唔使改程式。

日程都係真數據：程式讀同一個資料夾入面 ical_url.txt
嗰條 Google Calendar 私人連結，攞即將到來嘅活動。
ical_url.txt 唔可以上 GitHub（.gitignore 已經擋住佢）。
"""

import json
import re
import urllib.request
from datetime import datetime, timedelta, timezone
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

WIDTH, HEIGHT = 800, 480
# E6 六色電子墨水大概做到嘅顏色，唔好用太淺嘅色
BLACK = (20, 20, 20)
WHITE = (250, 248, 240)
BLUE = (0, 40, 200)
RED = (200, 20, 20)
GREEN = (0, 130, 60)
YELLOW = (240, 190, 0)
LIGHT_BLUE = (205, 225, 240)

WEEKDAYS = ["星期一", "星期二", "星期三", "星期四", "星期五", "星期六", "星期日"]

# Open-Meteo 天氣代碼 → 中文講法
WEATHER_CODES = {
    0: "晴天", 1: "大致晴朗", 2: "部分多雲", 3: "多雲",
    45: "有霧", 48: "有霧",
    51: "毛毛雨", 53: "毛毛雨", 55: "毛毛雨",
    61: "有雨", 63: "有雨", 65: "大雨",
    71: "有雪", 73: "有雪", 75: "大雪",
    80: "驟雨", 81: "驟雨", 82: "大驟雨",
    95: "雷暴", 96: "雷暴", 99: "雷暴",
}


def fetch_json(url):
    """去一個網址攞 JSON 資料，變成 Python 字典。"""
    with urllib.request.urlopen(url, timeout=10) as response:
        return json.loads(response.read().decode("utf-8"))


def fetch_weather():
    """回傳 (天氣大字, 天氣細字)。攞唔到就回傳提示，唔會令程式死。"""
    try:
        # 第一步：用 IP 估計所在城市同座標（城市級，唔使設定）
        place = fetch_json("http://ip-api.com/json/?fields=status,city,lat,lon")
        city, lat, lon = place["city"], place["lat"], place["lon"]
        # 第二步：用座標去 Open-Meteo 攞即時天氣
        url = (
            "https://api.open-meteo.com/v1/forecast"
            f"?latitude={lat}&longitude={lon}"
            "&current=temperature_2m,weather_code,wind_speed_10m"
            "&timezone=auto"
        )
        current = fetch_json(url)["current"]
        temp = round(current["temperature_2m"])
        desc = WEATHER_CODES.get(current["weather_code"], "天氣")
        wind = round(current["wind_speed_10m"])
        return f"{city} {desc} {temp}°C", f"風速 {wind} km/h · 資料來自 Open-Meteo"
    except Exception as error:
        return "天氣攞唔到", f"檢查網絡再試（{error}）"


def parse_ics_time(value):
    """將 iCal 時間文字變成 datetime（本地時間）。"""
    value = value.strip()
    if value.endswith("Z"):  # UTC 時間，轉本地
        dt = datetime.strptime(value, "%Y%m%dT%H%M%SZ").replace(tzinfo=timezone.utc)
        return dt.astimezone().replace(tzinfo=None)
    if "T" in value:  # 有時間
        return datetime.strptime(value[:15], "%Y%m%dT%H%M%S")
    return datetime.strptime(value[:8], "%Y%m%d")  # 全日活動


def fetch_events(limit=3):
    """讀 ical_url.txt 條私人連結，攞即將到來嘅活動。
    第一次行未有連結，程式會叫你貼上，之後自動記住。"""
    url_file = Path(__file__).parent / "ical_url.txt"
    if not url_file.exists():
        print("第一次使用，請貼上你嘅 Google Calendar iCal 私人連結，")
        print("然後按 Enter（連結只會存喺呢部電腦，唔會上載）：")
        url = input("> ").strip()
        if not url:
            return [("未設定", "未貼上 iCal 連結")]
        url_file.write_text(url, encoding="utf-8")
        # 自動整 .gitignore，確保連結永遠唔會上 GitHub
        ignore_file = Path(__file__).parent / ".gitignore"
        existing = ignore_file.read_text(encoding="utf-8") if ignore_file.exists() else ""
        if "ical_url.txt" not in existing:
            ignore_file.write_text(existing + "ical_url.txt\nclock-face.png\n", encoding="utf-8")
        print("記住咗，下次唔使再貼。")
    try:
        url = url_file.read_text(encoding="utf-8").strip()
        with urllib.request.urlopen(url, timeout=15) as response:
            text = response.read().decode("utf-8", errors="replace")
        # iCal 摺行：以空格開頭嘅行係上一行嘅延續，先拼返埋
        text = re.sub(r"\r?\n[ \t]", "", text)
        now = datetime.now()
        upcoming = []
        for block in text.split("BEGIN:VEVENT")[1:]:
            summary = re.search(r"^SUMMARY:(.*)$", block, re.M)
            start = re.search(r"^DTSTART[^:]*:(.*)$", block, re.M)
            if not summary or not start:
                continue
            try:
                when = parse_ics_time(start.group(1))
            except ValueError:
                continue
            if when >= now - timedelta(hours=1):
                upcoming.append((when, summary.group(1).strip()))
        upcoming.sort()
        if not upcoming:
            return [("嚟緊", "冇日曆活動")]
        result = []
        for when, what in upcoming[:limit]:
            if when.date() == now.date():
                label = f"今日 {when:%H:%M}"
            elif when.date() == (now + timedelta(days=1)).date():
                label = f"明日 {when:%H:%M}"
            else:
                label = f"{when.month}/{when.day} {WEEKDAYS[when.weekday()]} {when:%H:%M}"
            result.append((label, what[:16]))
        return result
    except Exception as error:
        return [("日程攞唔到", str(error)[:24])]


def find_font(size):
    """喺 Mac 同 Linux 都搵到中文字體。"""
    candidates = [
        "/System/Library/Fonts/PingFang.ttc",          # Mac
        "/System/Library/Fonts/STHeiti Medium.ttc",   # Mac 舊版
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
        "/usr/share/fonts/opentype/noto/NotoSerifCJK-Bold.ttc",
    ]
    for path in candidates:
        if Path(path).exists():
            return ImageFont.truetype(path, size)
    return ImageFont.load_default(size=size)


def main():
    now = datetime.now()
    img = Image.new("RGB", (WIDTH, HEIGHT), WHITE)
    d = ImageDraw.Draw(img)

    # 頂欄
    d.rectangle([0, 0, WIDTH, 52], fill=BLACK)
    d.text((24, 12), "BRUCE · ESP32 SMART CLOCK", font=find_font(24), fill=WHITE)
    d.text((WIDTH - 130, 14), "800 × 480", font=find_font(22), fill=YELLOW)

    # 左：日期、時間、天氣
    date_text = f"{now.month}月{now.day}日 {WEEKDAYS[now.weekday()]}"
    d.text((28, 72), date_text, font=find_font(38), fill=BLUE)
    d.text((24, 118), now.strftime("%H:%M"), font=find_font(118), fill=BLACK)
    weather_line, weather_detail = fetch_weather()
    d.rectangle([28, 252, 330, 260], fill=RED)
    d.text((28, 276), weather_line, font=find_font(32), fill=BLACK)
    d.text((28, 318), weather_detail, font=find_font(20), fill=BLACK)

    # 右：相片輪播位（第二階段先放真相）
    box = [440, 72, 772, 348]
    d.rounded_rectangle(box, radius=14, fill=LIGHT_BLUE, outline=BLACK, width=3)
    d.ellipse([688, 96, 748, 156], fill=YELLOW)                       # 太陽
    d.polygon([(452, 348), (560, 220), (640, 348)], fill=BLUE)        # 山
    d.polygon([(540, 348), (640, 190), (720, 348)], fill=GREEN)
    d.polygon([(640, 348), (720, 240), (772, 348)], fill=RED)
    d.rectangle([456, 88, 580, 126], fill=WHITE)
    d.text((466, 94), "相片輪播", font=find_font(24), fill=BLACK)

    # 底：即將到來
    d.line([28, 372, 772, 372], fill=BLACK, width=2)
    d.text((28, 382), "即將到來", font=find_font(26), fill=RED)
    x = 28
    for when, what in fetch_events():
        d.ellipse([x, 424, x + 14, 438], fill=GREEN)
        d.text((x + 22, 416), when, font=find_font(22), fill=BLACK)
        d.text((x + 22, 444), what, font=find_font(19), fill=BLACK)
        x += 256

    out = Path(__file__).parent / "clock-face.png"
    img.save(out)
    print(f"完成：{out}（{WIDTH}x{HEIGHT}）")


if __name__ == "__main__":
    main()
