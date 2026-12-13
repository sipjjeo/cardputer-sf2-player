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

## 常见坑

| 现象 | 原因 |
| --- | --- |
| 日志 `sound bank missing` | 只烧了 app，没烧 `0x210000` |
| 全部音色听起来一样 / 都是钢琴 | 库没有 GS bank 变体，program change 后仍落回 bank 0 |
| 鼓组没声音 | 该库把鼓放在 bank 128 但 preset 不完整；换成 `4gmgsmt` 验证 |
| 某个音特别响 / 削顶 | 单 zone 的 `initialAttenuation` 缺失，靠软限幅兜底；可在 `synth.c` 加 3 dB 余量 |
| 换库后开机白屏几秒 | 大库的 `phdr/pbag` 线性扫描，6 MB 约 200 ms，属正常 |
| `bank does not fit` | 库超过 6,225,920 B，用 `sf2_slim.py` 或换库 |
