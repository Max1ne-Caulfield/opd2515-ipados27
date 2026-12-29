# lockwake-fix-1：短按电源键“亮一下又灭”

**状态：** 已被 [lockwake-fix-2](../lockwake-fix-2/README.md) 取代，**不要单独刷入**。只有这一版时，约 9% 的随机操作仍会让屏幕状态错乱。

## 根因

屏幕的亮灭由 iPadOS（SpringBoard）和驱动各记一份状态，两者会变得相反，之后每次短按都会“亮一下又灭”。

- 短按 650 ms 后，驱动的备用灭屏逻辑绕过 SpringBoard 直接关屏。
- 触摸唤醒和电源键几乎同时发生时，驱动会多补发一次电源键，SpringBoard 又被锁上。
- 亮屏后 450 ms 内收到的灭屏请求被直接丢弃，留下“背光亮、画面全黑”。

依据：真机串口日志、v2 内核反汇编，以及用真实驱动源码做的模拟重现。

## 修复

- 备用灭屏默认关闭，启动参数 `lock-fallback=1` 可恢复旧行为。
- 只有 SpringBoard 确实已熄屏，而且亮屏期间没有按过电源键，触摸唤醒才补发电源键。
- 亮屏后收到的灭屏请求改为 1 秒后复查，不再丢弃。

## 文件

- `lockwake-fix-1.patch`：基于 `aaa7fc0` 之后的本地工作树，**不能直接用于 `main`**。合入 v2 源码时有两处上下文需要手工调整，逻辑不变。
- [`../simulator/`](../simulator/)：在电脑上用虚拟时钟运行真实的 `Opd2515InputBridge.cpp` 和 `Opd2515Backlight27.cpp`。

  ```sh
  python3 prep.py <源码的 package 目录> <输出目录>
  cp <源码的 package 目录>/Opd2515Backlight.h <输出目录>/
  g++ -std=c++20 -O1 -w -Iinc -I<输出目录> -o sim_new sim.cpp <输出目录>/ib.cpp <输出目录>/bl.cpp
  python3 sweep.py ./sim_new
  ```

## 编译结果

- `kernel-staged.macho` SHA-256：`9079b545764b1cfa17d5d1bb3abb8458190437aa7e5d4461a438efc749bbc419`
- 和 v2（`59b3cef5…`）相比，各段大小相同，只新增 7 个符号。
- 串口标记：`[btn27] lockwake-fix-1 active, lock-fallback=0`
