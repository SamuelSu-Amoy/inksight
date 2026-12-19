/*
 * 同安看板（iDevice ESP32-S3 + 5.83" 四色 648x480 JD79665）
 *
 * 布局（参照 InkBoard）：
 *   左列（窄）：日期（居中，周末/节假日红色）＋星期＋农历＋今日冷知识（DeepSeek 生成 / 内置库兜底）
 *   右上：厦门·同安 天气（InkBoard 天气屏样式：图标+7段温度+三行详情+三日列+24h 曲线图，
 *         降水概率柱彩色：<25% 黑斜纹、25-59% 黄、≥60% 红）
 *   右下：接下来的倒计时（稍小） + 更新时间
 *
 * 刷新：每 4 小时整点（0/4/8/12/16/20 点）唤醒一次，全刷后深睡
 * 配网：首次上电或长按 BOOT(GPIO0) 2 秒 → AP "InkWeather"（密码 12345678）→ 192.168.4.1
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
#include <sys/time.h>

#include <Adafruit_GFX.h>
#include <U8g2_for_Adafruit_GFX.h>

#include "epd_jd79665.h"
#include "lunar.h"
#include "trivia_data.h"

// ── 引脚（iDevice ESP32-S3 N16R8）───────────────────────
#define PIN_BOOT      0

// ── 配置 ────────────────────────────────────────────────
#define CITY_NAME     "厦门 · 同安"
#define LAT           24.7230f
#define LON           118.1520f
#define REFRESH_HOURS 4
#define REFRESH_SEC   ((uint64_t)REFRESH_HOURS * 3600ULL)
#define WIFI_TIMEOUT_MS 20000
#define NHOUR 24

#define SCR_W 648
#define SCR_H 480
#define ROW_BYTES (SCR_W / 4)   // 2bpp: 4 px / byte → 162

// 4 色（RGB565）→ Canvas4 里映射为 2bpp 码
#define COL_BLACK  0x0000
#define COL_WHITE  0xFFFF
#define COL_RED    0xF800
#define COL_YELLOW 0xFFE0

// 布局
#define LEFT_W   178      // 左列宽
#define VLINE_X  178      // 竖分隔线
#define RX       184      // 右列起点
#define RXM      188      // 右列内容左边距
#define RXR      634      // 右列内容右边界

// ── 2bpp 画布（4 px/byte，MSB 在前）────────────────────────
class Canvas4 : public Adafruit_GFX {
public:
    uint8_t fb[ROW_BYTES * SCR_H];   // 162 * 480 = 77760

    Canvas4() : Adafruit_GFX(SCR_W, SCR_H) { clear(); }

    void clear() { memset(fb, 0x55, sizeof(fb)); }   // 01 = white

    void drawPixel(int16_t x, int16_t y, uint16_t color) override {
        if (x < 0 || y < 0 || x >= SCR_W || y >= SCR_H) return;
        uint8_t c;
        if (color == COL_BLACK) c = 0;
        else if (color == COL_RED) c = 3;
        else if (color == COL_YELLOW) c = 2;
        else c = 1;
        uint32_t idx = (uint32_t)y * ROW_BYTES + (x >> 2);
        uint8_t shift = 6 - ((x & 3) * 2);
        fb[idx] = (uint8_t)((fb[idx] & ~(3 << shift)) | (c << shift));
    }
};

Canvas4 display;
U8G2_FOR_ADAFRUIT_GFX u8g2Fonts;
Preferences prefs;

// ── 天气数据 ────────────────────────────────────────────
struct DayInfo {
    int   code = -1;
    float tmax = 0;
    float tmin = 0;
    int   pop = 0;
};

struct HourInfo {
    float temp = 0;
    int   pop = 0;
    int   hour = 0;
};

struct WeatherData {
    bool  valid = false;
    float temp = 0, feels = 0, hum = 0, wind = 0, windDir = 0;
    int   code = -1;
    DayInfo days[4];
    int      nd = 0;
    HourInfo hours[NHOUR];
    int      nh = 0;
};
WeatherData wx;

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

// ── 文本工具 ────────────────────────────────────────────
static void txt(int x, int y, const uint8_t *font, const String &s, uint16_t col = COL_BLACK) {
    u8g2Fonts.setFont(font);
    u8g2Fonts.setForegroundColor(col);
    u8g2Fonts.drawUTF8(x, y, s.c_str());
}

static void txt(int x, int y, const uint8_t *font, const char *s, uint16_t col = COL_BLACK) {
    u8g2Fonts.setFont(font);
    u8g2Fonts.setForegroundColor(col);
    u8g2Fonts.drawUTF8(x, y, s);
}

static int txtW(const uint8_t *font, const String &s) {
    u8g2Fonts.setFont(font);
    return u8g2Fonts.getUTF8Width(s.c_str());
}
static int txtW(const uint8_t *font, const char *s) {
    u8g2Fonts.setFont(font);
    return u8g2Fonts.getUTF8Width(s);
}

// ── 7 段数码管大数字（InkBoard sevenseg 移植）─────────────
static const uint8_t SEG7[12] = {0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f, 0x00, 0x40};
static void hline7(int x, int y, int w, uint16_t c) { if (w > 0) display.fillRect(x, y, w, 1, c); }
static void vline7(int x, int y, int h, uint16_t c) { if (h > 0) display.fillRect(x, y, 1, h, c); }

static void draw7Number(int n, int x, int y, int cS, int nD, uint16_t col) {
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
                for (; b < h; b++, a--, w += 2) hline7(a, b, w, col);
                for (; b < t; b++, a++, w -= 2) hline7(a, b, w, col);
            } else {
                int w = S4, t = xLoc + ox + S3, h = xLoc + ox + cS, b = xLoc + ox, a = oy + cS;
                for (; b < h; b++, a--, w += 2) vline7(b, a, w, col);
                for (; b < t; b++, a++, w -= 2) vline7(b, a, w, col);
            }
        }
    }
}

static int size7w(int cS, int nD) { return nD * (11 * cS + 2) - 2 * cS; }
static int size7h(int cS) { return 20 * cS + 4; }

/** 大数字，返回右边缘 x */
static int drawBigNumber(int v, int x, int y, int cS, uint16_t col) {
    int nD = (abs(v) > 9) ? 2 : 1;
    int w = size7w(cS, nD);
    draw7Number(abs(v), x, y, cS, nD, col);
    return x + w;
}

