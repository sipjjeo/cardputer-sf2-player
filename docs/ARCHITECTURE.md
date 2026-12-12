# 架构

## 数据流

```
microSD (FAT32, SPI)
   │  .mid
   ▼
smf_stream.c ── 读 2–4 KB 块，format 1 多轨 k 路归并成一条格式 0 事件流
   │
   ▼
player.c ── 按 tempo/tick 调度事件（note on/off、CC、program、pitch bend、SysEx）
   │             ▲ s_speed 只缩放 tick 时钟，不改音高
   ▼
synth.c ── 32 复音分配、包络、4 点 Hermite 重采样、等功率 pan、软限幅
   │            ▲ 采样指针来自 bank.c 的 mmap 地址，直接读 Flash
   ▼
audio.c ── I²S DMA + ES8311（44.1 kHz / 16 bit / 立体声）
```

## 任务划分

| 任务 | 核心 | 优先级 | 职责 |
| --- | --- | --- | --- |
| `synth` | 1 | 5 | 128 帧一块（2.9 ms）渲染并 `audio_write`，忙等 I²S 排空 |
| `lvgl` | 0 | 3 | `lv_timer_handler()` + 刷屏同步（120 ms 超时兜底） |
| `cmd` | 0 | 2 | 串口行式控制台 |
| `keypad` | 0 | 4 | TCA8418 中断 + 扫描，回调进 `ui_handle_key` |

UI 与合成器共享状态全部走 `board_lvgl_lock()`，`ui.c` 里读电平/复音数都是短临界区。

## 内存预算（无 PSRAM，512 KB SRAM）

| 项 | 占用 |
| --- | --- |
| LVGL 堆（6 页对象一次建好） | 52,676 / 69,632 B（84%） |
| LVGL 双缓冲 | 2 × 240 × 32 × 2 = 30,720 B（静态） |
| 合成器累加器 + 输出块 | 128×4×2 + 128×2×2 ≈ 1.5 KB |
| 混响（懒分配） | 2,988 样本 ≈ 5.8 KB |
| Echo（懒分配） | 4,096 样本 ≈ 8 KB |
| SMF 流缓冲 | 4 KB × 2 |
| 播放时空闲堆 | ≈ 34 KB（双效果开启） |

关键取舍：SF2 的 `smpl` 区**不进 RAM**，`bank.c` 只建索引（preset → instrument zone → sample header），采样指针直接指向 `esp_partition_mmap` 的地址。

## SF2 索引

`bank.c` 自己解析 RIFF 的 `phdr / pbag / pgen / inst / ibag / igen / shdr / smpl` 八个 chunk：

- preset 层：`bank` + `program` → preset zone → instrument
- instrument 层：key range / velocity range → `shdr` 采样
- generator 只认识必要的十几个（`keyRange`、`velRange`、`sampleID`、`rootKey`、`fineTune`、`coarseTune`、`pan`、`sampleModes`、`overridingRootKey`、`initialAttenuation`），其余忽略

这样 19k generator 的 GS 库也不会有额外分配，查找是纯数组遍历。

## 合成器

- **插值**：4 点 Hermite（Catmull-Rom 系数固定点），相位 Q32，步进由 `note - root + tune` 算出。
- **包络**：线性 attack 6 ms → decay 到 72% 350 ms → sustain → release 90 ms；松键后 voice 进入 `releasing`，到 0 才回收。
- **力度**：velocity 同时决定幅度和**亮度**（一阶低通系数随力度变化），弱音更闷。
- **pan**：等功率（cos/sin 近似表），再叠加 SF2 instrument 的 pan。
- **限幅**：先求和，再用软拐点压到 ±30000，留 6 dB 余量，避免 32 复音时削顶。
- **冻结式暂停**：`synth_set_freeze(true)` 先把输出 4 ms 淡到 0 并清零 L/R 电平，然后**不再推进**采样位置与包络；恢复时从原位置继续，所以暂停再播不会有"音头重来"或"漏音"。

## FX 链

插在限幅器**之前**，只在 `s_echo_on || s_rev_on` 且块内有信号时执行：

- **REVERB**：4 个并联梳状延迟（557 / 593 / 641 / 677 样本，反馈 82%，一阶阻尼）→ 2 级 Schroeder 全通（227 / 293）→ 与干声按 26% 混合。
- **ECHO**：4,096 样本（44.1 kHz ≈ 93 ms）单声道延迟，反馈 34%，湿比 32%。
- 两者都是**懒分配**：打开时才 `heap_caps_malloc`，关闭立刻 `free`，所以不开效果不占堆。

## 显示链路

```
LVGL (240×133) → lvgl_flush_cb → esp_lcd_panel_draw_bitmap → SPI DMA（队列深度 10）
                                          └ on_color_trans_done → lv_display_flush_ready()
```

要点：

1. **必须等 DMA 完成再释放 LVGL 缓冲**。早期版本在 `draw_bitmap` 后立即 `flush_ready`，LVGL 会在传输途中复用同一块 buffer，底部高频刷新区出现撕裂噪带。
2. **可视区比 135 行多 1–2 行**。`LV_V_RES = 133`，初始化时把 132–139 行刷黑（`lcd_guard_band`），窗外行永远恒黑，不再显示上电残留。
3. **st7789 驱动的 gap 是"逻辑窗口偏移"**：`draw_bitmap` 只做 `x_start += x_gap; y_start += y_gap;` 再发 CASET/RASET，`swap_xy` 只改 MADCTL，不在软件里交换坐标。所以 `GAP_X=40 / GAP_Y=52` 直接决定窗口在 GRAM 里的位置。

## 启动顺序

```
nvs → board_init（SPI/I²C/LCD/LVGL/SD/背光）→ audio → bank → player
     → keypad → ui → imu → cmd
```

`ui_init()` 结尾**不自动播放**：有曲目时只把选中项置 0、显示曲名与 `00:00`，等用户按 ENTER（或串口 `p 0`）。
