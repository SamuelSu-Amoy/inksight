// ── JD79665 黑白黄红四色屏驱动（5.83" 648x480）──────────────────────────
// 移植自 InkBoard epd_driver_jd79665.cpp（源自 EPD-nRF5），在 iDevice +
// 5.83" 四色屏上验证过能点亮。
//
// 控制器接收 2bpp 码：00 黑、01 白、10 黄、11 红，经 DTM1 顺序写入。
// BUSY 为 LOW 时表示忙；每次刷新（DRF → POF → DSLP）后控制器进入深睡，
// 下次刷新前要重新硬件复位 + 初始化。

#include "epd_jd79665.h"

#include <SPI.h>

// ── 引脚（iDevice ESP32-S3 N16R8）───────────────────────
#define PIN_EPD_SCK   12
#define PIN_EPD_MOSI  11
#define PIN_EPD_CS    10
#define PIN_EPD_DC    13
#define PIN_EPD_RST   14
#define PIN_EPD_BUSY  15
#define PIN_EPD_MISO  21   // DC=GPIO13 是 S3 FSPI 默认 MISO，必须拿个空闲脚占位

#define EPDP_W 648
#define EPDP_H 480

#ifndef EPD_SPI_HZ
#define EPD_SPI_HZ 4000000
#endif

// ── SPI 辅助 ────────────────────────────────────────────

static void beginTransfer(bool data_mode) {
    digitalWrite(PIN_EPD_DC, data_mode ? HIGH : LOW);
    digitalWrite(PIN_EPD_CS, LOW);
    SPI.beginTransaction(SPISettings(EPD_SPI_HZ, MSBFIRST, SPI_MODE0));
}

static void endTransfer() {
    SPI.endTransaction();
    digitalWrite(PIN_EPD_CS, HIGH);
}

static void sendCommand(uint8_t cmd) {
    beginTransfer(false);
    SPI.transfer(cmd);
    endTransfer();
}

static void sendCommandData(uint8_t cmd, std::initializer_list<uint8_t> data) {
    sendCommand(cmd);
    beginTransfer(true);
    for (uint8_t d : data) SPI.transfer(d);
    endTransfer();
}

// ── BUSY / 复位 ─────────────────────────────────────────

static void waitBusy(const char *what, unsigned long timeout_ms = 30000) {
    delay(5);
    const unsigned long t0 = millis();
    while (digitalRead(PIN_EPD_BUSY) == LOW) {
        delay(5);
        if (millis() - t0 > timeout_ms) {
            Serial.printf("[EPD] %s: busy timeout\n", what);
            return;
        }
    }
    if (millis() - t0 > 100) Serial.printf("[EPD] %s: busy %lums\n", what, millis() - t0);
}

static void hardwareReset() {
    digitalWrite(PIN_EPD_RST, HIGH);
    delay(50);
    digitalWrite(PIN_EPD_RST, LOW);
    delay(50);
    digitalWrite(PIN_EPD_RST, HIGH);
    delay(50);
    waitBusy("reset", 5000);
    Serial.printf("[EPD] busy pin after reset = %d\n", digitalRead(PIN_EPD_BUSY));
}

// ── 控制器初始化（每次复位后都要做）────────────────────

static bool s_spiStarted = false;

static bool s_gpioDone = false;

static void gpioSetup() {
    if (s_gpioDone) return;
    pinMode(PIN_EPD_BUSY, INPUT);
    pinMode(PIN_EPD_RST, OUTPUT);
    pinMode(PIN_EPD_DC, OUTPUT);
    pinMode(PIN_EPD_CS, OUTPUT);
    pinMode(PIN_EPD_SCK, OUTPUT);
    pinMode(PIN_EPD_MOSI, OUTPUT);
    digitalWrite(PIN_EPD_RST, HIGH);
    digitalWrite(PIN_EPD_CS, HIGH);
    digitalWrite(PIN_EPD_SCK, LOW);
    s_gpioDone = true;
}

static void startSpi() {
    if (s_spiStarted) return;
    gpioSetup();
    SPI.begin(PIN_EPD_SCK, PIN_EPD_MISO, PIN_EPD_MOSI, PIN_EPD_CS);
    s_spiStarted = true;
}

// 全屏窗口 0x83（x/y 起止，含端点，mode 1）
static void setFullWindow() {
    sendCommandData(0x83, {0x00, 0x00, (uint8_t)((EPDP_W - 1) >> 8), (uint8_t)((EPDP_W - 1) & 0xFF),
                           0x00, 0x00, (uint8_t)((EPDP_H - 1) >> 8), (uint8_t)((EPDP_H - 1) & 0xFF), 0x01});
}

static void controllerInit() {
    startSpi();
    hardwareReset();
    sendCommandData(0x4D, {0x78});
    sendCommandData(0x00, {0x2F, 0x29});                    // PSR
    sendCommandData(0x06, {0x0F, 0x8B, 0x93, 0xA1});        // BTST
    sendCommandData(0x41, {0x00});                          // TSE
    sendCommandData(0x50, {0x37});                          // CDI
    sendCommandData(0x60, {0x02, 0x02});                    // TCON
    sendCommandData(0x61, {(uint8_t)(EPDP_W >> 8), (uint8_t)(EPDP_W & 0xFF),
                           (uint8_t)(EPDP_H >> 8), (uint8_t)(EPDP_H & 0xFF)});  // TRES
    sendCommandData(0x62, {0x98, 0x98, 0x98, 0x75, 0xCA, 0xB2, 0x98, 0x7E});
    sendCommandData(0x65, {0x00, 0x10, 0x00, 0x00});        // GSST (5.83")
    sendCommandData(0xE7, {0x1C});
    sendCommandData(0xE3, {0x00});                          // PWS
    sendCommandData(0xE9, {0x01});
    sendCommandData(0x30, {0x08});                          // PLL
    sendCommand(0x04);                                      // PON
    waitBusy("PON", 5000);
}

// ── 刷新并进入深睡 ──────────────────────────────────────

static void refreshAndSleep() {
    Serial.println("[EPD] refresh");
    setFullWindow();
    sendCommandData(0x12, {0x00});                          // DRF
    waitBusy("DRF", 60000);
    sendCommandData(0x02, {0x00});                          // POF
    waitBusy("POF", 5000);
    delay(100);
    sendCommandData(0x07, {0xA5});                          // DSLP
}

// ── 帧写入 ──────────────────────────────────────────────

static void frameBegin() {
    controllerInit();
    setFullWindow();
    sendCommand(0x10);                                      // DTM1: 2bpp 帧
}

static void frameWriteRow2bpp(const uint8_t *row2bpp) {
    beginTransfer(true);
    for (int i = 0; i < EPDP_W / 4; i++) SPI.transfer(row2bpp[i]);
    endTransfer();
}

// ── 对外接口 ────────────────────────────────────────────

void epdDisplay2bpp(const uint8_t *image2bpp) {
    frameBegin();
    for (int r = 0; r < EPDP_H; r++) frameWriteRow2bpp(image2bpp + r * (EPDP_W / 4));
    refreshAndSleep();
}
