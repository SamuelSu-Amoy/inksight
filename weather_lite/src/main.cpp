/*
 * InkWeather Lite —— ESP32-C3 + 4.2" 墨水屏（HINK-E042A13-A0 / SSD1619 主控）
 * 显示布局参照 InkBoard 的 weather 屏（4.2" 版）：
 *   顶栏(城市/更新时间/日期) + 当前天气(图标 + 7段大温度 + 三行详情)
 *   + 右侧未来三天 + 底部 24 小时气温曲线 / 降水概率柱状图
 *
 * 屏幕：HINK-E042A13-A0（4.2" 400x300，主控 SSD1619，与 GoodDisplay GDEH042Z96 同款）
 *       初始化序列参考 micropython-GDEH042Z96（SSD1619）
 * 板子：ESP32-C3 SuperMini + 速捷转接板
 * 引脚：SCK=4  MOSI=6  CS=7  DC=1  RST=2  BUSY=10（BOOT 键=GPIO9）
 * 数据：Open-Meteo（免费、免 key）厦门市同安区
 * 刷新：每 4 小时整点（0/4/8/12/16/20 点）唤醒一次，全刷后深度睡眠
 * 配网：首次上电或长按 BOOT 2 秒 → AP "InkWeather"（密码 12345678）→ 打开 192.168.4.1
 */

#include <Arduino.h>
#include <SPI.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <time.h>
#include <esp_sleep.h>

#include <Adafruit_GFX.h>
#include <U8g2_for_Adafruit_GFX.h>

// ── 引脚（ESP32-C3 SuperMini + 速捷转接板）──────────────
#define PIN_EPD_SCK   4
#define PIN_EPD_MOSI  6
#define PIN_EPD_CS    7
#define PIN_EPD_DC    1
#define PIN_EPD_RST   2
#define PIN_EPD_BUSY  10
#define PIN_BOOT      9

// ── 配置 ────────────────────────────────────────────────
#define CITY_NAME     "厦门 · 同安"
#define LAT           24.7230f
#define LON           118.1520f
#define REFRESH_HOURS 4
#define REFRESH_SEC   ((uint64_t)REFRESH_HOURS * 3600ULL)
#define WIFI_TIMEOUT_MS 20000
#define NHOUR 24

// 画布尺寸（横屏 400x300）
#define EPD_W 400
#define EPD_H 300
#define EPD_ROW_BYTES (EPD_W / 8)

#define GxEPD_WHITE 0xFFFF
#define GxEPD_BLACK 0x0000

// ── 1bit 画布（Adafruit_GFX 后端）───────────────────────
// 位=1 白、位=0 黑（与 SSD1619 的 RAM 约定一致）
class EpdCanvas : public Adafruit_GFX {
public:
    uint8_t fb[EPD_ROW_BYTES * EPD_H];

    EpdCanvas() : Adafruit_GFX(EPD_W, EPD_H) { clear(); }

    void clear() { memset(fb, 0xFF, sizeof(fb)); }

    void drawPixel(int16_t x, int16_t y, uint16_t color) override {
        if (x < 0 || y < 0 || x >= EPD_W || y >= EPD_H) return;
        uint16_t idx = (uint16_t)y * EPD_ROW_BYTES + (x >> 3);
        uint8_t bit = 0x80 >> (x & 7);
        if (color) fb[idx] |= bit;
        else       fb[idx] &= ~bit;
    }
};

EpdCanvas display;
U8G2_FOR_ADAFRUIT_GFX u8g2Fonts;
Preferences prefs;

// ── SSD1619 驱动（GDEH042Z96 初始化序列）────────────────
static void epdCmd(uint8_t c) {
    digitalWrite(PIN_EPD_DC, LOW);
    digitalWrite(PIN_EPD_CS, LOW);
    SPI.transfer(c);
    digitalWrite(PIN_EPD_CS, HIGH);
}

static void epdData(uint8_t d) {
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    SPI.transfer(d);
    digitalWrite(PIN_EPD_CS, HIGH);
}

static void epdData2(uint8_t a, uint8_t b) { epdData(a); epdData(b); }
static void epdData3(uint8_t a, uint8_t b, uint8_t c) { epdData(a); epdData(b); epdData(c); }
static void epdData4(uint8_t a, uint8_t b, uint8_t c, uint8_t d) { epdData(a); epdData(b); epdData(c); epdData(d); }

static void epdWaitBusy(uint32_t timeoutMs = 30000) {
    // SSD1619: BUSY=HIGH 表示忙
    uint32_t t0 = millis();
    while (digitalRead(PIN_EPD_BUSY) == HIGH) {
        delay(10);
        if (millis() - t0 > timeoutMs) {
            Serial.println("[EPD] busy timeout");
            return;
        }
    }
}

static void epdReset() {
    digitalWrite(PIN_EPD_RST, LOW);
    delay(10);
    digitalWrite(PIN_EPD_RST, HIGH);
    delay(10);
}

