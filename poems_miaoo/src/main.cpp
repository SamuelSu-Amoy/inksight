/*
 * InkPoems — 喵哎（MiaooAim）ESP32-S3 N16R8 + 4.2" 400x300 JD79668 黑白红黄四色
 * 一、二年级课本诗词板：每 6 小时（0/6/12/18 点整）随机换一首部编版课本古诗
 *
 * 样式（InkBoard 风格）：
 *   顶部：日期 + 星期 + 农历 + 节气倒计时（一行小字）+ 分隔横线
 *   中部：诗名（霞鹜文楷 24px 红色双描）+ 朝代作者（— 朝代 · 名 —）+ 诗句（文楷 24px 居中）
 *         右下角落款印章（红框白底，竖排红字作者名）
 *
 * 字体：wenkai24.h 为霞鹜文楷 Medium v1.530 的 24px 1bpp 位图子集（SIL OFL 1.1）
 *
 * 驱动序列取自喵哎原厂源码 main/epd/drivers/jd79xx.inc（ref_jd79668_init，
 * PLL=0x08），2bpp：00 黑 / 01 白 / 10 黄 / 11 红，BUSY 空闲=HIGH。
 *
 * 刷新：每 6 小时整点唤醒，全刷后深睡
 * 配网：首次上电或长按 BOOT(GPIO0) 2 秒 → AP "InkPoems"（密码 12345678）→ 192.168.4.1
 */

#include <Arduino.h>
#include <SPI.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <time.h>
#include <esp_sleep.h>
#include <sys/time.h>

#include <Adafruit_GFX.h>
#include <U8g2_for_Adafruit_GFX.h>

#include "lunar.h"
#include "poems_data.h"
#include "wenkai24.h"

// ── 引脚（喵哎 MiaooAim ESP32-S3）───────────────────────
#define PIN_BOOT      0

#define PIN_EPD_SCK   4
#define PIN_EPD_MOSI  5
#define PIN_EPD_CS    15
#define PIN_EPD_DC    7
#define PIN_EPD_RST   6
#define PIN_EPD_BUSY  16
#define PIN_EPD_DUMMY_MISO 39   // 屏未接 MISO，占位防 S3 回落默认脚

#define REFRESH_H 6
#define REFRESH_SEC ((uint64_t)REFRESH_H * 3600ULL)
#define WIFI_TIMEOUT_MS 20000

// ── 屏幕参数 ────────────────────────────────────────────
#define EPD_W 400
#define EPD_H 300
#define EPD_ROW_BYTES (EPD_W / 4)   // 2bpp: 4 px / byte → 100

#define COL_BLACK  0x0000
#define COL_WHITE  0xFFFF
#define COL_RED    0xF800
#define COL_YELLOW 0xFFE0

// ── 2bpp 画布（4 px/byte，MSB 在前）：00 黑 / 01 白 / 10 黄 / 11 红 ──
class PoemCanvas : public Adafruit_GFX {
public:
    uint8_t fb[EPD_ROW_BYTES * EPD_H];   // 100 * 300 = 30000

    PoemCanvas() : Adafruit_GFX(EPD_W, EPD_H) { clear(); }

    void clear() { memset(fb, 0x55, sizeof(fb)); }   // 01 = white

    void drawPixel(int16_t x, int16_t y, uint16_t color) override {
        if (x < 0 || y < 0 || x >= EPD_W || y >= EPD_H) return;
        uint8_t c;
        if (color == COL_BLACK) c = 0;
        else if (color == COL_RED) c = 3;
        else if (color == COL_YELLOW) c = 2;
        else c = 1;
        uint32_t idx = (uint32_t)y * EPD_ROW_BYTES + (x >> 2);
        uint8_t shift = 6 - ((x & 3) * 2);
        fb[idx] = (uint8_t)((fb[idx] & ~(3 << shift)) | (c << shift));
    }
};

PoemCanvas display;
U8G2_FOR_ADAFRUIT_GFX u8g2Fonts;
Preferences prefs;

// ── JD79668 四色驱动（序列来自喵哎原厂 jd79xx.inc）──────
static void epdFullWindow();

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
    // JD79668: BUSY 空闲 = HIGH（default_busy_idle=1），忙时为 LOW
    uint32_t t0 = millis();
    while (digitalRead(PIN_EPD_BUSY) == LOW) {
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
    delay(30);
}

