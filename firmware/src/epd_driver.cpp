#include "epd_driver.h"
#include "config.h"
#include <SPI.h>

#if defined(EPD_PANEL_42_SSD1683_BW) || defined(EPD_PANEL_42_DKE_RY683) || defined(EPD_PANEL_42_GDEM042F52)

// ── Software SPI (bit-bang) for 4.2" panels ──
// Avoids Busy Timeout on ESP32-C3 with non-default pins; no GxEPD2 dependency.

static void spiWriteByte(uint8_t data) {
    for (int i = 0; i < 8; i++) {
        digitalWrite(PIN_EPD_MOSI, (data & 0x80) ? HIGH : LOW);
        data <<= 1;
        digitalWrite(PIN_EPD_SCK, HIGH);
        digitalWrite(PIN_EPD_SCK, LOW);
    }
}

static void epdSendCommand(uint8_t cmd) {
    digitalWrite(PIN_EPD_DC, LOW);   // DC low = command
    digitalWrite(PIN_EPD_CS, LOW);
    spiWriteByte(cmd);
    digitalWrite(PIN_EPD_CS, HIGH);
}

static void epdSendData(uint8_t data) {
    digitalWrite(PIN_EPD_DC, HIGH);  // DC high = data
    digitalWrite(PIN_EPD_CS, LOW);
    spiWriteByte(data);
    digitalWrite(PIN_EPD_CS, HIGH);
}

// ── BUSY 极性（iDevice 板上自动判定）────────────────────────
// 2.13 那块 UC8151D 是「低 = 忙」，4.2 的 HINK 未必相同。
// 思路：复位前后的电平一定会翻转，翻成高就是高忙，翻成低就是低忙。
static bool g_busyHigh = true;

static void epdDetectBusyPolarity() {
#if defined(BOARD_PROFILE_IDEVICE_S3)
    // iDevice 板：SSD1619 / SSD1683 系列固定「高 = 忙」。
    // 之前的自动判定在复位窗口不够时会误判（2.13 那块屏已经踩过一次），
    // 直接固定极性，只在日志里打印一次真实电平。
    g_busyHigh = true;
    pinMode(PIN_EPD_BUSY, INPUT_PULLUP);
    delay(50);
    Serial.printf("[EPD] BUSY fixed: HIGH=busy, current read=%d\n", digitalRead(PIN_EPD_BUSY));
#endif
}

