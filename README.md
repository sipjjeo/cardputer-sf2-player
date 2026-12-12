# Cardputer-ADV SF2 MIDI Player — v0.7 发布包

一块 M5Stack Cardputer-ADV（ESP32-S3FN8，8 MB Flash / 512 KB SRAM / 无 PSRAM），加上这个包，就是一台能放 SoundFont 的硬件 MIDI 播放器。

```
换库烧录工具.exe          双击用（6 MB 分区版）
换库烧录工具_6MB.exe      同上，横幅标注 6MB 分区，二者同一构建
flash_app.bat             烧固件（可拖参数：flash_app.bat COM8）
firmware\                 app / bootloader / 分区表
sf2\                      10 个可直接用的音色库
docs\                     架构、硬件、串口、UI、音色库文档
SHA256SUMS.txt            全部文件的校验和
```

## 一、三步跑起来

**1. 烧固件**

```bat
flash_app.bat COM8
```

需要电脑上有 `python` + `esptool`（装 ESP-IDF 或 `pip install esptool` 都行）。没有 Python 就用官方 Flash Download Tool 按下面的地址烧：

| 文件 | 地址 |
| --- | --- |
| `firmware\bootloader.bin` | `0x0` |
| `firmware\partition-table.bin` | `0x8000` |
| `firmware\cardputer_sf2_player.bin` | `0x10000` |

**2. 烧音色库**

把 `sf2\` 里任意一个 `.sf2` 放到 **exe 同级**（工具会自动找 `.\sf2\`、`.\`、`..\sf2\`），双击 `换库烧录工具_6MB.exe`，选库、选串口，回车。

工具会：读 SF2 → 补齐成 6,225,920 B 的分区镜像 → `write_flash 0x210000`。

> 只换库不用重烧固件，10 秒完成。分区是独立的 `soundfile`。

**3. 放 MIDI**

SD 卡 FAT32，`.mid` 丢根目录或 `midi\` 子目录，插卡上电。

固件**开机不自动播放**：屏幕显示第一首曲名与 `00:00`，按 `ENTER` 才开始。

## 二、操作

| 按键 | 作用 |
| --- | --- |
| `ENTER` | 播放选中曲目 |
| `SPC` | 暂停 / 继续（冻结式，位置与包络原样保留） |
| `TAB` | 下一页，六页循环 |
| `ESC` | 回播放页 |
| `↑ ↓` | 选曲目 / 菜单项 |
| `← →` | 调参数（速度、FX） |
| `1` `2` `3` | 直接发 GM / GS / XG Reset |
| 摇一摇 | 换皮肤（4 套） |

六页：**PLAYER**（16 通道电平 + 示波器 + 进度）、**SYSTEM**（采样率/堆/复音/库信息）、**SYSEX LOG**、**SYSEX RESET**（GM/GS/XG 三张卡）、**PLAY FX**（混响 / Echo / 变速）、**LIBRARY**。

## 三、这个包里的音色库

| 文件 | 体积 | 特点 |
| --- | --- | --- |
| `TimGM6mb.sf2` | 5.69 MB | 最接近默认 GM 的一套，钢琴/弦乐均衡，**推荐先用这个** |
| `4gmgsmt.sf2` | 3.98 MB | GS 味更足，鼓组好，体积友好 |
| `GM_Roland.sf2` | 3.21 MB | Roland SC 系列风格 |
| `SC-55 Deemster [GZDoom].sf2` | 3.13 MB | SC-55 复刻，游戏 MIDI 对味 |
| `Eternal Hydrogen II - 3MGMGS.sf2` | 3.13 MB | 3 MB 级 GM/GS，空间省一半 |
| `SCC1_Florestan_Basic_GM_GS.sf2` | 3.12 MB | SCC-1 基础集，GS 味道正 |
| `Microsoft GS Wavetable Synth.sf2` | 3.06 MB | Windows 自带软波表采样 |
| `2MBGMGSMT.sf2` | 1.99 MB | 2 MB 极限小 |
| `2mb_gmgs.sf2` | 1.98 MB | 同上，另一份 |
| `Gervill.sf2` | 1.79 MB | Java 软音源，最小 |

全部 ≤ 6,225,920 B，都能直接烧。**音色库版权归各自作者**，这里只做本地收集，请勿二次分发；正式使用请到原始发布页确认授权。

## 四、串口（115200）

```
l        列曲目          p <n>   播第 n 首（0 起）
n / b    下/上一首        t       暂停      s       停止
i        状态（heap/复音/库/电平/rev/echo/speed/mode）
e        Echo 开关        v       混响开关   x       变速
1/2/3    GM/GS/XG Reset   k       换皮肤     g       翻页
r        重启            y       I2C 扫描
```

启动日志会打印 `lcd init done: 240x135 (ui 133)`、`guard band: rows 132..139 black`、`ui ready, heap=… lvgl used=…`，可用来确认固件与屏幕守卫带正常。

## 五、已知限制

- SysEx 单条 ≤ 32 字节；不支持 RPN/NRPN、GS patch 编辑、合唱。
- 曲中 tempo 变化不跟随（只认文件头 BPM）。
- 变速只改时钟（50–200%），不重采样，音高不变。
- 混响 / Echo 默认关闭，需在 PLAY FX 页或串口 `e` / `v` 打开（打开会占 5.8 KB / 8 KB 堆）。
- 屏幕最底保留 2 px 黑边：玻璃比 135 行窗口多露 1–2 行，那几行是上电残留，固件直接把 132–139 行刷黑做了守卫带。

## 六、源码

完整工程（含 CI、工具链、逐页 UI 文档）在仓库根目录，`docs\` 里是同一套文档的副本。要改固件请用仓库而不是这个发布包。