// ── 天气图标 ────────────────────────────────────────────
static void drawSun(int cx, int cy, int r, bool rays, uint16_t col) {
    display.fillCircle(cx, cy, r, col);
    if (!rays) return;
    for (int i = 0; i < 8; i++) {
        float a = i * PI / 4.0f;
        int x1 = cx + (int)lroundf(cosf(a) * (r + r * 0.5f));
        int y1 = cy + (int)lroundf(sinf(a) * (r + r * 0.5f));
        int x2 = cx + (int)lroundf(cosf(a) * (r * 2.0f));
        int y2 = cy + (int)lroundf(sinf(a) * (r * 2.0f));
        display.drawLine(x1, y1, x2, y2, col);
        display.drawLine(x1 + 1, y1, x2 + 1, y2, col);
    }
}

static void drawMoon(int cx, int cy, int r, uint16_t col) {
    display.fillCircle(cx, cy, r, col);
    display.fillCircle(cx + (int)(r * 0.5f), cy - (int)(r * 0.35f), (int)(r * 0.85f), COL_WHITE);
}

static void drawCloudShape(int x, int y, int s, uint16_t col) {
    display.fillCircle(x + s * 52 / 100, y + s * 30 / 100, s * 24 / 100, col);
    display.fillCircle(x + s * 27 / 100, y + s * 42 / 100, s * 17 / 100, col);
    display.fillCircle(x + s * 76 / 100, y + s * 43 / 100, s * 16 / 100, col);
    display.fillRect(x + s * 27 / 100, y + s * 42 / 100, s * 49 / 100, s * 17 / 100, col);
}

static void drawWeatherIcon(IconKind k, int x, int y, int s, uint16_t col) {
    if (k == IC_CLEAR) { drawSun(x + s / 2, y + s / 2, s / 5, true, COL_YELLOW); return; }
    if (k == IC_PARTLY) {
        drawSun(x + s * 30 / 100, y + s * 30 / 100, s * 13 / 100, true, COL_YELLOW);
        drawCloudShape(x + s * 18 / 100, y + s * 22 / 100, s * 78 / 100, col);
        return;
    }
    if (k == IC_FOG) {
        drawCloudShape(x, y - s * 12 / 100, s, col);
        for (int i = 0; i < 3; i++)
            display.fillRect(x + s * 10 / 100, y + s * (56 + i * 14) / 100,
                             s * (80 - i * 14) / 100, s / 16, col);
        return;
    }
    drawCloudShape(x, y - s * 4 / 100, s, col);
    if (k == IC_RAIN) {
        for (int i = -1; i <= 1; i++) {
            int bx = x + s / 2 + i * s / 5;
            int t = y + s * 68 / 100, b = y + s * 92 / 100;
            display.drawLine(bx, t, bx - s / 10, b, COL_BLACK);
            display.drawLine(bx + 1, t, bx + 1 - s / 10, b, COL_BLACK);
        }
    } else if (k == IC_SNOW) {
        for (int i = -1; i <= 1; i++)
            display.drawCircle(x + s / 2 + i * s / 5, y + s * 80 / 100, s / 16, COL_BLACK);
    } else if (k == IC_THUNDER) {
        int cx = x + s / 2;
        int y0 = y + s * 66 / 100, y1 = y + s * 92 / 100;
        display.drawLine(cx + s / 12, y0, cx - s / 12, (y0 + y1) / 2, COL_RED);
        display.drawLine(cx - s / 12, (y0 + y1) / 2, cx + s / 14, (y0 + y1) / 2, COL_RED);
        display.drawLine(cx + s / 14, (y0 + y1) / 2, cx - s / 16, y1, COL_RED);
        display.drawLine(cx + s / 12 + 1, y0, cx - s / 12 + 1, (y0 + y1) / 2, COL_RED);
        display.drawLine(cx + s / 14 + 1, (y0 + y1) / 2, cx - s / 16 + 1, y1, COL_RED);
    }
}

// ── 日期/农历/倒计时数据 ────────────────────────────────
static const char *WD_CN[7] = {"日", "一", "二", "三", "四", "五", "六"};

// ── 法定节假日（国办 2025/2026 年通知：2026、2027 全年）──
struct HoliRange { uint8_t y, m1, d1, m2, d2; };
static const HoliRange HOLI_RANGES[] = {
    {26, 1, 1, 1, 3},   {26, 2, 15, 2, 23}, {26, 4, 4, 4, 6},
    {26, 5, 1, 5, 5},   {26, 6, 19, 6, 21}, {26, 9, 25, 9, 27},
    {26, 10, 1, 10, 7}, {27, 1, 1, 1, 3},   {27, 2, 5, 2, 13},
    {27, 4, 3, 4, 5},   {27, 5, 1, 5, 5},   {27, 6, 9, 6, 9},
    {27, 9, 15, 9, 15}, {27, 10, 1, 10, 7},
};
// 调休上班日（落在周末但需要上班 → 不标红）
struct AdjWorkday { uint8_t y, m, d; };
static const AdjWorkday ADJ_WORKDAYS[] = {
    {26, 1, 4},  {26, 2, 14}, {26, 2, 28}, {26, 5, 9},  {26, 9, 20}, {26, 10, 10},
    {27, 1, 31}, {27, 2, 14}, {27, 5, 8},  {27, 9, 26}, {27, 10, 9},
};

