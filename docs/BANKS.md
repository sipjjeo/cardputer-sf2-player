# 音色库（SF2）

## 硬约束

| 项目 | 值 |
| --- | --- |
| 分区 | `soundfile` @ `0x210000`，长 `0x5F0000` = **6,225,920 B** |
| 镜像 | 必须**正好** 6,225,920 B（不足部分用 `0xFF` 填充） |
| 采样格式 | 只支持 16 bit PCM（`smpl`）；24 bit / 压缩格式直接跳过 |
| 复音 | 32；一个 note on 只取**一个** zone（不做多层叠加） |
| 不支持 | modulator 矩阵、LFO、filter、chorus / reverb 的 SF2 内建单元 |

所以"能放进去"和"放进去好听"是两件事：GS 大库通常 4–8 MB，压进 6 MB 后要么瘦身（丢 zone/层），要么换小库。

## 实测过的库

| 库 | 体积 | 结果 |
| --- | --- | --- |
| `TimGM6mb.sf2` | 5,969,788 B | ✅ 塞得进，GM 128 音色 + 鼓组齐全，推荐默认 |
| `4gmgsmt.sf2` | 4,174,814 B | ✅ GM/GS，鼓组比 TimGM6mb 好，体积友好 |
| `2mb_gmgs.sf2` | 2,072,368 B | ✅ 极限小，钢琴/弦乐明显发干 |
| `SCC1_Florestan_Basic_GM_GS.sf2` | 3.2 MB | ✅ 本机长期在用，GS 味道最正 |
| `Roland SCC-1 (scc1t2.sf2)` | 6,391,238 B | ❌ 超上限 165 KB，且 19,293 个 generator |
| `WeedsGM3.sf2` | 54.9 MB | ❌ 差一个数量级 |

> SCC-1 的 165 KB 差距**不是**对齐能解决的：`smpl` 必须 46 字节对齐，且 `RIFF` 长度字段决定了文件末尾不能随意裁。用 `sf2_slim.py --keep-zones 1` 可以砍到 4 MB 左右，但会明显损失层次（多 zone 的力度分层被压平）。

## 制镜像

```bash
python tools/make_bank_image.py sf2/TimGM6mb.sf2 --out build/soundfile.bin
# file      : 5969788 bytes (RIFF says ...)
# partition : 6225920 bytes (5.94 MB)
# flash with:
#   esptool.py -p COMx -b 921600 write_flash 0x210000 build/soundfile.bin
```

烧写（app 与库是两个分区，可分开更新）：

```bash
esptool.py -p COM8 -b 921600 write_flash \
    0x8000  build/partition_table/partition-table.bin \
    0x10000 build/cardputer_sf2_player.bin \
    0x210000 build/soundfile.bin
```

只想换库时，**不要**碰 `0x10000`，只写 `0x210000` 即可，10 秒左右完成。

## 换库烧录工具（Windows，无需 Python）

`banktool/` 是一个 300 行的 C# 单文件工具，用 `csc.exe` 编译成 15 KB 的 exe：

```powershell
cd banktool
powershell -ExecutionPolicy Bypass -File build.ps1
```

用法：

