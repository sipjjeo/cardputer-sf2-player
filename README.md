# Cardputer-ADV SF2 MIDI Player（A 方案）

在 M5Stack Cardputer-ADV（ESP32-S3FN8：8MB Flash / 512KB SRAM / **无 PSRAM**）上，用 **SF2 音色库 + 硬解软合成** 的方式播放 microSD 卡上的 SMF MIDI 文件。

核心思路：把 SF2 整个塞进 Flash 的独立 `soundfile` 分区，运行时 `esp_partition_mmap` 零拷贝把采样区直接交给 `esp_midi` 合成器，**不占 RAM、不走 SD 流式读、不做重采样**。

---

## 1. 效果预览

![UI 预览](docs/ui_preview.png)

240×135 实机分辨率，4× 超采样出图（480×270）。三屏：播放器 / 曲库 / 信息。

---

## 2. 硬件事实（来自原理图与 M5GFX 板级 JSON）

| 项目 | 参数 |
| --- | --- |
| MCU | ESP32-S3FN8，8MB Flash（QIO 80MHz），512KB SRAM，无 PSRAM |
| LCD | ST7789V2，135×240 原生竖屏，portrait 偏移 (52,40)，invert，rotation_offset=1 |
| 背光 | GPIO38（LEDC ch7, freq 256, duty offset 16） |
| LCD SPI | MOSI 35 / SCLK 36 / CS 37 / DC 34 / RST 33 |
| microSD | **SPI 模式**（与 EXT 口复用）：CS 12 / MOSI 14 / MISO 39 / CLK 40 |
| 键盘 | TCA8418 @ I2C 0x34，INT=GPIO11，7×8 矩阵，remap 成 Cardputer 4×14 |
| 内部 I2C | SDA 8 / SCL 9 |
| 音频 Codec | ES8311：CCLK(1)=GPIO9=I2C SCL，CDATA(19)=GPIO8=I2C SDA，**MCLK(2) 悬空** |
| I2S | BCLK 41 / LRCK 43 / DOUT 42 / DIN 46 |
| 功放 | 硬件自动控制（HP_DET / AMP_EN 电路），`pa_pin = -1` |
| RGB LED | GPIO21 |

两个关键结论：

1. **ES8311 没有 MCLK**，必须 `use_mclk = false`，由芯片内部从 BCLK×8 得到 256fs。16bit 立体声时 BCLK=32fs，正好成立，因此 22050Hz 输出可行。
2. **8MB Flash 可以 mmap**，这是 A 方案成立的前提。

---

## 3. 为什么是 A 方案

| 方案 | 结论 |
| --- | --- |
| A. SF2 放 Flash 分区 + mmap 零拷贝 | ✅ 采用。RAM 只放索引，采样数据指针直指 Flash 映射区 |
| B. SD 卡流式读大库 | ❌ 走 SPI SD，随机寻址延迟不可控，实时合成会爆音 |
| C. 外挂 SAM2695 / VS1053 | 可行但另一条路线，需要额外硬件 |

`esp_midi` 组件（`espressif/esp_midi ~1.2.0`）是乐鑫官方预编译库（闭源 `.a`），loader 回调可插拔，其官方 flash loader 就是 `esp_partition_mmap` 后把映射区指针当作样本数据 —— 本工程直接复用这个机制。

其他候选被排除的原因：

- **ESP32-S3 SF2 Sampler**：要求 OPI PSRAM。
- **Marcel Licence esp32_midi_sampler**：要求 PSRAM 使能。

---

## 4. SF2 音色库体检：Roland SCC-1 (scc1t2.sf2)

来源：`https://archive.org/download/free-soundfonts-sf2-2019-04/Roland_SCC-1_scc1t2.sf2.sf2`

| 项目 | 结果 |
| --- | --- |
| 大小 | 3,281,786 B（约 3.28MB） |
| RIFF / sfbk | 正常 |
| 引擎串 | "GS sound set (16 bit)" / "Roland SCC-1" |
| SF2 版本 | 2.1 |
| smpl 区 | 3.0MB，**无 sm24**（纯 16bit） |
| preset / instrument / sample | 235 / 234 / 495（被引用 432） |
| 采样率 | 492 个 **22050Hz**、3 个 24000Hz，全部单声道 |
| bank 分布 | bank0 = GM 128 个；bank128 = 鼓组 9 个；其余 12 个 GS 变体 bank 共 98 个 |
| igen 操作码 | 1331 条链，reverbEffectsSend / sampleID / releaseVolEnv 齐全 |

**结论：完全可用，且是同类里最理想的库。** 采样率几乎全部与目标输出采样率一致（只有 3 个 24kHz 样本需要重采样，合成代价可忽略）；纯 16bit 无 24bit 扩展，解析路径最短；GS 兼容意味着大量老 MIDI 的 bank/program 切换都能对上。

体检工具（不依赖第三方库）：

```powershell
py -3 tools\sf2_inspect.py C:\path\to\scc1t2.sf2 --csv build\scc1_presets.csv
```