static void epdInit() {
    epdReset();
    epdWaitBusy();
    epdCmd(0x12); epdWaitBusy();          // SWRESET

    epdCmd(0x74); epdData(0x54);
    epdCmd(0x7E); epdData(0x3B);
    epdCmd(0x2B); epdData2(0x04, 0x63);
    epdCmd(0x0C); epdData4(0x8B, 0x9C, 0x96, 0x0F);
    epdCmd(0x01); epdData3(0x2B, 0x01, 0x00);   // 300 行
    epdCmd(0x11); epdData(0x01);                // Y 递减、X 递增
    epdCmd(0x44); epdData2(0x00, 0x31);         // X 窗口 0..49（400px / 8）
    epdCmd(0x45); epdData4(0x2B, 0x01, 0x00, 0x00); // Y 窗口 299..0
    epdCmd(0x3C); epdData(0x01);
    epdCmd(0x18); epdData(0x80);                // 内部温度
    epdCmd(0x22); epdData(0xB1);
    epdCmd(0x20); epdWaitBusy();
    epdCmd(0x4E); epdData(0x00);
    epdCmd(0x4F); epdData2(0x2B, 0x01);
    epdWaitBusy();
}

// 传一整屏数据：Y 递减模式 → 先送最底行（row 299）最后送 row 0
static void epdWritePlane(uint8_t cmd, const uint8_t *data, bool fillZero) {
    // 每次写平面都把地址指针复位到窗口起点（X=0, Y=299）
    epdCmd(0x4E); epdData(0x00);
    epdCmd(0x4F); epdData2(0x2B, 0x01);
    epdCmd(cmd);
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    for (int row = EPD_H - 1; row >= 0; row--) {
        if (fillZero) {
            for (int i = 0; i < EPD_ROW_BYTES; i++) SPI.transfer(0x00);
        } else {
            const uint8_t *p = data + row * EPD_ROW_BYTES;
            for (int i = 0; i < EPD_ROW_BYTES; i++) SPI.transfer(p[i]);
        }
    }
    digitalWrite(PIN_EPD_CS, HIGH);
}

static void epdRefresh() {
    epdCmd(0x22); epdData(0xC7);
    epdCmd(0x20);
    epdWaitBusy(30000);
}

// 把画布 fb 推到屏幕：0x24 黑白平面 + 0x26 红色平面（空，全 0）
static void epdPush(const uint8_t *frame) {
    epdWritePlane(0x24, frame, false);
    epdWritePlane(0x26, nullptr, true);
    epdRefresh();
}

// 用纯白刷一遍，清掉上一屏的残影
static void epdClearWhite() {
    static uint8_t white[EPD_ROW_BYTES * EPD_H];
    memset(white, 0xFF, sizeof(white));
    epdWritePlane(0x24, white, false);
    epdWritePlane(0x26, nullptr, true);
    epdRefresh();
}

static void epdSleep() {
    epdCmd(0x50); epdData(0xF7);
    epdCmd(0x02); epdWaitBusy();
    epdCmd(0x07); epdData(0xA5);
}

// ── 天气数据 ────────────────────────────────────────────
struct DayInfo {
    String date;      // "2026-12-17"
    int    code = -1;
    float  tmax = 0;
    float  tmin = 0;
    int    pop  = 0;
};

struct HourInfo {
    float temp = 0;
    int   pop  = 0;
    int   hour = 0;
};

struct WeatherData {
    bool  valid = false;
    float temp = 0, feels = 0, hum = 0, wind = 0, windDir = 0;
    int   code = -1;
    bool  isDay = true;
    HourInfo hours[NHOUR];
    int      nh = 0;
    DayInfo  days[4];
    int      nd = 0;
};
WeatherData wx;

// ── 天气代码 → 文案 / 图标（与 InkBoard 一致）────────────
enum IconKind { IC_CLEAR, IC_PARTLY, IC_CLOUDY, IC_FOG, IC_RAIN, IC_SNOW, IC_THUNDER };

static IconKind iconForCode(int code) {
    if (code == 0) return IC_CLEAR;
    if (code == 1 || code == 2) return IC_PARTLY;
    if (code == 3) return IC_CLOUDY;
    if (code == 45 || code == 48) return IC_FOG;
    if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) return IC_RAIN;
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return IC_SNOW;
    if (code >= 95) return IC_THUNDER;
    return IC_CLOUDY;
}

static const char *textForCode(int code) {
    if (code == 0) return "晴";
    if (code == 1) return "晴间多云";
    if (code == 2) return "多云";
    if (code == 3) return "阴";
    if (code == 45 || code == 48) return "雾";
    if (code >= 51 && code <= 57) return "毛毛雨";
    if (code == 61 || code == 80) return "小雨";
    if (code == 63 || code == 81) return "中雨";
    if (code == 65 || code == 82) return "大雨";
    if (code == 66 || code == 67) return "冻雨";
    if (code == 71 || code == 85) return "小雪";
    if (code == 73) return "中雪";
    if (code == 75 || code == 86) return "大雪";
    if (code == 77) return "雪粒";
    if (code >= 95) return (code == 95) ? "雷阵雨" : "雷阵雨伴冰雹";
    return "未知";
}