static void epdWaitBusy(unsigned long maxMs = 0) {
    unsigned long t0 = millis();
    unsigned long timeoutMs = maxMs > 0 ? maxMs :
#if defined(EPD_PANEL_42_DKE_RY683) || defined(EPD_PANEL_42_GDEM042F52)
        45000;
#else
        10000;
#endif
#if defined(BOARD_PROFILE_IDEVICE_S3)
    while ((digitalRead(PIN_EPD_BUSY) == HIGH) == g_busyHigh) {
#elif defined(EPD_PANEL_42_DKE_RY683) || defined(EPD_PANEL_42_GDEM042F52)
    while (digitalRead(PIN_EPD_BUSY) == LOW) {
#else
    while (digitalRead(PIN_EPD_BUSY) == HIGH) {
#endif
        delay(10);
        if (millis() - t0 > timeoutMs) {
            Serial.printf("EPD busy TIMEOUT (%lu ms, BUSY=%d)\n",
                          (unsigned long)(millis() - t0), digitalRead(PIN_EPD_BUSY));
            return;
        }
    }
#if defined(EPD_PANEL_42_DKE_RY683)
    delay(100);
#endif
}

static void epdReset() {
#if defined(EPD_PANEL_42_GDEM042F52)
    delay(20);
    digitalWrite(PIN_EPD_RST, LOW);  delay(40);
    digitalWrite(PIN_EPD_RST, HIGH); delay(50);
#elif defined(EPD_PANEL_42_DKE_RY683)
    digitalWrite(PIN_EPD_RST, LOW);  delay(10);
    digitalWrite(PIN_EPD_RST, HIGH); delay(10);
#else
    digitalWrite(PIN_EPD_RST, HIGH); delay(100);
    digitalWrite(PIN_EPD_RST, LOW);  delay(2);
    digitalWrite(PIN_EPD_RST, HIGH); delay(100);
#endif
}

// ── Helper: configure RAM window for full screen ────────────

static void epdSetFullWindow() {
    epdSendCommand(0x11);  // Data Entry Mode Setting
    epdSendData(0x03);     //   X increment, Y increment

    epdSendCommand(0x44);  // Set RAM X address range
    epdSendData(0x00);
    epdSendData((uint8_t)(ROW_BYTES - 1));

    epdSendCommand(0x45);  // Set RAM Y address range
    epdSendData(0x00);
    epdSendData(0x00);
    epdSendData((H - 1) & 0xFF);
    epdSendData(((H - 1) >> 8) & 0xFF);

    epdSendCommand(0x4E);  // Set RAM X address counter
    epdSendData(0x00);

    epdSendCommand(0x4F);  // Set RAM Y address counter
    epdSendData(0x00);
    epdSendData(0x00);
}

// ── GPIO initialization ─────────────────────────────────────

void gpioInit() {
    pinMode(PIN_EPD_BUSY, INPUT_PULLUP);
    pinMode(PIN_EPD_RST,  OUTPUT);
    pinMode(PIN_EPD_DC,   OUTPUT);
    pinMode(PIN_EPD_CS,   OUTPUT);
    pinMode(PIN_EPD_SCK,  OUTPUT);
    pinMode(PIN_EPD_MOSI, OUTPUT);
    pinMode(PIN_CFG_BTN,  INPUT_PULLUP);
    digitalWrite(PIN_EPD_RST, HIGH);
    digitalWrite(PIN_EPD_CS,  HIGH);
    digitalWrite(PIN_EPD_SCK, LOW);
}

// ── EPD full init (standard mode) ──

void epdInit() {
#if !defined(EPD_PANEL_42_DKE_RY683) && !defined(EPD_PANEL_42_GDEM042F52)
    static bool s_detected = false;
    if (!s_detected) { epdDetectBusyPolarity(); s_detected = true; }
#endif
#if defined(EPD_PANEL_42_DKE_RY683)
    Serial.printf("[EPD-init] begin BUSY=%d\n", digitalRead(PIN_EPD_BUSY));
    epdReset();
    epdWaitBusy();
    Serial.printf("[EPD-init] wait1 done BUSY=%d\n", digitalRead(PIN_EPD_BUSY));

    epdSendCommand(0x06);
    epdSendData(0x0F);
    epdSendData(0x8B);
    epdSendData(0x9C);
    epdSendData(0x96);

    epdSendCommand(0x00);
    epdSendData(0x2F);
    epdSendData(0x69);
    epdWaitBusy();
    Serial.printf("[EPD-init] wait2 done BUSY=%d\n", digitalRead(PIN_EPD_BUSY));

    epdSendCommand(0x01);
    epdSendData(0x07);
    epdSendData(0xF0);

    epdSendCommand(0x50);
    epdSendData(0x37);

    epdSendCommand(0x61);
    epdSendData(0x01);
    epdSendData(0x90);
    epdSendData(0x01);
    epdSendData(0x2C);

    epdSendCommand(0x62);
    epdSendData(0x64);
    epdSendData(0x53);

    epdSendCommand(0x65);
    epdSendData(0x00);
    epdSendData(0x00);
    epdSendData(0x00);
    epdSendData(0x00);

    epdSendCommand(0x30);
    epdSendData(0x08);

    epdSendCommand(0xE9);
    epdSendData(0x01);
#elif defined(EPD_PANEL_42_GDEM042F52)
    epdReset();

    epdSendCommand(0x4D);
    epdSendData(0x78);

    epdSendCommand(0x00);
    epdSendData(0x0F);
    epdSendData(0x29);

    epdSendCommand(0x06);
    epdSendData(0x0D);
    epdSendData(0x12);
    epdSendData(0x24);
    epdSendData(0x25);
    epdSendData(0x12);
    epdSendData(0x29);
    epdSendData(0x10);

    epdSendCommand(0x30);
    epdSendData(0x08);

    epdSendCommand(0x50);
    epdSendData(0x37);

    epdSendCommand(0x61);
    epdSendData(W >> 8);
    epdSendData(W & 0xFF);
    epdSendData(H >> 8);
    epdSendData(H & 0xFF);

    epdSendCommand(0xAE);
    epdSendData(0xCF);

    epdSendCommand(0xB0);
    epdSendData(0x13);

    epdSendCommand(0xBD);
    epdSendData(0x07);

    epdSendCommand(0xBE);
    epdSendData(0xFE);

    epdSendCommand(0xE9);
    epdSendData(0x01);

    epdSendCommand(0x04);
    epdWaitBusy();
#else
    unsigned long tInit = millis();
    Serial.printf("[EPD] SSD1683 init, %dx%d, BUSY pin read=%d\n", W, H, digitalRead(PIN_EPD_BUSY));

    epdReset();
    epdWaitBusy(3000);     // 复位：3 秒等不到就继续，别把开机拖死

    epdSendCommand(0x12);  // Software Reset
    epdWaitBusy(3000);

    epdSendCommand(0x21);  // Display Update Control 1
    epdSendData(0x40);     //   Source output mode
    epdSendData(0x00);

    epdSendCommand(0x3C);  // Border Waveform Control
    epdSendData(0x05);

    epdSetFullWindow();
    epdWaitBusy(3000);

    Serial.printf("[EPD] SSD1683 init done %lu ms\n", millis() - tInit);
#endif
}

// ── EPD fast init (loads fast-refresh LUT via temperature register) ──
// Based on official Waveshare epd4in2_V2 Init_Fast() implementation.
// The 0x1A register sets a temperature value that selects faster internal LUT.
// 0x6E = ~1.5s refresh, 0x5A = ~1s refresh.

void epdInitFast() {
#if defined(EPD_PANEL_42_DKE_RY683)
    epdInit();
#elif defined(EPD_PANEL_42_GDEM042F52)
    delay(100);
    epdReset();
    epdWaitBusy();

    epdSendCommand(0x4D);
    epdSendData(0x78);

    epdSendCommand(0x00);
    epdSendData(0x0F);
    epdSendData(0x29);

    epdSendCommand(0x01);
    epdSendData(0x07);
    epdSendData(0x00);

    epdSendCommand(0x03);
    epdSendData(0x10);
    epdSendData(0x54);
    epdSendData(0x44);

    epdSendCommand(0x06);
    epdSendData(0x0F);
    epdSendData(0x0A);
    epdSendData(0x2F);
    epdSendData(0x25);
    epdSendData(0x22);
    epdSendData(0x2E);
    epdSendData(0x21);

    epdSendCommand(0x50);
    epdSendData(0x37);

    epdSendCommand(0x61);
    epdSendData(W >> 8);
    epdSendData(W & 0xFF);
    epdSendData(H >> 8);
    epdSendData(H & 0xFF);

    epdSendCommand(0xE3);
    epdSendData(0x22);

    epdSendCommand(0xB6);
    epdSendData(0x6F);

    epdSendCommand(0xB4);
    epdSendData(0xD0);

    epdSendCommand(0xE9);
    epdSendData(0x01);

    epdSendCommand(0x30);
    epdSendData(0x08);

    epdSendCommand(0x04);
    epdWaitBusy();

    epdSendCommand(0xE0);
    epdSendData(0x02);

    epdSendCommand(0xE6);
    epdSendData(0x5A);

    epdSendCommand(0xA5);
    epdSendData(0x00);
    epdWaitBusy();
#else
    epdReset();
    epdWaitBusy();

    epdSendCommand(0x12);  // Software Reset
    epdWaitBusy();

    epdSendCommand(0x21);  // Display Update Control 1
    epdSendData(0x40);
    epdSendData(0x00);

    epdSendCommand(0x3C);  // Border Waveform Control
    epdSendData(0x05);

    epdSendCommand(0x1A);  // Write to temperature register
    epdSendData(0x6E);     //   Value for ~1.5s fast refresh

    epdSendCommand(0x22);  // Display Update Control 2
    epdSendData(0x91);     //   Load temperature + Load LUT, then power down
    epdSendCommand(0x20);  // Master Activation
    epdWaitBusy();

    epdSetFullWindow();
    epdWaitBusy();
#endif
}

// ── EPD full-screen display (standard full refresh, 0xF7) ───
// Clears all ghosting but has visible black-white flash (~3-4s).

static uint8_t packMonoPixelGroup(const uint8_t *image, int rowBytes, int y, int x) {
    uint8_t packed = 0;
    for (int bit = 0; bit < 4; bit++) {
        int px = x + bit;
        bool isBlack = (image[y * rowBytes + px / 8] & (0x80 >> (px % 8))) == 0;
        uint8_t color = isBlack ? 0x00 : 0x01;
        packed |= color << (6 - bit * 2);
    }
    return packed;
}

#if defined(EPD_PANEL_42_GDEM042F52)
static uint8_t epdRemap2bppColor(uint8_t color) {
    return color & 0x03;
}

static void epdWriteMapped2bpp(const uint8_t *buf2bpp) {
    epdSendCommand(0x10);
    for (int i = 0; i < COLOR_BUF_LEN; i++) {
        uint8_t src = buf2bpp[i];
        uint8_t dst = 0;
        dst |= epdRemap2bppColor((src >> 6) & 0x03) << 6;
        dst |= epdRemap2bppColor((src >> 4) & 0x03) << 4;
        dst |= epdRemap2bppColor((src >> 2) & 0x03) << 2;
        dst |= epdRemap2bppColor(src & 0x03);
        epdSendData(dst);
    }
}

static void epdPowerOff() {
    epdSendCommand(0x02);
    epdSendData(0x00);
    epdWaitBusy();
}
#endif

static void epdSend2bppAndRefresh(const uint8_t *buf2bpp) {
    for (int attempt = 0; attempt < 3; attempt++) {
        unsigned long t0 = millis();
        Serial.printf("[EPD] attempt %d start BUSY=%d\n", attempt, digitalRead(PIN_EPD_BUSY));
        epdInit();
        Serial.printf("[EPD] init done %lums BUSY=%d\n", millis()-t0, digitalRead(PIN_EPD_BUSY));
#if defined(EPD_PANEL_42_GDEM042F52)
        epdWriteMapped2bpp(buf2bpp);
#else
        epdSendCommand(0x10);
        for (int i = 0; i < COLOR_BUF_LEN; i++) {
            epdSendData(buf2bpp[i]);
        }
#endif
        Serial.printf("[EPD] data done %lums\n", millis()-t0);
#if defined(EPD_PANEL_42_GDEM042F52)
        epdSendCommand(0x12);
        epdSendData(0x00);
        epdWaitBusy();
        Serial.printf("[EPD] refresh done %lums\n", millis()-t0);
        epdPowerOff();
        Serial.printf("[EPD] all done %lums\n", millis()-t0);
        return;
#else
        epdSendCommand(0x04);
        delay(100);
        if (digitalRead(PIN_EPD_BUSY) == HIGH) {
            Serial.printf("[EPD] cmd04 no response, retry\n");
            continue;
        }
        epdWaitBusy();
        Serial.printf("[EPD] power-on done %lums\n", millis()-t0);
        epdSendCommand(0x12);
        epdSendData(0x00);
        epdWaitBusy();
        Serial.printf("[EPD] refresh done %lums\n", millis()-t0);
        epdSendCommand(0x02);
        epdSendData(0x00);
        epdWaitBusy();
        Serial.printf("[EPD] all done %lums\n", millis()-t0);
        return;
#endif
    }
    Serial.println("[EPD] display failed after 3 attempts");
}

void epdDisplay(const uint8_t *image) {
#if defined(EPD_PANEL_42_DKE_RY683) || defined(EPD_PANEL_42_GDEM042F52)
    if (!ensureColorBuf()) { Serial.println("[EPD] colorBuf alloc failed"); return; }
    int rowBytes = ROW_BYTES;
    int out = 0;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x += 4) {
            colorBuf[out++] = packMonoPixelGroup(image, rowBytes, y, x);
        }
    }
    epdSend2bppAndRefresh(colorBuf);
#else
    epdInit();

    int w = ROW_BYTES;

    epdSendCommand(0x24);  // Write Black/White RAM
    for (int j = 0; j < H; j++)
        for (int i = 0; i < w; i++)
            epdSendData(image[i + j * w]);

    // HINK-E042A13-A0 是 BWR 三色屏：0x26 的 bit=1 表示红。
    // InkSight 只有 1bit 黑白缓冲，所以红色平面整片写 0x00（不出红）。
    // 黑白屏忽略这个平面，写 0x00 也无害。
    epdSendCommand(0x26);
    for (int i = 0; i < w * H; i++)
        epdSendData(0x00);

    epdSendCommand(0x22);  // Display Update Control 2
    epdSendData(0xF7);     //   Full update sequence
    epdSendCommand(0x20);  // Activate Display Update Sequence
    unsigned long tRef = millis();
    epdWaitBusy(30000);    // 4.2 全刷 15~20 秒，给足时间
    Serial.printf("[EPD] refresh %lu ms\n", millis() - tRef);
#endif
}

void epdDisplay2bpp(const uint8_t *image2bpp) {
#if defined(EPD_PANEL_42_DKE_RY683) || defined(EPD_PANEL_42_GDEM042F52)
    epdSend2bppAndRefresh(image2bpp);
#else
    (void)image2bpp;
    epdDisplay(imgBuf);
#endif
}

// ── EPD deep clear (multi-cycle anti-ghosting) ──────────────
// SSD1683 BW: cycles all-black/all-white via 0x24/0x26 registers.
// 4-color panels: falls back to epdDisplay (no register-level deep clear).

void epdDisplayDeepClear(const uint8_t *image) {
#if defined(EPD_PANEL_42_DKE_RY683) || defined(EPD_PANEL_42_GDEM042F52)
    epdDisplay(image);
#else
    epdInit();
    int w = ROW_BYTES;
    int total = w * H;

    for (int pass = 0; pass < 2; pass++) {   // 4.2 全刷很慢，两轮黑白足够
        uint8_t fill = (pass % 2 == 0) ? 0x00 : 0xFF;

        epdSendCommand(0x24);
        for (int i = 0; i < total; i++)
            epdSendData(fill);

        epdSendCommand(0x26);
        for (int i = 0; i < total; i++)
            epdSendData(0x00);

        epdSendCommand(0x22);
        epdSendData(0xF7);
        epdSendCommand(0x20);
        epdWaitBusy(25000);
    }

    epdSendCommand(0x24);
    for (int j = 0; j < H; j++)
        for (int i = 0; i < w; i++)
            epdSendData(image[i + j * w]);

    epdSendCommand(0x26);
    for (int i = 0; i < w * H; i++)
        epdSendData(0x00);

    epdSendCommand(0x22);
    epdSendData(0xF7);
    epdSendCommand(0x20);
    epdWaitBusy(25000);
#endif
}

// ── EPD full-screen display (fast refresh, 0xC7) ────────────

void epdDisplayFast(const uint8_t *image) {
#if defined(EPD_PANEL_42_GDEM042F52)
    if (!ensureColorBuf()) { Serial.println("[EPD] colorBuf alloc failed"); return; }
    int rowBytes = ROW_BYTES;
    int out = 0;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x += 4) {
            colorBuf[out++] = packMonoPixelGroup(image, rowBytes, y, x);
        }
    }
    epdInitFast();
    epdWriteMapped2bpp(colorBuf);
    epdSendCommand(0x12);
    epdSendData(0x00);
    epdWaitBusy();
    epdPowerOff();
