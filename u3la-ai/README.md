# u3la-ai — CH32H417WEU6 无头 AI 引擎

`u3la-ai` 是面向 **CH32H417WEU6 USB 3.0 逻辑分析仪** 设计的纯无头（Headless）底层采集与分析引擎，完全与 Qt / PulseView GUI 解耦，直接链接已加固的 `libsigrok`（`wch-ch32h417` 与内置 `demo` 驱动）与 `libsigrokdecode`。

## 架构约束

- **严格 JSON 契约**：所有运行日志统一输出至 `stderr`，`stdout` **仅输出严格合法的 UTF-8 JSON**（任何异常或未插硬件场景均输出 `{"ok":false,"error":"...","message":"..."}`，绝不崩溃）。
- **零外部 JSON 依赖**：内置轻量级纯 C11 JSON 写入器（`json_out.c`），开启 `-std=c11 -Wall -Wextra -Werror`。
- **安全的 `GVariant` 引用管理**：全部 `sr_config_set()` 调用均经由 `u3la_sr_config_set()` 统一 `g_variant_ref_sink` + `g_variant_unref`，彻底杜绝浮动引用 Double-Free。
- **高性能 XOR 边沿流式体检**：逻辑采样回调采用 `(word ^ prev_word) & ch_mask` 配合 `__builtin_ctz` 仅处理发生翻转的通道（$O(\text{edges})$ 复杂度），采集结束统一结算尾段高电平。
- **WEU6 硬件物理边界保护**：
  - 16 路逻辑通道（`D0..D15`）+ 2 路单通道切换模拟通道（`A0`/`A1`，默认 `adc_ratio = 1.0`，ADC 默认采样率 `10 MHz`）
  - 阈值电压范围 `[1.16, 3.32] V`，按 WEU6 `DAC2` 标定公式 `code = clamp(round((3.4222 - threshold_v) / 0.003009), 33, 751)` 换算下发
  - USB 3.0 推荐持续无溢出上限：16 通道 `162.5 MHz`（`325 MB/s`），8 通道 `200 MHz`（`200 MB/s`）；USB 2.0 16 通道 `20 MHz`、8 通道 `40 MHz`
- **物理可信度信封**：采集结束自动查询 `SR_CONF_OVERFLOW_OCCURRED` 并结合触发超时状态生成 `trust.reliability`（`"ok"` / `"compromised"`）与降速/调阈值建议。
- **QPC 高精时间锚点**：采集过程记录 `QueryPerformanceFrequency` / `QueryPerformanceCounter`（`qpc_before_start`、`qpc_first_packet`、`qpc_after_stop`）与 `unix_start_us`，为后续多源抓包时间对齐提供微秒级基准。

## 目录结构

```text
u3la-ai/
├── README.md
└── engine/
    ├── CMakeLists.txt
    └── src/
        ├── u3la.h
        ├── json_out.c
        ├── cmd_info.c
        ├── cmd_capture.c
        └── main.c
```

## MSYS2 MINGW64 外部目录构建（Out-of-Source）

1. 先在仓库外目录构建并安装 `libsigrok` 与 `libsigrokdecode` 到 `<DEPS_PREFIX>`：
   ```bash
   cmake -G Ninja -S U3LogicAnalyzer_pre0v5/U3LogicAnalyzer_pre0v5/libsigrok -B <BUILD_DIR>/libsigrok \
     -DCMAKE_INSTALL_PREFIX=<DEPS_PREFIX> -DCMAKE_BUILD_TYPE=Release -DDISABLE_WERROR=ON -DWIN32=ON
   cmake --build <BUILD_DIR>/libsigrok && cmake --install <BUILD_DIR>/libsigrok

   PKG_CONFIG_PATH=<DEPS_PREFIX>/lib/pkgconfig \
   cmake -G Ninja -S U3LogicAnalyzer_pre0v5/U3LogicAnalyzer_pre0v5/libsigrokdecode -B <BUILD_DIR>/libsigrokdecode \
     -DCMAKE_INSTALL_PREFIX=<DEPS_PREFIX> -DCMAKE_BUILD_TYPE=Release -DDISABLE_WERROR=ON -DWIN32=ON
   cmake --build <BUILD_DIR>/libsigrokdecode && cmake --install <BUILD_DIR>/libsigrokdecode
   ```

2. 构建 `u3la-engine`：
   ```bash
   cmake -G Ninja -S u3la-ai/engine -B <BUILD_DIR>/engine \
     -DCMAKE_BUILD_TYPE=Release -DU3LA_DEPS_PREFIX=<DEPS_PREFIX>
   cmake --build <BUILD_DIR>/engine
   ```

## CLI 子命令契约

### 1. `u3la-engine info [--driver wch-ch32h417|demo] [--conn ch375/0]`
扫描并打开指定驱动设备（默认 `wch-ch32h417`，可选 `--driver demo` 用于无硬件端到端自测），输出设备型号、`connection_id`、USB 协商版本（`2`/`3`）、固件版本、逻辑/ADC 采样率列表及 WEU6 硬件边界档案。未连接设备时返回退出码 `1` 并输出 `{"ok":false,"error":"NO_DEVICE","message":"..."}`。

### 2. `u3la-engine capture --output <path.sr> [选项]`
主要参数：
- `--driver wch-ch32h417|demo`（默认 `wch-ch32h417`）
- `--mode logic|adc`（默认 `logic`；`--mode adc` 与数字 `--trigger` 互斥，组合使用将返回 `INVALID_ARG`）
- `--samplerate <hz|20M|162.5M|400k>`（逻辑模式默认 `20M`，ADC 模式默认 `10M`）
- `--duration-ms <ms>` 或 `--samples <n>`（默认 `100 ms`）
- `--channels 8|16`（默认 `16`）
- `--threshold-v <1.16..3.32>`（可选，仅 WCH 驱动）
- `--trigger <D0:rising|falling|edge|high|low>`（可选，支持逗号分隔多条件，仅 `--mode logic`）
- `--pretrigger-pct <0..80>`（默认 `10`）
- `--timeout-ms <ms>`（默认 `3000`）
- `--adc-channel 0|1`、`--adc-bits 8|10`、`--adc-ratio <float>`

输出 JSON 包含：`timing`（QPC 时间锚点）、`trust`（硬件溢出/触发超时可信度信封）、`channel_stats`（16 路 XOR 边沿流式翻转/占空比/最短脉宽/估算频率/活跃态体检表）或 `analog_stats`（min/max/avg/rms）。
