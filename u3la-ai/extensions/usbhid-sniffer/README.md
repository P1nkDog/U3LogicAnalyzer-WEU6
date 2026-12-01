# usbhid-sniffer — 独立 QPC 时间锚点 USB HID 抓包与总线对齐扩展

本目录为 `u3la-ai` 的**完全解耦独立扩展位**，不依赖 `u3la-ai/engine/` 编译，也不耦合 `u3la-ai/mcp/` 运行时。用于在同一台 Windows 主机上使用相同的 `QueryPerformanceCounter`（QPC）单调时钟源，将外部 USB HID 输入报告（如 PS5 DualSense 触摸板 / 8kHz 手柄主板回报）与 CH32H417WEU6 逻辑分析仪采集的板级总线波形（FPC INT / I2C / SPI）进行微秒级端到端延迟对齐。

## 文件说明

- `qpc_anchor_schema.json`：与 `u3la-engine capture` `timing` 字段完全兼容的 QPC 时间锚点与外部 HID 事件 JSON Schema。
- `qpc_align.py`：基于标准库 `ctypes` 调用 `kernel32.QueryPerformanceFrequency` / `QueryPerformanceCounter`（非 Windows 平滑降级至 `time.perf_counter_ns`），提供 `align_hid_to_logic(la_timing, hid_events, logic_events_ms)` 计算每条总线事件到最近后续 HID 报告的端到端延迟统计（`min` / `avg` / `p50` / `max` µs）。
- `hid_sniffer.py`：独立 USB HID 抓包 CLI 骨架，支持 `--mock-test` 无硬件自测与延迟加载 `hidapi` 的实时抓包模式。

## 快速用法

```powershell
# 1. 无硬件自测生成符合 qpc_anchor_schema.json 的 HID 抓包记录
python hid_sniffer.py --mock-test --vid 0x054C --pid 0x0CE6 --duration-ms 20 --output mock_hid.json

# 2. 独立运行 QPC 微秒级对齐自测
python qpc_align.py

# 3. 实时抓包（需额外安装 pip install hidapi）
python hid_sniffer.py --vid 0x054C --pid 0x0CE6 --duration-ms 500 --output live_hid.json
```