/** 周末或法定节假日（调休上班的周末除外）→ 休息日 */
static bool isRestDay(int Y, int M, int D, int wday) {
    int y2 = Y % 100;
    for (auto &w : ADJ_WORKDAYS)
        if (w.y == y2 && w.m == M && w.d == D) return false;
    for (auto &h : HOLI_RANGES) {
        if (h.y != y2 || h.m1 != M) continue;
        if (D >= h.d1 && D <= h.d2) return true;
    }
    return wday == 0 || wday == 6;
}

static long daysOf(int y, int m, int d) {
    int yy = y - (m <= 2);
    int era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (long)era * 146097 + (long)doe - 719468;
}

struct CdItem { char name[12]; int y, m, d; int days; };

static bool cdAdd(CdItem *arr, int &n, int maxN, const char *name, int sy, int sm, int sd, long todayVal) {
    long diff = daysOf(sy, sm, sd) - todayVal;
    if (diff <= 0 || diff > 400 || n >= maxN) return false;
    strncpy(arr[n].name, name, sizeof(arr[n].name) - 1);
    arr[n].name[sizeof(arr[n].name) - 1] = 0;
    arr[n].y = sy; arr[n].m = sm; arr[n].d = sd; arr[n].days = (int)diff;
    n++;
    return true;
}

static int buildCountdown(int y, int m, int d, CdItem out[3]) {
    CdItem all[24];
    int n = 0;
    long today = daysOf(y, m, d);

    LunarDate ld;
    int ly = y;
    if (solarToLunar(y, m, d, ld)) ly = ld.year;

    for (int k = 0; k < 2; k++) {
        int yy = y + k;
        cdAdd(all, n, 24, "元旦", yy, 1, 1, today);
        cdAdd(all, n, 24, "劳动节", yy, 5, 1, today);
        cdAdd(all, n, 24, "国庆", yy, 10, 1, today);
    }
    struct LF { const char *name; int lm, lday; };
    static const LF lfs[] = {{"春节", 1, 1}, {"端午", 5, 5}, {"中秋", 8, 15}};
    for (int k = 0; k < 2; k++) {
        int LY = ly + k;
        for (int i = 0; i < 3; i++) {
            int sy, sm, sd;
            if (lunarToSolar(LY, lfs[i].lm, lfs[i].lday, false, sy, sm, sd))
                cdAdd(all, n, 24, lfs[i].name, sy, sm, sd, today);
        }
    }
    for (int i = 1; i < n; i++) {
        CdItem key = all[i];
        int j = i - 1;
        while (j >= 0 && all[j].days > key.days) { all[j + 1] = all[j]; j--; }
        all[j + 1] = key;
    }
    int cnt = n < 3 ? n : 3;
    for (int i = 0; i < cnt; i++) out[i] = all[i];
    return cnt;
}

// ── 每日冷知识（DeepSeek AI 生成，失败回退内置库）───────

static String gTriTitle, gTriDetail;

/** wqy 小字自动换行；超出 maxLines 行时在末行右侧截断补 …；返回实际行数 */
static int drawWrapped(const char *s, int x, int y, int maxW, int lineH, int maxLines,
                       uint16_t col, const uint8_t *font) {
    u8g2Fonts.setFont(font);
    u8g2Fonts.setForegroundColor(col);
    int lines = 1;
    int cx = x, rowY = y;
    const char *p = s;
    const int ew = u8g2Fonts.getUTF8Width("…");
    while (*p) {
        int len = 1;
        uint8_t c = (uint8_t)*p;
        if (c >= 0xF0) len = 4; else if (c >= 0xE0) len = 3; else if (c >= 0xC0) len = 2;
        char buf[5] = {0, 0, 0, 0, 0};
        for (int i = 0; i < len && p[i]; i++) buf[i] = p[i];
        int w = u8g2Fonts.getUTF8Width(buf);
        if (cx + w > x + maxW && cx > x) {
            lines++;
            rowY += lineH;
            cx = x;
            if (lines > maxLines) {
                u8g2Fonts.drawUTF8(x + maxW - ew, rowY - lineH, "…");
                return maxLines;
            }
        }
        u8g2Fonts.drawUTF8(cx, rowY, buf);
        cx += w;
        p += len;
    }
    return lines;
}

// ── 单字临时画布（用于 2x 放大渲染）─────────────────────
class TinyCanvas : public Adafruit_GFX {
public:
    static const int TW = 24, TH = 24, TB = (TW + 7) / 8;
    uint8_t buf[TB * TH];
    TinyCanvas() : Adafruit_GFX(TW, TH) {}
    void clear() { memset(buf, 0, sizeof(buf)); }
    void drawPixel(int16_t px, int16_t py, uint16_t c) override {
        if (px < 0 || py < 0 || px >= TW || py >= TH) return;
        if (c) buf[py * TB + (px >> 3)] |= 0x80 >> (px & 7);
    }
    int getPix(int px, int py) const {
        if (px < 0 || py < 0 || px >= TW || py >= TH) return 0;
        return (buf[py * TB + (px >> 3)] >> (7 - (px & 7))) & 1;
    }
};

