# U3LogicAnalyzer-WEU6

[中文](#中文说明) | [English](#english)

---

## 中文说明

### 1. 项目简介与硬件来源

**U3LogicAnalyzer-WEU6** 是面向 **CH32H417WEU6（QFN68 封装）USB 3.0 逻辑分析仪 & 双通道示波器** 的全栈开源软硬件仓库，基于开源 **Q2H2 CH32H417 v2.0** 移植并深度加固，完整包含：

- **双核嵌入式固件（`firmware/`）**：IAP 引导固件（`fw-iap-v0.2.0`）与并发加固版 APP 主程序（`fw-app-v0.2.2`）
- **Windows 图形上位机（`U3LogicAnalyzer_pre0v5/`）**：基于 `libsigrok` + `libsigrokdecode` + `PulseView` 深度修复与打包的 `LogicAnalyzer`（`host-v0.5.1`，提供 `.exe` 安装包与绿色便携 `.zip`）
- **无头 AI 引擎与 MCP Server（`u3la-ai/`）**：纯 C11 无头采集/离线分析/132 协议解码引擎 `u3la-engine` + 标准 Python MCP Server `u3la-mcp`（含高清晰度波形 PNG 渲染器）+ 独立 Windows QPC USB HID 时间对齐扩展（`ai-v0.1.0`）
- **硬件工程文件**：PCB 制板 Gerber 与嘉立创 EDA 工程

#### 上游与适配硬件参考
- **源头上游硬件工程（CH32H417QEU6 原版）**：[立创开源硬件平台 - q2h2/project_bszkxrnf](https://oshwhub.com/q2h2/project_bszkxrnf)
- **本仓库适配硬件工程（CH32H417WEU6 硬件版）**：[立创开源硬件平台 - xljxlj/project_zlwgwauv](https://oshwhub.com/xljxlj/project_zlwgwauv)

#### 当前版本矩阵（`v0.5.1`）

| 组件 | 标签 / 版本 | 目录 | 说明 |
| :--- | :--- | :--- | :--- |
| **综合发布版本** | `v0.5.1` | 仓库根 | 包含以下全部组件源码与预编译 Release 附件 |
| **APP 主程序固件** | `fw-app-v0.2.2` | `firmware/CH32H417_Logic_Analyzer_APP/` | 并发安全加固 + USB 3.0 BOS/停机清链热修（合并包 `134,448` B） |
| **IAP 引导固件** | `fw-iap-v0.2.0` | `firmware/CH32H417_Logic_Analyzer_IAP/` | 首次烧录用引导程序（未改动，已有 `v0.2.0` 无需重刷） |
| **Windows 图形上位机** | `host-v0.5.1` | `U3LogicAnalyzer_pre0v5/` | 驱动越界/软触发/停机竞态/阈值回读/URB 时序全量修复 |
| **无头 AI 引擎 & MCP** | `ai-v0.1.0` | `u3la-ai/` | `u3la-engine` 6 大子命令 + `u3la-mcp` 10 工具 + QPC 扩展 |

---

### 2. 快速上手：固件烧录与上位机安装

> 💡 **懒人直装**：如果你不需要自行编译源码，可直接前往本仓库 **GitHub Releases** 下载最新预编译的 IAP/APP 固件 `.bin`、Windows 图形上位机安装包（`.exe`）或绿色便携包（`.zip`），以及无头 AI 引擎便携包。

#### Step 1：首次烧录 IAP 引导固件（仅新板需要一次）
1. 若从源码编译：用 **MounRiver Studio（MRS）**（[mounriver.com](http://www.mounriver.com/)）打开 `firmware/CH32H417_Logic_Analyzer_IAP/CH32H417_IAP.wvsln`，编译生成 `V3F/obj/CH32H417_IAP_V3F.bin`（或直接使用 Release 中的 `CH32H417_IAP_V3F_v0.2.0.bin`）。
   > 💡 若编译提示 `No rule to make target`，右键工程选择 **Clean** 后重新编译即可。
2. 在 MRS 顶部菜单打开 **Tools → WCH-LinkUtility**，使用 **WCH-LinkE** 连接板载 SWD 接口（`SWCLK`、`SWDIO`、`GND`），将 IAP 固件下载到起始地址 `0x08000000`。
   > 💡 **备选 ISP 方式**：也可利用芯片自带的 USB（`PA11`/`PA12`）或串口（`PB6`/`PB7`），通过 **Tools → WCH In-System Programmer** 烧录。

#### Step 2：安装上位机并升级 APP 主程序固件
1. 运行 Release 中的 Windows 安装包 `U3LogicAnalyzer-Host-v0.5.1-win64-Setup.exe`，或解压便携包 `U3LogicAnalyzer-Host-v0.5.1-win64-portable.zip` 后双击 `run.bat` 启动 **LogicAnalyzer**。
2. 用 USB 3.0 数据线将逻辑分析仪连接至电脑。
3. 在上位机顶部菜单栏点击 **帮助 → 固件升级**，选择合并版 APP 固件（Release 中的 `CH32H417_Logic_Analyzer_APP_v0.2.2.bin`，或由 MRS 按“**先编译 `V3F`、再编译 `V5F`**”自动合并生成的 `V5F/obj/CH32H417_Logic_Analyzer_APP.bin`，`134,448` 字节），等待进度条完成。
4. 升级完成后设备自动复位即可投入使用（后续升级 APP 只需重复本步，无需再次连接 WCH-LinkE）。

<details>
<summary><b>进阶选项：固件命令行编译与双核手动合并说明</b></summary>

本仓库内置 `tools/fix_mrs_paths.py`，可将 MRS 生成的绝对路径转为相对路径，支持在 PowerShell 中调用 `mingw32-make` 编译：

```powershell
# 1. 标准化构建路径
python tools/fix_mrs_paths.py

# 2. 先编译 V3F，再编译 V5F（命令行只产出 V3F.bin / V5F.bin，不会自动合并升级包）
mingw32-make -C firmware/CH32H417_Logic_Analyzer_APP/V3F/obj clean
mingw32-make -C firmware/CH32H417_Logic_Analyzer_APP/V3F/obj -B all
mingw32-make -C firmware/CH32H417_Logic_Analyzer_APP/V5F/obj clean
mingw32-make -C firmware/CH32H417_Logic_Analyzer_APP/V5F/obj -B all
```

> ⚠️ **合并规则**：双核合并是 MounRiver 工程自身的构建步骤（见 `V5F/CH32H417_Logic_Analyzer_V5F.wvproj`）。若命令行手动拼接，需将 `V3F.bin`（`10,828` B）置于偏移 `0x00000`，以 `0xFF` 填充至 `0x1A000`（`106,496` B），再接 `V5F.bin`（`27,952` B），合并后为 `134,448` 字节。
</details>

---

### 3. 无头 AI 引擎与 MCP Server（`u3la-ai`）

面向自动化测试与 AI Agent（Claude Desktop / Cursor / Windsurf / WorkBuddy 等），仓库新增完全与 GUI 解耦的 `u3la-ai/` 三层架构（详见 [u3la-ai/README.md](u3la-ai/README.md)）：

1. **Layer 1 — 纯 C11 无头引擎（`u3la-engine.exe`）**：直接链接 `libsigrok`、`libsigrokdecode`（132 个协议解码器）与 `libzip`，提供 `info` / `capture` / `discover` / `measure` / `decode` / `slice` 六大子命令，严格 `stdout` UTF-8 JSON 输出。
2. **Layer 2 — Python MCP Server（`u3la-ai/mcp/`）**：封装全部 10 个标准 MCP 工具（`la_info`、`la_capture`、`la_register_capture`、`la_list_captures`、`la_set_aliases`、`la_discover`、`la_measure`、`la_decode`、`la_slice`、`la_render_png`），内置 `.sr` 会话 LRU 缓存、双向引脚语义别名（如 `D0 <-> TP_SCL`）与基于 `Pillow` 的高清晰度暗色波形 PNG 渲染器（支持叠解码事务条）。
3. **独立扩展位（`u3la-ai/extensions/usbhid-sniffer/`）**：基于 Windows `QueryPerformanceCounter`（QPC）单调时钟锚点，实现板级总线波形与外部 USB HID 报告的微秒级端到端延迟对齐。

---

### 4. 硬件引脚与外设映射（CH32H417WEU6 / QFN68）

#### 4.1 系统外设对照表

| 功能模块 | 上游基线（QEU6） | 本板硬件（WEU6） | 寄存器 / 宏配置 | 备注 |
| :--- | :--- | :--- | :--- | :--- |
| **主控芯片** | CH32H417QEU6 (QFN88) | **CH32H417WEU6 (QFN68)** | RISC-V V3F + V5F 双核 | 400 MHz 系统主频 |
| **逻辑电平阈值 DAC** | `PA4` (`DAC_Channel_1`) | **`PA5` (`DAC_Channel_2`)** | `DAC_SetChannel2Data` | 对应 `VIOH_SET`，支持 `1.16~3.32 V` 调节与实测回读 |
| **双通道示波器 HSADC** | `PF0` / `PF1` | **`PC2` / `PC3`** | `HSADC_Channel_2/3` (`GPIOC`) | 同步开启 `RCC_HB2Periph_GPIOC` 时钟 |
| **状态指示灯 LED** | `PB3` / `PB4` | **`PB0` / `PB1`** | `USB_RUN` (`PB0`) / `USB_LINK` (`PB1`) | 推挽输出指示运行与传输状态 |
| **APP 调试串口** | `UART1` (`PA9`) | **`UART6` (`PD1`, AF8)** | `DEBUG_UART6` (`GPIOD`, `921600 bps`) | 同步开启 `RCC_HB2Periph_GPIOD` 时钟 |
| **UHSIF 采样时钟** | `PC0` | **`PC0` (Pin 15)** | `DEF_UHSIF_CLKREMAP1` | 内部时钟源，无需外部飞线 |
| **UHSIF 16 路数据总线** | `PORT16` ~ `PORT31` | **`PORT16` ~ `PORT31`** | **`DEF_UHSIF_PINREMAP2`** | 与上游保持一致，符合手册表 9-33 (`1x`) |

#### 4.2 16 通道逻辑分析仪引脚定义（`D0` ~ `D15`）

| 通道 | MCU 引脚 | QFN68 脚号 | 通道 | MCU 引脚 | QFN68 脚号 |
| :---: | :---: | :---: | :---: | :---: | :---: |
| **D0** | `PD10` | 33 | **D8** | `PF2` | 41 |
| **D1** | `PD11` | 34 | **D9** | `PC6` | 42 |
| **D2** | `PD12` | 35 | **D10** | `PC7` | 43 |
| **D3** | `PD13` | 36 | **D11** | `PC8` | 44 |
| **D4** | `PD14` | 37 | **D12** | `PC9` | 45 |
| **D5** | `PD15` | 38 | **D13** | `PA13` | 46 |
| **D6** | `PF0` | 39 | **D14** | `PA14` | 47 |
| **D7** | `PF1` | 40 | **D15** | `PA15` | 48 |

---

### 5. 核心稳定性与并发修复

#### 固件层（`fw-app-v0.2.2`）
1. **修复 USB 3.0 BOS 描述符冲突与空闲态清链卡顿**：移除 `MyBOSDesc` 中虚假的 10 Gbps `SuperSpeedPlus` 能力声明并将 U1/U2 退出延迟置 0；在 `CMD_SET_STOP` 与 `HSADC_Function_Stop` 中增加 `usb_trans_flag == ENABLE` 守卫，彻底消除与其他高速 USB 外设（如 8kHz 手柄）共存点击开始采集时可能触发的 Windows 整机卡顿。
2. **EP1 非阻塞 2 槽发送队列与并发加固**：防止 `CMD_LOGIC_OVER`（`0xBD`）与常规命令响应互相覆写；改用槽索引直算 UHSIF DMA 地址并显式兜底 `UHSIF_IRQn`；修复 `LOGIC_Upload_State_Reset()` 误清 `endp1_down` 死锁与停机误复位 USB 3.0 SeqNum 问题。
3. **缓冲清零、USB 2.0 端点与 HSADC 显式双队列**：修正 `usb_uhsif_reclen_buf` `volatile` 与 `sizeof` 清零长度、USB 2.0 `UEP1_TX_CTRL` 误读、HSADC 显式 2 槽队列及 200 MHz 溢出打印限流防死锁。

#### 上位机与驱动层（`host-v0.5.1`）
1. **采集启动 URB 竞态与多线程停机修复**：调整 `ch32h417_acquisition_start()` 为先停机并下发采样参数、再开启单管道 `CH375SetBufUploadEx` 缓冲上传、最后发送启动命令（失败自动释放缓冲）；修复多线程停机竞态、软触发样本对齐偏移与驱动内存越界。
2. **真实阈值 DAC 回读与通道数类型兼容**：默认阈值码值对齐 WEU6 上电初值 `34`（约 `3.32 V`），读取 `SR_CONF_THRESHOLD_VALUE_1` 时主动下发 `0xA5` 回读硬件真实 DAC 码值；`SR_CONF_NUM_LOGIC_CHANNELS` 同时兼容标准 `int32` 与 `PulseView` `uint64`。

---

### 6. 实测性能与已知限制

- **USB 3.0 Gen1 物理带宽边界**：
  - 在 **16 通道 @ 200 MHz** 满速采样下，原始数据流高达 `200 MSa/s × 2 Bytes = 400 MB/s`，已触及 USB 3.0 Gen1（5 Gbps 经 8b/10b 编码）的持续有效吞吐物理上限。
  - **推荐采样配置**：16 通道长时间连续无丢点采集建议使用 **≤ 162.5 MHz**（`325 MB/s`）；如需使用 **200 MHz** 满速采样，请切换至 **8 通道**模式（`200 MB/s`）。
- **采样时钟引脚**：本板 `PC0`（Pin 15）使用内部时钟源，外部排针未引出 `P_CLK` 网络。

---

## English

### 1. Overview & Hardware References

**U3LogicAnalyzer-WEU6** is a full-stack open-source distribution for the **CH32H417WEU6 (QFN68)** USB 3.0 Logic Analyzer & Dual-Channel Oscilloscope (based on upstream **Q2H2 CH32H417 v2.0**), covering:

- **Dual-Core MCU Firmware (`firmware/`)**: IAP bootloader (`fw-iap-v0.2.0`) and concurrency-hardened APP firmware (`fw-app-v0.2.2`).
- **Windows Host Software (`U3LogicAnalyzer_pre0v5/`)**: Hardened `libsigrok` + `libsigrokdecode` + `PulseView` build (`host-v0.5.1`, distributed as both NSIS `.exe` installer and portable `.zip`).
- **Headless AI Engine & MCP Server (`u3la-ai/`)**: Pure C11 CLI engine `u3la-engine` (6 JSON subcommands + 132 protocol decoders) + Python MCP Server `u3la-mcp` (10 tools, LRU `.sr` cache, pin aliases, Pillow PNG waveform renderer) + decoupled Windows QPC USB HID alignment extension (`ai-v0.1.0`).
- **Hardware Design Files**: PCB Gerbers and EasyEDA project files.

- **Original Upstream Hardware (CH32H417QEU6)**: [OSHWHub - q2h2/project_bszkxrnf](https://oshwhub.com/q2h2/project_bszkxrnf)
- **Target Hardware Adapted Here (CH32H417WEU6)**: [OSHWHub - xljxlj/project_zlwgwauv](https://oshwhub.com/xljxlj/project_zlwgwauv)

---

### 2. Quick Start: Flashing & Installation

> 💡 Prebuilt binaries (IAP/APP `.bin`, Windows `.exe` installer & portable `.zip`, and headless `u3la-ai` bundle) are available directly on **GitHub Releases**.

1. **Initial IAP Flash (once per new board)**: Flash `CH32H417_IAP_V3F_v0.2.0.bin` to `0x08000000` via **WCH-LinkE** (`SWCLK`/`SWDIO`/`GND`) using MounRiver Studio **Tools → WCH-LinkUtility** (or build from `firmware/CH32H417_Logic_Analyzer_IAP/CH32H417_IAP.wvsln`).
2. **Install Host & Upgrade APP via USB**:
   - Run `U3LogicAnalyzer-Host-v0.5.1-win64-Setup.exe` (or extract `U3LogicAnalyzer-Host-v0.5.1-win64-portable.zip` and launch `run.bat`).
   - Connect the board over USB 3.0, open **Help → Firmware Upgrade**, and select `CH32H417_Logic_Analyzer_APP_v0.2.2.bin` (`134,448` bytes; if building from source in MRS, build `V3F` first and then `V5F`).
3. **Headless AI / MCP Usage**: See [u3la-ai/README.md](u3la-ai/README.md) for CLI contracts and ready-to-paste `mcpServers` JSON configuration.

---

### 3. Hardware Porting Matrix (CH32H417WEU6 / QFN68)

| Peripheral | Upstream (QEU6) | Target Board (WEU6) | Firmware Configuration | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **MCU** | CH32H417QEU6 (QFN88) | **CH32H417WEU6 (QFN68)** | Dual-core RISC-V (V3F + V5F) | 400 MHz system clock |
| **Threshold DAC** | `PA4` (`DAC_Channel_1`) | **`PA5` (`DAC_Channel_2`)** | `DAC_SetChannel2Data` | Programmable `1.16–3.32 V` threshold with live readback |
| **Dual-Ch HSADC** | `PF0` / `PF1` | **`PC2` / `PC3`** | `HSADC_Channel_2/3` (`GPIOC`) | Enabled `RCC_HB2Periph_GPIOC` clock |
| **Status LEDs** | `PB3` / `PB4` | **`PB0` / `PB1`** | `USB_RUN` (`PB0`) / `USB_LINK` (`PB1`) | Push-pull status indicators |
| **Debug UART** | `UART1` (`PA9`) | **`UART6` (`PD1`, AF8)** | `DEBUG_UART6` (`GPIOD`, `921600 bps`) | Enabled `RCC_HB2Periph_GPIOD` clock |
| **UHSIF Sample Clock** | `PC0` | **`PC0` (Pin 15)** | `DEF_UHSIF_CLKREMAP1` | Internal clock routing |
| **UHSIF 16-Bit Data Bus** | `PORT16` – `PORT31` | **`PORT16` – `PORT31`** | **`DEF_UHSIF_PINREMAP2`** | Kept identical to upstream (`RM = 1x`) |

#### 16-Channel Logic Analyzer Pinout (`D0` – `D15`)

| Channel | MCU Pin | QFN68 Pin | Channel | MCU Pin | QFN68 Pin |
| :---: | :---: | :---: | :---: | :---: | :---: |
| **D0** | `PD10` | 33 | **D8** | `PF2` | 41 |
| **D1** | `PD11` | 34 | **D9** | `PC6` | 42 |
| **D2** | `PD12` | 35 | **D10** | `PC7` | 43 |
| **D3** | `PD13` | 36 | **D11** | `PC8` | 44 |
| **D4** | `PD14` | 37 | **D12** | `PC9` | 45 |
| **D5** | `PD15` | 38 | **D13** | `PA13` | 46 |
| **D6** | `PF0` | 39 | **D14** | `PA14` | 47 |
| **D7** | `PF1` | 40 | **D15** | `PA15` | 48 |

---

### 4. Key Stability & Concurrency Fixes

- **Firmware (`fw-app-v0.2.2`)**: Fixed fake 10 Gbps SuperSpeedPlus BOS descriptor & U1/U2 latency mismatch and guarded idle-state EP2/EP3 DMA chain clears to eliminate Windows host freeze when coexisting with high-rate USB peripherals; added 2-slot non-blocking EP1 TX queue, safe UHSIF DMA addressing, volatile buffer zeroing, HSADC 2-slot explicit queue, and rate-limited overflow reporting.
- **Host & Driver (`host-v0.5.1`)**: Fixed `ch32h417_acquisition_start()` URB arming order race, multi-threaded stop races, software trigger alignment, memory bounds, live `0xA5` DAC threshold readback, and dual `int32`/`uint64` compatibility for `SR_CONF_NUM_LOGIC_CHANNELS`.

---

### 5. Known Limitations

- **USB 3.0 Gen1 Physical Bandwidth Ceiling**: Streaming **16 channels @ 200 MHz** generates `400 MB/s`, saturating USB 3.0 Gen1 sustained payload limits. Use **≤ 162.5 MHz** (`325 MB/s`) for long continuous 16-channel captures, or switch to **8-channel mode** (`200 MB/s`) for continuous **200 MHz** captures.
