# ARCS-Mini3 Herdr

基于 ListenAI **ARCS-Mini3**（`LS2663L0U`）的独立 DIY 固件与 Linux 宿主机桥接工程，脱离原厂语音助手应用运行，将小设备改造成 **USB 双向声卡 + Herdr Agent 状态副屏**。

## 核心特性

- **原生 48 kHz 全双工 USB 声卡（UAC1）**：单声道 16-bit PCM，直通 PipeWire 零重采样，独立功放控制与偶字节对齐环形缓冲。
- **240×240 Herdr AI娘动图副屏（ST7789P3 + LVGL 8）**：顶栏左侧实时显示宿主机 **`CPU xx% MEM xx%`**（按负载自动变色），右侧保留 `SPK` / `MIC` 指示；主区域无边框深色画布 + `1px` 细线分割（1 槽放大居中、2 槽 `|`、3 槽 T 形、4 槽 `+`），仅显示 `working` / `blocked` 最多 4 个 Agent，按模型名匹配 4 套 12 帧 AI娘 GIF 皮肤（Gemini / DeepSeek / GPT / GLM）并随实时 TPS 变速播放。
- **USB 复合设备（ADB + UAC1）**：保留无密码 ADB Shell 与在线一键刷机/诊断能力；电源键支持 **长按 3 秒松手软关机**、**长按 10 秒进 Recovery**。
- **事件驱动长连接宿主机桥接**：纯 Python 3 标准库实现，订阅 `hc events --json` 并直连 ADB Server `127.0.0.1:5037` TCP 协议；空闲稳态零 `fork/exec` 子进程拉起（仅 1 个 `hc events` 常驻子进程，每 2 秒零子进程直读 `/proc` 刷新顶栏 CPU/内存），有 `working` 槽时每 2 秒刷新三路 TPS（终端 `tok/s` → 本地 `agy` `transcript.jsonl` → Magpie `usage.jsonl`），常驻内存约 13 MB。
- **独立固件**：编译后 **1.14 MB**（`1,199,240 B / 4 MB` CP Flash 占比 `28.59%`，其中 4 套 12 帧 RGB565 AI娘帧资源占 `.rodata` `759,552 B` ≈ 742 KB）。

## 目录结构

| 路径 | 说明 |
| --- | --- |
| `firmware/main.c` | 启动初始化（电源自锁、看门狗、PSRAM 堆、Shell、USB、音频、UI）与电源键软关机 / Recovery |
| `firmware/audio/` | `audio0` 48 kHz 全双工 ADC/DAC 驱动封装与 `CH32V003`（`exgpioc-2`）PA 开关 |
| `firmware/usb/` | CherryUSB 复合设备：ADB（`ITF 0`）+ 双向 UAC1 麦克风/扬声器（`ITF 1..3`） |
| `firmware/ui/` | 240×240 ST7789P3 总线挂载、LVGL 8 四槽自适应 AI娘 UI 与 `pet_assets.{h,c}` RGB565 帧资源 |
| `tools/gen_pet_assets.py` | 将 `assets/pets/*.gif` 合成并生成 `firmware/ui/pet_assets.{h,c}` |
| `firmware/sys/` | ADB Shell 命令（`recovery`、`herdr`、`vol`、`micgain`、`diag`、`bl`、`init_ui`） |
| `host/herdr_bridge.py` | Linux 端事件驱动状态桥接脚本（`hc events` + ADB TCP `5037` + `blocked` 提示音） |
| `host/herdr-bridge.service` | `systemd --user` 用户级服务单元文件 |
| `host/51-arcs-mini3-herdr.conf` | WirePlumber 0.5 规则：插入 USB 后自动切为默认扬声器/麦克风 |
| `prj.conf` / `arcs_mini3_override.conf` / `memap.h` | Kconfig 与 LS2663 内存/Flash 分区配置 |
| `build.sh` / `flash.sh` | 一键编译与一键进 Recovery 刷机脚本 |

## 快速上手