/** 逐字符 2x 放大绘制（wqy16 → 32px 字高），支持换行与末行截断补 …；返回行数 */
static int drawWrappedBig(const char *s, int x, int y, int maxW, int lineH, int maxLines, uint16_t col) {
    static TinyCanvas tiny;
    u8g2Fonts.begin(tiny);
    u8g2Fonts.setFontMode(1);
    u8g2Fonts.setFontDirection(0);
    u8g2Fonts.setForegroundColor(1);
    u8g2Fonts.setBackgroundColor(0);
    u8g2Fonts.setFont(u8g2_font_wqy16_t_gb2312);

    int lines = 1;
    int cx = x, rowY = y;
    const char *p = s;
    while (*p) {
        int len = 1;
        uint8_t c = (uint8_t)*p;
        if (c >= 0xF0) len = 4; else if (c >= 0xE0) len = 3; else if (c >= 0xC0) len = 2;
        char buf[5] = {0, 0, 0, 0, 0};
        for (int i = 0; i < len && p[i]; i++) buf[i] = p[i];
        int cw = u8g2Fonts.getUTF8Width(buf);
        int cw2 = cw * 2;
        if (cx + cw2 > x + maxW && cx > x) {
            lines++;
            rowY += lineH;
            cx = x;
            if (lines > maxLines) {
                tiny.clear();
                u8g2Fonts.drawUTF8(0, 16, "…");
                int ew2 = u8g2Fonts.getUTF8Width("…") * 2;
                for (int py = 0; py < 17; py++)
                    for (int px = 0; px < 17; px++)
                        if (tiny.getPix(px, py))
                            display.fillRect(x + maxW - ew2 + px * 2,
                                             rowY - lineH + 6 + py * 2, 2, 2, col);
                u8g2Fonts.begin(display);
                return maxLines;
            }
        }
        tiny.clear();
        u8g2Fonts.drawUTF8(0, 16, buf);
        for (int py = 0; py < 17; py++)
            for (int px = 0; px < cw && px < 20; px++)
                if (tiny.getPix(px, py))
                    display.fillRect(cx + px * 2, rowY - 32 + py * 2, 2, 2, col);
        cx += cw2;
        p += len;
    }
    u8g2Fonts.begin(display);
    return lines;
}

static void triviaFallback(int yday) {
    const Trivia &t = TRIVIA_ITEMS[(yday >= 0 ? yday % TRIVIA_N : 0)];
    gTriTitle = t.title;
    gTriDetail = t.detail;
}

/** 解析 AI 输出：第1行冷知识标题，其余合并为解释 */
static bool parseTriviaContent(const String &content) {
    String ls[8];
    int n = 0, start = 0;
    while (n < 8) {
        int nl = content.indexOf('\n', start);
        String seg = (nl < 0) ? content.substring(start) : content.substring(start, nl);
        seg.replace("*", "");
        seg.trim();
        if (seg.length()) ls[n++] = seg;
        if (nl < 0) break;
        start = nl + 1;
    }
    if (n < 2) return false;
    String t = ls[0];
    if (t.startsWith("「") || t.startsWith("\"") || t.startsWith("“")) t = t.substring(1);
    if (t.endsWith("」") || t.endsWith("\"") || t.endsWith("”")) t = t.substring(0, t.length() - 1);
    String d;
    for (int i = 1; i < n; i++) { if (d.length()) d += " "; d += ls[i]; }
    d.trim();
    gTriTitle = t;
    gTriDetail = d;
    return gTriTitle.length() > 2 && gTriDetail.length() > 2;
}

static bool fetchTrivia(int Y, int M, int D) {
    prefs.begin("inkw", true);
    String key = prefs.getString("dsk", "");
    prefs.end();
    key.trim();
    if (key.length() < 10) {
        Serial.println("[TRIVIA] no api key, use builtin");
        return false;
    }

    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(30000);
    HTTPClient http;
    http.setTimeout(30000);
    if (!http.begin(client, "https://api.deepseek.com/chat/completions")) return false;
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Authorization", "Bearer " + key);

    const char *sys =
        "你是冷知识作者。严格按以下两段输出，不要输出任何其他内容："
        "第一行：一条真实的冷知识，不超过12个字，不加引号，不要感叹号；"
        "第二行直接开始：不超过30字的补充解释，讲清楚原因或数据依据，"
        "语言轻松自然，全部写在同一行，不要分段。"
        "标题和解释合计不超过50个字。"
        "只输出你确定真实的冷知识，不要编造数据。";
    char today[48];
    snprintf(today, sizeof(today), "%d年%d月%d日", Y, M, D);

    JsonDocument req;
    req["model"] = "deepseek-chat";
    req["temperature"] = 1.3;
    req["max_tokens"] = 200;
    JsonArray msgs = req["messages"].to<JsonArray>();
    JsonObject m1 = msgs.add<JsonObject>(); m1["role"] = "system"; m1["content"] = sys;
    JsonObject m2 = msgs.add<JsonObject>();
    m2["role"] = "user";
    m2["content"] = String("今天是") + today
                  + "，请给一条冷知识。领域随机（天文/生物/地理/历史/科技/人体/语言等），"
                    "与常识反差越大越好，但必须真实可靠。";

    String body;
    serializeJson(req, body);
    int code = http.POST(body);
    Serial.printf("[TRIVIA] HTTP %d\n", code);
    if (code != 200) { http.end(); return false; }
    String payload = http.getString();
    http.end();

    JsonDocument doc;
    if (deserializeJson(doc, payload)) return false;
    const char *content = doc["choices"][0]["message"]["content"] | "";
    return parseTriviaContent(String(content));
}

