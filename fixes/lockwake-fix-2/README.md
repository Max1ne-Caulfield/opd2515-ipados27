# lockwake-fix-2 + power-fix-2：锁屏和长按电源

**状态：** 已编入 v2 内核，静态检查通过，**尚未在真机验证**。包含并取代 [lockwake-fix-1](../lockwake-fix-1/README.md)。

## 锁屏：fix-1 剩下的三个缺陷

1. 亮灭屏的后台任务没有限制单实例，XNU 允许同一个 `thread_call` 并发执行。第二个实例会抢走唤醒请求。现在同一时间只运行一个。
2. 灭屏后 250 ms 内的唤醒请求被丢弃。现在只在驱动自己灭屏时保留这段等待。
3. 亮屏过程中收到的灭屏请求被丢弃。现在推迟 1 秒复查。

另外修了两处：暗屏时很短的点按不再漏掉；实体电源键按着时不再补发模拟按键。

## 长按电源：弹出关机滑块

本机使用的 iPad17,3 标识没有 Home 键。这类 iPad 长按顶部按钮是 Siri，关机滑块要“音量键 + 顶部按钮”。驱动原来如实上报长按，所以不会出现滑块。

现在单独长按电源键满 600 ms 时，驱动同时上报“电源 + 音量加”。

- 启动参数 `pwr-hold=<毫秒>`，默认 600，范围 300 到 3000；`pwr-hold=0` 恢复旧行为。
- 代价：亮屏时短按锁屏比原来晚约 150 ms，因为要等松手才能判断是短按。
- 暗屏按键和音量组合键不受影响。

## 模拟结果

用 v2 的真实驱动源码在电脑上运行（[`../simulator/`](../simulator/)）：

| 版本 | 随机操作轮数 | 屏幕状态错乱 | 点按失败 | 按键卡住 |
|---|---:|---:|---:|---:|
| v2 + lockwake-fix-1 | 6,000 | 546 | – | – |
| v2 + lockwake-fix-2 + power-fix-2 | 44,000 | 0 | 0 | 0 |

44,000 轮包括默认设置 30,000 轮、无按键中断 6,000 轮、`pwr-hold=0` 8,000 轮。

## 补丁

`lockwake-fix-2.patch` 以“v2 源码 + lockwake-fix-1”为基础，**不能直接用于 `main`**。只改 `package/Opd2515InputBridge.cpp` 和 `package/Opd2515Backlight27.cpp`。

## 编译结果

- `kernel-staged.macho` SHA-256：`92fadb38b12e321c6c07926baa1571df1a689b95f241b481bcb24e92c4f5f6eb`，96,894,976 字节
- 和 v2（`59b3cef5…`）相比，46 个 fileset 条目的各段大小都相同；`com.apple.kernel` 的 `__DATA` 为 1856 KiB，上限 1952 KiB。
- 和 lockwake-fix-1 相比只多 5 个符号：`gScreenWorkRunning`、`gOwnOff`、`gWakeInProgress`、`gPwrHoldMs`、`opd2515_buttons_wake_in_progress`。
- 串口标记：`[btn27] lockwake-fix-2 active, lock-fallback=0` 和 `[btn27] power-fix-2 active, pwr-hold=600 ms`
