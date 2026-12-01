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

## 三层解耦架构总览

1. **Layer 1 — 纯 C 无头引擎（`engine/`，`u3la-engine.exe`）**：直接链接 `libsigrok`、`libsigrokdecode`（132 个协议解码器）与 `libzip`，提供 `info` / `capture` / `discover` / `measure` / `decode` / `slice` 六大原子子命令，严格 `stdout` JSON 输出。
2. **Layer 2 — Python MCP Server（`mcp/`，`u3la_mcp`）**：基于标准 MCP stdio 协议封装上述 6 大子命令并扩展为 10 个 AI 友好工具，内置 `.sr` 会话 LRU 缓存、双向通道语义别名解析（如 `D0 <-> TP_SCL`）以及基于 `Pillow` 的高清晰度暗色工程风局部波形 PNG 渲染器（支持叠加解码事务条）。
3. **独立扩展位（`extensions/usbhid-sniffer/`）**：与核心引擎和 MCP 服务完全解耦，共享 Windows `QueryPerformanceCounter`（QPC）单调时钟锚点规范，用于板级总线波形与外部 USB HID 输入报告的微秒级端到端延迟对齐。

## 目录结构

```text
u3la-ai/
├── README.md
├── engine/
│   ├── CMakeLists.txt
│   └── src/
│       ├── u3la.h
│       ├── json_out.c
│       ├── sr_reader.c
│       ├── cmd_info.c
│       ├── cmd_capture.c
│       ├── cmd_discover.c
│       ├── cmd_measure.c
│       ├── cmd_decode.c
│       ├── cmd_slice.c
│       └── main.c
├── mcp/
│   ├── pyproject.toml
│   ├── requirements.txt
│   └── u3la_mcp/
│       ├── __init__.py
│       ├── __main__.py
│       ├── engine_client.py
│       ├── session_store.py
│       ├── waveform_render.py
│       └── server.py
└── extensions/
    └── usbhid-sniffer/
        ├── README.md
        ├── qpc_anchor_schema.json
        ├── qpc_align.py
        └── hid_sniffer.py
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

---

## Layer 2：Python MCP Server（`u3la-ai/mcp/`）

### 已注册 MCP 工具清单（10 个）

| 工具名 | 功能说明 |
| :--- | :--- |
| `la_info` | 查询 CH32H417WEU6（或 `demo`）硬件状态、USB 速度、固件版本与实测阈值 DAC |
| `la_capture` | 采集逻辑/模拟波形落盘至托管 LRU 缓存，分配 `capture_id` 并返回 QPC 锚点与体检表 |
| `la_register_capture` | 注册已有离线 `.sr` 文件并分配 `capture_id`（LRU 淘汰时仅移除索引，不删原文件） |
| `la_list_captures` | 列出当前会话缓存中的全部 `.sr` 记录、托管标志与通道别名 |
| `la_set_aliases` | 为指定会话绑定或更新物理通道语义别名（如 `{"D0": "TP_SCL", "D1": "TP_SDA"}`） |
| `la_discover` | 执行 16 通道 FPC 盲测画像、协议候选打分与突发因果时间线，并自动附加语义别名 |
| `la_measure` | 测量脉宽/周期/频率及通道间边沿延迟（支持直接传入别名，如 `TP_INT:falling->TP_SCL:falling`） |
| `la_decode` | 调用 132 个 `libsigrokdecode` 解码器并支持别名映射（如 `scl=TP_SCL,sda=TP_SDA`） |
| `la_slice` | 导出指定时间窗与通道子集的压缩跳变事件流（支持别名） |
| `la_render_png` | 使用 `Pillow` 渲染高清晰度暗色工程风波形 PNG，支持叠加 I2C/UART/原始解码事务条 |

### MCP 客户端配置示例（Claude Desktop / Cursor / Windsurf / WorkBuddy）

```json
{
  "mcpServers": {
    "u3la-logic-analyzer": {
      "command": "D:\\path\\to\\venv\\Scripts\\python.exe",
      "args": ["-m", "u3la_mcp"],
      "env": {
        "PYTHONPATH": "D:\\project\\逻辑分析仪\\U3LogicAnalyzer-WEU6\\u3la-ai\\mcp",
        "PYTHONDONTWRITEBYTECODE": "1",
        "U3LA_ENGINE_BIN": "D:\\path\\to\\u3la-engine.exe",
        "U3LA_CACHE_DIR": "D:\\path\\to\\u3la_cache"
      }
    }
  }
}
```

---

## 独立扩展位：USB HID QPC 时间对齐（`u3la-ai/extensions/usbhid-sniffer/`）

详见 [extensions/usbhid-sniffer/README.md](extensions/usbhid-sniffer/README.md)。提供与 `u3la-engine capture` `timing` 严格对齐的 `qpc_anchor_schema.json`、`qpc_align.py` 微秒级延迟对齐模块以及独立 `hid_sniffer.py` CLI 骨架（支持 `--mock-test` 无硬件自测）。
