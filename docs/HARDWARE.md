# 硬件

数据来自 M5Stack 原理图、M5GFX 板级描述（`M5Cardputer` board JSON）与实机测量。

## 引脚

| 功能 | 引脚 | 说明 |
| --- | --- | --- |
| I²C SDA | 8 | 键盘 / IMU / ES8311 / EXT 共用 |
| I²C SCL | 9 | 400 kHz |
| LCD MOSI | 35 | SPI2 |
| LCD SCLK | 36 | 40 MHz |
| LCD CS | 37 | |
| LCD DC | 34 | |
| LCD RST | 33 | |
| LCD BL | 38 | LEDC ch7, 256 Hz, duty 0–100% |
| SD CS | 12 | SPI3，**必须** 4 MHz（10 MHz 起丢包） |
| SD MOSI | 14 | |
| SD MISO | 39 | |
| SD CLK | 40 | |
| I²S BCLK | 41 | |
| I²S LRCK | 43 | |
| I²S DOUT | 42 | |
| I²S DIN | 46 | 本工程不用（无麦克风） |
| 键盘 INT | 11 | TCA8418，低有效 |
| RGB LED | 21 | WS2812 |

## 坑 1：ES8311 没有 MCLK

原理图上 ES8311 的 MCLK（pin 2）**悬空**，CCLK/CDATA 直接挂在内部 I²C 上。因此：

- `use_mclk = false`，由 ES8311 内部 PLL 从 BCLK 倍频出 256 fs；
- I²S 必须是 **16 bit 立体声**（BCLK = 32 fs），此时 256 fs 才是整数分频；
- 输出采样率取 **44.1 kHz**：`mclk_div = 256`，实测无爆音、无漂移。

如果误开 `use_mclk = true`，表现是**完全静音但没有报错** —— 因为 I²S 数据在正常发送，只是 codec 没有时钟。

## 坑 2：可视区比 135 行多

ST7789V2 的窗口是 240×135，`GAP_X = 40`、`GAP_Y = 52` 把它摆在 GRAM 的正确位置。但实机照片测量（见 issue 讨论）显示**玻璃下沿比 135 行多 1–2 行**，那几行从未被 `draw_bitmap` 写过，保持上电随机值 → 屏幕最底出现一条 2 行高的彩色噪带。

尝试过但**无效**的方向：

| 尝试 | 结果 |
| --- | --- |
| 刷屏同步（等 `on_color_trans_done` 再 `flush_ready`） | 消除撕裂，但噪带仍在 → 证明不是 DMA 竞争 |
| 把 `GAP_Y` 调 51/53 | 整体位移，噪带跟着走或换到顶部 |
| 加 `invert_color` | 与噪带无关 |

最终做法（`board.c`）：

1. `LV_V_RES = 133`，LVGL 只渲染 0–132 行，UI 底栏整体上移 2 px；
2. `lcd_guard_band()` 在初始化时直接把 **132–139 行刷纯黑**（8 行，逐行 `draw_bitmap`）。

结果：屏幕最底恒为 2 px 黑边，噪带彻底消失，且不依赖"玻璃到底多几行"这个未知量。

## 键盘：TCA8418

7×8 矩阵，行/列与 Cardputer 的 4×14 键盘不是一一对应，需要重映射：

```c
code     = (ev & 0x7F) - 1;      /* 事件里存的是 key + 1 */
row_raw  = code / 10;
col_raw  = code % 10;
col      = row_raw * 2 + (col_raw > 3);
row      = (col_raw + 4) % 4;
```

配置：`KP1 = 0x7F`、`KP2 = 0xFF`、`CFG = 0x03`（`KE_IEN | INT_CFG`），`INT = 0x03` 清中断。INT 引脚下降沿触发，任务里读 FIFO 直到空。

Fn 组合：

| 组合 | 发送键 |
| --- | --- |
| Fn + `` ` `` | ESC |
| Fn + `;` `.` `,` `/` | ↑ ↓ ← → |
| Fn + `1`..`0` | F1..F10 |

## IMU：BMI270

- I²C 0x69，CHIP_ID 0x24，100 Hz，±4 g；
- 上电必须**先上传 8 KiB 配置文件**（`bmi270_config.bin`，用 `target_add_binary_data` 嵌进固件），否则不出数；
- 摇一摇判定：`|acc| > 700 mg` 进入 900 ms 窗口，窗口内再来一次就触发，之后 900 ms 冷却，避免连击。

## 电源与功放

Cardputer-ADV 的功放使能由 HP_DET / AMP_EN 硬件电路自动完成，固件不需要控制 `pa_pin`（置 -1）。插耳机时扬声器自动静音。
