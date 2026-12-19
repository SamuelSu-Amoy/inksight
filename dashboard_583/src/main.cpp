/*
 * 同安看板（iDevice ESP32-S3 + 5.83" 四色 648x480 JD79665）
 *
 * 布局（参照 InkBoard）：
 *   顶栏：标题 + 更新时间 + 分隔线
 *   左列：日期（大字）＋星期＋农历＋干支＋简易黄历（宜/忌）
 *   右上：厦门·同安 天气（当前+三天）
 *   右下：接下来的三个倒计时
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

// ── 引脚（iDevice ESP32-S3 N16R8）───────────────────────
#define PIN_BOOT      0
#define LED_PIN       -1

// ── 配置 ────────────────────────────────────────────────
#define CITY_NAME     "厦门 · 同安"
#define LAT           24.7230f
#define LON           118.1520f
#define REFRESH_HOURS 4
#define REFRESH_SEC   ((uint64_t)REFRESH_HOURS * 3600ULL)
#define WIFI_TIMEOUT_MS 20000

#define SCR_W 648
#define SCR_H 480
#define ROW_BYTES (SCR_W / 4)   // 2bpp: 4 px / byte → 162

// 4 色（RGB565）→ Canvas4 里映射为 2bpp 码
#define COL_BLACK  0x0000
#define COL_WHITE  0xFFFF
#define COL_RED    0xF800
#define COL_YELLOW 0xFFE0

// ── 1bit 画布（2bpp 打包，4 px/byte，MSB 在前）────────────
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
};

struct WeatherData {
    bool  valid = false;
    float temp = 0, feels = 0, hum = 0, wind = 0, windDir = 0;
    int   code = -1;
    DayInfo days[4];
    int      nd = 0;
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

// ── 日期/农历/黄历/倒计时数据 ────────────────────────────
static const char *WD_CN[7] = {"日", "一", "二", "三", "四", "五", "六"};
static const char *ZODIAC[12] = {"鼠", "牛", "虎", "兔", "龙", "蛇", "马", "羊", "猴", "鸡", "狗", "猪"};

struct Huangli { const char *yi; const char *ji; };
// 建除十二神：建 除 满 平 定 执 破 危 成 收 开 闭（简化版）
static const Huangli JIANCHU[12] = {
    {"出行 上任 会友", "动土 开仓"},
    {"除服 疗病 出行", "求官 上任"},
    {"祈福 结亲 开市", "服药 求医"},
    {"修造 涂泥 安床", "祈福 求嗣"},
    {"交易 签约 纳财", "诉讼 出行"},
    {"祈福 祭祀 求子", "开市 交易"},
    {"破屋 求医 解除", "诸事不宜"},
    {"祭祀 安床 修造", "登高 行船"},
    {"嫁娶 开市 出行", "诉讼 争执"},
    {"纳财 收账 进人", "安葬 出行"},
    {"开市 出行 求财", "安葬 动土"},
    {"安葬 筑堤 收藏", "开市 出行"},
};
static const char *JIANCHU_NAME[12] = {"建", "除", "满", "平", "定", "执", "破", "危", "成", "收", "开", "闭"};

static const char *ZHI_CN[12] = {"子", "丑", "寅", "卯", "辰", "巳", "午", "未", "申", "酉", "戌", "亥"};
static const char *PENGZU_STEM[10] = {
    "甲不开仓", "乙不栽植", "丙不修灶", "丁不剃头", "戊不受田",
    "己不破券", "庚不经络", "辛不合酱", "壬不汲水", "癸不词讼"};
static const char *PENGZU_ZHI[12] = {
    "子不问卜", "丑不冠带", "寅不祭祀", "卯不穿井", "辰不哭泣", "巳不远行",
    "午不苫盖", "未不服药", "申不安床", "酉不会客", "戌不吃犬", "亥不嫁娶"};
static const char *SHA_FANG[12] = {"南", "东", "北", "西", "南", "东", "北", "西", "南", "东", "北", "西"};

static long daysOf(int y, int m, int d) {
    // Howard Hinnant
    int yy = y - (m <= 2);
    int era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (long)era * 146097 + (long)doe - 719468;
}

struct CdItem { char name[12]; int y, m, d; int days; };

static bool cdAdd(CdItem *arr, int &n, int maxN, const char *name, int sy, int sm, int sd,
                  long todayVal) {
    long v = daysOf(sy, sm, sd);
    long diff = v - todayVal;
    if (diff <= 0 || diff > 400) return false;
    if (n >= maxN) return false;
    strncpy(arr[n].name, name, sizeof(arr[n].name) - 1);
    arr[n].name[sizeof(arr[n].name) - 1] = 0;
    arr[n].y = sy; arr[n].m = sm; arr[n].d = sd; arr[n].days = (int)diff;
    n++;
    return true;
}

// 收集未来 400 天内的节日，取最近的 3 个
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

    // 插入排序按日期升序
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
               + "&daily=weather_code,temperature_2m_max,temperature_2m_min"
               + "&timezone=Asia%2FShanghai&forecast_days=4";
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

    JsonArray dm = doc["daily"]["temperature_2m_max"];
    JsonArray dn = doc["daily"]["temperature_2m_min"];
    JsonArray dc = doc["daily"]["weather_code"];
    wx.nd = 0;
    for (int i = 0; i < 4 && i < (int)dm.size(); i++) {
        wx.days[i].code = dc[i] | -1;
        wx.days[i].tmax = dm[i] | 0.0f;
        wx.days[i].tmin = dn[i] | 0.0f;
        wx.nd = i + 1;
    }
    wx.valid = true;
    Serial.printf("[WX] %.1fC code=%d\n", wx.temp, wx.code);
    return wx.nd >= 2;
}

// ── 配网 Portal ─────────────────────────────────────────
static const char PORTAL_HTML[] PROGMEM = R"rawliteral(<!doctype html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>InkDash 配网</title><style>body{font-family:-apple-system,sans-serif;margin:22px;background:#f6f6f6;color:#111}h2{margin:0 0 4px}p{color:#777;font-size:13px}input,button{width:100%;padding:12px;margin:8px 0;font-size:16px;box-sizing:border-box;border:1px solid #ccc;border-radius:8px}button{background:#111;color:#fff;border:0}</style></head><body><h2>InkDash 配网</h2><p>仅支持 2.4GHz WiFi</p><form method="POST" action="/save"><input name="ssid" placeholder="WiFi 名称" required><input name="pass" type="password" placeholder="WiFi 密码"><button type="submit">保存并重启</button></form></body></html>)rawliteral";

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
        if (s.length() == 0) { web.send(400, "text/plain; charset=utf-8", "SSID 不能为空"); return; }
        prefs.begin("inkw", false);
        prefs.putString("ssid", s);
        prefs.putString("pass", p);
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

// ── 主界面绘制 ──────────────────────────────────────────
static void drawDashboard(const struct tm *t, const LunarDate *ld, bool haveLunar,
                          const CdItem *cd, int ncd) {
    const int W = SCR_W;
    const int MX = 20;

    display.clear();
    u8g2Fonts.setFontMode(1);
    u8g2Fonts.setBackgroundColor(COL_WHITE);
    u8g2Fonts.setForegroundColor(COL_BLACK);

    bool hasTime = (t && t->tm_year > 100);

    // ── 顶栏 ──
    txt(MX, 34, u8g2_font_wqy16_t_gb2312, "看板", COL_BLACK);
    if (hasTime) {
        char up[48];
        snprintf(up, sizeof(up), "更新于 %02d:%02d", t->tm_hour, t->tm_min);
        int w = txtW(u8g2_font_wqy12_t_gb2312, up);
        txt(W - MX - w, 32, u8g2_font_wqy12_t_gb2312, up, COL_BLACK);
    }
    display.fillRect(MX, 44, W - 2 * MX, 2, COL_BLACK);

    // ══ 左列：日期 + 农历 + 黄历 ══════════════════════
    int lx = MX;
    if (hasTime) {
        char ym[32];
        snprintf(ym, sizeof(ym), "%d年%d月", t->tm_year + 1900, t->tm_mon + 1);
        txt(lx, 84, u8g2_font_wqy12_t_gb2312, ym, COL_BLACK);

        // 大号日期数字
        int day = t->tm_mday;
        int cS = 4;                       // 高 84px
        int dw = drawBigNumber(day, lx, 94, cS, COL_BLACK);
        int rx = dw + 14;

        // 星期
        char wd[24];
        snprintf(wd, sizeof(wd), "星期%s", WD_CN[t->tm_wday % 7]);
        txt(rx, 118, u8g2_font_wqy16_t_gb2312, wd, COL_BLACK);

        // 农历
        if (haveLunar && ld) {
            String lunar = String(lunarMonthName(ld->month, ld->leap)) + lunarDayName(ld->day);
            int lw = txtW(u8g2_font_wqy12_t_gb2312, "农历");
            txt(rx, 150, u8g2_font_wqy12_t_gb2312, "农历", COL_RED);
            txt(rx + lw + 4, 150, u8g2_font_wqy16_t_gb2312, lunar, COL_BLACK);
        }

        // 干支
        if (haveLunar && ld) {
            char gzY[8], gzM[8], gzD[8];
            ganzhiYear(ld->year, gzY);
            ganzhiMonth(ld->year, ld->month, gzM);
            ganzhiDay(t->tm_year + 1900, t->tm_mon + 1, t->tm_mday, gzD);
            int zidx = ((ld->year - 4) % 12 + 12) % 12;
            char line[64];
            snprintf(line, sizeof(line), "%s%s年 · %s月 · %s日", gzY, ZODIAC[zidx], gzM, gzD);
            txt(lx, 196, u8g2_font_wqy12_t_gb2312, line, COL_BLACK);
        }
    }
    // 分线
    display.fillRect(MX, 210, 288, 2, COL_BLACK);

    // 黄历（建除十二神）
    if (hasTime && haveLunar && ld) {
        int jc = jianchuIndex(t->tm_year + 1900, t->tm_mon + 1, t->tm_mday, *ld);

        txt(lx, 246, u8g2_font_wqy16_t_gb2312, "宜", COL_RED);
        txt(lx + 32, 246, u8g2_font_wqy16_t_gb2312, JIANCHU[jc].yi, COL_BLACK);

        txt(lx, 296, u8g2_font_wqy16_t_gb2312, "忌", COL_BLACK);
        txt(lx + 32, 296, u8g2_font_wqy16_t_gb2312, JIANCHU[jc].ji, COL_BLACK);

        // 十二建星名
        String jcLine = String("建除十二神 · ") + JIANCHU_NAME[jc] + "日";
        txt(lx, 344, u8g2_font_wqy12_t_gb2312, jcLine, COL_BLACK);

        int dgz = dayGanzhiIndex(t->tm_year + 1900, t->tm_mon + 1, t->tm_mday);
        int ds = dgz % 10, db = dgz % 12;

        // 彭祖百忌
        String pz = String("彭祖百忌  ") + PENGZU_STEM[ds] + "  " + PENGZU_ZHI[db];
        txt(lx, 378, u8g2_font_wqy12_t_gb2312, pz, COL_BLACK);

        // 冲煞
        int chong = (db + 6) % 12;
        String cs = String("冲") + ZODIAC[chong] + "(" + ZHI_CN[chong] + ") · 煞" + SHA_FANG[db];
        txt(lx, 406, u8g2_font_wqy12_t_gb2312, cs, COL_BLACK);
    }
    txt(lx, 448, u8g2_font_wqy12_t_gb2312, "简易黄历 · 仅供参考", COL_BLACK);

    // ── 左右分栏竖线 ──
    display.fillRect(314, 56, 2, 408, COL_BLACK);

    // ══ 右上：天气 ══════════════════════════════════════
    int rx0 = 330;
    int rw = W - MX - rx0;   // 298
    txt(rx0, 82, u8g2_font_wqy16_t_gb2312, CITY_NAME, COL_BLACK);

    if (wx.valid) {
        int iconSize = 56;
        drawWeatherIcon(iconForCode(wx.code), rx0, 92, iconSize, COL_BLACK);

        int tx = rx0 + iconSize + 12;    // 398
        int cS = 2;
        int tEnd = drawBigNumber((int)lroundf(wx.temp), tx, 96, cS, COL_BLACK);
        txt(tEnd + 4, 96 + 12 + 4, u8g2_font_wqy12_t_gb2312, "℃", COL_BLACK);

        txt(478, 120, u8g2_font_wqy16_t_gb2312, textForCode(wx.code), COL_RED);

        char l2[96];
        snprintf(l2, sizeof(l2), "体感 %d℃   湿度 %d%%   %s %d级",
                 (int)lroundf(wx.feels), (int)lroundf(wx.hum),
                 windDirText(wx.windDir), windLevel(wx.wind));
        txt(rx0, 168, u8g2_font_wqy12_t_gb2312, l2, COL_BLACK);

        // 三天预报
        for (int i = 0; i < 3 && i < wx.nd; i++) {
            const char *tag = (i == 0) ? "今天" : ((i == 1) ? "明天" : "后天");
            char l3[64];
            snprintf(l3, sizeof(l3), "%s   %s   %d~%d℃", tag, textForCode(wx.days[i].code),
                     (int)lroundf(wx.days[i].tmin), (int)lroundf(wx.days[i].tmax));
            txt(rx0, 198 + i * 24, u8g2_font_wqy12_t_gb2312, l3, COL_BLACK);
        }
    } else {
        txt(rx0, 120, u8g2_font_wqy12_t_gb2312, "天气获取失败", COL_BLACK);
    }

    // 右上/右下分隔线
    display.fillRect(rx0, 262, rw, 2, COL_BLACK);

    // ══ 右下：倒计时 ════════════════════════════════════
    txt(rx0, 288, u8g2_font_wqy12_t_gb2312, "接下来", COL_BLACK);
    for (int i = 0; i < ncd; i++) {
        int y = 326 + i * 40;
        txt(rx0, y, u8g2_font_wqy16_t_gb2312, cd[i].name, COL_BLACK);

        char dt[24];
        snprintf(dt, sizeof(dt), "%d-%02d-%02d", cd[i].y, cd[i].m, cd[i].d);
        txt(rx0 + 96, y - 2, u8g2_font_wqy12_t_gb2312, dt, COL_BLACK);

        char dys[24];
        snprintf(dys, sizeof(dys), "%d 天", cd[i].days);
        int w = txtW(u8g2_font_wqy16_t_gb2312, dys);
        uint16_t col = (cd[i].days <= 7) ? COL_RED : COL_BLACK;
        txt(W - MX - w, y, u8g2_font_wqy16_t_gb2312, dys, col);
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

    // 长按 BOOT 2 秒 → 清 WiFi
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

    // 农历 / 黄历 / 倒计时都在本地计算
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

    struct tm now2;
    if (getLocalTime(&now2, 100)) tmnow = now2;

    drawDashboard(&tmnow, &ld, haveLunar, cd, ncd);

    uint64_t sleepSec = haveTime ? secondsToNextBoundary() : REFRESH_SEC;
    sleepNow(sleepSec);
}

void loop() {}