---

## 5. 分区表与 Flash 布局

`firmware\partitions.csv`：

| Name | Type | SubType | Offset | Size |
| --- | --- | --- | --- | --- |
| nvs | data | nvs | 0x9000 | 0x6000 |
| phy_init | data | phy | 0xF000 | 0x1000 |
| factory | app | factory | 0x10000 | 0x200000 (2MB) |
| **soundfile** | data | 0x40 | **0x210000** | **0x350000 (3.3MB)** |
| storage | data | fat | 0x560000 | 0x2A0000 (2.6MB) |

---

## 6. 编译

本机只有 Python 3.12，而 IDF 默认找 `idf5.4_py3.13_env`，必须显式指定环境：

```powershell
$env:IDF_TOOLS_PATH='C:\Espressif'
$env:IDF_PYTHON_ENV_PATH='C:\Espressif\python_env\idf5.4_py3.12_env'
cmd /c "call C:\Espressif\frameworks\esp-idf-v5.4.1\export.bat && cd /d <本工程>\firmware && idf.py build"
```

环境：ESP-IDF 5.4.1 / target esp32s3 / 组件 esp_midi 1.2.0、esp_codec_dev 1.6.2、lvgl 9.6.0。

`sdkconfig.defaults` 关键项：

```
CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y        # 8MB QIO 80M
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_240=y
CONFIG_FREERTOS_HZ=1000
CONFIG_ESP32S3_DATA_CACHE_64KB=y
CONFIG_CODEC_ES8311_SUPPORT=y
CONFIG_LV_COLOR_DEPTH_16=y
CONFIG_LV_MEM_SIZE=40960
CONFIG_LV_BUILD_EXAMPLES=n              # 砍掉 LVGL 示例，显著缩短编译
CONFIG_LV_BUILD_DEMOS=n
CONFIG_FATFS_LFN_HEAP=y
```

编译踩过的坑（都已修好，留档避免重犯）：

1. **`spi_flash_mmap.h` 找不到** —— IDF 5.x 里 `esp_partition_mmap()` 已并入 `esp_partition.h`，删掉旧头即可。
2. **`-Werror=format-truncation`** —— `snprintf("%s/%s")` 拼路径被 GCC 判为可能截断，改成手写 `join_path()` 精确判长。
3. **`esp_log()` 未定义** —— 预编译的 `libesp_midi.a` 仍在引用 IDF v3 时代的 `esp_log()` 入口，IDF 5.x 已删除。`app_main.c` 里留了一个空实现顶上，库内部日志会丢，但链接通过、功能不受影响。
4. **LVGL 示例拖慢编译** —— `CONFIG_LV_BUILD_EXAMPLES=n` 后目标数从 1603 降到 1586，首次全量编译仍需约 25 分钟。

---

## 7. 烧录

```powershell
# 1) 生成音色库分区镜像（把 3.28MB 的 sf2 补齐到 3.31MB 分区大小）
py -3 tools\make_bank_image.py C:\path\to\scc1t2.sf2 --out firmware\build\soundfile.bin

# 2) 一次烧全（bootloader + 分区表 + app + 音色库）
esptool.py -p COMx -b 921600 write_flash `
  0x0    firmware\build\bootloader\bootloader.bin `
  0x8000 firmware\build\partition_table\partition-table.bin `
  0x10000 firmware\build\cardputer_sf2_player.bin `
  0x210000 firmware\build\soundfile.bin

# 之后只改代码时
idf.py -p COMx flash
```

实测产物：app `837,888 B`（2MB 应用分区，余量充足），`soundfile.bin` `3,473,408 B`（正好等于分区大小，首 4 字节为 `RIFF`）。
静态 DRAM 占用 180,414 B / 341,760 B（52.8%），运行时堆约 150KB 级别 —— 足够放下 SF2 索引（预估 60–100KB），但**不要**再往静态区加大缓冲。

---

## 8. microSD 卡文件系统

FATFS，Long Filename 堆模式，挂载点 `/sdcard`。开机扫描三个目录：

```
/sdcard/*.mid
/sdcard/midi/*.mid
/sdcard/MIDI/*.mid
```

支持扩展名：`.mid` `.midi` `.smf` `.rmi`（RIFF RMID 也支持）。

曲库按文件名排序，列表滚动浏览，`Enter` 播放，`Del`/`BkSp` 返回。

---

## 9. 按键

| 按键 | 功能 |
| --- | --- |
| `Fn` + `←/→` | 上一首 / 下一首 |
| `Enter` | 播放 / 暂停 |
| `Space` | 停止 |
| `Fn` + `↑/↓` | 音量 +/− |
| `Tab` | 切换 播放器 / 曲库 / 信息 三屏 |
| `Esc` | 返回 |

---

## 10. 代码结构