static void drawTrivia() {
    const int CX = 92, TX = 14, maxW = 154;
    int tw = txtW(u8g2_font_wqy16_t_gb2312, "今日冷知识");
    txt(CX - tw / 2, 236, u8g2_font_wqy16_t_gb2312, "今日冷知识", COL_RED);

    int y = 258;                       // 大字基线（2x 放大，字高 32）
    int used = drawWrappedBig(gTriTitle.c_str(), TX, y, maxW, 36, 4, COL_BLACK);
    y += used * 36 + 6;
    drawWrapped(gTriDetail.c_str(), TX, y, maxW, 16, 3, COL_BLACK,
                u8g2_font_wqy14_t_gb2312);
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
               + "&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code,wind_speed_10m,wind_direction_10m"
               + "&hourly=temperature_2m,precipitation_probability,weather_code"
               + "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
               + "&timezone=Asia%2FShanghai&forecast_days=5";
    if (!http.begin(client, url)) { Serial.println("[WX] http.begin failed"); return false; }
    http.addHeader("User-Agent", "InkDash/1.0");
    int status = http.GET();
    Serial.printf("[WX] HTTP %d\n", status);
    if (status != 200) { http.end(); return false; }
    String payload = http.getString();
    http.end();

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, payload);
    if (err) { Serial.printf("[WX] json err %s\n", err.c_str()); return false; }
    JsonObject cur = doc["current"];
    if (cur.isNull()) return false;

    wx.temp    = cur["temperature_2m"] | 0.0f;
    wx.feels   = cur["apparent_temperature"] | 0.0f;
    wx.hum     = cur["relative_humidity_2m"] | 0.0f;
    wx.wind    = cur["wind_speed_10m"] | 0.0f;
    wx.windDir = cur["wind_direction_10m"] | 0.0f;
    wx.code    = cur["weather_code"] | -1;

    String curTime = cur["time"] | "";
    String hourStart = curTime.substring(0, 13) + ":00";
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
        wx.days[k].code = doc["daily"]["weather_code"][j] | -1;
        wx.days[k].tmax = doc["daily"]["temperature_2m_max"][j] | 0.0f;
        wx.days[k].tmin = doc["daily"]["temperature_2m_min"][j] | 0.0f;
        wx.days[k].pop  = doc["daily"]["precipitation_probability_max"][j] | 0;
        wx.nd = k + 1;
    }
    wx.valid = true;
    Serial.printf("[WX] %.1fC code=%d nh=%d nd=%d\n", wx.temp, wx.code, wx.nh, wx.nd);
    return wx.nh > 1 && wx.nd >= 3;
}

// ── 配网 Portal ─────────────────────────────────────────
static const char PORTAL_HTML[] PROGMEM = R"rawliteral(<!doctype html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>InkDash 配网</title><style>body{font-family:-apple-system,sans-serif;margin:22px;background:#f6f6f6;color:#111}h2{margin:0 0 4px}p{color:#777;font-size:13px}input,button{width:100%;padding:12px;margin:8px 0;font-size:16px;box-sizing:border-box;border:1px solid #ccc;border-radius:8px}button{background:#111;color:#fff;border:0}</style></head><body><h2>InkDash 配网</h2><p>仅支持 2.4GHz WiFi。DeepSeek API Key 为可选项，填入后左下角为 AI 生成的冷知识，留空则显示内置冷知识库。</p><form method="POST" action="/save"><input name="ssid" placeholder="WiFi 名称" required><input name="pass" type="password" placeholder="WiFi 密码"><input name="dsk" placeholder="DeepSeek API Key（可选，sk-…）"><button type="submit">保存并重启</button></form></body></html>)rawliteral";

static void runPortal() {
    WiFi.disconnect(true, true);
    WiFi.mode(WIFI_AP);
    WiFi.softAP("InkWeather", "12345678");
    IPAddress ip = WiFi.softAPIP();
    Serial.printf("[PORTAL] %s\n", ip.toString().c_str());

    DNSServer dns;
    dns.start(53, "*", ip);

    WebServer web(80);
    web.on("/", HTTP_GET, [&web]() { web.send(200, "text/html; charset=utf-8", PORTAL_HTML); });
    web.on("/save", HTTP_POST, [&web]() {
        String s = web.arg("ssid");
        String p = web.arg("pass");
        String k = web.arg("dsk");
        prefs.begin("inkw", false);
        if (s.length()) {                    // ssid 留空则只更新 API Key
            prefs.putString("ssid", s);
            prefs.putString("pass", p);
        }
        prefs.putString("dsk", k);
        prefs.end();
        web.send(200, "text/html; charset=utf-8", "<meta charset=utf-8><h3>已保存，正在重启…</h3>");
        delay(1200);
        ESP.restart();
    });
    web.onNotFound([&web]() { web.send(200, "text/html; charset=utf-8", PORTAL_HTML); });
    web.begin();

    unsigned long t0 = millis();
    while (true) {
        dns.processNextRequest();
        web.handleClient();
        delay(2);
        if (millis() - t0 > 10UL * 60UL * 1000UL) ESP.restart();
    }
}

// ── 提示屏 ──────────────────────────────────────────────
static void showMessage(const char *line1, const char *line2) {
    display.clear();
    u8g2Fonts.setFontMode(1);
    u8g2Fonts.setBackgroundColor(COL_WHITE);
    txt(30, 210, u8g2_font_wqy16_t_gb2312, line1, COL_BLACK);
    txt(30, 250, u8g2_font_wqy12_t_gb2312, line2, COL_BLACK);
    epdDisplay2bpp(display.fb);
}

