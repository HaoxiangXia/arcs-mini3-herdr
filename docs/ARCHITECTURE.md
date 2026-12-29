# 架构与硬件映射

本文档说明 ARCS-Mini3 Herdr 固件与 Linux 宿主机桥接的整体设计、关键硬件参数与并发约束。

## 1. 芯片与内存分区（LS2663L0U）

配置以 `prj.conf` 与 `memap.h` 同步为准：

| 区域 | 基址 | 大小 | 用途 |
| --- | --- | --- | --- |
| CP Flash（App） | `0x30600000` | `4 MB`（`0x00400000`） | 对应 Recovery 分区 `/RAW/NAND/600000` |
| AP PSRAM | `0x28000000` | `3 MB` | AP 侧预留 |
| CP PSRAM | `0x28300000` | `5 MB`（`0x500000`） | 含 PSRAM 堆（`3 MB`）与 LVGL 堆（`1 MB`） |
| SRAM | `0x20016000` | `168 KB`（`0x2A000`） | 堆栈、DMA/BSS 与系统变量 |

启动要点（`firmware/main.c`）：
- `board_power_init()` 拉高 `POWER_EN_PIN`（`PB03`）完成电池电源自锁，并将 `POWER_KEY_PIN` 配为上拉输入；`check_power_key()` 使用 `xTaskGetTickCount()` 计时：**长按 3 秒熄屏提示、松手关功放并拉低 `POWER_EN_PIN` 软关机**（USB 供电下进入熄屏待机，短按唤醒），**长按 10 秒触发 `sys_platform_recovery()`**。
- `boot.bin` 跳转应用前已开启看门狗，固件开启 `CONFIG_BOOT_WITH_WATCHDOG=y`，并在启动阶段与主循环（每 20 ms）持续调用 `boot_watchdog_feed()`。
- 启动时调用 `heap_caps_malloc_extmem_enable(16)` 开启 PSRAM 堆分配，`CONFIG_MAIN_TASK_STACK_SIZE=8192`。

## 2. 外设与引脚映射

| 子系统 | 设备 / 总线 | 关键参数与引脚 |
| --- | --- | --- |
| LCD 屏幕 | `display` / `spi0`（ST7789P3） | 240×240，RGB565，SPI 4-wire @ 50 MHz，`X/Y_OFFSET=0`，`CONFIG_LISA_DISPLAY_COLOR_INVERT=y`，`CONFIG_LISA_DISPLAY_TE_SYNC=y`，`CONFIG_LISA_DISPLAY_SOFTWARE_ROTATE=n` |
| LCD 控制脚 | `gpioa` / `gpiob` | CS=`LCD_CS_PIN`（`gpioa`），DC=`LCD_CD_PIN`（`gpioa`），TE=`LCD_TE_PIN`（`gpioa`），RST=`LCD_RST_PIN`（`gpiob`） |
| 屏幕背光 | `pwm0` ch1 | PWM 高电平有效，频率 `2000 Hz`，默认亮度 `80%` |
| 音频 ADC/DAC | `audio0` | 原生 48 kHz、16-bit、全双工；ADC 立体声采集（L=物理麦克风，R=回采），DAC 左声道输出 |
| 功放 PA 静音 | `i2c1` → `CH32V003`（`0x6c`） | `exgpioc-2`（`PA_MUTE_ACTIVE_LEVEL=0`，LOW=静音，HIGH=开启） |
| 电源/按键 | `gpiob` | `POWER_EN_PIN`（`PB03`）、`POWER_KEY_PIN` |

## 3. USB 复合设备（CherryUSB）

VID/PID：`0x0483:0x0ADB`（High-Speed，独立项目级 `firmware/usb/usb_config.h`）。

| 接口 | 功能 | 端点 | 方向 / 类型 | MPS / FIFO |
| --- | --- | --- | --- | --- |
| `ITF 0` | ADB（Shell + Recovery） | `0x82` / `0x02` | Bulk IN / OUT | HS 512 B / FS 64 B（SDK 拆分独立 TX/RX FIFO） |
| `ITF 1` | UAC1 Audio Control | — | 控制接口 | 绑定 Mic FU（ID=2）与 Spk FU（ID=5） |
| `ITF 2` | UAC1 Streaming IN（Mic） | `0x83` | ISO IN（Async） | 128 B（EP3 FIFO 1024 B，48 kHz 需 96 B/ms） |
| `ITF 3` | UAC1 Streaming OUT（Spk） | `0x04` | ISO OUT（Adaptive） | 128 B（EP4 FIFO 512 B，48 kHz 需 96 B/ms） |

初始化顺序（`firmware/usb/usb_device.c`）：
1. 开启 USB 时钟与 PHY，拉低 `SOFTCONN`/`SESSION` 20 ms 制造干净重连窗口；
2. `usb_descriptors_register()` 注册描述符与接口；
3. `adb_init()` + `adb_reboot_init()` + `adb_shell_init()` + `usb_audio_init()`；
4. `usbd_initialize(USB_BUS_ID, USBC_BASE, usb_event_handler)`。