```
firmware/main/
├── board.c      板级：I2C、背光、ST7789、手写 LVGL 移植、递归互斥锁、SD 挂载
├── audio.c      I2S 22.05k 16bit 立体声 + ES8311 + esp_codec_dev，音量/采样时钟/峰值
├── bank.c       partition mmap + 内存版 fread/fseek + esp_midi_sf_parse + 零拷贝 note_on
├── keypad.c     TCA8418 轮询 8ms + 4×14 键值表 + Fn 组合键
├── player.c     esp_midi_sound_open/load_sf_lib/parse 分块喂数据/process，独立任务
├── smf.c        自写 SMF 解析：VLQ、running status、tempo map、ticks→ms、时间线
├── ui.c         LVGL 三屏 UI、16 通道电平表、示波器、进度条
└── app_main.c   入口与主循环
tools/
├── sf2_inspect.py      SF2 结构体检
├── make_bank_image.py  生成 soundfile.bin + 打印 esptool 命令
└── ui_preview.py       按 ui.c 坐标渲染 240×135 预览图
```

---

## 11. 已知风险与实机调试点

这些是纸面推导无法覆盖、必须上机确认的项：

1. **LCD 方向/镜像/偏移**：当前用 `swap_xy + mirror(1,0) + gap(40,52)`，是推算值。若画面上下颠倒或偏移，改 `board.c` 里 `esp_lcd_panel_*` 组合。
2. **TCA8418 键位映射**：矩阵 7×8 → Cardputer 4×14 的 remap 需要实机逐个按键校验。
3. **ES8311 无 MCLK 下 22.05k 是否锁频**：若出现音调偏移或爆音，先试 `use_mclk=false` + 内部倍频路径，再考虑降到 16kHz。
4. **esp_midi 对多轨 SMF 的处理**：`esp_midi_sound_parse` 是否只吃第一轨需实测，必要时在 `smf.c` 里合并轨道。
5. **索引 RAM 占用**：全量解析的裸估算 166.7KB，实际库内索引应显著更小（60–100KB）。开机日志会打印 `SF2 mounted: ... free heap=`，若余量低于 60KB，用 GM 子集裁剪（只保留 bank0 + bank128，样本约 2.5MB）作为 plan B。
6. **每次播放重新建索引**：当前 `esp_midi_sound_load_sf_lib()` 在每次开播时走完整库加载，日志里的 `iterations` 就是分块次数。若觉得切歌慢，后续可把 handle 常驻、跨曲复用。
7. **音符包络/调制器保真度**：GS 库的 NRPN 与调制器参数 `esp_midi` 是否完整支持，听感上判定。

---

## 12. 实机调试记录（2026-12-10 首次上机）

硬件全部烧录成功（bootloader + 分区表 + app 837,968B + 音色库 3,473,408B，hash 校验通过），串口日志确认：

- `board ready`：I2C / 背光 / ST7789 / 键盘初始化通过
- `audio ready: 22050 Hz / 16 bit / 2 ch`：I2S + ES8311 打开成功（无 MCLK 方案成立）
- `ui ready, heap=204508`：LVGL 跑起来了

两个未通过的点：

1. **SD 挂载失败**：`sdspi_transaction: cmd=52, R1 response: command CRC error` → `sdmmc_card_init failed (0x109)`。cmd52 无响应基本等于“卡没插好/没卡/不是 FAT”，先确认卡况。
2. **SF2 解析失败**：
   - 完整 SCC-1（235 preset / 1331 zone / **19,293 条 generator** / 1332 调制器）→ `ESP_MIDI_ERR_MEM_LACK (-2)`。解析器要给每条 generator 建索引节点，19k 条远超本机 172KB 的最大连续堆。
   - 用 `tools/sf2_slim.py` 裁成 235 preset / 235 zone / 2,127 generator / 166 样本（1.41MB）后，不再内存不足，但返回 `ESP_MIDI_ERR_FAIL (-1)`，卡在 pgen 之后、inst 之前，属于解析器对我重写后的表结构有额外要求，尚未定位。

另外踩到一个坑：预编译 `libesp_midi.a` 里的 `esp_log()` 不是 printf 语义（参数是 level/tag/format/…），照 printf 转发会直接 `Guru Meditation (LoadProhibited)` 重启，只能做空实现。

**结论**：A 方案在无 PSRAM 的 Cardputer-ADV 上，瓶颈不在采样数据（mmap 零拷贝没问题），而在 `esp_midi` 自带的 SF2 索引器——它按 generator 逐条建节点，GS 级别的库必爆内存。

**下一步建议（按代价排序）**：

1. **离线编译索引**：在 PC 上把 SF2 解析成紧凑索引二进制（每 preset 的 zone 表 + 样本描述），放进 flash 分区；固件自己做 `note_on` 查表，完全不调用 `esp_midi` 的解析器。RAM 占用接近 0，可保留全部 235 个音色与力度分层。`tools/sf2_slim.py` 里的解析逻辑可直接复用。
2. 换有 PSRAM 的板子（Cardputer 原版/ESP32-S3-BOX），A 方案原封不动可用。
3. 先用 `esp_midi` 的 wav 表 loader（官方键盘例程那套），放弃 SF2，换成固定音色。

