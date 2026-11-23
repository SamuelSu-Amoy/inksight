# 给 InkSight 加一块新屏（完整流程）

以 iDevice ESP32-S3 板 + 标准 24P 屏为例。整个适配只有 **5 个地方**要动，其中 4 个是模板填空。

---

## 0. 先填这张表

动手前必须把这几项确认下来，缺一项后面一定卡住：

| 项 | 从哪来 | 例（HINK-E042A13-A0） |
|---|---|---|
| 控制器型号 | 屏背面丝印 / 卖家页 | SSD1683 / UC8176 / JD79686 |
| 分辨率 W×H | spec 或卖家页 | 400 × 300 |
| 一帧字节数 | `W×H/8` | 15000 |
| BUSY 极性 | spec 的 Busy 说明 | 高=忙 |
| 是否三色 | 型号后缀 / 看有无红色 | 是（BWR） |
| 复位脉宽 | spec 的 Reset 时序 | ≥10µs |

**FPC 引脚定义**按屏的 spec 来，不要按板子猜。标准 24P 如下（HINK 4.2" spec）：

```
1 NC        9 BUSY      17 VSS
2 GDR      10 RES#      18 VDD
3 RESE     11 D/C#      19 VPP
4 NC       12 CS#       20 VSH1
5 VSH2     13 SCL       21 VGH
6 TSCL     14 SDA       22 VSL
7 TSDA     15 VDDIO     23 VGL
8 BS1      16 VCI       24 VCOM
```

---

## 1. 判断走哪条驱动路线

```
屏的控制器是 GxEPD2 已经支持的？
├─ 是 → 路线 A：用现成类，只改 env（5 分钟）
└─ 否 → 能确认属于 UC81xx / SSD16xx 家族？
        ├─ 是 → 路线 B：照现有裸驱动抄一份，改命令表
        └─ 否 → 路线 C：拿 spec 从头写（半天）
```

**GxEPD2 支持列表**：`lib/GxEPD2/src/epd/`、`gdey/`、`gdeq/` 目录下的头文件。

---

## 2. 路线 A：GxEPD2 现成类

只改 `firmware/platformio.ini`：

```ini
[env:epd_XXX_mypanel_s3]
extends = env:epd_42_hink_idevice_s3_n16r8
build_flags =
    ${env:epd_42_hink_idevice_s3_n16r8.build_flags}
    -DEPD_WIDTH=400
    -DEPD_HEIGHT=300
    -DEPD_PANEL_42_GXEPD2_420      # 换成对应宏
```

然后在 `epd_driver.cpp` 的 include 链（搜索 `EPD_PANEL_42_GXEPD2_420`）里加一个同名分支。**你仓库里已经写好了大部分**，照着抄。

---

## 3. 路线 B：加一个裸驱动分支（最常用）

### 3.1 在 `epd_driver.cpp` 里加分支

找到文件末尾的 `#elif defined(EPD_PANEL_213)` 那一段，**在它后面**插一个新分支：

```c
#elif defined(EPD_PANEL_MYPANEL)

#define MP_W          400
#define MP_H          300
#define MP_ROW_BYTES  ((MP_W + 7) / 8)      // 250 这种非 8 倍数一定要向上取整
#define MP_LEN        (MP_ROW_BYTES * MP_H)

// 软件 SPI（不用外设，避免默认 MISO/CS 抢引脚）
static void mpByte(uint8_t b) {
    for (int i = 0; i < 8; i++) {
        digitalWrite(PIN_EPD_MOSI, (b & 0x80) ? HIGH : LOW);
        b <<= 1;
        digitalWrite(PIN_EPD_SCK, HIGH);
        digitalWrite(PIN_EPD_SCK, LOW);
    }
}
static void mpCmd(uint8_t c) {
    digitalWrite(PIN_EPD_DC, LOW); digitalWrite(PIN_EPD_CS, LOW);
    mpByte(c);
    digitalWrite(PIN_EPD_CS, HIGH);
}
static void mpData(uint8_t d) { /* 同上，DC 拉高 */ }
static void mpDataBuf(const uint8_t *buf, int len) { /* 连续发 */ }

// BUSY 等待（极性按第 0 步的表）
static bool mpWait(const char *tag, uint32_t timeoutMs) {
    uint32_t t0 = millis();
    while (digitalRead(PIN_EPD_BUSY) == HIGH) {     // 高=忙
        if (millis() - t0 > timeoutMs) {
            Serial.printf("[EPD] %s TIMEOUT %lu ms\n", tag, millis() - t0);
            return false;
        }
        delay(10);
    }
    return true;
}

static bool g_mp_ready = false;

void gpioInit()        { /* 6 根脚 pinMode，CS/RST 置高 */ }

void epdInit() {
    if (g_mp_ready) return;
    digitalWrite(PIN_EPD_RST, LOW);  delay(20);
    digitalWrite(PIN_EPD_RST, HIGH); delay(20);
    mpWait("reset", 5000);

    // ── 这里填 spec 里的初始化命令 ──
    mpCmd(0x12); mpWait("softreset", 3000);
    mpCmd(0x11); mpData(0x03);
    /* ... */

    g_mp_ready = true;
}

void epdDisplay(const uint8_t *image) {
    epdInit();
    mpCmd(0x24); mpDataBuf(image, MP_LEN);   // 黑白平面
    /* 三色屏再加：mpCmd(0x26); 全 0（不出红） */
    mpCmd(0x20);                              // 激活
    mpWait("refresh", 45000);
}
```