static const char *windDirText(float deg) {
    static const char *dirs[] = {"北风", "东北风", "东风", "东南风", "南风", "西南风", "西风", "西北风"};
    int i = (int)lroundf(((deg < 0 ? deg + 360 : deg)) / 45.0f) % 8;
    if (i < 0) i += 8;
    return dirs[i];
}

static int windLevel(float kmh) {
    static const float lim[] = {1, 6, 12, 20, 29, 39, 50, 62, 75, 89, 103, 118};
    for (int i = 0; i < 12; i++) if (kmh < lim[i]) return i;
    return 12;
}

// ── 绘制工具 ────────────────────────────────────────────
static void dottedH(int x0, int x1, int y) {
    for (int x = x0; x <= x1; x += 4) display.fillRect(x, y, 2, 1, GxEPD_BLACK);
}

// 7 段数码管大数字（移植自 InkBoard sevenseg.ts）
static const uint8_t SEG7[12] = {0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f, 0x00, 0x40};
static void hline7(int x, int y, int w) { if (w > 0) display.fillRect(x, y, w, 1, GxEPD_BLACK); }
static void vline7(int x, int y, int h) { if (h > 0) display.fillRect(x, y, 1, h, GxEPD_BLACK); }

static void draw7Number(int n, int x, int y, int cS, int nD) {
    int num = n < 0 ? -n : n;
    int S2 = 5 * cS, S3 = 2 * cS, S4 = 7 * cS;
    int x1 = cS + 1, x2 = S3 + S2 + 1, y1 = y + x1, y3 = y + S3 + S4 + 1;
    struct Seg { int ox, oy; bool horiz; };
    const Seg seg[7] = {
        {x1, y,       true},
        {x2, y1,      false},
        {x2, y3 + x1, false},
        {x1, 2 * y3 - y, true},
        {0,  y3 + x1, false},
        {0,  y1,      false},
        {x1, y3,      true},
    };
    int cnt = nD < 1 ? 1 : nD;
    int d = S2 + 3 * S3 + 2;
    int xLoc = x + cnt * d;
    for (; cnt > 0; cnt--) {
        int dig = (num > 9) ? num % 10 : ((nD < 0 && num == 0) ? 10 : num);
        xLoc -= d;
        num /= 10;
        for (int j = 0; j < 7; j++) {
            if (!(SEG7[dig] & (1 << j))) continue;
            int ox = seg[j].ox, oy = seg[j].oy;
            if (seg[j].horiz) {
                int w = S2, t = oy + S3, h = oy + cS, a = xLoc + ox + cS, b = oy;
                for (; b < h; b++, a--, w += 2) hline7(a, b, w);
                for (; b < t; b++, a++, w -= 2) hline7(a, b, w);
            } else {
                int w = S4, t = xLoc + ox + S3, h = xLoc + ox + cS, b = xLoc + ox, a = oy + cS;
                for (; b < h; b++, a--, w += 2) vline7(b, a, w);
                for (; b < t; b++, a++, w -= 2) vline7(b, a, w);
            }
        }
    }
}

static int size7w(int cS, int nD) { return nD * (11 * cS + 2) - 2 * cS; }
static int size7h(int cS) { return 20 * cS + 4; }

/** 大温度：返回右边缘 x */
static int drawBigTemperature(float t, int x, int y, int cS) {
    int v = (int)lroundf(t);
    int nD = (abs(v) > 9) ? 2 : 1;
    int szw = size7w(cS, nD);
    if (v < 0) {
        display.fillRect(x, y + size7h(cS) / 2 - cS, 4 * cS, 2 * cS, GxEPD_BLACK);
        x += 6 * cS;
    }
    draw7Number(abs(v), x, y, cS, nD);
    return x + szw;
}

// ── 天气图标（简化几何，黑白）───────────────────────────
static void drawSun(int cx, int cy, int r, bool rays) {
    display.fillCircle(cx, cy, r, GxEPD_BLACK);
    if (!rays) return;
    for (int i = 0; i < 8; i++) {
        float a = i * PI / 4.0f;
        int x1 = cx + (int)lroundf(cosf(a) * (r + r * 0.5f));
        int y1 = cy + (int)lroundf(sinf(a) * (r + r * 0.5f));
        int x2 = cx + (int)lroundf(cosf(a) * (r * 2.0f));
        int y2 = cy + (int)lroundf(sinf(a) * (r * 2.0f));
        display.drawLine(x1, y1, x2, y2, GxEPD_BLACK);
        display.drawLine(x1 + 1, y1, x2 + 1, y2, GxEPD_BLACK);
    }
}

static void drawMoon(int cx, int cy, int r) {
    display.fillCircle(cx, cy, r, GxEPD_BLACK);
    display.fillCircle(cx + (int)(r * 0.5f), cy - (int)(r * 0.35f), (int)(r * 0.85f), GxEPD_WHITE);
}

