#!/usr/bin/env python3
"""
ESP32 智能鐘 — 第一階段：喺電腦生成 800x480 鐘面圖

點行（Mac）：
    python3 clock_face.py

行完會喺同一個資料夾整出 clock-face.png。
之後部 Waveshare 相框到咗，就係將呢張圖俾佢顯示。

而家天氣同日程係手寫喺下面「你可以改嘅資料」嗰度，
下一步先接真天氣同 Google Calendar。
"""

from datetime import datetime
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

# ── 你可以改嘅資料 ──────────────────────────────────────────
WEATHER_LINE = "香港 寒冷大風 8°C"
WEATHER_DETAIL = "中午升至約 12–13°C · 唔使帶遮，著防風外套"
EVENTS = [
    ("星期一 12:30", "Lunch"),
    ("12/24 15:00後", "長沙酒店入住"),
    ("今日", "冇日曆活動"),
]
# ────────────────────────────────────────────────────────────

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
    d.rectangle([28, 252, 330, 260], fill=RED)
    d.text((28, 276), WEATHER_LINE, font=find_font(32), fill=BLACK)
    d.text((28, 318), WEATHER_DETAIL, font=find_font(20), fill=BLACK)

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
    for when, what in EVENTS:
        d.ellipse([x, 424, x + 14, 438], fill=GREEN)
        d.text((x + 22, 416), when, font=find_font(22), fill=BLACK)
        d.text((x + 22, 444), what, font=find_font(19), fill=BLACK)
        x += 256

    out = Path(__file__).parent / "clock-face.png"
    img.save(out)
    print(f"完成：{out}（{WIDTH}x{HEIGHT}）")


if __name__ == "__main__":
    main()