#elif defined(EPD_PANEL_42_DKE_RY683)
    epdDisplay(image);
#else
    epdInitFast();

    int w = ROW_BYTES;

    epdSendCommand(0x24);  // Write Black/White RAM
    for (int j = 0; j < H; j++)
        for (int i = 0; i < w; i++)
            epdSendData(image[i + j * w]);

    epdSendCommand(0x26);  // Write RED RAM —— 三色屏 1=红，这里整片写 0
    for (int i = 0; i < w * H; i++)
        epdSendData(0x00);

    epdSendCommand(0x22);  // Display Update Control 2
    epdSendData(0xC7);     //   Fast update: skip LUT load (already loaded by InitFast)
    epdSendCommand(0x20);  // Activate Display Update Sequence
    epdWaitBusy(30000);
#endif
}

// ── EPD partial refresh ─────────────────────────────────────

void epdPartialDisplay(uint8_t *data, int xStart, int yStart, int xEnd, int yEnd) {
    epdPartialDisplayWithOld(data, nullptr, xStart, yStart, xEnd, yEnd);
}

bool epdSupportsPartialRefresh() {
#if defined(EPD_PANEL_42_DKE_RY683) || defined(EPD_PANEL_42_GDEM042F52)
    return false;
#else
    return true;
#endif
}

void epdPartialDisplayWithOld(uint8_t *data, const uint8_t *oldData, int xStart, int yStart, int xEnd, int yEnd) {
#if defined(EPD_PANEL_42_DKE_RY683) || defined(EPD_PANEL_42_GDEM042F52)
    (void)data;
    (void)oldData;
    (void)xStart;
    (void)yStart;
    (void)xEnd;
    (void)yEnd;
    epdDisplay(imgBuf);
#else
    int xS = xStart / 8;
    int xE = (xEnd - 1) / 8;
    int width = xE - xS + 1;
    int count = width * (yEnd - yStart);

    epdSendCommand(0x3C);  // Border Waveform Control
    epdSendData(0x80);

    epdSendCommand(0x21);  // Display Update Control 1
    epdSendData(0x00);
    epdSendData(0x00);

    epdSendCommand(0x3C);  // Border Waveform Control
    epdSendData(0x80);

    epdSendCommand(0x44);  // Set RAM X address range
    epdSendData(xS & 0xFF);
    epdSendData(xE & 0xFF);

    epdSendCommand(0x45);  // Set RAM Y address range
    epdSendData(yStart & 0xFF);
    epdSendData((yStart >> 8) & 0xFF);
    epdSendData((yEnd - 1) & 0xFF);
    epdSendData(((yEnd - 1) >> 8) & 0xFF);

    epdSendCommand(0x4E);  // Set RAM X address counter
    epdSendData(xS & 0xFF);

    epdSendCommand(0x4F);  // Set RAM Y address counter
    epdSendData(yStart & 0xFF);
    epdSendData((yStart >> 8) & 0xFF);

    epdSendCommand(0x24);  // Write Black/White RAM
    for (int i = 0; i < count; i++)
        epdSendData(data[i]);

    if (oldData) {
        epdSendCommand(0x4E);  // Set RAM X address counter
        epdSendData(xS & 0xFF);

        epdSendCommand(0x4F);  // Set RAM Y address counter
        epdSendData(yStart & 0xFF);
        epdSendData((yStart >> 8) & 0xFF);

        epdSendCommand(0x26);  // Write old/secondary RAM for stable partial inversion
        for (int i = 0; i < count; i++)
            epdSendData(oldData[i]);
    }

    epdSendCommand(0x22);  // Display Update Control 2
    epdSendData(0xFF);     //   Partial update sequence
    epdSendCommand(0x20);  // Activate Display Update Sequence
    epdWaitBusy();
#endif
}

// ── EPD sleep ───────────────────────────────────────────────

void epdSleep() {
#if defined(EPD_PANEL_42_DKE_RY683) || defined(EPD_PANEL_42_GDEM042F52)
    epdSendCommand(0x07);
    epdSendData(0xA5);
    delay(200);
#else
    epdSendCommand(0x10);  // Deep Sleep Mode
    epdSendData(0x01);     //   Enter deep sleep
    delay(200);
#endif
}

#elif defined(EPD_PANEL_42_WFT)
// ── WFT042 4.2" Panel (Waveshare-compatible, supports BW and tricolor via EPD_BPP) ──

#include "epd_wft.h"

// ── GPIO initialization ─────────────────────────────────────

void gpioInit() {
    pinMode(PIN_CFG_BTN, INPUT_PULLUP);
    EPD_initSPI();
}

// ── EPD full init ──

void epdInit() {
#if EPD_BPP >= 2
    EPD_dispIndex = 1; // tricolor mode
#else
    EPD_dispIndex = 0; // BW mode
#endif
    EPD_dispInit();
}

// ── EPD fast init ──

void epdInitFast() { epdInit(); }

// ── BW full refresh ──

void epdDisplay(const uint8_t *image) {
    int w = EPD_WIDTH / 8;
    epdInit();

    EPD_SendCommand(0x10);
    delay(2);
    for (int i = 0; i < w * EPD_HEIGHT; i++) {
        EPD_SendData(0xFF);
    }

    EPD_SendCommand(0x13);
    delay(2);
    for (int i = 0; i < w * EPD_HEIGHT; i++) {
        EPD_SendData(image[i]);
    }

    EPD_dispMass[EPD_dispIndex].show();
}

// ── Deep clear (multi-cycle flush) ──

void epdDisplayDeepClear(const uint8_t *image) {
    epdDisplay(image);
}

// ── Tricolor display (2bpp packed data) ──

void epdDisplay2bpp(const uint8_t *image2bpp) {
#if EPD_BPP >= 2
    int w = EPD_WIDTH / 8;
    int total = w * EPD_HEIGHT;
    epdInit();

    uint8_t *blackBuf = (uint8_t *)malloc(total);
    uint8_t *redBuf = (uint8_t *)malloc(total);
    if (!blackBuf || !redBuf) {
        Serial.println("[EPD] 2bpp buffer alloc failed");
        free(blackBuf);
        free(redBuf);
        return;
    }
    memset(blackBuf, 0xFF, total);
    memset(redBuf, 0x00, total);

    for (int y = 0; y < EPD_HEIGHT; y++) {
        for (int x = 0; x < EPD_WIDTH; x++) {
            int index = (y * EPD_WIDTH + x) / 4;
            int bitOffset = ((y * EPD_WIDTH + x) % 4) * 2;
            uint8_t color = (image2bpp[index] >> (6 - bitOffset)) & 0x03;
            if (color == 0x02) color = 0x01; // map yellow to red

            int bufIndex = y * w + (x / 8);
            int bitPos = x % 8;

            if (color == 0x00) { // Black
                blackBuf[bufIndex] &= ~(0x80 >> bitPos);
                redBuf[bufIndex] |= (0x80 >> bitPos);
            } else if (color == 0x01) { // Red
                redBuf[bufIndex] |= (0x80 >> bitPos);
                blackBuf[bufIndex] |= (0x80 >> bitPos);
            } else { // White (0x03)
                blackBuf[bufIndex] |= (0x80 >> bitPos);
                redBuf[bufIndex] &= ~(0x80 >> bitPos);
            }
        }
    }

    EPD_SendCommand(0x10);
    delay(2);
    for (int i = 0; i < total; i++) {
        EPD_SendData(blackBuf[i]);
    }

    EPD_SendCommand(0x13);
    delay(2);
    for (int i = 0; i < total; i++) {
        EPD_SendData(redBuf[i]);
    }

    free(blackBuf);
    free(redBuf);

    EPD_dispMass[EPD_dispIndex].show();
#else
    epdDisplay(image2bpp);
#endif
}

// ── Fast refresh (same as full for WFT panel) ──

void epdDisplayFast(const uint8_t *image) {
    epdDisplay(image);
}

bool epdSupportsPartialRefresh() {
    return false;
}

// ── Partial display (not supported on LG, fallback to full) ──

void epdPartialDisplay(uint8_t *data, int xStart, int yStart, int xEnd, int yEnd) {
    (void)xStart; (void)yStart; (void)xEnd; (void)yEnd;
    epdDisplay(data);
}

// ── Sleep ──

void epdPartialDisplayWithOld(uint8_t *data, const uint8_t *oldData, int xStart, int yStart, int xEnd, int yEnd) {
    (void)oldData;
    epdPartialDisplay(data, xStart, yStart, xEnd, yEnd);
}

void epdSleep() {
    EPD_SendCommand(0x02); // power off
    EPD_WaitUntilIdle();
    EPD_Send_1(0x07, 0xA5); // deep sleep
}

#elif defined(EPD_PANEL_213)
// ═════════════════════════════════════════════════════════════
// 2.13"  UC8151D  裸驱动（软件 SPI）
//
// 参数全部取自板上原厂 MicroPython 驱动（已实测点亮）：
//   Panel Setting  : 0x00 <- 0x0F      (LUT from OTP, BWR)
//   RAM X          : 0x44 <- 0x00 0x0F (16 字节 = 128 像素)
//   RAM Y          : 0x45 <- 0x00 0x00 0xF9 0x00
//   Counter        : 0x4E / 0x4F
//   VCOM & interval: 0x50 <- 0x11 0x07
//   Power On       : 0x04
//   写黑白         : 0x10   (1 = 白, 0 = 黑)
//   刷新           : 0x12
//   BUSY           : 低 = 忙，引脚内部上拉
// ═════════════════════════════════════════════════════════════