static void drawCloudShape(int x, int y, int s) {
    display.fillCircle(x + s * 52 / 100, y + s * 30 / 100, s * 24 / 100, GxEPD_BLACK);
    display.fillCircle(x + s * 27 / 100, y + s * 42 / 100, s * 17 / 100, GxEPD_BLACK);
    display.fillCircle(x + s * 76 / 100, y + s * 43 / 100, s * 16 / 100, GxEPD_BLACK);
    display.fillRect(x + s * 27 / 100, y + s * 42 / 100, s * 49 / 100, s * 17 / 100, GxEPD_BLACK);
}

static void drawWeatherIcon(IconKind k, bool isDay, int x, int y, int s) {
    if (k == IC_CLEAR) {
        if (isDay) drawSun(x + s / 2, y + s / 2, s / 5, true);
        else       drawMoon(x + s / 2, y + s / 2, s / 4);
        return;
    }
    if (k == IC_PARTLY) {
        if (isDay) drawSun(x + s * 30 / 100, y + s * 30 / 100, s * 13 / 100, true);
        else       drawMoon(x + s * 30 / 100, y + s * 30 / 100, s * 14 / 100);
        drawCloudShape(x + s * 18 / 100, y + s * 22 / 100, s * 78 / 100);
        return;
    }
    if (k == IC_FOG) {
        drawCloudShape(x, y - s * 12 / 100, s);
        for (int i = 0; i < 3; i++)
            display.fillRect(x + s * 10 / 100, y + s * (56 + i * 14) / 100, s * (80 - i * 14) / 100, s / 16, GxEPD_BLACK);
        return;
    }
    drawCloudShape(x, y - s * 4 / 100, s);
    if (k == IC_RAIN) {
        for (int i = -1; i <= 1; i++) {
            int bx = x + s / 2 + i * s / 5;
            int t = y + s * 68 / 100, b = y + s * 92 / 100;
            display.drawLine(bx, t, bx - s / 10, b, GxEPD_BLACK);
            display.drawLine(bx + 1, t, bx + 1 - s / 10, b, GxEPD_BLACK);
        }
    } else if (k == IC_SNOW) {
        for (int i = -1; i <= 1; i++)
            display.drawCircle(x + s / 2 + i * s / 5, y + s * 80 / 100, s / 16, GxEPD_BLACK);
    } else if (k == IC_THUNDER) {
        int cx = x + s / 2;
        int y0 = y + s * 66 / 100, y1 = y + s * 92 / 100;
        display.drawLine(cx + s / 12, y0, cx - s / 12, (y0 + y1) / 2, GxEPD_BLACK);
        display.drawLine(cx - s / 12, (y0 + y1) / 2, cx + s / 14, (y0 + y1) / 2, GxEPD_BLACK);
        display.drawLine(cx + s / 14, (y0 + y1) / 2, cx - s / 16, y1, GxEPD_BLACK);
        display.drawLine(cx + s / 12 + 1, y0, cx - s / 12 + 1, (y0 + y1) / 2, GxEPD_BLACK);
        display.drawLine(cx + s / 14 + 1, (y0 + y1) / 2, cx - s / 16 + 1, y1, GxEPD_BLACK);
    }
}

// ── 屏幕渲染 ────────────────────────────────────────────
static void showMessage(const char *line1, const char *line2) {
    display.clear();
    u8g2Fonts.setFontMode(1);
    u8g2Fonts.setForegroundColor(GxEPD_BLACK);
    u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
    u8g2Fonts.setFont(u8g2_font_wqy16_t_gb2312);
    u8g2Fonts.drawUTF8(16, 130, line1);
    u8g2Fonts.setFont(u8g2_font_wqy12_t_gb2312);
    u8g2Fonts.drawUTF8(16, 162, line2);
    epdPush(display.fb);
}