## 4. 音频流水线与并发模型

- **硬件采集（`firmware/audio/audio_hw.c`）**：
  - `lisa_audio_record` 的回调参数 `event->record_samples` 是左右双声道**总 `int16_t` 采样点数**（`512 = 256×2`），因此提取左声道帧数固定为 `frames = event->record_samples / 2U`（256 帧/回调）。
  - 麦克风默认模拟增益 `22 dB`、数字增益 `0 dB`（可通过 `micgain` 在线调节），并在 `usb_mic_task` 内置**自适应近讲噪声门**（~120 Hz 高通侧链 + 非对称底噪跟踪 + `20 ms` Look-ahead 预读缓冲 + `450 ms` Hold + `-28 dB` 柔衰减，默认 `margin=11 dB`、`min_open=-46 dB`，可通过 `micgate` 在线调节，零宿主机 CPU 开销）。
  - 扬声器对齐原厂功放标定：`analog_gain = -2 dB`；宿主 UAC1 传入有符号 `volume_db`（限幅 `[-60, 0]`），在 `usb_spk_task` 中预留 `-10 dB` 数字余量后下发给 DAC。
- **环形缓冲与线程/ISR 同步（`firmware/usb/usb_audio.c`）**：
  - `s_mic_rb` 与 `s_spk_rb` 各 `32 KB`（PSRAM），`rb_write()` / `rb_read()` 强制偶字节对齐（`& ~1U`），防止写满截断引发 16-bit PCM 字节错位。
  - USB DMA 仅访问 `USB_NOCACHE_RAM_SECTION` 的 `s_mic_tx_buf` / `s_spk_rx_buf` 暂存缓冲。
  - **预缓冲与漂移控制**：Mic 预缓冲 `2880 B`（30 ms），Spk 预缓冲 `4800 B`（50 ms）；超出 3 倍预缓冲时由 `rb_drop_even()` 按整样本丢弃旧帧。
  - **ISR 安全复位**：`usbd_audio_open()` / `usbd_audio_close()` / `usb_audio_on_disconnect()` 仅置位 `s_mic_reset_req` / `s_spk_reset_req`（断连与关闭同时唤醒 `s_spk_sem`），由音频任务在 `taskENTER_CRITICAL()` 临界区内安全执行 `rb_reset()` 与 PA 关闭；复位期间回调跳过 `rb_write()`。
  - **初始化清理与 Mic 状态同步**：`usb_audio_init()` 任一步失败会按序撤销回调、任务、信号量与环形缓冲；`s_mic_ep_busy` 的读取、检查并置位以及启动失败回滚均在短临界区内完成。

## 5. 显示与 LVGL 8 架构

`firmware/ui/ui_herdr.c` 启动与渲染要点：
1. 幂等保护：`s_inited` 防止 `init_ui` 重复执行时重建 `lv_init()` / `lv_port_disp_init()` 与 `s_ui_lock`。
2. 校验 `display`、`spi0`、`gpioa`、`gpiob`、`pwm0` 就绪状态，绑定总线与面板驱动，首帧绘制后解除 blanking 并设背光亮度 `80%`。
3. 4 槽状态数据 `s_agents[4]` 由 `s_ui_lock` 保护，Shell 命令 `herdr set <0..3> <state> <name> [skin] [tps_x10]`（严格校验 `idx` 与 `tps_x10`）写入后置位 `s_dirty = true`；主循环每 **20 ms** 调用 `ui_herdr_tick()` 刷新控件、同步顶栏 `SPK` / `MIC` 状态并推进动画帧。
4. **无边框自适应布局与 AI娘 动画**：画布统一 `#111827`，以 `1px` `#263244` 细线内部切分（1 槽放大居中 `1.8×`，2 槽 `|` `1.15×`，3 槽 T 形，4 槽 `+` `1.0×`）。4 套皮肤各 12 帧（`92×86` RGB565，基础间隔 `67 ms`），共 `759,552 B` 存于 Flash `.rodata`。`calc_speed_mult()` 用 6 次牛顿迭代 `fast_sqrtf()` 计算倍速（`blocked` `0.35×`，`idle`/`done` `0.5×`，`working` 无 TPS `1.6×`，`working` 有 TPS `0.5 + 4.0 * sqrt(clamp((tps - 15) / 245))`），帧间隔夹紧在 `[20, 260] ms`（受主循环 20 ms 节拍限制最高 ~50 FPS）。界面仅展示整数 TPS（`%lut/s`）或 `WAIT`。

## 6. 宿主机桥接架构（`host/herdr_bridge.py`）

针对低算力宿主机（2c2t），桥接脚本采用纯 Python 3 标准库的**事件驱动长连接**架构：空闲稳态仅 1 个常驻子进程（`hc events --json`），零轮询 `fork/exec`；存在 `working` 槽时每 **2 秒**刷新一次 TPS：