// ref_jd79668_init（PLL=0x08）：复位 → standby 配置 → PON
static void epdInit() {
    epdReset();
    epdWaitBusy();                        // 等 BUSY 回到空闲
    delay(30);

    epdCmd(0x4D); epdData(0x78);
    epdCmd(0x00); epdData2(0x0F, 0x29);   // PSR（保留出厂 FOPT 选项）
    epdCmd(0x06);                          // BTST 7 字节
    epdData(0x0D); epdData(0x12); epdData(0x24); epdData(0x25);
    epdData(0x12); epdData(0x29); epdData(0x10);
    epdCmd(0x30); epdData(0x08);           // PLL
    epdCmd(0x50); epdData(0x37);           // CDI
    epdCmd(0x61); epdData4(0x01, 0x90, 0x01, 0x2C);   // TRES 400x300
    epdCmd(0xAE); epdData(0xCF);
    epdCmd(0xB0); epdData(0x13);
    epdCmd(0xBD); epdData(0x07);
    epdCmd(0xBE); epdData(0xFE);
    epdCmd(0xE9); epdData(0x01);

    epdFullWindow();
    epdCmd(0x04);                          // PON
    epdWaitBusy();
}

// 全屏窗口 0x83（x/y 起止含端点，mode 1）
static void epdFullWindow() {
    epdCmd(0x83);
    epdData(0x00); epdData(0x00); epdData(0x01); epdData(0x8F);   // x: 0..399
    epdData(0x00); epdData(0x00); epdData(0x01); epdData(0x2B);   // y: 0..299
    epdData(0x01);
}

// 0x10 写 2bpp 全帧（Y 顺序 0..299）
static void epdWriteFrame() {
    epdCmd(0x10);
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    for (uint32_t i = 0; i < sizeof(display.fb); i++) SPI.transfer(display.fb[i]);
    digitalWrite(PIN_EPD_CS, HIGH);
}

static void epdRefresh() {
    epdFullWindow();
    epdCmd(0x12); epdData(0x00);           // DRF
    delay(100);
    epdWaitBusy(45000);
    delay(200);
}

static void epdPush() {
    epdInit();
    epdFullWindow();
    epdWriteFrame();
    epdRefresh();
    epdCmd(0x02); epdData(0x00);           // POF
    epdWaitBusy();
    delay(30);
    epdCmd(0x07); epdData(0xA5);           // DSLP
}

// 纯白刷一遍清残影
static void epdClearWhite() {
    epdInit();
    static uint8_t white[EPD_ROW_BYTES * EPD_H];
    memset(white, 0x55, sizeof(white));
    epdFullWindow();
    epdCmd(0x10);
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    for (uint32_t i = 0; i < sizeof(white); i++) SPI.transfer(white[i]);
    digitalWrite(PIN_EPD_CS, HIGH);
    epdRefresh();
    epdCmd(0x02); epdData(0x00);           // POF
    epdWaitBusy();
    delay(30);
    epdCmd(0x07); epdData(0xA5);           // DSLP
}

// ── 文本工具 ────────────────────────────────────────────
static void txt(int x, int y, const uint8_t *font, const String &s, uint16_t col = COL_BLACK) {
    u8g2Fonts.setFont(font);
    u8g2Fonts.setForegroundColor(col);
    u8g2Fonts.drawUTF8(x, y, s.c_str());
}

static int txtW(const uint8_t *font, const String &s) {
    u8g2Fonts.setFont(font);
    return u8g2Fonts.getUTF8Width(s.c_str());
}

// ── 霞鹜文楷 24px 位图子集绘制 ──────────────────────────
static const WK24Glyph *wk24Find(uint16_t cp) {
    uint16_t lo = 0, hi = WK24_N;
    while (lo < hi) {
        uint16_t mid = lo + (hi - lo) / 2;
        if (WK24_GLYPHS[mid].cp < cp) lo = mid + 1;
        else hi = mid;
    }
    if (lo < WK24_N && WK24_GLYPHS[lo].cp == cp) return &WK24_GLYPHS[lo];
    return nullptr;
}