### 环境要求

- **ListenAI 官方 ARCS-Mini3 SDK**（内含 `arcs-sdk/` 及 `boards/arcs_mini3`）：
  ```bash
  git clone https://cloud.listenai.com/CSKG836746/arcs-sdk/public/arcs_mini.git
  ```
- **ListenAI RISC-V GCC 工具链**（默认路径 `~/.listenai/gcc`，具体安装方式见官方 SDK 说明）。
- 宿主机安装 `adb`、`hc`（`herdr-core`）与 `aplay`（ALSA），所有 `adb` 命令需设置 `ADB_LIBUSB=0`（避免耗尽 inotify 实例）。

### 编译与烧录

```bash
# 通过 ARCS_BASE 指向官方 SDK 中的 arcs-sdk 目录并编译（产物约 1.14 MB）
ARCS_BASE=/path/to/arcs_mini/arcs-sdk bash build.sh

# 一键进 Recovery、刷写 /RAW/NAND/600000 并重启
ADB_LIBUSB=0 bash flash.sh
```

> 说明：如果已提前 `export ARCS_BASE=...`（或将官方 `arcs_mini` 放在项目同级的 `../reference/arcs_mini`），可以直接运行 `bash build.sh`。

> **手动进入 Recovery 手势**（设备卡死或 ADB 不可达时）：保持 USB 连接，**按住「功能键」不放，短按一下「RST」复位键**，等待 1～2 秒后松开功能键，直到 `ADB_LIBUSB=0 adb devices` 出现 `BOOT-6d7b101a1630c7a5`。

### 安装并启用宿主机桥接服务

> 安装前请先将 `host/herdr-bridge.service` 中的 `ExecStart` 改为你本机实际的 `herdr_bridge.py` 绝对路径。

```bash
mkdir -p ~/.config/systemd/user
cp host/herdr-bridge.service ~/.config/systemd/user/
systemctl --user daemon-reload
systemctl --user enable --now herdr-bridge.service

# 可选：配置 WirePlumber 0.5，插上 USB 自动切为默认扬声器/麦克风（拔掉自动回退内置声卡）
mkdir -p ~/.config/wireplumber/wireplumber.conf.d
cp host/51-arcs-mini3-herdr.conf ~/.config/wireplumber/wireplumber.conf.d/
systemctl --user restart wireplumber.service
```

常用管理命令：

```bash
systemctl --user status herdr-bridge.service
journalctl --user -u herdr-bridge.service -f
systemctl --user restart herdr-bridge.service
```

手动单次运行或调试：

```bash
python3 host/herdr_bridge.py --dry-run --once   # 仅打印将要发送的命令
python3 host/herdr_bridge.py --once --no-beep   # 单次直推屏幕，不播提示音
```

## ADB Shell 命令速查

通过 `ADB_LIBUSB=0 adb shell "<cmd>"` 调用：

| 命令 | 示例 | 说明 |
| --- | --- | --- |
| `diag` | `diag` | 打印 UI、外设就绪状态、`caps`、LVGL ticks 及音频收发/丢帧/音量统计 |
| `herdr` | `herdr set 0 working arcs-mini3 gemini 254` | 更新指定槽位（`0..3`）状态、名称（≤10 字符）、可选皮肤（`gemini`/`deepseek`/`gpt`/`glm`）与 `tps_x10`（`0..60000`）；`herdr clear` 清屏 |
| `sysmon` | `sysmon 28 61` | 更新顶栏左上角宿主机 CPU 与内存占用百分比（`0..100`） |
| `vol` | `vol -6` | 设置扬声器数字增益（`-60..0` dB） |
| `micgain` | `micgain 22 0` | 在线调整麦克风模拟增益（`-12..36` dB，默认 `22`）与数字增益（`-60..24` dB） |
| `micgate` | `micgate 11 450 -46` | 查看/开关/调整自适应近讲噪声门（`margin_db` / `hold_ms` / `min_open_db`，含 20 ms 预读与 -28 dB 柔衰减） |
| `bl` | `bl 80` | 设置屏幕背光亮度（`0..100`%） |
| `recovery` | `recovery` | 软复位进入 `BOOT-*` USB 刷机模式 |