1. 把 `.sf2` 放进 exe 同级的 `sf2\`（不存在会自动往上找 `..\sf2`、exe 目录本身）；
2. 双击 exe，按提示选库、选串口；
3. 它会自己生成 6,225,920 B 镜像并调 `esptool` 写 `0x210000`。

命令行：

```text
换库烧录工具_6MB.exe --list                 # 列出找到的库
换库烧录工具_6MB.exe 4gmgsmt.sf2 --no-flash -o t.bin   # 只生成镜像
换库烧录工具_6MB.exe --quiet-exit           # 出错直接退出，不等人按回车（CI 用）
```

> 早期版本在 `sf2\` 为空时会"闪退"：其实是打印"没找到 .sf2"后 `return 2`，双击的窗口一闪就关。现在会停住等回车，并打印三个可放库的位置。

## 外挂音色库（v0.8，TF 卡）

固件除了 flash 分区里那一个库，还支持直接从 TF 卡加载 `.sf2`，运行时切换。

### 怎么用

1. 把 `.sf2` 放到卡上任意一个目录（推荐专用的 `/sf2/`）：
   - `/sdcard/sf2/` ← 首选，专用的库目录
   - `/sdcard/midi/` ← 兼容：库和曲子放一起
   - `/sdcard/` ← 卡根目录也认
2. 开机后在 **第 6 页 SOUNDFONT**（`Fn+←/→` 或 `Tab` 翻页）里会列出卡上找到的所有库；
3. `↑/↓` 选择，**`ENT` 加载**；`ESC` 回到播放页。

加载后这个库优先于 flash 里的内置库；某个音符在它里面找不到时，会自动回落到内置库。

### 和 flash 换库的区别

| | flash 换库（换库烧录工具） | TF 卡外挂 |
| --- | --- | --- |
| 需要烧录 | 是（只写 `0x210000`） | 否 |
| 切换速度 | 断电重烧，约 10 秒 | 按一下 `ENT`，立即生效 |
| 可用库数量 | 1 个 | 卡上有几个都行，最多列 8 个 |
| 库体积上限 | 6,225,920 B | 64 MB 以内都行（只有索引进 RAM） |
| 采样来源 | flash，mmap 零拷贝 | TF 卡，播放时按需读取 |

### 内存与性能

外挂库只把**索引**放进 RAM（presets / zones / instruments / sample headers，约 45 KB），
采样数据留在卡上，播放时按需读进一个共享缓冲池：

- 池上限 72 KB，约可缓存十几个采样；
- 同一个采样被多个声部同时用到时**只读一份**（引用计数）；
- 单个采样超过 72 KB 的库无法缓存，这类库请用 flash 换库方式。

采样读取发生在 MIDI 任务里（优先级 6），不在混音任务（优先级 5）里，
所以即使卡读得慢也不会让 I2S 欠载——最坏的情况是音符起音稍晚一点。

### 注意

- 切库会立刻停掉当前播放并静音正在响的音符（避免指针指向已释放的缓冲）。
- 外挂库**不占用** flash 分区，内置库始终保留，随时可以切回去。
- `FluidR3_GS.sf2` 缺 GM bank0，挂在卡上也一样会让标准 GM 曲子静音，不建议用。


### 用自己找的大库（v0.8.1 修复）

外挂库支持**任意大小的 .sf2**（实测到 275 MB），不限于发布包里那 20 个：
索引时只把「采样头/预设/Zone」读进 RAM，采样数据仍在卡上按需读取。
早年版本加载第三方大库会 `LOAD FAIL`，原因是堆碎片化和栈溢出，现已修复：

- 生成器表用 2 KB 滑动窗口读取，不再一次性申请 100~200 KB 连续内存；
- Zone 数组按「堆当前能给出的最大连续块」定量分配，不再按上限硬申请；
- 加载在独立的高栈任务里跑（3 KB 的按键任务栈会溢出）；
- 加载前等 MIDI 播放任务真正停止，避免两条任务同时读 SD 卡。

大库**首次加载约几秒**（要建索引），属正常；加载后播放与其他库无异。
若某个库仍失败，屏幕会显示具体原因（`BAD FORMAT` / `NO RAM` / `NO FILE` / `TOO BIG`），
串口 `i` 之后用 `B` 命令可打印精确错误。

### 稳定性说明（v0.8 修复）

外挂库上线初期出现过"翻页/切歌就重启"，已定位并修复：

- **翻到 SOUNDFONT 页重启**：早期实现在 UI 刷新时同步扫描 TF 卡目录，
  FATFS 的目录遍历与正在播放的 MIDI 读文件在 SD SPI 总线上竞争，触发 CPU panic。
  现改为**开机时扫描一次并缓存**，UI 只显示缓存列表。开机后再插卡不会被识别，
  需要重启一次才能看到新拷入的库。
- **快速连续切歌偶发重启**：mixer 任务被高优先级 MIDI 解析抢占时会让 I2S DMA 欠载，
  进而触发 TX 中断竞态。已把 I2S DMA 队列从 6 加深到 12 个描述符（约 70ms 音频）。

## 常见坑

| 现象 | 原因 |
| --- | --- |
| 日志 `sound bank missing` | 只烧了 app，没烧 `0x210000` |
| 全部音色听起来一样 / 都是钢琴 | 库没有 GS bank 变体，program change 后仍落回 bank 0 |
| 鼓组没声音 | 该库把鼓放在 bank 128 但 preset 不完整；换成 `4gmgsmt` 验证 |
| 某个音特别响 / 削顶 | 单 zone 的 `initialAttenuation` 缺失，靠软限幅兜底；可在 `synth.c` 加 3 dB 余量 |
| 换库后开机白屏几秒 | 大库的 `phdr/pbag` 线性扫描，6 MB 约 200 ms，属正常 |
| `bank does not fit` | 库超过 6,225,920 B，用 `sf2_slim.py` 或换库 |