static int wk24W(const String &s) {
    int n = 0;
    for (int i = 0; i < (int)s.length();) {
        uint8_t c = (uint8_t)s[i];
        i += (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 1;
        n++;
    }
    return n * WK24_CELL;
}

static void wk24Draw(int x, int y, const String &s, uint16_t col) {
    int cx = x;
    for (int i = 0; i < (int)s.length();) {
        uint8_t c = (uint8_t)s[i];
        int len = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 1;
        uint16_t cp = 0;
        if (len == 1) cp = c;
        else if (len == 2) cp = ((uint16_t)(c & 0x1F) << 6) | ((uint8_t)s[i + 1] & 0x3F);
        else if (len == 3) cp = ((uint16_t)(c & 0x0F) << 12) | ((uint16_t)((uint8_t)s[i + 1] & 0x3F) << 6) | ((uint8_t)s[i + 2] & 0x3F);
        else cp = ((uint16_t)(c & 0x07) << 18) | ((uint16_t)((uint8_t)s[i + 1] & 0x3F) << 12) |
                  ((uint16_t)((uint8_t)s[i + 2] & 0x3F) << 6) | ((uint8_t)s[i + 3] & 0x3F);
        const WK24Glyph *g = wk24Find(cp);
        if (g) {
            for (int gy = 0; gy < WK24_CELL; gy++) {
                for (int gx = 0; gx < WK24_CELL; gx++) {
                    if (g->bits[gy * WK24_ROW_BYTES + (gx >> 3)] & (0x80 >> (gx & 7)))
                        display.drawPixel(cx + gx, y + gy, col);
                }
            }
        }
        cx += WK24_CELL;
        i += len;
    }
}

static long daysOf(int y, int m, int d) {
    int yy = y - (m <= 2);
    int era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (long)era * 146097 + (long)doe - 719468;
}

static const char *WD_CN[7] = {"日", "一", "二", "三", "四", "五", "六"};

/** 去掉行内标点（InkBoard 诗句样式：一句一行，无标点） */
static String stripPunct(const char *s) {
    String out;
    for (int i = 0; s[i];) {
        int len = 1;
        uint8_t c = (uint8_t)s[i];
        if (c >= 0xF0) len = 4; else if (c >= 0xE0) len = 3; else if (c >= 0xC0) len = 2;
        bool punct = false;
        if (len == 3 && (uint8_t)s[i] == 0xE3 && (uint8_t)s[i + 1] == 0x80) punct = true;  // 。，、；：…
        if (len == 3 && (uint8_t)s[i] == 0xEF && (uint8_t)s[i + 1] == 0xBC) punct = true;  // ！？（）
        if (len == 3 && (uint8_t)s[i] == 0xE2 && (uint8_t)s[i + 1] == 0x80) punct = true;  // — …
        if (!punct) for (int k = 0; k < len; k++) out += s[i + k];
        i += len;
    }
    return out;
}

/** 每 6 小时窗口稳定且"随机"的选诗 */
static int pickPoemIndex(int Y, int M, int D, int hour) {
    long days = daysOf(Y, M, D);
    int slot = hour / 6;
    uint32_t s = (uint32_t)days * 4u + (uint32_t)slot;
    s *= 2654435761u;                // Knuth 乘法散列
    s ^= s >> 13;
    s *= 0x9E3779B9u;
    s ^= s >> 16;
    return (int)(s % (uint32_t)POEM_N);
}

// ── 诗词版面绘制 ────────────────────────────────────────
static void drawPoem(const struct tm *t, const LunarDate *ld, bool haveLunar,
                     const Poem &p, int idx) {
    display.clear();
    u8g2Fonts.setFontMode(1);
    u8g2Fonts.setBackgroundColor(COL_WHITE);
    u8g2Fonts.setForegroundColor(COL_BLACK);

    int Y = t->tm_year + 1900, M = t->tm_mon + 1, D = t->tm_mday;

    // ── 顶部：日期 + 星期 + 农历 + 节气倒计时 ──
    char dateLine[96];
    snprintf(dateLine, sizeof(dateLine), "%d年%d月%d日 星期%s",
             Y, M, D, WD_CN[t->tm_wday % 7]);
    String top = String(dateLine);
    if (haveLunar && ld)
        top += String(" · ") + lunarMonthName(ld->month, ld->leap) + lunarDayName(ld->day);

    char tn[16];
    int tY, tM, tD, daysLeft;
    if (nextSolarTerm(Y, M, D, tn, tY, tM, tD, daysLeft)) {
        char termBuf[32];
        if (daysLeft == 0) snprintf(termBuf, sizeof(termBuf), " · 今日%s", tn);
        else snprintf(termBuf, sizeof(termBuf), " · 距%s %d天", tn, daysLeft);
        top += termBuf;
    }
    int tw = txtW(u8g2_font_wqy12_t_gb2312, top);
    txt((EPD_W - tw) / 2, 22, u8g2_font_wqy12_t_gb2312, top, COL_BLACK);
    display.fillRect(0, 32, EPD_W, 2, COL_BLACK);

    // ── 诗名（霞鹜文楷 24px，红色双描加粗）──
    String title = String(p.title);
    int titleW = wk24W(title);
    int titleX = (EPD_W - titleW) / 2;
    wk24Draw(titleX, 50, title, COL_RED);
    wk24Draw(titleX + 1, 50, title, COL_RED);

    // ── 作者行（InkBoard 样式：— 朝代 · 名 —）──
    String author = p.dynasty[0] ? String(p.dynasty) + " · " + p.author : String(p.author);
    String authorLine = "— " + author + " —";
    int aw = txtW(u8g2_font_wqy12_t_gb2312, authorLine);
    txt((EPD_W - aw) / 2, 94, u8g2_font_wqy12_t_gb2312, authorLine, COL_BLACK);

    // ── 诗句（霞鹜文楷 24px，去标点，一句一行居中）──
    int lineH = (p.nlines <= 4) ? 40 : (p.nlines == 5 ? 34 : 26);
    int startY = (p.nlines <= 4) ? 118 : (p.nlines == 5 ? 114 : 110);
    int lastBottom = startY + (p.nlines - 1) * lineH + WK24_CELL;
    for (int i = 0; i < p.nlines; i++) {
        String line = stripPunct(p.lines[i]);
        wk24Draw((EPD_W - wk24W(line)) / 2, startY + i * lineH, line, COL_BLACK);
    }

    // ── 印章（InkBoard seal：右下角落款，红框白底，竖排红字作者名，最多 4 字）──
    {
        String authorName(p.author);
        int charCount = 0;
        for (int i = 0; i < (int)authorName.length();) {
            uint8_t c = (uint8_t)authorName[i];
            i += (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 1;
            charCount++;
        }
        if (charCount > 4) charCount = 4;
        const int cellH = 20;
        int boxH = charCount * cellH + 10;
        int boxW = 16 + 12;
        int sealBottom = lastBottom + 12;
        if (sealBottom > 288) sealBottom = 288;
        int SY = sealBottom - boxH;
        if (SY < 112) SY = 112;
        int SX = EPD_W - boxW - 20;
        display.drawRect(SX, SY, boxW, boxH, COL_RED);
        display.drawRect(SX + 1, SY + 1, boxW - 2, boxH - 2, COL_RED);
        u8g2Fonts.setFont(u8g2_font_wqy16_t_gb2312);
        u8g2Fonts.setForegroundColor(COL_RED);
        int ci = 0;
        for (int i = 0; i < (int)authorName.length() && ci < 4;) {
            int len = 1;
            uint8_t c = (uint8_t)authorName[i];
            if (c >= 0xF0) len = 4; else if (c >= 0xE0) len = 3; else if (c >= 0xC0) len = 2;
            char buf[5] = {0, 0, 0, 0, 0};
            for (int k = 0; k < len && authorName[i + k]; k++) buf[k] = authorName[i + k];
            int bw2 = u8g2Fonts.getUTF8Width(buf);
            u8g2Fonts.drawUTF8(SX + (boxW - bw2) / 2, SY + 18 + ci * cellH, buf);
            ci++; i += len;
        }
    }

    epdPush();
}

static void showMessage(const char *line1, const char *line2) {
    display.clear();
    u8g2Fonts.setFontMode(1);
    u8g2Fonts.setBackgroundColor(COL_WHITE);
    txt(30, 140, u8g2_font_wqy16_t_gb2312, line1, COL_BLACK);
    txt(30, 170, u8g2_font_wqy12_t_gb2312, line2, COL_BLACK);
    epdPush();
}

// ── 配网 Portal ─────────────────────────────────────────
static const char PORTAL_HTML[] PROGMEM = R"rawliteral(<!doctype html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>InkPoems 配网</title><style>body{font-family:-apple-system,sans-serif;margin:22px;background:#f6f6f6;color:#111}h2{margin:0 0 4px}p{color:#777;font-size:13px}input,button{width:100%;padding:12px;margin:8px 0;font-size:16px;box-sizing:border-box;border:1px solid #ccc;border-radius:8px}button{background:#111;color:#fff;border:0}</style></head><body><h2>InkPoems 配网</h2><p>仅支持 2.4GHz WiFi（用于校时，诗词内置）</p><form method="POST" action="/save"><input name="ssid" placeholder="WiFi 名称" required><input name="pass" type="password" placeholder="WiFi 密码"><button type="submit">保存并重启</button></form></body></html>)rawliteral";

static void runPortal() {
    WiFi.disconnect(true, true);
    WiFi.mode(WIFI_AP);
    WiFi.softAP("InkPoems", "12345678");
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
        prefs.begin("poem", false);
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
    int period = REFRESH_H * 3600;
    int into = secOfDay % period;
    int remain = period - into;
    if (remain < 30) remain += period;
    return (uint64_t)remain;
}

// ── setup ───────────────────────────────────────────────
void setup() {
    Serial.begin(115200);
    delay(200);
    Serial.println("\n[InkPoems] boot");

    pinMode(PIN_BOOT, INPUT_PULLUP);
    u8g2Fonts.begin(display);

    if (digitalRead(PIN_BOOT) == LOW) {
        unsigned long t = millis();
        while (digitalRead(PIN_BOOT) == LOW && millis() - t < 2000) delay(10);
        if (millis() - t >= 2000) {
            prefs.begin("poem", false); prefs.clear(); prefs.end();
            Serial.println("[CFG] wifi cleared");
        }
    }

    pinMode(PIN_EPD_CS, OUTPUT);  digitalWrite(PIN_EPD_CS, HIGH);
    pinMode(PIN_EPD_DC, OUTPUT);  digitalWrite(PIN_EPD_DC, HIGH);
    pinMode(PIN_EPD_RST, OUTPUT); digitalWrite(PIN_EPD_RST, HIGH);
    pinMode(PIN_EPD_BUSY, INPUT_PULLUP);

    SPI.begin(PIN_EPD_SCK, PIN_EPD_DUMMY_MISO, PIN_EPD_MOSI, PIN_EPD_CS);

    // ── WiFi ──
    prefs.begin("poem", false);
    String ssid = prefs.getString("ssid", "");
    String pass = prefs.getString("pass", "");
    prefs.end();

    if (ssid.length() == 0) {
        Serial.println("[CFG] no wifi, portal");
        showMessage("配网模式", "AP: InkPoems 密码 12345678  浏览器打开 192.168.4.1");
        runPortal();
        return;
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
        int into = secOfDay % (REFRESH_H * 3600);
        int remain = REFRESH_H * 3600 - into;
        if (remain <= 90) {
            Serial.printf("[TIME] wait %d s\n", remain);
            delay((remain + 1) * 1000);
        }
    }

    // ── 选诗 ──
    LunarDate ld;
    bool haveLunar = false;
    if (haveTime)
        haveLunar = solarToLunar(tmnow.tm_year + 1900, tmnow.tm_mon + 1, tmnow.tm_mday, ld);

    int idx = haveTime ? pickPoemIndex(tmnow.tm_year + 1900, tmnow.tm_mon + 1,
                                       tmnow.tm_mday, tmnow.tm_hour)
                       : (int)(millis() % POEM_N);
    Serial.printf("[POEM] #%d %s\n", idx, POEMS[idx].title);

    // ── 刷屏（epdPush 已含 POF+DSLP，无需再单独休眠）──
    epdClearWhite();           // 清残影
    if (haveTime)
        drawPoem(&tmnow, &ld, haveLunar, POEMS[idx], idx);
    else
        showMessage("时间同步失败", "下次唤醒将自动重试");

    uint64_t sleepSec = haveTime ? secondsToNextBoundary() : REFRESH_SEC;
    sleepNow(sleepSec);
}

void loop() {}