static void ucByte(uint8_t b) {
    for (int i = 0; i < 8; i++) {
        digitalWrite(PIN_EPD_MOSI, (b & 0x80) ? HIGH : LOW);
        b <<= 1;
        digitalWrite(PIN_EPD_SCK, HIGH);
        digitalWrite(PIN_EPD_SCK, LOW);
    }
}

static void ucCmd(uint8_t c) {
    digitalWrite(PIN_EPD_DC, LOW);
    digitalWrite(PIN_EPD_CS, LOW);
    ucByte(c);
    digitalWrite(PIN_EPD_CS, HIGH);
}

static void ucData(uint8_t d) {
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    ucByte(d);
    digitalWrite(PIN_EPD_CS, HIGH);
}

static void ucDataBuf(const uint8_t *buf, int len) {
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    for (int i = 0; i < len; i++) ucByte(buf[i]);
    digitalWrite(PIN_EPD_CS, HIGH);
}

// 原厂驱动：while busy.value() == 0  → 低电平表示忙
static bool ucWaitBusy(const char *tag, uint32_t timeoutMs = 30000) {
    uint32_t t0 = millis();
    while (digitalRead(PIN_EPD_BUSY) == LOW) {
        if (millis() - t0 > timeoutMs) {
            Serial.printf("[EPD] %s busy timeout (%lu ms)\n", tag, (unsigned long)(millis() - t0));
            return false;
        }
        delay(5);
    }
    Serial.printf("[EPD] %s ok, %lu ms\n", tag, (unsigned long)(millis() - t0));
    return true;
}

// ── 横屏布局 → 竖屏面板 的 90° 旋转 ────────────────────────
// 布局按 EPD_WIDTH × EPD_HEIGHT（250 × 122，横向），
// 面板本身是 122 宽 × 250 高，所以这里做一次像素搬运。
// 方向按 2.9" 那块屏的既有实现（rotate_landscape_to_panel）。
// 面板 RAM 是 128x250，但玻璃真正能显示的区域只有 104x212，
// 而且是从 RAM 的 (0,0) 左上角对齐开始（原厂 epd.py 的 length = 2756 = 13*212 就是这个窗口）。
// 所以这里直接以「104 x 212」为目标：写 13 字节 x 212 行，一字节都不浪费。
#define PANEL_ROW_BYTES  13                 // 104 px / 8 = 13
#define PANEL_ROWS       212
#define PANEL_BUF_LEN    (PANEL_ROW_BYTES * PANEL_ROWS)   // 2756，与原厂 length 一致

static uint8_t g_rot_buf[PANEL_BUF_LEN];

static void rotateLandscapeToPanel(const uint8_t *src) {
    const int srcRow = (EPD_WIDTH + 7) / 8;          // 212 -> 27
    memset(g_rot_buf, 0xFF, sizeof(g_rot_buf));      // 先涂白

    for (int sy = 0; sy < EPD_HEIGHT; sy++) {        // 104 行
        for (int sx = 0; sx < EPD_WIDTH; sx++) {     // 212 列
            if (src[sy * srcRow + (sx >> 3)] & (0x80 >> (sx & 7))) continue;  // 白
            int dx = sy;                             // 0..103
            int dy = EPD_WIDTH - 1 - sx;             // 211..0
            g_rot_buf[dy * PANEL_ROW_BYTES + (dx >> 3)] &= ~(0x80 >> (dx & 7));
        }
    }
}

static bool g_uc_ready = false;

void gpioInit() {
    pinMode(PIN_EPD_CS,   OUTPUT);
    pinMode(PIN_EPD_DC,   OUTPUT);
    pinMode(PIN_EPD_RST,  OUTPUT);
    pinMode(PIN_EPD_SCK,  OUTPUT);
    pinMode(PIN_EPD_MOSI, OUTPUT);
    pinMode(PIN_EPD_BUSY, INPUT_PULLUP);   // 原厂也是上拉
    pinMode(PIN_CFG_BTN,  INPUT_PULLUP);
    digitalWrite(PIN_EPD_CS,  HIGH);
    digitalWrite(PIN_EPD_RST, HIGH);
    digitalWrite(PIN_EPD_DC,  LOW);
    digitalWrite(PIN_EPD_SCK, LOW);
}

void epdInit() {
    if (g_uc_ready) return;

    digitalWrite(PIN_EPD_RST, LOW);
    delay(50);
    digitalWrite(PIN_EPD_RST, HIGH);
    delay(50);
    ucWaitBusy("reset", 5000);

    ucCmd(0x00); ucData(0x0F);                        // panel setting: LUT from OTP, BWR
    ucCmd(0x44); ucData(0x00); ucData(PANEL_ROW_BYTES - 1);   // RAM X 0..12  = 104 px
    ucCmd(0x45); ucData(0x00); ucData(0x00);                  // RAM Y 0..211 = 212 行
    ucData((PANEL_ROWS - 1) & 0xFF); ucData(((PANEL_ROWS - 1) >> 8) & 0x01);
    ucCmd(0x4E); ucData(0x00);
    ucCmd(0x4F); ucData(0x00); ucData(0x00);
    ucCmd(0x50); ucData(0x11); ucData(0x07);          // VCOM & data interval
    ucCmd(0x04);                                      // power on
    ucWaitBusy("power on", 15000);

    g_uc_ready = true;
    Serial.printf("[EPD] UC8151D ready, layout %dx%d, panel 122x250, src buf %d, out buf %d\n", EPD_WIDTH, EPD_HEIGHT, IMG_BUF_LEN, (int)sizeof(g_rot_buf));
}

void epdInitFast() { epdInit(); }

void epdDisplay(const uint8_t *image) {
    epdInit();

    // 先清红色平面：这块是 BWR 屏，只写 0x10 的话红色 RAM 里留着上电随机值，
    // 叠加到黑白画面上就是一片花。原厂驱动两个平面都写，我们照做。
    memset(g_rot_buf, 0x00, sizeof(g_rot_buf));
    ucCmd(0x4E); ucData(0x00);
    ucCmd(0x4F); ucData(0x00); ucData(0x00);
    ucCmd(0x13); ucDataBuf(g_rot_buf, sizeof(g_rot_buf));   // 红色平面：0x00 = 不出红（实测 0xFF 会全红）

    rotateLandscapeToPanel(image);

    ucCmd(0x4E); ucData(0x00);
    ucCmd(0x4F); ucData(0x00); ucData(0x00);
    ucCmd(0x10); ucDataBuf(g_rot_buf, sizeof(g_rot_buf));   // 黑白平面
    ucCmd(0x12);                                            // display refresh
    delay(10);
    ucWaitBusy("refresh", 30000);
}

void epdDisplayFast(const uint8_t *image) { epdDisplay(image); }

void epdDisplayDeepClear(const uint8_t *image) {
    epdInit();
    uint8_t *buf = (uint8_t *)malloc(IMG_BUF_LEN);
    if (buf) {
        for (int pass = 0; pass < 4; pass++) {
            memset(buf, (pass % 2 == 0) ? 0x00 : 0xFF, IMG_BUF_LEN);
            ucCmd(0x4E); ucData(0x00);
            ucCmd(0x4F); ucData(0x00); ucData(0x00);
            memset(g_rot_buf, (pass % 2 == 0) ? 0x00 : 0xFF, sizeof(g_rot_buf));
            ucCmd(0x4E); ucData(0x00);
            ucCmd(0x4F); ucData(0x00); ucData(0x00);
            ucCmd(0x10); ucDataBuf(g_rot_buf, sizeof(g_rot_buf));
            ucCmd(0x12); delay(10);
            ucWaitBusy("deep clear", 30000);
        }
        free(buf);
    }
    epdDisplay(image);
}

void epdDisplay2bpp(const uint8_t *image2bpp) {
    (void)image2bpp;   // 这块屏是 BWR，InkSight 的 2bpp 管线不适用
}

bool epdSupportsPartialRefresh() { return false; }

void epdPartialDisplay(uint8_t *data, int xStart, int yStart, int xEnd, int yEnd) {
    (void)data; (void)xStart; (void)yStart; (void)xEnd; (void)yEnd;
    epdDisplay(imgBuf);      // 不支持局刷，整屏重绘
}

void epdPartialDisplayWithOld(uint8_t *data, const uint8_t *oldData,
                              int xStart, int yStart, int xEnd, int yEnd) {
    (void)data; (void)oldData; (void)xStart; (void)yStart; (void)xEnd; (void)yEnd;
    epdDisplay(imgBuf);
}

void epdSleep() {
    ucCmd(0x50); ucData(0xF7);
    ucCmd(0x02);                                      // power off
    ucWaitBusy("power off", 5000);
    ucCmd(0x07); ucData(0xA5);                        // deep sleep
    g_uc_ready = false;
}

#elif defined(EPD_PANEL_583_JD79665)
// ═════════════════════════════════════════════════════════════
// 5.83" 648x480 四色（JD79665）—— 逐行照搬 InkBoard 原装实现
// InkBoard firmware/src/epd_driver_jd79665.cpp (linchbeta/inkboard)
// 该组合（原装驱动 + iDevice 引脚）已实测点亮，因此这里不做任何"优化"。
//   PSR 2F 29 / BTST 0F 8B 93 A1 / TSE 41 00 / CDI 37 / TCON 02 02
//   TRES / 0x62 / GSST 00 10 00 00 / E7 1C / E3 00 / E9 01 / PLL 08 / PON
//   每帧：0x83 全窗 -> 0x10 逐行 2bpp -> 0x12 00 -> 0x02 00 -> 0x07 A5
// ═════════════════════════════════════════════════════════════
#include <SPI.h>

#ifndef JD65_SPI_HZ
#define JD65_SPI_HZ 4000000
#endif

#define JD65_W EPD_WIDTH
#define JD65_H EPD_HEIGHT

