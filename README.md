# 智能密码锁（STM32F103C8 + uC/OS-II）

微机原理与接口技术课程设计 · 独立完成 · 无实物，基于 Keil 仿真 + Proteus 联合仿真验证

基于 STM32F103C8 的电子密码锁：独立按键输入，LCD1602 显示，继电器（LED 模拟）开锁，有源蜂鸣器提示与报警；按键扫描与显示/逻辑分为两个 uC/OS-II 任务，经消息队列传递键值。

## 功能

- **密码开锁**：4 位密码（默认 `1234`），实时后缀匹配，支持“虚位密码”（输入流中包含连续正确密码即可开锁）
- **修改密码**：`#` 键进入，先验证旧密码，再输入新密码并确认；`*` 键为后退删除
- **掉电保存**：密码写入 STM32 内部 Flash 末页（`0x0800FC00`），复位后仍然有效
- **防暴力破解**：2 分钟窗口内累计 3 次密码错误 → 锁定 2 分钟并蜂鸣器报警，期间忽略按键与遥控输入，到期自动解锁
- **一键恢复**：重置键恢复默认密码 `1234`
- **遥控模拟**：Proteus 中没有红外接收头，用 Virtual Terminal 经 USART1 发送字符模拟遥控器，映射为同一套键值入队

## 硬件资源分配（Proteus 仿真）

| 模块 | 引脚 / 外设 | 说明 |
| --- | --- | --- |
| 主控 | STM32F103C8 | 72 MHz，标准外设库 + uC/OS-II |
| LCD1602 | D0–D7 → PA0–PA7，RS → PB0，EN → PB1，RW 接地 | 8 位并行，输入时仅显示 `*` 掩码 |
| 按键 ×14 | PB2–PB12：数字 1–9、0、后退；PB13：确认；PB14：修改密码；PA14：重置 | 上拉输入，低电平有效，软件消抖 |
| 蜂鸣器 | PA15 | 提示音 / 报警 |
| 开锁指示（继电器） | PB15 | 高电平开锁，LED 模拟电磁锁 |
| 遥控模拟 | USART1：PA9 TX / PA10 RX，9600 bps | 虚拟终端发 `0-9`、`*`、`#`、`OK` |

## 软件结构

- `main()`：GPIO → LCD → USART1 → 从 Flash 读密码（失败用默认 `1234`）→ SysTick → `OSInit()` → 创建消息队列 `Key_Queue`（长度 10）→ 创建 `Task_Key`（优先级 5）和 `Task_LCD`（优先级 6）→ `OSStart()`
- `Task_Key`：每 20 ms 扫描一轮按键，`OSTimeDly(10/20)` 消抖并等待松手（等待期间让出 CPU），通过 `OSQPost()` 发送键值
- `Task_LCD`：`OSQPend()` 阻塞等待键值（不占 CPU），按 `sys_mode` 状态机处理：1 开锁 / 2 验证旧密码 / 3 输入新密码；负责 LCD 刷新、Flash 保存、错误计数与锁定
- `USART1_IRQHandler`：中断中把虚拟终端字符映射为键值并直接入队；`OK` 两字符顺序拼成确认键
- 锁定计时用 `OSTime` 系统节拍：`WINDOW_TIME_TICKS = LOCK_TIME_TICKS = 12000`

## 目录结构

```
firmware/
  code.uvprojx          Keil MDK 工程（Target: STM32F103C8）
  main.c                主程序（UTF-8 编码；GBK 注释已转码，仅保留最终版本，删除了文件尾部的历史草稿）
  App/
    includes.h          总头文件（引入 ucos_ii.h）
    os_cfg.h            uC/OS-II 裁剪配置
    app_cfg.h           任务优先级/堆栈等配置
    app_hooks.c         uC/OS-II 钩子函数
    stm32f10x_it.c/.h   异常与中断服务入口
simulation/
  smart_lock_sim.pdsprj Proteus 8 仿真工程（STM32F103C8 + LCD1602 + 按键 + 蜂鸣器 + 继电器 + 虚拟终端）
```

## 运行方式

1. 安装 Keil MDK5，并安装 STM32F10x 器件支持包（工程使用 RTE 的 CMSIS 与 StdPeriph 组件）。
2. 准备 uC/OS-II V2.91 源码：**Micrium 的 uC/OS-II 内核与移植文件受版权保护，未随仓库分发**。请在 `firmware/` 下新建 `uCOS-II/`，放入 `Source/`（`os_core.c`、`os_q.c`、`os_task.c`、`os_time.c` 等）和 `Ports/`（`os_cpu.h`、`os_cpu_a.asm`、`os_cpu_c.c`、`os_dbg.c`）；本仓库 `App/` 已包含适配好的 `os_cfg.h`、`app_cfg.h`、`includes.h`、`app_hooks.c`。
3. 打开 `firmware/code.uvprojx` 编译，生成 `.hex` / `.axf`。
4. 用 Proteus 8 打开 `simulation/smart_lock_sim.pdsprj`，双击 STM32 模型载入刚生成的 `.hex`，运行仿真。
5. 操作：点击按键输入密码；在 Virtual Terminal 窗口输入 `0-9` 相当于遥控数字键，`*` 后退，`#` 修改密码，输入 `OK` 相当于确认键。

## 设计要点与踩过的坑

- **按键消抖与松手等待**：按下后 `OSTimeDly(10~20)` 再确认，发送键值前循环等待全部按键释放并 `OSTimeDly(20)` 让出 CPU，避免一次按压重复入队、也不阻塞低优先级任务。
- **任务间只靠消息队列通信**：`Task_Key` 与串口中断都只负责 `OSQPost`，显示和逻辑集中在 `Task_LCD`，不用全局键值变量，避免竞争。
- **长延时必须用 `OSTimeDly`**：`Delay_us` 的 for 循环只用于微秒级短延时；锁定 2 分钟这类长延时不占用 CPU。
- **掉电保存**：`Save_Password_To_Flash` / `Load_Password_From_Flash` 直接操作内部 Flash 末页，复位后读回验证过。
- **仿真边界**：硬件验证全部在 Proteus 联合仿真中完成，没有焊接实物；真实红外接收头（VS1838 + EXTI 解码）只写在课程设计说明书里，本工程实际实现的是虚拟终端串口模拟。

> 课程设计说明书原文不随仓库公开。