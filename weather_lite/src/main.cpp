/*
 * InkWeather Lite —— ESP32-C3 + 4.2" SSD1683 黑白墨水屏，只看天气
 *
 * 板子：ESP32-C3 SuperMini + 速捷转接板
 * 引脚：SCK=4  MOSI=6  CS=7  DC=1  RST=2  BUSY=10（BOOT 键=GPIO9）
 * 屏幕：GDEY042T81 / SSD1683 400x300
 * 数据：Open-Meteo（免费、免 key）厦门市同安区
 * 刷新：每 2 小时唤醒一次，全刷后深度睡眠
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

#include <GxEPD2_BW.h>
#include <gdey/GxEPD2_420_GDEY042T81.h>
#include <U8g2_for_Adafruit_GFX.h>
#include <Fonts/FreeSansBold24pt7b.h>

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
#define REFRESH_MIN   120
#define REFRESH_SEC   (REFRESH_MIN * 60ULL)
#define WIFI_TIMEOUT_MS 20000

GxEPD2_BW<GxEPD2_420_GDEY042T81, GxEPD2_420_GDEY042T81::HEIGHT> display(
    GxEPD2_420_GDEY042T81(PIN_EPD_CS, PIN_EPD_DC, PIN_EPD_RST, PIN_EPD_BUSY));
U8G2_FOR_ADAFRUIT_GFX u8g2Fonts;
Preferences prefs;

// ── 天气数据 ────────────────────────────────────────────
struct DayInfo {
    String date;      // "12/16"
    int    code = -1;
    float  tmax = 0;
    float  tmin = 0;
    int    pop  = 0;
};

struct WeatherData {
    bool  valid = false;
    float temp = 0, feels = 0, hum = 0, wind = 0, windDir = 0;
    int   code = -1;
    DayInfo days[3];
};
WeatherData wx;

// ── 天气代码 → 中文 ─────────────────────────────────────
static const char *weatherText(int c) {
    switch (c) {
        case 0:  return "晴";
        case 1:  return "少云";
        case 2:  return "多云";
        case 3:  return "阴";
        case 45: case 48: return "雾";
        case 51: case 53: case 55: return "毛毛雨";
        case 56: case 57: return "冻雨";
        case 61: return "小雨";
        case 63: return "中雨";
        case 65: return "大雨";
        case 66: case 67: return "冻雨";
        case 71: return "小雪";
        case 73: return "中雪";
        case 75: return "大雪";
        case 77: return "雪粒";
        case 80: case 81: return "阵雨";
        case 82: return "强阵雨";
        case 85: case 86: return "阵雪";
        case 95: return "雷阵雨";
        case 96: case 99: return "雷雨";
    }
    return "—";
}

static const char *windDirText(float deg) {
    static const char *dirs[] = {"北", "东北", "东", "东南", "南", "西南", "西", "西北"};
    int i = (int)((deg + 22.5f) / 45.0f) % 8;
    if (i < 0) i += 8;
    return dirs[i];
}

// ── 绘制工具 ────────────────────────────────────────────
static void txt(int x, int y, const uint8_t *font, const String &s) {
    u8g2Fonts.setFont(font);
    u8g2Fonts.drawUTF8(x, y, s.c_str());
}

static void drawCloud(int cx, int cy, int s) {
    display.fillCircle(cx - s * 45 / 100, cy + s * 10 / 100, s * 35 / 100, GxEPD_BLACK);
    display.fillCircle(cx,                cy - s * 5 / 100,  s * 48 / 100, GxEPD_BLACK);
    display.fillCircle(cx + s * 48 / 100, cy + s * 12 / 100, s * 33 / 100, GxEPD_BLACK);
    display.fillRect(cx - s * 75 / 100, cy + s * 12 / 100, s * 150 / 100, s * 33 / 100, GxEPD_BLACK);
}

static void drawIcon(int code, int cx, int cy) {
    // 晴 / 少云
    if (code == 0 || code == 1) {
        display.drawCircle(cx, cy, 16, GxEPD_BLACK);
        display.drawCircle(cx, cy, 15, GxEPD_BLACK);
        for (int i = 0; i < 8; i++) {
            float a = i * PI / 4.0f;
            int x1 = cx + (int)lroundf(cosf(a) * 22), y1 = cy + (int)lroundf(sinf(a) * 22);
            int x2 = cx + (int)lroundf(cosf(a) * 32), y2 = cy + (int)lroundf(sinf(a) * 32);
            display.drawLine(x1, y1, x2, y2, GxEPD_BLACK);
            display.drawLine(x1 + 1, y1, x2 + 1, y2, GxEPD_BLACK);
        }
        return;
    }
    // 雾
    if (code == 45 || code == 48) {
        for (int i = 0; i < 4; i++)
            display.drawLine(cx - 32, cy - 18 + i * 12, cx + 32, cy - 18 + i * 12, GxEPD_BLACK);
        return;
    }
    // 其他：云 + 降水
    drawCloud(cx, cy - 6, 42);
    if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) {
        for (int i = -1; i <= 1; i++) {
            display.drawLine(cx + i * 16, cy + 22, cx + i * 16 - 8, cy + 40, GxEPD_BLACK);
            display.drawLine(cx + i * 16 + 1, cy + 22, cx + i * 16 - 7, cy + 40, GxEPD_BLACK);
        }
    } else if ((code >= 71 && code <= 77) || code == 85 || code == 86) {
        for (int i = -1; i <= 1; i++)
            display.drawCircle(cx + i * 16, cy + 30, 4, GxEPD_BLACK);
    } else if (code >= 95) {
        display.drawLine(cx + 2, cy + 18, cx - 8, cy + 36, GxEPD_BLACK);
        display.drawLine(cx - 8, cy + 36, cx + 4, cy + 36, GxEPD_BLACK);
        display.drawLine(cx + 4, cy + 36, cx - 6, cy + 54, GxEPD_BLACK);
        display.drawLine(cx + 3, cy + 18, cx - 7, cy + 36, GxEPD_BLACK);
    }
}

// ── 屏幕渲染 ────────────────────────────────────────────
static void showMessage(const char *line1, const char *line2) {
    display.setFullWindow();
    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);
        u8g2Fonts.setFontMode(1);
        u8g2Fonts.setForegroundColor(GxEPD_BLACK);
        u8g2Fonts.setBackgroundColor(GxEPD_WHITE);
        txt(16, 130, u8g2_font_wqy16_t_gb2312, String(line1));
        txt(16, 162, u8g2_font_wqy12_t_gb2312, String(line2));
    } while (display.nextPage());
}

static void drawWeather(const struct tm *t) {
    display.setFullWindow();
    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);
        u8g2Fonts.setFontMode(1);
        u8g2Fonts.setForegroundColor(GxEPD_BLACK);
        u8g2Fonts.setBackgroundColor(GxEPD_WHITE);

        // ── 顶栏 ──
        txt(10, 21, u8g2_font_wqy16_t_gb2312, String(CITY_NAME));
        String ts = "";
        if (t && t->tm_year > 100) {
            static const char *wd[] = {"日", "一", "二", "三", "四", "五", "六"};
            char b[48];
            snprintf(b, sizeof(b), "%02d/%02d 周%s %02d:%02d",
                     t->tm_mon + 1, t->tm_mday, wd[t->tm_wday % 7], t->tm_hour, t->tm_min);
            ts = b;
        }
        u8g2Fonts.setFont(u8g2_font_wqy12_t_gb2312);
        int tw = u8g2Fonts.getUTF8Width(ts.c_str());
        u8g2Fonts.drawUTF8(398 - tw, 21, ts.c_str());
        display.drawLine(10, 31, 390, 31, GxEPD_BLACK);

        // ── 当前温度（大字）──
        char buf[16];
        snprintf(buf, sizeof(buf), "%.1f", wx.temp);
        display.setFont(&FreeSansBold24pt7b);
        display.setTextColor(GxEPD_BLACK);
        display.setCursor(14, 108);
        display.print(buf);
        int16_t bx, by;
        uint16_t bw, bh;
        display.getTextBounds(buf, 14, 108, &bx, &by, &bw, &bh);
        txt(bx + bw + 6, 100, u8g2_font_wqy16_t_gb2312, String("°C"));

        // ── 天气 / 体感 / 湿度 / 风 ──
        txt(14, 152, u8g2_font_wqy16_t_gb2312, String(weatherText(wx.code)));

        char b2[64];
        snprintf(b2, sizeof(b2), "体感 %.1f°C   湿度 %d%%", wx.feels, (int)lroundf(wx.hum));
        txt(14, 178, u8g2_font_wqy16_t_gb2312, String(b2));

        char b3[64];
        snprintf(b3, sizeof(b3), "%s风 %.1f km/h", windDirText(wx.windDir), wx.wind);
        txt(14, 202, u8g2_font_wqy16_t_gb2312, String(b3));

        drawIcon(wx.code, 322, 108);

        // ── 分隔线 ──
        display.drawLine(10, 214, 390, 214, GxEPD_BLACK);

        // ── 三天预报 ──
        for (int i = 0; i < 3; i++) {
            int x = 12 + i * 130;
            String head = (i == 0 ? "今天 " : (i == 1 ? "明天 " : "后天 ")) + wx.days[i].date;
            txt(x, 234, u8g2_font_wqy12_t_gb2312, head);
            txt(x, 254, u8g2_font_wqy12_t_gb2312, String(weatherText(wx.days[i].code)));
            char t2[40];
            snprintf(t2, sizeof(t2), "%.0f°/%.0f°", wx.days[i].tmax, wx.days[i].tmin);
            txt(x, 274, u8g2_font_wqy12_t_gb2312, String(t2));
            char p2[32];
            snprintf(p2, sizeof(p2), "降水 %d%%", wx.days[i].pop);
            txt(x, 293, u8g2_font_wqy12_t_gb2312, String(p2));
        }
    } while (display.nextPage());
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
               + "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
               + "&timezone=Asia%2FShanghai&forecast_days=3";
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

    JsonArray days = doc["daily"]["time"];
    for (int i = 0; i < 3; i++) {
        const char *ds = (i < (int)days.size()) ? (const char *)(days[i] | "") : "";
        String s(ds);
        wx.days[i].date = (s.length() >= 10) ? (s.substring(5, 7) + "/" + s.substring(8, 10)) : String("—");
        wx.days[i].code = doc["daily"]["weather_code"][i] | -1;
        wx.days[i].tmax = doc["daily"]["temperature_2m_max"][i] | 0.0f;
        wx.days[i].tmin = doc["daily"]["temperature_2m_min"][i] | 0.0f;
        wx.days[i].pop  = doc["daily"]["precipitation_probability_max"][i] | 0;
    }
    wx.valid = true;
    Serial.printf("[WX] %.1fC code=%d  today %.0f/%.0f\n", wx.temp, wx.code,
                  wx.days[0].tmax, wx.days[0].tmin);
    return true;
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
        if (millis() - t0 > 10UL * 60UL * 1000UL) ESP.restart();   // 10 分钟无操作重启
    }
}

// ── 睡眠 ────────────────────────────────────────────────
static void sleepNow(uint64_t sec) {
    display.hibernate();
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    Serial.printf("[SLEEP] deep sleep %llu s\n", (unsigned long long)sec);
    Serial.flush();
    esp_sleep_enable_timer_wakeup(sec * 1000000ULL);
    esp_deep_sleep_start();
}

// ── setup ───────────────────────────────────────────────
void setup() {
    Serial.begin(115200);
    delay(200);
    Serial.println("\n[InkWeather] boot");

    pinMode(PIN_BOOT, INPUT_PULLUP);

    // 初始化屏幕（C3 的 SPI.begin 必须给真实 MISO，-1 会失败）
    SPI.begin(PIN_EPD_SCK, 5, PIN_EPD_MOSI, PIN_EPD_CS);
    display.epd2.selectSPI(SPI, SPISettings(4000000, MSBFIRST, SPI_MODE0));
    display.init(0);
    display.setRotation(0);
    u8g2Fonts.begin(display);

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
    if (!getLocalTime(&tmnow, 8000)) {
        Serial.println("[NTP] sync failed");
    }

    // 拉天气
    if (!fetchWeather()) {
        showMessage("天气获取失败", "120 分钟后自动重试");
        sleepNow(REFRESH_SEC);
    }

    drawWeather(&tmnow);
    sleepNow(REFRESH_SEC);
}

void loop() {
    // 不会走到这里（每次刷完直接 deep sleep）
}