其余函数照 213 分支抄：`epdInitFast` / `epdDisplayFast` / `epdDisplayDeepClear` / `epdDisplay2bpp` / `epdSupportsPartialRefresh` / `epdPartialDisplay` / `epdPartialDisplayWithOld` / `epdSleep`。

### 3.2 在 include 链里占位

`epdDriver.cpp` 里搜 `#elif defined(EPD_PANEL_583)`，在它附近加一个同名分支，声明一个 `display` 对象（裸驱动不用它，只是让通用代码编过）。

### 3.3 加 env

```ini
[env:epd_XXX_mypanel_s3]
extends = env:epd_42_hink_idevice_s3_n16r8
build_flags =
    ${env:epd_42_hink_idevice_s3_n16r8.build_flags}
    -DEPD_WIDTH=400
    -DEPD_HEIGHT=300
    -DEPD_PANEL_MYPANEL
```

### 3.4 加下拉菜单

`.github/workflows/build.yml` 的 `options:` 里加一行：

```yaml
- epd_XXX_mypanel_s3        # 我的屏 · 400x300 · SSD1683
```

---

## 4. 编译前自检清单

| 检查项 | 为什么 |
|---|---|
| `W % 8 != 0` 时用了 `(W+7)/8` | 否则 `display.cpp` 逐行偏移，满屏横纹 |
| BUSY 极性写对 | 写反就是永远 TIMEOUT |
| 一帧字节数 = `行宽 × H` | 少一个字节整屏错位 |
| 三色屏的 `0x26` 写 0 | 不写会残留随机红点 |
| 初始化超时 ≤ 5 秒 | 屏没接时别把开机拖死 |
| 刷新超时 ≥ 30 秒 | 5.83 全刷要 17 秒，10 秒必误报 |

---

## 5. 验证流程

**第一次刷一定要先确认电气通**，不要指望固件能救硬件：

```python
# MicroPython REPL
import time
from machine import Pin
for p in [10,11,12,13,14,15]:
    a=Pin(p,Pin.IN,Pin.PULL_UP); time.sleep_ms(2); v1=a.value()
    b=Pin(p,Pin.IN,Pin.PULL_DOWN); time.sleep_ms(2); v2=b.value()
    print('GPIO%d  PU=%d PD=%d  %s' % (p,v1,v2,'DRIVEN' if v1==v2 else 'float'))
```

**GPIO15（BUSY）必须出现 `DRIVEN`**，否则屏没接上，固件改了也白改。

然后刷固件看串口：

```
[EPD] reset ok 12 ms
[EPD] power on ok 340 ms
[EPD] refresh ok 18300 ms     ← 有真实耗时 = 通了
```

---

## 6. 排错表

| 现象 | 原因 |
|---|---|
| 全 TIMEOUT，BUSY 不动 | 屏没接通 / 极性反 / 供电缺 |
| `refresh 0 ms` | 命令没生效，检查 CS/DC/SCL/SDA 是否对位 |
| 满屏密集横纹 | 行宽用了 `W/8`，改 `(W+7)/8` |
| 画面斜着撕裂 | 同上（偏移累积） |
| 全红 / 满屏红点 | 红色平面没清，`0x26` 补写 0 |
| 上下颠倒 / 左右镜像 | 旋转映射反了，交换 `dx`/`dy` 表达式 |
| 内容被切边 | 面板有可视区，布局尺寸要用可视区而不是 RAM 尺寸（2.13 就是 104×212 而不是 128×250） |
| 白屏但日志全 ok | 初始化序列和屏不匹配，换一版 LUT/参数 |
