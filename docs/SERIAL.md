# 串口控制台

115200 8N1，行式命令，回车执行。固件启动时会打印版本、LCD 参数、守卫带、LVGL 内存与空闲堆。

## 命令

| 命令 | 参数 | 说明 |
| --- | --- | --- |
| `l` | — | 列出曲目（序号 + 文件名） |
| `p` | `<n>` | 播放第 n 首（0 起） |
| `n` / `b` | — | 下一首 / 上一首 |
| `t` | — | 暂停 ↔ 继续 |
| `s` | — | 停止（松所有音、归零位置） |
| `i` | — | 状态行，见下 |
| `+` / `-` | — | 音量 ±10%（0–100） |
| `e` | — | Echo 开/关（懒分配 8 KB） |
| `v` | — | 混响开/关（懒分配 5.8 KB） |
| `x` | — | 变速 100 → 125 → 150 → 175 → 200 → 50 → 75 → 100 循环 |
| `1` `2` `3` | — | 发送 GM / GS / XG Reset（等价于 RESET 页回车） |
| `a` | — | 打印 IMU 原始加速度与摇一摇状态 |
| `k` | — | 下一套皮肤 |
| `g` | — | 下一页 |
| `y` | — | I²C 扫描（0x08–0x77） |
| `d` / `c` | — | 播放内置鼓 loop / 和弦（自检用） |
| `r` | — | 软重启 |

## `i` 状态行

```
cmd: info: heap=34128 voices=3 track=1/43 bank="Florestan Basic GM GS" 3196KB L/R 2092/422 rev=1 echo=1 speed=100 mode=0
```

| 字段 | 含义 |
| --- | --- |
| `heap` | 当前空闲内部堆 |
| `voices` | 活跃复音数（含 release 阶段） |
| `track` | 当前曲目序号 / 总曲目数 |
| `bank` | 音色库名与体积（来自 SF2 `INAM`） |
| `L/R` | 最近一个渲染块的左右峰值（暂停时为 0） |
| `rev` / `echo` | 效果开关 |
| `speed` | 变速百分比 |
| `mode` | bit0 GM、bit1 GS、bit2 XG（收到过对应 Reset 才置位） |

## 典型日志

```
I (501) board: lcd init done: 240x135 (ui 133) swap=1 mirror=1,0 gap=40,52
I (516) board: guard band: rows 132..139 black
I (960) ui: ui ready, heap=68188 lvgl used=52676 (84%) frag=15% free_big=8748
I (961) ui: boot: idle, 43 track(s) queued
I (970) synth: audio ready: 44100 Hz / 16 bit / 2 ch
I (9399) synth: mix 83 us, worst 129 us (budget 2900)
I (9483) board: lvgl: flush_calls=1065 trans_done=1081
```

- `flush_calls` 与 `trans_done` 必须同步增长；只涨前者说明 DMA 回调没回来（会触发 120 ms 兜底）。
- `mix … budget 2900` 是 128 帧块的时间预算，超过就会爆音。

## 自动化验收脚本

仓库不带 GUI 工具，只有一条 pyserial 小脚本就够（示例，非仓库文件）：

```python
# console.py COM8 "r;w8;i;w1;p 0;w3;e;w1;v;w1;i"
import serial, sys, time
port, script = sys.argv[1], sys.argv[2]
s = serial.Serial(port, 115200, timeout=0.2)
end = time.time() + 25
for tok in script.split(';'):
    if tok.startswith('w'):
        time.sleep(float(tok[1:])); continue
    s.write((tok + '\r').encode())
    while time.time() < end:
        line = s.readline()
        if not line: break
        print(line.decode('utf-8', 'replace').rstrip())
```

常用验收序列：

| 目的 | 序列 |
| --- | --- |
| 冷启动 | `r;w8;i` |
| 播放 + 效果 | `p 0;w3;e;w1;v;w1;i` |
| 暂停静音 | `t;w2;i`（`L/R` 应为 `0/0`，`voices` 不变） |
| SysEx 三连 | `1;w1;2;w1;3;w1;i`（`mode` 依次 1 → 3 → 7） |
| 变速 | `x;w3;i`（`speed=125`，`pos` 前进变快） |