### 麦克风调参注意事项

默认配置针对 **0.3 m 近讲、1~5 m 背景人声**场景调优：`micgain 22 0`（模拟增益 `22 dB` / 数字增益 `0 dB`）+ **自适应近讲噪声门** `micgate 11 450 -46`（默认开启：~120 Hz 高通侧链 + 非对称底噪跟踪 + **20 ms Look-ahead 预读**防吞首字 + **450 ms Hold** 防句内断字 + **-28 dB 柔衰减**）。

- **在线修改不持久化**：通过 `adb shell` 调整的 `micgain` / `micgate` 仅在当前运行期（RAM）生效，断电或重启后会恢复固件默认值。确定最佳参数后，请同步修改 `firmware/audio/audio_hw.c`（`rec_cfg.gain_l.analog_gain`）与 `firmware/usb/usb_audio.c`（`s_gate_margin_db` / `s_gate_hold_ms` / `s_gate_min_open_db`）并重新编译刷写。
- **`micgain` 增益范围与建议**：模拟增益范围 `-12..36 dB`，过高（如 `≥ 30 dB`）会显著放大 1~5 m 远处人声与环境底噪；数字增益建议保持 `0 dB`（调成正值会同步放大底噪并增加近讲削波风险）。
- **`micgate` 自适应原理与参数建议**：固件会慢速跟踪环境底噪 `floor`，按 `floor + margin_db` 动态生成开门阈值（夹紧在 `[min_open_db, -24 dB]`），关门阈值自动留出 `5 dB` 迟滞；安静轻声时自动放低门限，吵闹环境自动抬高门限，说话开门期间冻结底噪更新。
- **实时观察与速调**：录音期间执行 `ADB_LIBUSB=0 adb shell "micgate"` 可查看 `state=OPEN/CLOSED`、`rms`、`floor`（估计底噪）与 `open`（当前动态开门线）：
  - 轻声说话仍偏紧 / 句内断字：`ADB_LIBUSB=0 adb shell "micgate 8 550 -50"`（降低信噪比裕量、拉长保持时间）
  - 吵闹环境远处旁人偶尔开门：`ADB_LIBUSB=0 adb shell "micgate 14 400 -42"`（提高信噪比裕量，必要时再 `micgain 18 0`）
  - 排查原始拾音效果时可临时关闭：`ADB_LIBUSB=0 adb shell "micgate off"`（旁路零延迟，测完用 `micgate on` 恢复）

## 文档导航

- [架构与硬件映射](docs/ARCHITECTURE.md) — 内存分区、外设引脚、USB 端点/FIFO、音频并发模型与宿主机桥接设计
- [踩坑与排查手册](docs/PITFALLS.md) — 宿主机、Kconfig、CherryUSB、音频、屏幕与 systemd 真实踩坑与解法

## 致谢

- [KurekouYuki/tps-gif-pet](https://github.com/KurekouYuki/tps-gif-pet)（MIT）：提供 4 套模型 AI娘 GIF 素材及实时 TPS 驱动动画倍速的灵感与曲线参考。
- **ListenAI `arcs_mini` / `arcs-sdk`**：提供 LS2663 硬件驱动、USB 与显示适配基础。
- **CherryUSB**、**LVGL 8**、**FreeRTOS** 等底层开源组件。

## 开源协议

本项目原创代码采用 **MIT-NC（MIT Non-Commercial License）** 协议开源，详见 [LICENSE](LICENSE)：允许在非商业用途下免费使用、复制、修改、合并、发布与分发；未经版权方书面授权，禁止用于商业销售、商业分发或集成至商业产品/服务。

仓库中引用的第三方素材与依赖库（包括 `assets/pets/*.gif` 等）继续遵循其各自原开源协议。
