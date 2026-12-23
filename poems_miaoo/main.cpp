/*
 * InkPoems — 喵哎（MiaooAim）ESP32-S3 N16R8 + 4.2" 400x300 SSD1619 黑白红三色
 * 二年级课本诗词板：每 6 小时（0/6/12/18 点整）随机换一首部编版二年级古诗
 *
 * 样式（InkBoard 风格）：
 *   顶部：日期 + 星期 + 农历（一行小字）+ 分隔横线
 *   中部：诗名（加粗，右侧红底白字"诗"印章）+ 朝代作者（红字）+ 诗句居中
 *   底部：分隔横线 + 左"部编版二年级"右"第 N / 15 首"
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
#define EPD_ROW_BYTES (EPD_W / 8)   // 50

#define COL_BLACK  0x0000
#define COL_WHITE  0xFFFF
#define COL_RED    0xF800

// ── 三色画布：黑白平面(1=白) + 红色平面(1=红) ────────────
class PoemCanvas : public Adafruit_GFX {
public:
    uint8_t bw[EPD_ROW_BYTES * EPD_H];   // 1 = 白
    uint8_t red[EPD_ROW_BYTES * EPD_H];  // 1 = 红

    PoemCanvas() : Adafruit_GFX(EPD_W, EPD_H) { clear(); }

    void clear() {
        memset(bw, 0xFF, sizeof(bw));
        memset(red, 0x00, sizeof(red));
    }

    void drawPixel(int16_t x, int16_t y, uint16_t color) override {
        if (x < 0 || y < 0 || x >= EPD_W || y >= EPD_H) return;
        uint16_t idx = (uint16_t)y * EPD_ROW_BYTES + (x >> 3);
        uint8_t bit = 0x80 >> (x & 7);
        if (color == COL_RED) {
            red[idx] |= bit;      // 红：红色平面置 1（覆盖黑白）
        } else if (color == COL_WHITE) {
            bw[idx] |= bit;
            red[idx] &= ~bit;     // 白：清红
        } else {
            bw[idx] &= ~bit;
            red[idx] &= ~bit;     // 黑
        }
    }
};

PoemCanvas display;
U8G2_FOR_ADAFRUIT_GFX u8g2Fonts;
Preferences prefs;

// ── SSD1619 驱动（GDEH042Z96 初始化序列，400x300 三色）──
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

// Y 递减模式 → 先送最底行（row 299）最后送 row 0
static void epdWritePlane(uint8_t cmd, const uint8_t *data) {
    epdCmd(0x4E); epdData(0x00);
    epdCmd(0x4F); epdData2(0x2B, 0x01);
    epdCmd(cmd);
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    for (int row = EPD_H - 1; row >= 0; row--) {
        const uint8_t *p = data + row * EPD_ROW_BYTES;
        for (int i = 0; i < EPD_ROW_BYTES; i++) SPI.transfer(p[i]);
    }
    digitalWrite(PIN_EPD_CS, HIGH);
}

static void epdRefresh() {
    epdCmd(0x22); epdData(0xC7);   // 全刷（三色）
    epdCmd(0x20);
    epdWaitBusy(30000);
}

static void epdPush() {
    epdWritePlane(0x24, display.bw);
    epdWritePlane(0x26, display.red);
    epdRefresh();
}

// 纯白刷一遍清残影
static void epdClearWhite() {
    static uint8_t white[EPD_ROW_BYTES * EPD_H];
    memset(white, 0xFF, sizeof(white));
    epdWritePlane(0x24, white);
    static uint8_t nored[EPD_ROW_BYTES * EPD_H];
    memset(nored, 0x00, sizeof(nored));
    epdWritePlane(0x26, nored);
    epdRefresh();
}

static void epdSleep() {
    epdCmd(0x50); epdData(0xF7);
    epdCmd(0x02); epdWaitBusy();
    epdCmd(0x07); epdData(0xA5);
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

static long daysOf(int y, int m, int d) {
    int yy = y - (m <= 2);
    int era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (long)era * 146097 + (long)doe - 719468;
}

static const char *WD_CN[7] = {"日", "一", "二", "三", "四", "五", "六"};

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

    // ── 顶部：日期 + 星期 + 农历 ──
    char dateLine[96];
    snprintf(dateLine, sizeof(dateLine), "%d年%d月%d日 星期%s",
             Y, M, D, WD_CN[t->tm_wday % 7]);
    String top = String(dateLine);
    if (haveLunar && ld)
        top += String(" · ") + lunarMonthName(ld->month, ld->leap) + lunarDayName(ld->day);
    int tw = txtW(u8g2_font_wqy12_t_gb2312, top);
    txt((EPD_W - tw) / 2, 22, u8g2_font_wqy12_t_gb2312, top, COL_BLACK);
    display.fillRect(0, 32, EPD_W, 2, COL_BLACK);

    // ── 印章（右上角，红底白字"诗"）──
    const int SX = EPD_W - 44, SY = 44, SS = 32;
    display.fillRect(SX, SY, SS, SS, COL_RED);
    int px = SX + (SS - 16) / 2, py = SY + (SS + 16) / 2;
    u8g2Fonts.setFont(u8g2_font_wqy16_t_gb2312);
    u8g2Fonts.setForegroundColor(COL_WHITE);
    u8g2Fonts.drawUTF8(px, py, "诗");

    // ── 诗名（加粗 = 画两遍）＋ 朝代作者（红字）──
    String title = String(p.title);
    int titleW = txtW(u8g2_font_wqy16_t_gb2312, title);
    int titleX = (EPD_W - titleW) / 2;
    txt(titleX, 76, u8g2_font_wqy16_t_gb2312, title, COL_BLACK);
    txt(titleX + 1, 76, u8g2_font_wqy16_t_gb2312, title, COL_BLACK);

    String author = p.dynasty[0] ? String(p.dynasty) + " · " + p.author : String(p.author);
    int aw = txtW(u8g2_font_wqy12_t_gb2312, author);
    txt((EPD_W - aw) / 2, 104, u8g2_font_wqy12_t_gb2312, author, COL_RED);

    // ── 诗句（居中，行距按行数自适应）──
    int lineH = (p.nlines <= 4) ? 34 : 28;
    int startY = 201 - ((p.nlines - 1) * lineH) / 2;
    for (int i = 0; i < p.nlines; i++) {
        String line(p.lines[i]);
        int lw = txtW(u8g2_font_wqy16_t_gb2312, line);
        txt((EPD_W - lw) / 2, startY + i * lineH, u8g2_font_wqy16_t_gb2312, line, COL_BLACK);
    }

    // ── 底部：横线 + 出处信息 ──
    display.fillRect(0, EPD_H - 28, EPD_W, 1, COL_BLACK);
    txt(12, EPD_H - 12, u8g2_font_wqy12_t_gb2312, "部编版二年级", COL_BLACK);
    char cnt[24];
    snprintf(cnt, sizeof(cnt), "第 %d / %d 首", idx + 1, POEM_N);
    int cw = txtW(u8g2_font_wqy12_t_gb2312, cnt);
    txt(EPD_W - cw - 12, EPD_H - 12, u8g2_font_wqy12_t_gb2312, cnt, COL_BLACK);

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
        epdInit();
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

    // ── 刷屏 ──
    epdInit();
    epdClearWhite();           // 清残影
    epdInit();
    if (haveTime)
        drawPoem(&tmnow, &ld, haveLunar, POEMS[idx], idx);
    else
        showMessage("时间同步失败", "下次唤醒将自动重试");
    epdSleep();

    uint64_t sleepSec = haveTime ? secondsToNextBoundary() : REFRESH_SEC;
    sleepNow(sleepSec);
}

void loop() {}