static void jd65Begin(bool data_mode) {
    digitalWrite(PIN_EPD_DC, data_mode ? HIGH : LOW);
    digitalWrite(PIN_EPD_CS, LOW);
    SPI.beginTransaction(SPISettings(JD65_SPI_HZ, MSBFIRST, SPI_MODE0));
}
static void jd65End() {
    SPI.endTransaction();
    digitalWrite(PIN_EPD_CS, HIGH);
}
static void jd65Cmd(uint8_t c) {
    jd65Begin(false);
    SPI.transfer(c);
    jd65End();
}
static void jd65CmdData(uint8_t c, std::initializer_list<uint8_t> d) {
    jd65Cmd(c);
    jd65Begin(true);
    for (uint8_t b : d) SPI.transfer(b);
    jd65End();
}
static void jd65WaitBusy(const char *what, unsigned long timeout_ms = 30000) {
    delay(5);
    const unsigned long t0 = millis();
    while (digitalRead(PIN_EPD_BUSY) == LOW) {
        delay(5);
        if (millis() - t0 > timeout_ms) {
            Serial.printf("[EPD-JD79665] %s: busy timeout\n", what);
            return;
        }
    }
    if (millis() - t0 > 100) Serial.printf("[EPD-JD79665] %s: busy %lums\n", what, millis() - t0);
}
static void jd65Reset() {
    digitalWrite(PIN_EPD_RST, HIGH); delay(50);
    digitalWrite(PIN_EPD_RST, LOW);  delay(50);
    digitalWrite(PIN_EPD_RST, HIGH); delay(50);
    jd65WaitBusy("reset", 5000);
}
static bool s_jd65Spi = false;
static bool s_jd65Asleep = true;

void gpioInit() {
    pinMode(PIN_EPD_BUSY, INPUT);
    pinMode(PIN_EPD_RST, OUTPUT);
    pinMode(PIN_EPD_DC, OUTPUT);
    pinMode(PIN_EPD_CS, OUTPUT);
    pinMode(PIN_EPD_SCK, OUTPUT);
    pinMode(PIN_EPD_MOSI, OUTPUT);
    pinMode(PIN_CFG_BTN, INPUT_PULLUP);
    digitalWrite(PIN_EPD_RST, HIGH);
    digitalWrite(PIN_EPD_CS, HIGH);
    digitalWrite(PIN_EPD_SCK, LOW);
}

static void jd65StartSpi() {
    if (s_jd65Spi) return;
#if defined(BOARD_PROFILE_IDEVICE_S3)
    // DC=GPIO13 is the S3 FSPI default MISO; hand SPI the spare GPIO21 instead.
    SPI.begin(PIN_EPD_SCK, PIN_EPD_MISO, PIN_EPD_MOSI, PIN_EPD_CS);
#elif defined(BOARD_PROFILE_ESP32_C3)
    SPI.begin(PIN_EPD_SCK, (PIN_LED == 3) ? 5 : 3, PIN_EPD_MOSI, PIN_EPD_CS);
#elif defined(BOARD_PROFILE_YD_ESP32_S3_N16R8)
    SPI.begin(PIN_EPD_SCK, 13, PIN_EPD_MOSI, PIN_EPD_CS);
#else
    SPI.begin(PIN_EPD_SCK, -1, PIN_EPD_MOSI, PIN_EPD_CS);
#endif
    s_jd65Spi = true;
}

static void jd65Window() {
    jd65CmdData(0x83, {0x00, 0x00, (uint8_t)((JD65_W - 1) >> 8), (uint8_t)((JD65_W - 1) & 0xFF),
                       0x00, 0x00, (uint8_t)((JD65_H - 1) >> 8), (uint8_t)((JD65_H - 1) & 0xFF), 0x01});
}

static void jd65ControllerInit() {
    jd65StartSpi();
    jd65Reset();
    jd65CmdData(0x4D, {0x78});
    jd65CmdData(0x00, {0x2F, 0x29});
    jd65CmdData(0x06, {0x0F, 0x8B, 0x93, 0xA1});
    jd65CmdData(0x41, {0x00});
    jd65CmdData(0x50, {0x37});
    jd65CmdData(0x60, {0x02, 0x02});
    jd65CmdData(0x61, {(uint8_t)(JD65_W >> 8), (uint8_t)(JD65_W & 0xFF),
                       (uint8_t)(JD65_H >> 8), (uint8_t)(JD65_H & 0xFF)});
    jd65CmdData(0x62, {0x98, 0x98, 0x98, 0x75, 0xCA, 0xB2, 0x98, 0x7E});
    jd65CmdData(0x65, {0x00, 0x10, 0x00, 0x00});
    jd65CmdData(0xE7, {0x1C});
    jd65CmdData(0xE3, {0x00});
    jd65CmdData(0xE9, {0x01});
    jd65CmdData(0x30, {0x08});
    jd65Cmd(0x04);
    jd65WaitBusy("PON", 5000);
    s_jd65Asleep = false;
}

static void jd65RefreshAndSleep() {
    Serial.println("[EPD-JD79665] refresh");
    jd65Window();
    jd65CmdData(0x12, {0x00});
    jd65WaitBusy("DRF", 60000);
    jd65CmdData(0x02, {0x00});
    jd65WaitBusy("POF", 5000);
    delay(100);
    jd65CmdData(0x07, {0xA5});
    s_jd65Asleep = true;
}

static void jd65FrameBegin() {
    jd65ControllerInit();
    jd65Window();
    jd65Cmd(0x10);
}

static void jd65WriteRow2bpp(const uint8_t *row2bpp) {
    jd65Begin(true);
    for (int i = 0; i < JD65_W / 4; i++) SPI.transfer(row2bpp[i]);
    jd65End();
}

// 1bpp (1 = white, MSB first) -> 2bpp black(00) / white(01)
static void jd65WriteRow1bpp(const uint8_t *row1bpp) {
    static const uint8_t T[16] = {
        0x00, 0x01, 0x04, 0x05, 0x10, 0x11, 0x14, 0x15,
        0x40, 0x41, 0x44, 0x45, 0x50, 0x51, 0x54, 0x55
    };
    jd65Begin(true);
    for (int i = 0; i < JD65_W / 8; i++) {
        SPI.transfer(T[row1bpp[i] >> 4]);
        SPI.transfer(T[row1bpp[i] & 0x0F]);
    }
    jd65End();
}

void epdInit() { jd65ControllerInit(); }
void epdInitFast() { epdInit(); }

void epdDisplay(const uint8_t *image) {
    jd65FrameBegin();
    for (int r = 0; r < JD65_H; r++) jd65WriteRow1bpp(image + (size_t)r * (JD65_W / 8));
    jd65RefreshAndSleep();
}
void epdDisplayFast(const uint8_t *image) { epdDisplay(image); }

void epdDisplayDeepClear(const uint8_t *image) { epdDisplay(image); }

void epdDisplay2bpp(const uint8_t *image2bpp) {
    jd65FrameBegin();
    for (int r = 0; r < JD65_H; r++) jd65WriteRow2bpp(image2bpp + (size_t)r * (JD65_W / 4));
    jd65RefreshAndSleep();
}

bool epdSupportsPartialRefresh() { return false; }

void epdPartialDisplay(uint8_t *data, int xStart, int yStart, int xEnd, int yEnd) {
    (void)data; (void)xStart; (void)yStart; (void)xEnd; (void)yEnd;
}
void epdPartialDisplayWithOld(uint8_t *data, const uint8_t *oldData,
                              int xStart, int yStart, int xEnd, int yEnd) {
    (void)oldData;
    epdPartialDisplay(data, xStart, yStart, xEnd, yEnd);
}

void epdSleep() {
    if (s_jd65Asleep) return;
    jd65CmdData(0x02, {0x00});
    jd65WaitBusy("POF", 5000);
    jd65CmdData(0x07, {0xA5});
    s_jd65Asleep = true;
}

#elif defined(EPD_PANEL_583_JD79686)
// ═════════════════════════════════════════════════════════════
// 5.83" 648x480 裸驱动：JD79686 三色 / JD79665 四色（硬件 SPI）
//
// JD79xxx 属于 UC81xx 指令家族（社区归类：JD79665/JD79668 为 UC81xx 扩展），
// 所以这里按 UC8179 5.83 三色的标准序列写，寄存器：
//   0x00 panel setting / 0x01 power / 0x03 power-off seq / 0x06 booster
//   0x30 PLL / 0x50 VCOM / 0x61 resolution / 0xE3 / 0x04 power on
//   0x10 黑白平面 / 0x13 红色平面（1=红） / 0x12 刷新
//
// 不用 SPI 外设：C3 的默认 SPI 引脚和这里不冲突，但保持与其它屏一致的
// bit-bang 实现，调试更可控。
// BUSY 默认「低 = 忙」；如实测相反，加 -DEPD_JD_BUSY_HIGH 重编。
// ═════════════════════════════════════════════════════════════

#define JD_W          648
#define JD_H          480
#define JD_ROW_BYTES  ((JD_W + 7) / 8)          // 81
#define JD_LEN        (JD_ROW_BYTES * JD_H)     // 38880

// Hardware SPI, same bus configuration the working 4.2" InkSight build and the
// InkBoard 5.83 build use (SPI_MODE0, MSB first). The previous bit-bang loop never
// worked on the C3 while GxEPD2 on the very same pins drives a 4.2" panel fine, so
// the bus itself is proven -- only the software-toggling was the odd one out.
#ifndef JD_SPI_HZ
#define JD_SPI_HZ 4000000
#endif

static void jdByte(uint8_t b) {
    SPI.transfer(b);          // transaction must be opened by the caller
}