// 24 小时气温曲线 + 降水概率柱状图（对齐 InkBoard drawHourlyChart 4.2" 版）
static void drawHourlyChart(int x0, int y0, int x1, int y1) {
    if (wx.nh < 2) return;

    const int labelH = 14, valueH = 16, barsH = 22;
    const int smAsc = 12;
    const int thick = 1, gap = 4;
    const int barsBottom = y1 - labelH - 2;
    const int popTop = barsBottom - barsH - 3 - 7;         // 7 = 5x7 字体 ascent
    const int lineBottom = popTop - 3 - (gap + smAsc + thick);
    const int legendH = 14;
    const int lineTop = y0 + legendH + valueH;

    // ── 图例（右上角）：── 气温(℃)   ▮降水概率(%) ──
    u8g2Fonts.setFont(u8g2_font_wqy12_t_gb2312);
    int lbas = y0 + smAsc + 2;
    const char *lgPop = "降水概率(%)";
    int lx = x1 - u8g2Fonts.getUTF8Width(lgPop);
    u8g2Fonts.drawUTF8(lx, lbas, lgPop);
    for (int k = 3; k >= 1; k--) {
        int sw = 6, sh = 10;
        lx -= sw + (k == 3 ? 4 : 0);
        display.drawRect(lx, lbas - sh + 1, sw, sh, GxEPD_BLACK);
        if (k == 3) display.fillRect(lx + 1, lbas - sh + 2, sw - 2, sh - 2, GxEPD_BLACK);
        else if (k == 2) {
            for (int yy = lbas - sh + 2; yy <= lbas - 1; yy++)
                for (int xx = lx + 1; xx < lx + sw - 1; xx++)
                    if ((xx + yy) & 1) display.drawPixel(xx, yy, GxEPD_BLACK);
        }
    }
    const char *tl = "气温(℃)";
    lx -= 10 + u8g2Fonts.getUTF8Width(tl);
    u8g2Fonts.drawUTF8(lx, lbas, tl);
    int ly = lbas - 4;
    display.fillRect(lx - 16, ly, 12, 2, GxEPD_BLACK);
    display.fillCircle(lx - 8, ly + 1, 2, GxEPD_BLACK);

    // ── 坐标换算 ──
    float tmin = 1e9f, tmax = -1e9f;
    for (int i = 0; i < wx.nh; i++) {
        if (wx.hours[i].temp < tmin) tmin = wx.hours[i].temp;
        if (wx.hours[i].temp > tmax) tmax = wx.hours[i].temp;
    }
    float span = tmax - tmin;
    if (span < 4) span = 4;
    float mid = (tmin + tmax) / 2.0f;
    int padX = 12;
    float stepF = (float)(x1 - x0 - 2 * padX) / (wx.nh - 1);

    auto PX = [&](int i) { return (int)lroundf(x0 + padX + i * stepF); };
    auto PY = [&](float t) { return (int)lroundf(lineBottom - (t - mid + span / 2.0f) / span * (lineBottom - lineTop)); };

    // ── 降水概率柱 ──
    int barW = (int)stepF - 2;
    if (barW < 2) barW = 2;
    int lastRight = -10000;
    u8g2Fonts.setFont(u8g2_font_5x7_tf);
    for (int i = 0; i < wx.nh; i++) {
        int p = wx.hours[i].pop;
        int h = p > 0 ? (int)lroundf(p / 100.0f * barsH) : 0;
        if (h < 1 && p > 0) h = 1;
        int bx = PX(i) - barW / 2;
        if (h > 0) {
            display.drawRect(bx, barsBottom - h, barW, h, GxEPD_BLACK);
            for (int yy = barsBottom - h + 1; yy < barsBottom - 1; yy++)
                for (int xx = bx + 1; xx < bx + barW - 1; xx++)
                    if (((xx + yy) & 1) == 0) display.drawPixel(xx, yy, GxEPD_BLACK);
        }
        char nb[8];
        snprintf(nb, sizeof(nb), "%d", p);
        int nw = u8g2Fonts.getUTF8Width(nb);
        int nx = PX(i) - nw / 2;
        if (nx > lastRight + 1) {
            u8g2Fonts.drawUTF8(nx, barsBottom - h - 3, nb);
            lastRight = nx + nw;
        }
    }
    display.fillRect(x0, barsBottom, x1 - x0, 2, GxEPD_BLACK);

    // ── 气温折线 ──
    for (int i = 0; i + 1 < wx.nh; i++) {
        display.drawLine(PX(i), PY(wx.hours[i].temp), PX(i + 1), PY(wx.hours[i + 1].temp), GxEPD_BLACK);
    }

    // ── 每 4 小时：圆点 + 温度值 + 时刻 ──
    u8g2Fonts.setFont(u8g2_font_wqy12_t_gb2312);
    for (int i = 0; i < wx.nh; i += 4) {
        int px = PX(i), py = PY(wx.hours[i].temp);
        display.fillCircle(px, py, 2, GxEPD_BLACK);

        char tb[12];
        snprintf(tb, sizeof(tb), "%d°", (int)lroundf(wx.hours[i].temp));
        int tw = u8g2Fonts.getUTF8Width(tb);
        int vy = (py - gap - smAsc < lineTop) ? (py + gap + smAsc) : (py - gap);
        u8g2Fonts.drawUTF8(px - tw / 2, vy, tb);

        char hb[16];
        if (i == 0) strcpy(hb, "现在");
        else snprintf(hb, sizeof(hb), "%d时", wx.hours[i].hour);
        int hw = u8g2Fonts.getUTF8Width(hb);
        u8g2Fonts.drawUTF8(px - hw / 2, y1 - 2, hb);
    }
}