// ── 24 小时温度曲线 + 降水概率柱（InkBoard drawHourlyChart 样式）──
static void drawHourlyChart(int x0, int y0, int x1, int y1) {
    if (wx.nh < 2) return;

    const int labelH = 14, valueH = 16, barsH = 30;
    const int smAsc = 12;
    const int thick = 2, gap = 6;
    const int barsBottom = y1 - labelH - 2;
    const int popTop = barsBottom - barsH - 3 - 7;         // 7 = 5x7 字体 ascent
    const int lineBottom = popTop - 3 - (gap + smAsc + thick);
    const int legendH = 18;
    const int lineTop = y0 + legendH + valueH;

    // ── 图例（右上角）：── 气温(℃)   ▮降水概率(%) ──
    u8g2Fonts.setFont(u8g2_font_wqy12_t_gb2312);
    int lbas = y0 + smAsc + 2;
    const char *lgPop = "降水概率(%)";
    int lx = x1 - u8g2Fonts.getUTF8Width(lgPop);
    txt(lx, lbas, u8g2_font_wqy12_t_gb2312, lgPop, COL_BLACK);
    for (int k = 3; k >= 1; k--) {
        int sw = 7, sh = 12;
        lx -= sw + (k == 3 ? 4 : 0);
        display.drawRect(lx, lbas - sh + 1, sw, sh, COL_BLACK);
        if (k == 3) display.fillRect(lx + 1, lbas - sh + 2, sw - 2, sh - 2, COL_BLACK);
        else if (k == 2) {
            for (int yy = lbas - sh + 2; yy <= lbas - 1; yy++)
                for (int xx = lx + 1; xx < lx + sw - 1; xx++)
                    if ((xx + yy) & 1) display.drawPixel(xx, yy, COL_BLACK);
        }
    }
    const char *tl = "气温(℃)";
    lx -= 12 + u8g2Fonts.getUTF8Width(tl);
    txt(lx, lbas, u8g2_font_wqy12_t_gb2312, tl, COL_BLACK);
    int ly = lbas - 4;
    display.fillRect(lx - 20, ly, 14, 2, COL_BLACK);
    display.fillCircle(lx - 10, ly + 1, 2, COL_BLACK);

    // ── 坐标换算 ──
    float tmin = 1e9f, tmax = -1e9f;
    for (int i = 0; i < wx.nh; i++) {
        if (wx.hours[i].temp < tmin) tmin = wx.hours[i].temp;
        if (wx.hours[i].temp > tmax) tmax = wx.hours[i].temp;
    }
    float span = tmax - tmin;
    if (span < 4) span = 4;
    float mid = (tmin + tmax) / 2.0f;
    const int padX = 20;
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
            display.drawRect(bx, barsBottom - h, barW, h, COL_BLACK);
            if (p >= 60)      display.fillRect(bx + 1, barsBottom - h + 1, barW - 2, h - 2, COL_RED);
            else if (p >= 25) display.fillRect(bx + 1, barsBottom - h + 1, barW - 2, h - 2, COL_YELLOW);
            else {
                for (int yy = barsBottom - h + 1; yy < barsBottom - 1; yy++)
                    for (int xx = bx + 1; xx < bx + barW - 1; xx++)
                        if (((xx + yy) & 1) == 0) display.drawPixel(xx, yy, COL_BLACK);
            }
        }
        char nb[8];
        snprintf(nb, sizeof(nb), "%d", p);
        int nw = u8g2Fonts.getUTF8Width(nb);
        int nx = PX(i) - nw / 2;
        if (nx > lastRight + 1) {
            u8g2Fonts.setForegroundColor((p >= 60) ? COL_RED : COL_BLACK);
            u8g2Fonts.drawUTF8(nx, barsBottom - h - 3, nb);
            lastRight = nx + nw;
        }
    }
    display.fillRect(x0, barsBottom, x1 - x0, 2, COL_BLACK);

    // ── 气温折线 ──
    for (int i = 0; i + 1 < wx.nh; i++) {
        int ax = PX(i), ay = PY(wx.hours[i].temp);
        int bx = PX(i + 1), by = PY(wx.hours[i + 1].temp);
        display.drawLine(ax, ay, bx, by, COL_BLACK);
        if (thick > 1) display.drawLine(ax, ay + 1, bx, by + 1, COL_BLACK);
    }

    // ── 每 3 小时：圆点 + 温度值 + 时刻 ──
    u8g2Fonts.setFont(u8g2_font_wqy12_t_gb2312);
    for (int i = 0; i < wx.nh; i += 3) {
        int px = PX(i), py = PY(wx.hours[i].temp);
        display.fillCircle(px, py, 2, COL_BLACK);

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

// ── 主界面绘制 ──────────────────────────────────────────
static void drawDashboard(const struct tm *t, const LunarDate *ld, bool haveLunar,
                          const CdItem *cd, int ncd) {
    bool hasTime = (t && t->tm_year > 100);

    display.clear();
    u8g2Fonts.setFontMode(1);
    u8g2Fonts.setBackgroundColor(COL_WHITE);
    u8g2Fonts.setForegroundColor(COL_BLACK);

    // ══ 左列（窄）：日期（居中，休息日红色）+ 农历 + 历史上的今天 ══
    const int LX = 14;
    const int CX = 92;              // 左列文本区中心 (14+170)/2
    if (hasTime) {
        int Y = t->tm_year + 1900, M = t->tm_mon + 1, D = t->tm_mday;
        bool rest = isRestDay(Y, M, D, t->tm_wday);
        uint16_t dateCol = rest ? COL_RED : COL_BLACK;

        char ym[32];
        snprintf(ym, sizeof(ym), "%d年%d月", Y, M);
        int ymW = txtW(u8g2_font_wqy12_t_gb2312, ym);
        txt(CX - ymW / 2, 40, u8g2_font_wqy12_t_gb2312, ym, dateCol);

        // 大号日期
        int cS = 3;
        drawBigNumber(D, CX - size7w(cS, (D > 9) ? 2 : 1) / 2, 48, cS, dateCol);

        // 星期
        char wd[24];
        snprintf(wd, sizeof(wd), "星期%s", WD_CN[t->tm_wday % 7]);
        int wdW = txtW(u8g2_font_wqy16_t_gb2312, wd);
        txt(CX - wdW / 2, 140, u8g2_font_wqy16_t_gb2312, wd, dateCol);

        // 农历（整行居中）
        if (haveLunar && ld) {
            String lunar = String(lunarMonthName(ld->month, ld->leap)) + lunarDayName(ld->day);
            int tagW = txtW(u8g2_font_wqy12_t_gb2312, "农历");
            int lw = txtW(u8g2_font_wqy16_t_gb2312, lunar);
            int x0 = CX - (tagW + 4 + lw) / 2;
            txt(x0, 172, u8g2_font_wqy12_t_gb2312, "农历", COL_RED);
            txt(x0 + tagW + 4, 172, u8g2_font_wqy16_t_gb2312, lunar, COL_BLACK);

            char gzY[8], gzM[8], gzD[8];
            ganzhiYear(ld->year, gzY);
            ganzhiMonth(ld->year, ld->month, gzM);
            ganzhiDay(Y, M, D, gzD);
            char line[64];
            snprintf(line, sizeof(line), "%s年 %s月 %s日", gzY, gzM, gzD);
            int gw = txtW(u8g2_font_wqy12_t_gb2312, line);
            txt(CX - gw / 2, 198, u8g2_font_wqy12_t_gb2312, line, COL_BLACK);
        }
    }
    display.fillRect(LX, 212, LEFT_W - LX - 8, 2, COL_BLACK);

    // ── 左下：今日冷知识 ──
    drawTrivia();

    // ── 左右竖分隔线 ──
    display.fillRect(VLINE_X, 12, 2, 456, COL_BLACK);

    // ══ 右列：InkBoard 天气屏样式 ═══════════════════════
    // 城市 + 横线（InkBoard 的头，仅保留城市）
    txt(RXM, 24, u8g2_font_wqy12_t_gb2312, CITY_NAME, COL_BLACK);
    display.fillRect(RXM, 30, RXR - RXM, 2, COL_BLACK);

    int curTop = 38;

    if (wx.valid) {
        // ── 当前天气 ──
        const int iconSize = 76;
        const int cS = 3;
        drawWeatherIcon(iconForCode(wx.code), RXM, curTop, iconSize, COL_BLACK);

        int tempX = RXM + iconSize + 10;          // 274
        int tEnd = drawBigNumber((int)lroundf(wx.temp), tempX, curTop + 2, cS, COL_BLACK);
        txt(tEnd + 4, curTop + 2 + 12 + 2, u8g2_font_wqy12_t_gb2312, "℃", COL_BLACK);

        int textTop = curTop + size7h(cS) + 12;   // 114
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
            int w2 = txtW(u8g2_font_wqy12_t_gb2312, la[i]);
            if (w2 > maxW) maxW = w2;
        }
        int col2 = tempX + maxW + 12;
        for (int i = 0; i < 3; i++) {
            int y = textTop + i * 20;
            txt(tempX, y, u8g2_font_wqy12_t_gb2312, la[i], COL_BLACK);
            txt(col2, y, u8g2_font_wqy12_t_gb2312, lb[i], COL_BLACK);
        }

        // ── 三天预报（右侧三列，InkBoard large 的列式）──
        const int fx0 = 448;
        const int colW = (RXR - fx0) / 3;         // 62
        const int dIcon = 44;
        for (int i = 1; i <= 3 && i < wx.nd; i++) {
            int cx = fx0 + (i - 1) * colW + colW / 2;
            String label;
            if (i == 1) label = "明天";
            else if (i == 2) label = "后天";
            else label = (hasTime) ? String("周") + WD_CN[(t->tm_wday + i) % 7] : String("第3天");

            int lw = txtW(u8g2_font_wqy12_t_gb2312, label);
            txt(cx - lw / 2, curTop + 12, u8g2_font_wqy12_t_gb2312, label, COL_BLACK);

            drawWeatherIcon(iconForCode(wx.days[i].code), cx - dIcon / 2, curTop + 24, dIcon, COL_BLACK);

            String range = String((int)lroundf(wx.days[i].tmin)) + "～" + String((int)lroundf(wx.days[i].tmax)) + "℃";
            int rw = txtW(u8g2_font_wqy12_t_gb2312, range);
            int ry = curTop + 24 + dIcon + 18;
            txt(cx - rw / 2, ry, u8g2_font_wqy12_t_gb2312, range, COL_BLACK);

            String dt = String(textForCode(wx.days[i].code));
            if (wx.days[i].pop >= 10) dt += " " + String(wx.days[i].pop) + "%";
            int dw = txtW(u8g2_font_wqy12_t_gb2312, dt);
            txt(cx - dw / 2, ry + 18, u8g2_font_wqy12_t_gb2312, dt, COL_BLACK);

            if (i > 1) {
                // dottedV 竖虚线
                for (int y = curTop; y < curTop + 130; y += 4)
                    display.fillRect(fx0 + (i - 1) * colW, y, 1, 2, COL_BLACK);
            }
        }

        // ── 24 小时曲线 ──
        int chartTop = 172;
        display.fillRect(RXM, chartTop - 8, RXR - RXM, 1, COL_BLACK);
        drawHourlyChart(RXM, chartTop, RXR, 340);
    } else {
        txt(RXM, 120, u8g2_font_wqy12_t_gb2312, "天气获取失败", COL_BLACK);
    }

    // ══ 右下：倒计时 ════════════════════════════════════
    txt(RXM, 362, u8g2_font_wqy12_t_gb2312, "接下来", COL_BLACK);
    for (int i = 0; i < ncd; i++) {
        int y = 386 + i * 24;
        txt(RXM, y, u8g2_font_wqy16_t_gb2312, cd[i].name, COL_BLACK);

        char dt[24];
        snprintf(dt, sizeof(dt), "%d-%02d-%02d", cd[i].y, cd[i].m, cd[i].d);
        txt(RXM + 96, y - 2, u8g2_font_wqy12_t_gb2312, dt, COL_BLACK);

        char dys[24];
        snprintf(dys, sizeof(dys), "%d 天", cd[i].days);
        int w = txtW(u8g2_font_wqy16_t_gb2312, dys);
        uint16_t col = (cd[i].days <= 7) ? COL_RED : COL_BLACK;
        txt(RXR - w, y, u8g2_font_wqy16_t_gb2312, dys, col);
    }

    // ── 右下角：更新时间 ──
    if (hasTime) {
        char up[48];
        snprintf(up, sizeof(up), "更新于 %02d:%02d", t->tm_hour, t->tm_min);
        int w = txtW(u8g2_font_wqy12_t_gb2312, up);
        txt(RXR - w, 462, u8g2_font_wqy12_t_gb2312, up, COL_BLACK);
    }

    epdDisplay2bpp(display.fb);
}