static void jdCmd(uint8_t c) {
    digitalWrite(PIN_EPD_DC, LOW);
    digitalWrite(PIN_EPD_CS, LOW);
    SPI.beginTransaction(SPISettings(JD_SPI_HZ, MSBFIRST, SPI_MODE0));
    jdByte(c);
    SPI.endTransaction();
    digitalWrite(PIN_EPD_CS, HIGH);
    delayMicroseconds(20);
}

static void jdData(uint8_t d) {
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    SPI.beginTransaction(SPISettings(JD_SPI_HZ, MSBFIRST, SPI_MODE0));
    jdByte(d);
    SPI.endTransaction();
    digitalWrite(PIN_EPD_CS, HIGH);
    delayMicroseconds(20);
}

static void jdDataFill(uint8_t v, int len) {
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    SPI.beginTransaction(SPISettings(JD_SPI_HZ, MSBFIRST, SPI_MODE0));
    for (int i = 0; i < len; i++) jdByte(v);
    SPI.endTransaction();
    digitalWrite(PIN_EPD_CS, HIGH);
}

static void jdDataBuf(const uint8_t *buf, int len) {
    digitalWrite(PIN_EPD_DC, HIGH);
    digitalWrite(PIN_EPD_CS, LOW);
    SPI.beginTransaction(SPISettings(JD_SPI_HZ, MSBFIRST, SPI_MODE0));
    for (int i = 0; i < len; i++) jdByte(buf[i]);
    SPI.endTransaction();
    digitalWrite(PIN_EPD_CS, HIGH);
}

static void jdProbe(const char *tag) {
    Serial.printf("[EPD] probe %-10s BUSY=", tag);
    for (int i = 0; i < 12; i++) {
        Serial.printf("%d", digitalRead(PIN_EPD_BUSY));
        delay(25);
    }
    Serial.println();
}

static bool jdWait(const char *tag, uint32_t timeoutMs) {
    uint32_t t0 = millis();
#if defined(EPD_JD_BUSY_HIGH)
    const int busyLevel = HIGH;
#else
    const int busyLevel = LOW;
#endif
    while (digitalRead(PIN_EPD_BUSY) == busyLevel) {
        if (millis() - t0 > timeoutMs) {
            Serial.printf("[EPD] %s TIMEOUT %lu ms, BUSY=%d\n", tag,
                          (unsigned long)(millis() - t0), digitalRead(PIN_EPD_BUSY));
            return false;
        }
        delay(10);
    }
    Serial.printf("[EPD] %s ok %lu ms\n", tag, (unsigned long)(millis() - t0));
    return true;
}

static bool g_jd_ready = false;

void gpioInit() {
    pinMode(PIN_EPD_CS,   OUTPUT);
    pinMode(PIN_EPD_DC,   OUTPUT);
    pinMode(PIN_EPD_RST,  OUTPUT);
    pinMode(PIN_EPD_SCK,  OUTPUT);
    pinMode(PIN_EPD_MOSI, OUTPUT);
    pinMode(PIN_EPD_BUSY, INPUT_PULLUP);
    pinMode(PIN_CFG_BTN,  INPUT_PULLUP);
    digitalWrite(PIN_EPD_CS,   HIGH);
    digitalWrite(PIN_EPD_RST,  HIGH);
    digitalWrite(PIN_EPD_DC,   LOW);
    digitalWrite(PIN_EPD_SCK,  LOW);
    digitalWrite(PIN_EPD_MOSI, LOW);
}

// Full hardware sequence: reset -> parameters -> PON.
// Deliberately WITHOUT the g_jd_ready short-circuit, because the working reference
// (InkBoard on ESP32-C3) re-runs this whole sequence on every single refresh.
// Doing it only once at boot means the booster has long auto-powered-down by the
// time DRF runs, and a bare extra PON re-issues power while the panel is already
// powered, which wedges the controller (observed: DRF no longer even pulls BUSY).
static void jdInitPanel() {
    // Reset per the FITI reference: RST low 100 ms, high 100 ms.
    digitalWrite(PIN_EPD_RST, LOW);  delay(100);
    digitalWrite(PIN_EPD_RST, HIGH); delay(100);
    jdWait("reset", 5000);
    jdProbe("after-reset");

    // ---------------------------------------------------------------------
    // FITI JD79686 reference sequence (2024-09-26), via avanx/Moulin-EPDPanel
    // src/epd/ctrl/jd79686.c and cross-checked against Seeed-Studio/Seeed_GFX2
    // Driver_JD79686B.cpp -- the first six commands are identical in both:
    //   0x4D=0x55 0xA6=0x38 0xB4=0x5D 0xB6=0x80 0xB7=0x00 0xF7=0x02
    //
    // Everything used before this was JD79665 (0x4D=0x78, BTST 0x0F 0x8B 0x93
    // 0xA1) or UC8179 (0x01/0x15/0x50=0x77/0x60=0x22). Neither drives a real
    // JD79686: this controller needs 0xA6/0xB4/0xB6/0xB7/0xF7/0xE8/0x62 and a
    // completely different BTST/OSC/CDI/TCON set.
    // ---------------------------------------------------------------------
#if defined(EPD_PANEL_583_JD79665)
    // JD79665 quad-colour (B/W/Y/R). Single 2bpp plane written through DTM1.
    // Sequence taken from EPD-nRF5 via InkBoard epd_driver_jd79665.cpp, which is
    // the 5.83" variant of that driver (GSST 0x65 = 00 10 00 00).
    jdCmd(0x4D); jdData(0x78);
    jdCmd(0x00); jdData(0x2F); jdData(0x29);               // PSR
    jdCmd(0x06); jdData(0x0F); jdData(0x8B);               // BTST
                 jdData(0x93); jdData(0xA1);
    jdCmd(0x41); jdData(0x00);                             // TSE
    jdCmd(0x50); jdData(0x37);                             // CDI
    jdCmd(0x60); jdData(0x02); jdData(0x02);               // TCON
    jdCmd(0x61); jdData(JD_W >> 8); jdData(JD_W & 0xFF);   // TRES
                 jdData(JD_H >> 8); jdData(JD_H & 0xFF);
    jdCmd(0x62); jdData(0x98); jdData(0x98); jdData(0x98); jdData(0x75);
                 jdData(0xCA); jdData(0xB2); jdData(0x98); jdData(0x7E);
    jdCmd(0x65); jdData(0x00); jdData(0x10); jdData(0x00); jdData(0x00); // GSST 5.83"
    jdCmd(0xE7); jdData(0x1C);
    jdCmd(0xE3); jdData(0x00);                             // PWS
    jdCmd(0xE9); jdData(0x01);
    jdCmd(0x30); jdData(0x08);                             // PLL
#else
    jdCmd(0x4D); jdData(0x55);
    jdCmd(0xA6); jdData(0x38);
    jdCmd(0xB4); jdData(0x5D);
    jdCmd(0xB6); jdData(0x80);
    jdCmd(0xB7); jdData(0x00);
    jdCmd(0xF7); jdData(0x02);
    jdCmd(0xE0); jdData(0x01);
    jdCmd(0x00); jdData(0x9F); jdData(0x0D);               // PSR
    jdCmd(0x06); jdData(0x57); jdData(0x24); jdData(0x28); // BTST
                 jdData(0x32); jdData(0x08); jdData(0x48);
    jdCmd(0x30); jdData(0x3C);                             // OSC
    jdCmd(0x50); jdData(0x47);                             // CDI (VCOM/data interval)
    jdCmd(0x60); jdData(0x31);                             // TCON
    jdCmd(0x61); jdData(JD_W >> 8); jdData(JD_W & 0xFF);   // TRES 648
                 jdData(JD_H >> 8); jdData(JD_H & 0xFF);   //      480
    jdCmd(0x62); jdData(0x00); jdData(0x00); jdData(0x00); jdData(0x00);
    jdCmd(0xE8); jdData(0x01);
#endif

    jdCmd(0x04);                                            // PON
    delay(200);                                             // vendor: let rails start
    jdProbe("after-PON");
    jdWait("power on", 15000);
}

void epdInit() {
    if (g_jd_ready) return;

    Serial.println();
    Serial.println("[EPD] ##################################");
    Serial.println("[EPD] ##  JD79686 FITI v6 hardware SPI ##");
    Serial.println("[EPD] ##################################");

    // Characterise the BUSY line: bare / pulled-up / pulled-down.
    //   pu=0 pd=0 -> panel is hard-driving it LOW (busy, or shorted to GND)
    //   pu=1 pd=0 -> floating, nothing is driving it
    //   pu=1 pd=1 -> panel is driving it HIGH
    pinMode(PIN_EPD_BUSY, INPUT);          delay(20);
    const int b_bare = digitalRead(PIN_EPD_BUSY);
    pinMode(PIN_EPD_BUSY, INPUT_PULLUP);   delay(20);
    const int b_pu   = digitalRead(PIN_EPD_BUSY);
    pinMode(PIN_EPD_BUSY, INPUT_PULLDOWN); delay(20);
    const int b_pd   = digitalRead(PIN_EPD_BUSY);
    pinMode(PIN_EPD_BUSY, INPUT_PULLUP);
    Serial.printf("[EPD] BUSY bare=%d pullup=%d pulldown=%d\n", b_bare, b_pu, b_pd);
    if (b_pu == 0 && b_pd == 0)      Serial.println("[EPD] => BUSY hard LOW (panel busy or shorted)");
    else if (b_pu == 1 && b_pd == 0) Serial.println("[EPD] => BUSY floating (panel not driving)");
    else if (b_pu == 1 && b_pd == 1) Serial.println("[EPD] => BUSY hard HIGH (panel idle)");
    else                              Serial.println("[EPD] => BUSY ambiguous");

    // RST low, sample BUSY across the whole 300 ms window.
    digitalWrite(PIN_EPD_RST, LOW);
    Serial.print("[EPD] RST-low 300ms BUSY:");
    for (int i = 0; i < 10; i++) {
        Serial.printf("%d", digitalRead(PIN_EPD_BUSY));
        delay(30);
    }
    Serial.println();

    jdInitPanel();
    g_jd_ready = true;
    Serial.println("[EPD] JD79686 ready");
}