static void drawWeather(const struct tm *t) {
    static const char *wd[] = {"日", "一", "二", "三", "四", "五", "六"};
    const int W = 400, M = 10;

    display.clear();
    u8g2Fonts.setFontMode(1);
    u8g2Fonts.setForegroundColor(GxEPD_BLACK);
    u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
    u8g2Fonts.setFont(u8g2_font_wqy12_t_gb2312);

    // ── 顶栏 ──
    int titleBase = 22;
    int x = M;
    u8g2Fonts.drawUTF8(x, titleBase, CITY_NAME);
    x += u8g2Fonts.getUTF8Width(CITY_NAME);
    bool hasTime = (t && t->tm_year > 100);
    if (hasTime) {
        char up[40];
        snprintf(up, sizeof(up), "  更新于 %02d:%02d", t->tm_hour, t->tm_min);
        u8g2Fonts.drawUTF8(x, titleBase, up);
        char ds[40];
        snprintf(ds, sizeof(ds), "%d月%d日 星期%s", t->tm_mon + 1, t->tm_mday, wd[t->tm_wday % 7]);
        int dw = u8g2Fonts.getUTF8Width(ds);
        u8g2Fonts.drawUTF8(W - M - dw, titleBase, ds);
    }
    display.fillRect(M, 30, W - 2 * M, 2, GxEPD_BLACK);

    // ── 当前天气（左）──
    int iconSize = 64, curTop = 38;
    drawWeatherIcon(iconForCode(wx.code), wx.isDay, M, curTop, iconSize);
    int cS = 3;
    int tempX = M + iconSize + 8;
    int tEnd = drawBigTemperature(wx.temp, tempX, curTop + 2, cS);
    u8g2Fonts.drawUTF8(tEnd + 4, curTop + 2 + 12 + 2, "℃");

    int textTop = curTop + size7h(cS) + 14;
    int popNext = 0;
    for (int i = 0; i < 12 && i < wx.nh; i++)
        if (wx.hours[i].pop > popNext) popNext = wx.hours[i].pop;

    String la[3], lb[3];
    la[0] = String(textForCode(wx.code));
    lb[0] = String((int)lroundf(wx.days[0].tmin)) + "～" + String((int)lroundf(wx.days[0].tmax)) + "℃";
    la[1] = String("体感 ") + String((int)lroundf(wx.feels)) + "℃";
    lb[1] = String("湿度 ") + String((int)lroundf(wx.hum)) + "%";
    la[2] = String(windDirText(wx.windDir)) + " " + String(windLevel(wx.wind)) + "级";
    lb[2] = String("降水 ") + String(popNext) + "%";

    int maxW = 0;
    for (int i = 0; i < 3; i++) {
        int w2 = u8g2Fonts.getUTF8Width(la[i].c_str());
        if (w2 > maxW) maxW = w2;
    }
    int col2 = tempX + maxW + 10;
    for (int i = 0; i < 3; i++) {
        int y = textTop + i * 15;
        u8g2Fonts.drawUTF8(tempX, y, la[i].c_str());
        u8g2Fonts.drawUTF8(col2, y, lb[i].c_str());
    }

    // ── 未来三天（右侧行）──
    int fx0 = 236, rowH = 32, dIcon = 24;
    for (int i = 1; i <= 3 && i < wx.nd; i++) {
        int top = curTop + (i - 1) * rowH;
        int mid = top + rowH / 2;
        int lbas = mid + 4;

        String label;
        if (i == 1) label = "明天";
        else if (i == 2) label = "后天";
        else {
            if (hasTime) label = String("周") + wd[(t->tm_wday + i) % 7];
            else label = String("第3天");
        }
        u8g2Fonts.drawUTF8(fx0, lbas, label.c_str());
        drawWeatherIcon(iconForCode(wx.days[i].code), true, fx0 + 30, mid - dIcon / 2, dIcon);

        String range = String((int)lroundf(wx.days[i].tmin)) + "～" + String((int)lroundf(wx.days[i].tmax)) + "℃";
        int rx = fx0 + 30 + dIcon + 6;
        u8g2Fonts.drawUTF8(rx, lbas, range.c_str());

        if (wx.days[i].pop >= 30) {
            String ps = String(wx.days[i].pop) + "%";
            int pw = u8g2Fonts.getUTF8Width(ps.c_str());
            int rangeEnd = rx + u8g2Fonts.getUTF8Width(range.c_str());
            if (W - M - pw > rangeEnd + 2)
                u8g2Fonts.drawUTF8(W - M - pw, lbas, ps.c_str());
        }
        if (i > 1) dottedH(fx0, W - M, top);
    }

    // ── 底部 24h 图表 ──
    int currentBottom = max(curTop + iconSize, textTop + 2 * 15 + 4);
    int chartTop = max(currentBottom, curTop + 100) + 6;
    display.fillRect(M, chartTop - 4, W - 2 * M, 1, GxEPD_BLACK);
    drawHourlyChart(M, chartTop, W - M, 296);

    epdPush(display.fb);
}