// ── 睡眠 ────────────────────────────────────────────────
static void sleepNow(uint64_t sec) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    Serial.printf("[SLEEP] %llu s\n", (unsigned long long)sec);
    Serial.flush();
    esp_sleep_enable_timer_wakeup(sec * 1000000ULL);
    esp_deep_sleep_start();
}

static uint64_t secondsToNextBoundary() {
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    int secOfDay = t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
    int period = REFRESH_HOURS * 3600;
    int into = secOfDay % period;
    int remain = period - into;
    if (remain < 30) remain += period;
    return (uint64_t)remain;
}

// ── setup ───────────────────────────────────────────────
void setup() {
    Serial.begin(115200);
    delay(200);
    Serial.println("\n[InkDash] boot");

    pinMode(PIN_BOOT, INPUT_PULLUP);
    u8g2Fonts.begin(display);

    if (digitalRead(PIN_BOOT) == LOW) {
        unsigned long t = millis();
        while (digitalRead(PIN_BOOT) == LOW && millis() - t < 2000) delay(10);
        if (millis() - t >= 2000) {
            prefs.begin("inkw", false); prefs.clear(); prefs.end();
            Serial.println("[CFG] wifi cleared");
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

    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.begin(ssid.c_str(), pass.c_str());
    Serial.printf("[WIFI] connecting %s\n", ssid.c_str());
    unsigned long t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_TIMEOUT_MS) delay(200);
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[WIFI] fail");
        showMessage("WiFi 连接失败", "长按 BOOT 2 秒可重新配网");
        sleepNow(REFRESH_SEC);
    }
    Serial.printf("[WIFI] %s\n", WiFi.localIP().toString().c_str());

    configTime(8 * 3600, 0, "ntp.aliyun.com", "pool.ntp.org", "time.windows.com");
    struct tm tmnow;
    memset(&tmnow, 0, sizeof(tmnow));
    bool haveTime = getLocalTime(&tmnow, 8000);
    if (!haveTime) Serial.println("[NTP] fail");

    if (haveTime) {
        int secOfDay = tmnow.tm_hour * 3600 + tmnow.tm_min * 60 + tmnow.tm_sec;
        int into = secOfDay % (REFRESH_HOURS * 3600);
        int remain = REFRESH_HOURS * 3600 - into;
        if (remain <= 90) {
            Serial.printf("[TIME] wait %d s\n", remain);
            delay((remain + 1) * 1000);
        }
    }

    LunarDate ld;
    bool haveLunar = false;
    CdItem cd[3];
    int ncd = 0;
    if (haveTime) {
        haveLunar = solarToLunar(tmnow.tm_year + 1900, tmnow.tm_mon + 1, tmnow.tm_mday, ld);
        ncd = buildCountdown(tmnow.tm_year + 1900, tmnow.tm_mon + 1, tmnow.tm_mday, cd);
    }

    if (!fetchWeather()) {
        Serial.println("[WX] fail, draw without weather");
    }

    if (haveTime) {
        if (!fetchTrivia(tmnow.tm_year + 1900, tmnow.tm_mon + 1, tmnow.tm_mday))
            triviaFallback(tmnow.tm_yday);
    } else {
        triviaFallback(-1);
    }

    struct tm now2;
    if (getLocalTime(&now2, 100)) tmnow = now2;

    drawDashboard(&tmnow, &ld, haveLunar, cd, ncd);

    uint64_t sleepSec = haveTime ? secondsToNextBoundary() : REFRESH_SEC;
    sleepNow(sleepSec);
}

void loop() {}