void epdInitFast() { epdInit(); }

void epdDisplay(const uint8_t *image) {
    // Rebuild the panel from scratch on every refresh, exactly like the working
    // InkBoard/C3 pipeline: reset -> params -> PON -> data -> DRF, back to back.
    jdInitPanel();

    uint32_t t0 = millis();

#if defined(EPD_PANEL_583_JD79665)
    // Full-panel window (0x83), then one 2bpp plane through DTM1 (0x10).
    // Code map: 00 black, 01 white, 10 yellow, 11 red.
    {
        const uint8_t win[9] = {
            0x00, 0x00, (uint8_t)((JD_W - 1) >> 8), (uint8_t)((JD_W - 1) & 0xFF),
            0x00, 0x00, (uint8_t)((JD_H - 1) >> 8), (uint8_t)((JD_H - 1) & 0xFF), 0x01
        };
        digitalWrite(PIN_EPD_DC, LOW);
        digitalWrite(PIN_EPD_CS, LOW);
        SPI.beginTransaction(SPISettings(JD_SPI_HZ, MSBFIRST, SPI_MODE0));
        SPI.transfer(0x83);
        digitalWrite(PIN_EPD_DC, HIGH);
        for (int i = 0; i < 9; i++) SPI.transfer(win[i]);
        SPI.endTransaction();
        digitalWrite(PIN_EPD_CS, HIGH);
        delayMicroseconds(20);
    }

    jdCmd(0x10);                        // DTM1
    {
        static const uint8_t T[16] = {
            0x00, 0x01, 0x04, 0x05, 0x10, 0x11, 0x14, 0x15,
            0x40, 0x41, 0x44, 0x45, 0x50, 0x51, 0x54, 0x55
        };
        digitalWrite(PIN_EPD_DC, HIGH);
        digitalWrite(PIN_EPD_CS, LOW);
        SPI.beginTransaction(SPISettings(JD_SPI_HZ, MSBFIRST, SPI_MODE0));
        for (int r = 0; r < JD_H; r++) {
            const uint8_t *row = image + (size_t)r * JD_ROW_BYTES;
            for (int i = 0; i < JD_ROW_BYTES; i++) {
                SPI.transfer(T[row[i] >> 4]);
                SPI.transfer(T[row[i] & 0x0F]);
            }
        }
        SPI.endTransaction();
        digitalWrite(PIN_EPD_CS, HIGH);
    }

    jdCmd(0x12); jdData(0x00);          // DRF
#else
    jdCmd(0x10);                        // 黑白平面：1=白，0=黑
    jdDataBuf(image, JD_LEN);

    jdCmd(0x13);                        // colour plane: UC8179 DTM2 is active-low,
                                        // 0 = red, 1 = no colour -> 0xFF = no red
    for (int i = 0; i < JD_LEN; i += 4096) {
        int n = (JD_LEN - i > 4096) ? 4096 : (JD_LEN - i);
        jdDataFill(0xFF, n);
    }

    jdCmd(0x12);                        // display refresh
#endif
    delay(100);
    jdProbe("after-DRF");
    jdWait("refresh", 45000);

    jdCmd(0x02);                        // POF
    delay(60);
    jdWait("power off", 10000);
    jdCmd(0x07); jdData(0xA5);          // deep sleep, as the reference does
    delay(60);

    Serial.printf("[EPD] refresh total %lu ms\n", (unsigned long)(millis() - t0));
}

void epdDisplayFast(const uint8_t *image) { epdDisplay(image); }

void epdDisplayDeepClear(const uint8_t *image) {
    epdInit();
    for (int pass = 0; pass < 2; pass++) {
        uint8_t v = (pass == 0) ? 0x00 : 0xFF;
        jdCmd(0x10); jdDataFill(v, JD_LEN);
        jdCmd(0x13); jdDataFill(0x00, JD_LEN);
        jdCmd(0x12); delay(10);
        jdWait("deep clear", 45000);
    }
    epdDisplay(image);
}

void epdDisplay2bpp(const uint8_t *image2bpp) {
    (void)image2bpp;
}

bool epdSupportsPartialRefresh() { return false; }

void epdPartialDisplay(uint8_t *data, int xStart, int yStart, int xEnd, int yEnd) {
    (void)data; (void)xStart; (void)yStart; (void)xEnd; (void)yEnd;
    epdDisplay(imgBuf);
}

void epdPartialDisplayWithOld(uint8_t *data, const uint8_t *oldData,
                              int xStart, int yStart, int xEnd, int yEnd) {
    (void)data; (void)oldData; (void)xStart; (void)yStart; (void)xEnd; (void)yEnd;
    epdDisplay(imgBuf);
}

void epdSleep() {
    jdCmd(0x02);                        // power off
    jdWait("power off", 10000);
    jdCmd(0x07); jdData(0xA5);          // deep sleep
    g_jd_ready = false;
}

#else
// ── Other panel sizes: GxEPD2 (hardware SPI) ─────────────────

#include <SPI.h>
#include <GxEPD2_BW.h>

#ifndef EPD_GXEPD2_SPI_HZ
#define EPD_GXEPD2_SPI_HZ 4000000
#endif

#if defined(EPD_PANEL_42_GXEPD2_T81)
  #include <gdey/GxEPD2_420_GDEY042T81.h>
  GxEPD2_BW<GxEPD2_420_GDEY042T81, GxEPD2_420_GDEY042T81::HEIGHT / 4> display(
      GxEPD2_420_GDEY042T81(PIN_EPD_CS, PIN_EPD_DC, PIN_EPD_RST, PIN_EPD_BUSY));
#elif defined(EPD_PANEL_42_GXEPD2_GYE042A87)
  #include <other/GxEPD2_420_GYE042A87.h>
  GxEPD2_BW<GxEPD2_420_GYE042A87, GxEPD2_420_GYE042A87::HEIGHT> display(
      GxEPD2_420_GYE042A87(PIN_EPD_CS, PIN_EPD_DC, PIN_EPD_RST, PIN_EPD_BUSY));
#elif defined(EPD_PANEL_42_GXEPD2_420)
  #include <epd/GxEPD2_420.h>
  GxEPD2_BW<GxEPD2_420, GxEPD2_420::HEIGHT / 4> display(
      GxEPD2_420(PIN_EPD_CS, PIN_EPD_DC, PIN_EPD_RST, PIN_EPD_BUSY));
#elif defined(EPD_PANEL_42_GXEPD2_M01)
  #include <epd/GxEPD2_420_M01.h>
  GxEPD2_BW<GxEPD2_420_M01, GxEPD2_420_M01::HEIGHT / 4> display(
      GxEPD2_420_M01(PIN_EPD_CS, PIN_EPD_DC, PIN_EPD_RST, PIN_EPD_BUSY));
#elif defined(EPD_PANEL_29)
  #include <gdey/GxEPD2_290_GDEY029T94.h>
  GxEPD2_BW<GxEPD2_290_GDEY029T94, GxEPD2_290_GDEY029T94::HEIGHT> display(
      GxEPD2_290_GDEY029T94(PIN_EPD_CS, PIN_EPD_DC, PIN_EPD_RST, PIN_EPD_BUSY));
  static uint8_t rotated_buffer[IMG_BUF_LEN];

  static bool is_black_pixel(const uint8_t* buffer, int width, int x, int y) {
      int row_bytes = (width + 7) / 8;
      return (buffer[y * row_bytes + x / 8] & (0x80 >> (x % 8))) == 0;
  }

  static void set_black_pixel(uint8_t* buffer, int width, int x, int y) {
      int row_bytes = (width + 7) / 8;
      buffer[y * row_bytes + x / 8] &= ~(0x80 >> (x % 8));
  }

  static void rotate_landscape_to_panel(const uint8_t* source) {
      memset(rotated_buffer, 0xFF, sizeof(rotated_buffer));
      for (int src_y = 0; src_y < H; src_y++) {
          for (int src_x = 0; src_x < W; src_x++) {
              if (!is_black_pixel(source, W, src_x, src_y)) continue;
              int dst_x = src_y;
              int dst_y = W - 1 - src_x;
              set_black_pixel(rotated_buffer, GxEPD2_290_GDEY029T94::WIDTH, dst_x, dst_y);
          }
      }
  }
  #define EPD_ACTIVE_W GxEPD2_290_GDEY029T94::WIDTH
  #define EPD_ACTIVE_H GxEPD2_290_GDEY029T94::HEIGHT