// ── 天气请求 ────────────────────────────────────────────
static bool fetchWeather() {
    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(20000);

    HTTPClient http;
    http.setTimeout(20000);
    String url = String("https://api.open-meteo.com/v1/forecast?latitude=") + String(LAT, 4)
               + "&longitude=" + String(LON, 4)
               + "&current=temperature_2m,relative_humidity_2m,apparent_temperature,is_day,weather_code,wind_speed_10m,wind_direction_10m"
               + "&hourly=temperature_2m,precipitation_probability,weather_code"
               + "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
               + "&timezone=Asia%2FShanghai&forecast_days=5";
    if (!http.begin(client, url)) {
        Serial.println("[WX] http.begin failed");
        return false;
    }
    http.addHeader("User-Agent", "InkWeatherLite/1.0");
    int status = http.GET();
    Serial.printf("[WX] HTTP %d\n", status);
    if (status != 200) {
        http.end();
        return false;
    }
    String payload = http.getString();
    http.end();
    Serial.printf("[WX] payload %u bytes\n", (unsigned)payload.length());

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, payload);
    if (err) {
        Serial.printf("[WX] json error: %s\n", err.c_str());
        return false;
    }

    JsonObject cur = doc["current"];
    if (cur.isNull()) return false;

    wx.temp    = cur["temperature_2m"]        | 0.0f;
    wx.feels   = cur["apparent_temperature"]   | 0.0f;
    wx.hum     = cur["relative_humidity_2m"]   | 0.0f;
    wx.wind    = cur["wind_speed_10m"]         | 0.0f;
    wx.windDir = cur["wind_direction_10m"]     | 0.0f;
    wx.code    = cur["weather_code"]           | -1;
    wx.isDay   = (cur["is_day"] | 1) != 0;

    String curTime = cur["time"] | "";
    String hourStart = curTime.substring(0, 13) + ":00";   // "YYYY-MM-DDTHH:00"
    String today = curTime.substring(0, 10);

    // 24 小时（从当前小时开始）
    JsonArray ht = doc["hourly"]["time"];
    int i0 = 0;
    for (int i = 0; i < (int)ht.size(); i++) {
        const char *s = ht[i] | "";
        if (String(s) == hourStart) { i0 = i; break; }
    }
    wx.nh = 0;
    for (int k = 0; k < NHOUR; k++) {
        int i = i0 + k;
        if (i >= (int)ht.size()) break;
        wx.hours[k].temp = doc["hourly"]["temperature_2m"][i] | 0.0f;
        wx.hours[k].pop  = doc["hourly"]["precipitation_probability"][i] | 0;
        String ts = ht[i] | "";
        wx.hours[k].hour = ts.substring(11, 13).toInt();
        wx.nh = k + 1;
    }

    // 今天 + 未来 3 天
    JsonArray dt = doc["daily"]["time"];
    int j0 = 0;
    for (int i = 0; i < (int)dt.size(); i++) {
        const char *s = dt[i] | "";
        if (String(s) == today) { j0 = i; break; }
    }
    wx.nd = 0;
    for (int k = 0; k < 4; k++) {
        int j = j0 + k;
        if (j >= (int)dt.size()) break;
        const char *ds = dt[j] | "";
        wx.days[k].date = String(ds);
        wx.days[k].code = doc["daily"]["weather_code"][j] | -1;
        wx.days[k].tmax = doc["daily"]["temperature_2m_max"][j] | 0.0f;
        wx.days[k].tmin = doc["daily"]["temperature_2m_min"][j] | 0.0f;
        wx.days[k].pop  = doc["daily"]["precipitation_probability_max"][j] | 0;
        wx.nd = k + 1;
    }
    wx.valid = true;
    Serial.printf("[WX] %.1fC code=%d isDay=%d nh=%d nd=%d today %.0f~%.0f\n",
                  wx.temp, wx.code, (int)wx.isDay, wx.nh, wx.nd,
                  wx.days[0].tmin, wx.days[0].tmax);
    return wx.nh > 1 && wx.nd >= 3;
}

// ── 配网 Portal ─────────────────────────────────────────
static const char PORTAL_HTML[] PROGMEM = R"rawliteral(<!doctype html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>InkWeather 配网</title><style>body{font-family:-apple-system,sans-serif;margin:22px;background:#f6f6f6;color:#111}h2{margin:0 0 4px}p{color:#777;font-size:13px}input,button{width:100%;padding:12px;margin:8px 0;font-size:16px;box-sizing:border-box;border:1px solid #ccc;border-radius:8px}button{background:#111;color:#fff;border:0}</style></head><body><h2>InkWeather 配网</h2><p>仅支持 2.4GHz WiFi</p><form method="POST" action="/save"><input name="ssid" placeholder="WiFi 名称" required><input name="pass" type="password" placeholder="WiFi 密码"><button type="submit">保存并重启</button></form></body></html>)rawliteral";

static void runPortal() {
    WiFi.disconnect(true, true);
    WiFi.mode(WIFI_AP);
    WiFi.softAP("InkWeather", "12345678");
    IPAddress ip = WiFi.softAPIP();
    Serial.printf("[PORTAL] AP=InkWeather pwd=12345678 ip=%s\n", ip.toString().c_str());

    DNSServer dns;
    dns.start(53, "*", ip);

    WebServer web(80);
    web.on("/", HTTP_GET, [&web]() {
        web.send(200, "text/html; charset=utf-8", PORTAL_HTML);
    });
    web.on("/save", HTTP_POST, [&web]() {
        String s = web.arg("ssid");
        String p = web.arg("pass");
        if (s.length() == 0) {
            web.send(400, "text/plain; charset=utf-8", "SSID 不能为空");
            return;
        }
        prefs.begin("inkw", false);
        prefs.putString("ssid", s);
        prefs.putString("pass", p);
        prefs.end();
        web.send(200, "text/html; charset=utf-8",
                 "<meta charset=utf-8><h3>已保存，正在重启…</h3>");
        delay(1200);
        ESP.restart();
    });
    web.onNotFound([&web]() {
        web.send(200, "text/html; charset=utf-8", PORTAL_HTML);
    });
    web.begin();

    unsigned long t0 = millis();
    while (true) {
        dns.processNextRequest();
        web.handleClient();
        delay(2);
        if (millis() - t0 > 10UL * 60UL * 1000UL) ESP.restart();
    }
}

