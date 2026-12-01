# u3la-ai — CH32H417WEU6 无头 AI 引擎

`u3la-ai` 是面向 **CH32H417WEU6 USB 3.0 逻辑分析仪** 设计的纯无头（Headless）底层采集、离线分析与协议解码引擎，完全与 Qt / PulseView GUI 解耦，直接链接已加固的 `libsigrok`（`wch-ch32h417` 与内置 `demo` 驱动）、`libsigrokdecode`（132 个协议解码器）与 `libzip`。

## 架构约束

- **严格 JSON 契约**：所有运行日志统一输出至 `stderr`，`stdout` **仅输出严格合法的 UTF-8 JSON**（任何异常或未插硬件场景均输出 `{"ok":false,"error":"...","message":"..."}`，绝不崩溃）。
- **零外部 JSON 依赖**：内置轻量级纯 C11 JSON 写入器（`json_out.c`），开启 `-std=c11 -Wall -Wextra -Werror`。
- **安全的 `GVariant` 引用管理**：全部 `sr_config_set()` 调用均经由 `u3la_sr_config_set()` 统一 `g_variant_ref_sink` + `g_variant_unref`，彻底杜绝浮动引用 Double-Free。
- **高性能流式处理**：
  - 实时采集与离线分析均采用 XOR 边沿快路径 `(word ^ prev_word) & ch_mask` 配合 `__builtin_ctz`（$O(\text{edges})$ 复杂度）；
  - `.sr` 离线读取通过 `libzip` 流式分块按时间窗切片读取，避免超大文件展开爆内存。
- **WEU6 硬件物理边界保护**：
  - 16 路逻辑通道（`D0..D15`）+ 2 路单通道切换模拟通道（`A0`/`A1`，默认 `adc_ratio = 1.0`，ADC 默认采样率 `10 MHz`）
  - 阈值电压范围 `[1.16, 3.32] V`，按 WEU6 `DAC2` 标定公式 `code = clamp(round((3.4222 - threshold_v) / 0.003009), 33, 751)` 换算下发，且支持回读硬件真实 DAC 码值
  - USB 3.0 推荐持续无溢出上限：16 通道 `162.5 MHz`（`325 MB/s`），8 通道 `200 MHz`（`200 MB/s`）；USB 2.0 16 通道 `20 MHz`、8 通道 `40 MHz`

## 目录结构

```text
u3la-ai/
├── README.md
└── engine/
    ├── CMakeLists.txt
    └── src/
        ├── u3la.h
        ├── json_out.c
        ├── sr_reader.c
        ├── cmd_info.c
        ├── cmd_capture.c
        ├── cmd_discover.c
        ├── cmd_measure.c
        ├── cmd_decode.c
        ├── cmd_slice.c
        └── main.c
```

## CLI 子命令契约（6 大子命令）

### 1. `u3la-engine info [--driver wch-ch32h417|demo] [--conn ch375/0]`
扫描并打开设备，输出设备型号、`connection_id`、USB 协商版本（`2`/`3`）、固件版本、当前阈值 DAC/电压、逻辑/ADC 采样率列表及 WEU6 硬件边界档案。

### 2. `u3la-engine capture --output <path.sr> [选项]`
采集逻辑或模拟波形保存为 `.sr`，输出 QPC 时间锚点、`trust` 溢出/超时可信度信封与通道体检表。
- `--driver wch-ch32h417|demo`、`--mode logic|adc`、`--samplerate <hz|20M|162.5M>`、`--duration-ms <ms>` / `--samples <n>`、`--channels 8|16`、`--threshold-v <1.16..3.32>`、`--trigger <D0:rising|falling|edge|high|low>`、`--pretrigger-pct <0..80>`、`--timeout-ms <ms>`、`--adc-channel 0|1`、`--adc-bits 8|10`、`--adc-ratio <float>`。

### 3. `u3la-engine discover <file.sr> [--start-ms <ms>] [--end-ms <ms>]`
16 通道 FPC 盲测发现引擎：输出每路通道角色推断（`stuck_low`/`stuck_high`/`clock_candidate`/`cs_or_gate_candidate`/`int_or_reset_candidate`/`data_candidate`）、I2C/SPI/UART 协议候选置信度 Top 5 与全局突发因果时间线（`burst_timeline`）。

### 4. `u3la-engine measure <file.sr> [--channels D0,D1] [--start-ms <ms>] [--end-ms <ms>] [--delay D0:rising->D1:falling]`
在指定时间窗内精确测量各通道高/低脉宽、上升沿周期与频率，并支持 `--delay` 通道间边沿延迟统计（`min`/`avg`/`p50`/`max`）。

### 5. `u3la-engine decode <file.sr> --decoder <id> --channels <pin=D0,...> [--options k=v,...] [--start-ms <ms>] [--end-ms <ms>] [--offset <n>] [--limit <n>] [--raw]`
直接调用 `libsigrokdecode` 与 132 个协议解码器离线解码；默认 `--limit 200` 并对 `i2c`（事务聚合）与 `uart`（收发帧聚合）提供防上下文爆炸摘要，传入 `--raw` 可输出分页原始注解。

### 6. `u3la-engine slice <file.sr> --start-ms <ms> --end-ms <ms> [--channels D0,D1,...] [--max-events <n>]`
导出指定时间窗与通道子集的压缩跳变事件流（`initial_levels` + `events`，默认上限 `2000` 条并输出 `truncated` 标志）。