```text
herdr-core (hc events --json) ──[子进程管道]──► hc-events 线程（过滤无关高频事件）
                                                      │
                                                      ▼
ADB Server (127.0.0.1:5037) ◄─[host:track-devices]─ adb-track 线程 ──► queue.Queue ──► 主线程
         ▲                                                                                  │
         └────────[host:transport + shell:herdr set <idx> <state> <name> <skin> <tps_x10>]──┘
                                                                                            │
                                                                                  新进 blocked ──► aplay 轻提示音
```

- **ADB 协议直连**：仅在 `127.0.0.1:5037` 拒绝连接时执行一次 `ADB_LIBUSB=0 adb start-server`；设备插拔/重连由 `host:track-devices` 长连接监听，重连时自动清空缓存全量重推 4 槽。
- **`missed` 事件兜底**：收到不带 `terminals` 列表的 `missed` 通知时，触发一次 `hc ls --json` 全量刷新。
- **状态过滤与命名裁剪**：默认仅显示 `state == "live"` 且状态为 `working` 或 `blocked` 的终端（可用 `--include-shells` 放开），按 `blocked > working > done > idle` 排序取前 `4`（`MAX_SLOTS=4`）；名称净化为 ASCII（`MAX_NAME_LEN=10` 字符，固件缓冲 16 B）。
- **三路 TPS 与仅模型名皮肤匹配**（`TPS_POLL_INTERVAL_S=2.0`，`TPS_HYSTERESIS_X10=30` 即变化 ≥ `3.0 t/s` 或 `0`/非 `0` 切换才推送）：
  - **TPS 优先级（`working` 时）**：1) 终端底部 `tok/s`（`hc read`） → 2) `AgyLocalTranscriptReader`（经 `--conversation` 或 `/proc/<pid>/fd` 优先 `presence/*.lock` 定位本地 `transcript.jsonl`，按 `(st_ino, mtime_ns, size)` 缓存，过滤 `USER_INPUT` 等待间隔，120s 过期） → 3) `MagpieUsageTailer`（增量 tail `~/.config/magpie/usage.jsonl`，按 `st_ino` 检测轮转并解析真实时间戳 `t`，120s 过期；思考模型用 `ms - ttft_ms` 避免 `flow_ms` 仅计正文导致 TPS 虚高；经 `/proc/<pid>/fd` 优先会话锁 `.lock` 对 `codex`/`omp`/`agy` 按会话 UUID 精确匹配，已知 UUID 未命中时不回退 `by_agent` 防并发串扰） → 4) `0`。
  - **皮肤优先级（严格仅匹配模型名，不匹配 `codex`/`agy`/`antigravity`/`omp`/`openai` 等 harness 名）**：1) CLI `--model`/`-m` → 2) `AgyLocalTranscriptReader` `model` → 3) 终端底部模型文本 → 4) `MagpieUsageTailer` `req`/`model` → 5) 默认 `gemini`。
- **宿主机 CPU / 内存监控**（`SystemStatsReader`）：每 `2.0s` 零子进程直读 `/proc/stat` 与 `/proc/meminfo`，变化达到阈值（CPU ≥ `2%` 或内存 ≥ `1%`）时发送 `sysmon <cpu> <mem>` 更新顶栏左侧 `CPU xx% MEM xx%`（`<70%` 浅白 / `70~89%` 黄 / `≥90%` 红）。
- **AGY 过期 PID 自愈**：当 `agy` 重启导致缓存的 `foreground.pid` 失效（`/proc/<pid>/fd` 不存在）时，`AgyLocalTranscriptReader` 按 30s 冷却调用 `hc get <addr> --json` 刷新 `foreground`，自动恢复 TPS。
- **切回 `working` 防陈旧缓存**：`meta_cache` 记录 `was_working`，从非 `working` 恢复 `working` 时立即强制重读，避免沿用旧 TPS。
- **优雅退出**：`SIGINT` / `SIGTERM` 触发 `ShutdownHandle` 关闭 `hc events` 子进程与 TCP Socket；`ChimePlayer.close()` 先终止并等待 `aplay` 子进程退出，再删除临时 WAV。
- **systemd 用户服务**（`host/herdr-bridge.service`）：显式设置 `Environment=ADB_LIBUSB=0` 与 `Environment=PATH=%h/.local/bin:/usr/local/bin:/usr/bin:/bin`，`After=default.target pipewire.service`，`KillSignal=SIGTERM`。
- **WirePlumber 默认声卡规则**（`host/51-arcs-mini3-herdr.conf`）：匹配 `alsa_output/input.usb-ListenAI_DIY_ARCS-Mini3_Herdr.*`，提高 `priority.driver` / `priority.session` 至 `2500`，插入 USB 后自动接管默认扬声器与麦克风，拔出自动回退内置声卡。