// ── 睡眠 ────────────────────────────────────────────────
static void sleepNow(uint64_t sec) {
    epdSleep();
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    Serial.printf("[SLEEP] deep sleep %llu s (%llu h)\n",
                  (unsigned long long)sec, (unsigned long long)(sec / 3600));
    Serial.flush();
    esp_sleep_enable_timer_wakeup(sec * 1000000ULL);
    esp_deep_sleep_start();
}

// 距下一个 4 小时整点的秒数（用 NTP 时间算）
static uint64_t secondsToNextBoundary() {
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    int secOfDay = t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
    int period = REFRESH_HOURS * 3600;
    int into = secOfDay % period;
    int remain = period - into;
    if (remain < 30) remain += period;   // 刚过整点就等下一轮
    return (uint64_t)remain;
}

// ── setup ───────────────────────────────────────────────
void setup() {
    Serial.begin(115200);
    delay(200);
    Serial.println("\n[InkWeather] boot (SSD1619 / HINK-E042A13-A0)");

    pinMode(PIN_BOOT, INPUT_PULLUP);
    pinMode(PIN_EPD_CS, OUTPUT);  digitalWrite(PIN_EPD_CS, HIGH);
    pinMode(PIN_EPD_DC, OUTPUT);  digitalWrite(PIN_EPD_DC, HIGH);
    pinMode(PIN_EPD_RST, OUTPUT); digitalWrite(PIN_EPD_RST, HIGH);
    pinMode(PIN_EPD_BUSY, INPUT_PULLUP);

    // C3 的 SPI.begin 必须给真实 MISO（-1 会失败），GPIO5 只是占位不接
    SPI.begin(PIN_EPD_SCK, 5, PIN_EPD_MOSI, PIN_EPD_CS);
    SPI.beginTransaction(SPISettings(4000000, MSBFIRST, SPI_MODE0));

    epdInit();
    u8g2Fonts.begin(display);
    epdClearWhite();          // 先刷一屏纯白，清掉旧残影

    // 长按 BOOT 2 秒 → 清除 WiFi 配置
    if (digitalRead(PIN_BOOT) == LOW) {
        unsigned long t = millis();
        while (digitalRead(PIN_BOOT) == LOW && millis() - t < 2000) delay(10);
        if (millis() - t >= 2000) {
            prefs.begin("inkw", false);
            prefs.clear();
            prefs.end();
            Serial.println("[CFG] WiFi config cleared");
        }
    }

    prefs.begin("inkw", true);
    String ssid = prefs.getString("ssid", "");
    String pass = prefs.getString("pass", "");
    prefs.end();

    if (ssid.length() == 0) {
        showMessage("配网模式", "连 WiFi「InkWeather」密码 12345678 → 浏览器打开 192.168.4.1");
        runPortal();
    }

    // 连接 WiFi
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.begin(ssid.c_str(), pass.c_str());
    Serial.printf("[WIFI] connecting %s ...\n", ssid.c_str());
    unsigned long t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_TIMEOUT_MS) delay(200);
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[WIFI] connect failed");
        showMessage("WiFi 连接失败", "请检查 2.4GHz 信号；长按 BOOT 2 秒可重新配网");
        sleepNow(REFRESH_SEC);
    }
    Serial.printf("[WIFI] connected %s\n", WiFi.localIP().toString().c_str());

    // NTP（北京时间）
    configTime(8 * 3600, 0, "ntp.aliyun.com", "pool.ntp.org", "time.windows.com");
    struct tm tmnow;
    memset(&tmnow, 0, sizeof(tmnow));
    bool haveTime = getLocalTime(&tmnow, 8000);
    if (!haveTime) Serial.println("[NTP] sync failed");

    // 如果离整点还差不到 90 秒，等一下子就到整点再刷
    if (haveTime) {
        int secOfDay = tmnow.tm_hour * 3600 + tmnow.tm_min * 60 + tmnow.tm_sec;
        int into = secOfDay % (REFRESH_HOURS * 3600);
        int remain = REFRESH_HOURS * 3600 - into;
        if (remain <= 90) {
            Serial.printf("[TIME] wait %d s to next boundary\n", remain);
            delay((remain + 1) * 1000);
        }
    }

    // 拉天气
    if (!fetchWeather()) {
        showMessage("天气获取失败", "4 小时后自动重试");
        uint64_t s = haveTime ? secondsToNextBoundary() : REFRESH_SEC;
        sleepNow(s);
    }

    // 刷新时间取此刻
    struct tm now2;
    if (getLocalTime(&now2, 100)) tmnow = now2;

    drawWeather(&tmnow);

    uint64_t sleepSec = haveTime ? secondsToNextBoundary() : REFRESH_SEC;
    sleepNow(sleepSec);
}

void loop() {
    // 不会走到这里（每次刷完直接 deep sleep）
}