#elif defined(EPD_PANEL_213)
  // 2.13" 250x122 landscape layout; the glass is 122x250 portrait, so the frame
  // has to be rotated just like the 2.9" one.
  // SSD1680 is the default; -DEPD_213_UC8151 selects the UC8151 variant.
  #if defined(EPD_213_UC8151)
    #include <epd/GxEPD2_213.h>
    typedef GxEPD2_213 EPD213Type;
  #else
    #include <epd/GxEPD2_213_B74.h>
    typedef GxEPD2_213_B74 EPD213Type;
  #endif
  GxEPD2_BW<EPD213Type, EPD213Type::HEIGHT> display(
      EPD213Type(PIN_EPD_CS, PIN_EPD_DC, PIN_EPD_RST, PIN_EPD_BUSY));
  // The rotated frame is PANEL_W x PANEL_H (122x250), which is NOT the same byte
  // count as the landscape IMG_BUF_LEN when the width is not a multiple of 8
  // (250 -> 32 B/row vs 122 -> 16 B/row * 250 rows). Size it explicitly.
  static const size_t ROT_BUF_LEN = ((EPD213Type::WIDTH + 7) / 8) * EPD213Type::HEIGHT;
  static uint8_t rotated_buffer[ROT_BUF_LEN];

  static bool is_black_pixel(const uint8_t* buffer, int width, int x, int y) {
      int row_bytes = (width + 7) / 8;
      return (buffer[y * row_bytes + x / 8] & (0x80 >> (x % 8))) == 0;
  }

  static void set_black_pixel(uint8_t* buffer, int width, int x, int y) {
      int row_bytes = (width + 7) / 8;
      buffer[y * row_bytes + x / 8] &= ~(0x80 >> (x % 8));
  }

  static void rotate_landscape_to_panel(const uint8_t* source) {
      memset(rotated_buffer, 0xFF, sizeof(rotated_buffer));
      for (int src_y = 0; src_y < H; src_y++) {
          for (int src_x = 0; src_x < W; src_x++) {
              if (!is_black_pixel(source, W, src_x, src_y)) continue;
              int dst_x = src_y;
              int dst_y = W - 1 - src_x;
              set_black_pixel(rotated_buffer, EPD213Type::WIDTH, dst_x, dst_y);
          }
      }
  }
  #define EPD_ACTIVE_W EPD213Type::WIDTH
  #define EPD_ACTIVE_H EPD213Type::HEIGHT
#elif defined(EPD_PANEL_583_UC8179)
  #include <gdeq/GxEPD2_583_GDEQ0583T31.h>
  GxEPD2_BW<GxEPD2_583_GDEQ0583T31, GxEPD2_583_GDEQ0583T31::HEIGHT / 4> display(
      GxEPD2_583_GDEQ0583T31(PIN_EPD_CS, PIN_EPD_DC, PIN_EPD_RST, PIN_EPD_BUSY));
#elif defined(EPD_PANEL_583_JD79686)
  // JD79686 走下面 583" 的裸驱动，这里只是让通用代码里的 display 符号存在
  #include <gdeq/GxEPD2_583_GDEQ0583T31.h>
  GxEPD2_BW<GxEPD2_583_GDEQ0583T31, GxEPD2_583_GDEQ0583T31::HEIGHT / 4> display(
      GxEPD2_583_GDEQ0583T31(PIN_EPD_CS, PIN_EPD_DC, PIN_EPD_RST, PIN_EPD_BUSY));
#elif defined(EPD_PANEL_583)
  #include <gdeq/GxEPD2_583_GDEQ0583T31.h>
  GxEPD2_BW<GxEPD2_583_GDEQ0583T31, GxEPD2_583_GDEQ0583T31::HEIGHT / 4> display(
      GxEPD2_583_GDEQ0583T31(PIN_EPD_CS, PIN_EPD_DC, PIN_EPD_RST, PIN_EPD_BUSY));
#elif defined(EPD_PANEL_75)
  #include <epd/GxEPD2_750_T7.h>
  GxEPD2_BW<GxEPD2_750_T7, GxEPD2_750_T7::HEIGHT / 4> display(
      GxEPD2_750_T7(PIN_EPD_CS, PIN_EPD_DC, PIN_EPD_RST, PIN_EPD_BUSY));
#else
  #error "No EPD panel type defined. Use -DEPD_PANEL_42_SSD1683_BW, -DEPD_PANEL_42_DKE_RY683, -DEPD_PANEL_42_GDEM042F52, -DEPD_PANEL_42_GXEPD2_T81, -DEPD_PANEL_42_GXEPD2_GYE042A87, -DEPD_PANEL_42_GXEPD2_420, -DEPD_PANEL_42_GXEPD2_M01, -DEPD_PANEL_29, -DEPD_PANEL_583_UC8179, -DEPD_PANEL_583, or -DEPD_PANEL_75"
#endif

static bool _initialized = false;
#if defined(EPD_PANEL_42_GXEPD2_GYE042A87)
static bool _needs_full_refresh_write = true;
#endif
static const uint8_t DISPLAY_ROTATION =
#if defined(EPD_PANEL_42_GXEPD2_T81) || defined(EPD_PANEL_42_GXEPD2_GYE042A87) || defined(EPD_PANEL_42_GXEPD2_420) || defined(EPD_PANEL_42_GXEPD2_M01)
    0;
#else
    1;
#endif

void gpioInit() {
    pinMode(PIN_CFG_BTN, INPUT_PULLUP);
#if defined(BOARD_PROFILE_IDEVICE_S3)
    // GPIO13 is the EPD DC line on this board, so SPI must never fall back to it as
    // the default FSPI MISO. GPIO21 is unused and only acts as a no-connect input.
    SPI.begin(PIN_EPD_SCK, 21, PIN_EPD_MOSI, PIN_EPD_CS);
#elif defined(BOARD_PROFILE_ESP32_C3) || defined(BOARD_PROFILE_ESP32_C3_WROOM02)
    // ESP32-C3 FSPI defaults are SCK=4, MISO=5, MOSI=6, CS=7. Passing -1 for MISO
    // makes SPI.begin() fail on this chip ("SPI Does not have default pins on
    // ESP32C3"), so supply GPIO5 -- it is unused by the panel anyway.
    SPI.begin(PIN_EPD_SCK, 5, PIN_EPD_MOSI, PIN_EPD_CS);
#else
    SPI.begin(PIN_EPD_SCK, -1, PIN_EPD_MOSI, PIN_EPD_CS);
#endif
}

void epdInit() {
    if (!_initialized) {
        display.epd2.selectSPI(SPI, SPISettings(EPD_GXEPD2_SPI_HZ, MSBFIRST, SPI_MODE0));
        display.init(0);
        display.setRotation(DISPLAY_ROTATION);
        _initialized = true;
    }
}

void epdInitFast() {
    epdInit();
}

void epdDisplay(const uint8_t *image) {
    epdInit();
#if defined(EPD_PANEL_29) || defined(EPD_PANEL_213)
    rotate_landscape_to_panel(image);
    display.writeImage(
        rotated_buffer,
        0,
        0,
        EPD_ACTIVE_W,
        EPD_ACTIVE_H,
        false,
        false,
        false
    );
#elif defined(EPD_PANEL_42_GXEPD2_GYE042A87)
    if (_needs_full_refresh_write) {
        display.epd2.writeImageForFullRefresh(image, 0, 0, W, H, false, false, false);
        _needs_full_refresh_write = false;
    } else {
        display.writeImage(image, 0, 0, W, H, false, false, false);
    }
#else
    display.writeImage(image, 0, 0, W, H, false, false, false);
#endif
    display.refresh(false);
    display.powerOff();
}

void epdDisplayFast(const uint8_t *image) {
#if defined(EPD_PANEL_583_UC8179)
    // 583 UC8179: always full refresh (GxEPD2 refresh(false)); avoids partial LUT ghosting.
    epdDisplay(image);
    return;
#endif
#if defined(EPD_PANEL_42_GXEPD2_GYE042A87)
    epdDisplay(image);
    return;
#endif
    epdInit();
#if defined(EPD_PANEL_29) || defined(EPD_PANEL_213)
    rotate_landscape_to_panel(image);
    display.writeImage(
        rotated_buffer,
        0,
        0,
        EPD_ACTIVE_W,
        EPD_ACTIVE_H,
        false,
        false,
        false
    );
#else
    display.writeImage(image, 0, 0, W, H, false, false, true);
#endif
    display.refresh(true);
    display.powerOff();
}

void epdDisplayDeepClear(const uint8_t *image) {
    epdInit();

    uint8_t *clearBuf = (uint8_t *)malloc(IMG_BUF_LEN);
    if (clearBuf) {
        for (int pass = 0; pass < 4; pass++) {
            memset(clearBuf, (pass % 2 == 0) ? 0x00 : 0xFF, IMG_BUF_LEN);
            display.writeImage(clearBuf, 0, 0, W, H, false, false, true);
            display.refresh(false);
        }
        free(clearBuf);
        display.powerOff();
    }

    epdDisplay(image);
}

void epdPartialDisplay(uint8_t *data, int xStart, int yStart, int xEnd, int yEnd) {
    epdPartialDisplayWithOld(data, nullptr, xStart, yStart, xEnd, yEnd);
}

bool epdSupportsPartialRefresh() {
#if defined(EPD_PANEL_29) || defined(EPD_PANEL_213)
    return false;
#else
    return true;
#endif
}

void epdPartialDisplayWithOld(uint8_t *data, const uint8_t *oldData, int xStart, int yStart, int xEnd, int yEnd) {
    epdInit();
#if defined(EPD_PANEL_29) || defined(EPD_PANEL_213)
    (void)data;
    (void)oldData;
    (void)xStart;
    (void)yStart;
    (void)xEnd;
    (void)yEnd;
    rotate_landscape_to_panel(imgBuf);
    display.writeImage(
        rotated_buffer,
        0,
        0,
        EPD_ACTIVE_W,
        EPD_ACTIVE_H,
        false,
        false,
        false
    );
    display.refresh(true);
#else
    int w = xEnd - xStart;
    int h = yEnd - yStart;
    if (oldData) {
        display.epd2.writeImageAgain(oldData, xStart, yStart, w, h, false, false, true);
        display.writeImage(data, xStart, yStart, w, h, false, false, true);
    } else {
        display.writeImage(data, xStart, yStart, w, h, false, false, true);
        display.epd2.writeImageAgain(data, xStart, yStart, w, h, false, false, true);
    }
    display.refresh(xStart, yStart, w, h);
#endif
    display.powerOff();
}

void epdSleep() {
    display.hibernate();
    _initialized = false;
#if defined(EPD_PANEL_42_GXEPD2_GYE042A87)
    _needs_full_refresh_write = true;
#endif
}
#endif // EPD_PANEL_42_SSD1683_BW
