# ARCS-Mini3 Herdr 踩坑与排查手册

本文档汇总基于 ListenAI 官方 `arcs-sdk`（`arcs_mini` v3.3.1）构建独立固件 `arcs-mini3-herdr` 及 Linux 宿主机桥接过程中遇到的所有真实问题、根因与已验证解法。

---

## 1. 宿主机环境、ADB 与 systemd

### 1.1 `adb` 启动崩溃：`failed to create inotify fd: Too many open files`
- **现象**：Linux Mint 宿主机 `fs.inotify.max_user_instances=128`，ListenAI 自带 `adb` 使用 libusb 后端启动 daemon 时直接退出。
- **根因**：libusb 后端监控大量 USB 设备节点消耗过多 inotify 实例。
- **解法**：所有 `adb` 调用加环境变量 `ADB_LIBUSB=0`（已写入 `~/.bashrc`、`flash.sh`、`host/herdr_bridge.py` 与 `host/herdr-bridge.service`）。

### 1.2 进入 Recovery（`BOOT-*`）按键手势失效
- **现象**：拔掉 USB → 按住功能键 → 插回 USB 无法进入 `BOOT-6d7b101a1630c7a5`。
- **根因**：Arcs-Mini3 内置电池。只要当前固件拉高 `POWER_EN_PIN (PB03)` 自锁且持续喂看门狗，**拔插 USB 不会触发芯片冷复位**，`boot.bin` 不会重新运行。
- **解法**：
  - 硬件强制进入：**保持 USB 插入，按住「功能键」不放，短按「RST」复位键**，1～2 秒后松开功能键即可进入 `BOOT-*`。
  - 正常运行时：长按电源键 3 秒熄屏、松手软关机；持续长按 10 秒自动软复位进入 Recovery，或直接执行 `ADB_LIBUSB=0 adb shell recovery`。

### 1.3 `systemd --user` 服务找不到 `hc` / `adb`
- **现象**：启用用户级服务后，日志报找不到 `hc` 或 `adb` 可执行文件。
- **根因**：本机 `hc` 与 `adb` 位于 `~/.local/bin`，而 `systemd --user` 默认 `PATH` 不包含该目录。
- **解法**：在 `host/herdr-bridge.service` 中显式配置 `Environment=PATH=%h/.local/bin:/usr/local/bin:/usr/bin:/bin`。

---

## 2. 独立工程与 Kconfig / 编译配置

### 2.1 独立目录无法识别 `ARCS_BASE` 的 Kconfig
- **现象**：将 DIY 工程放到独立目录、通过 `ARCS_BASE` 环境变量引用官方 `arcs-sdk` 时，CMake/Kconfig 报错。
- **解法**：在工程根目录放置 `Kconfig`，内容为 `source "$(ARCS_BASE)/Kconfig"`。

### 2.2 板级 `overlay.conf` 强制覆盖 `prj.conf`
- **现象**：在 `prj.conf` 中写 `CONFIG_CHERRYUSB_HOST=n` 仍被 `arcs-sdk/boards/arcs_mini3/overlay.conf` 覆盖。
- **解法**：在 `CMakeLists.txt` 中（`find_package(listenai-cmake ...)` 之前）通过 `list(APPEND CONFIG_FILES ${CMAKE_CURRENT_SOURCE_DIR}/arcs_mini3_override.conf)` 追加覆盖配置。同时将 `prj.conf` 中 `CONFIG_LISA_DISPLAY_TE_SYNC` 保持为 `y`，与板级配置实际生效值一致。

### 2.3 内存分区、Flash 上限与看门狗 / PSRAM 初始化
- **现象**：最小化固件刷入 `/RAW/NAND/600000` 后重启反复复位或无法正常启动。
- **根因**：
  1. `boot.bin` 跳转应用前已开启看门狗，应用必须开启 `CONFIG_BOOT_WITH_WATCHDOG=y` 并在 `main()` 及主循环持续调用 `boot_watchdog_feed()`。
  2. 需调用 `heap_caps_malloc_extmem_enable(16)` 开启 PSRAM 堆分配，并将 `CONFIG_MAIN_TASK_STACK_SIZE=8192`。
  3. LS2663 PSRAM 为 8 MB（AP=3 MB @ `0x28000000`，CP=5 MB @ `0x28300000`），App 位于 CP Flash `0x30600000`（`4 MB`，对应 `/RAW/NAND/600000`）；`prj.conf` 显式设置 `CONFIG_MEM_FLASH_SIZE=0x00400000` 与 `memap.h` 保持一致。

---

## 3. CherryUSB 复合设备与双向 UAC1 音频

### 3.1 `adb_init()` 与 `usb_descriptors_register()` 调用顺序错误
- **现象**：USB 枚举超时（`device descriptor read/64, error -110`）。
- **根因**：CherryUSB app-class ADB 要求先注册描述符与接口，再初始化 ADB/音频协议栈，最后调用 `usbd_initialize()`。
- **解法**：严格按 `firmware/usb/usb_device.c` 的顺序初始化（时钟与 PHY → 20 ms 软断开 → `usb_descriptors_register()` → `adb_init()`/`adb_reboot_init()`/`adb_shell_init()`/`usb_audio_init()` → `usbd_initialize()`）。

### 3.2 缺少项目级 `usb_config.h`
- **现象**：主机仍报 `device descriptor read/64, error -110`。
- **根因**：回退到 SDK 默认 `usb_config.h` 时，`CONFIG_USBDEV_REQUEST_BUFFER_LEN` 仅为 `64`（无法容纳复合配置描述符），且缺少 `CONFIG_USB_MUSB_EP_NUM 8`。
- **注意**：新增或修改 `firmware/usb/usb_config.h` 后需执行 `ninja -C build -t clean` 全量重编。

### 3.3 UAC1 采样率字段长度写错（4 字节 vs 3 字节）
- **现象**：ADB 枚举成功，但 Linux 报错 `config 1 has an invalid descriptor of length 0`，不生成 ALSA 声卡。
- **根因**：UAC1 Format Type I 描述符（`bLength = 0x0B`）的 `tSamFreq` 为 **3 字节**，误用 4 字节宏会导致后续描述符整体错位。
- **解法**：改用 `AUDIO_SAMPLE_FREQ_3B(USB_AUDIO_SAMPLE_RATE)`（`firmware/usb/usb_descriptors.c`）。

### 3.4 MUSB 端点 FIFO 冲突
- **根因**：`usb_glue_lisa.c` 中 EP4 为共享 `FIFO_TXRX`，麦克风和扬声器不能同时挂在 EP4。
- **解法**：ADB 使用 `0x82`/`0x02`（独立 TX/RX FIFO），麦克风 ISO IN 使用 `0x83`，扬声器 ISO OUT 使用 `0x04`。

### 3.5 `usbd_audio_open()` 中断里直接发 ISO IN 导致 `arecord` I/O error
- **现象**：`aplay` 正常，但 `arecord` 报 `Input/output error`。
- **根因**：在 `SET_INTERFACE` 控制传输 ISR 中直接调用 `usbd_ep_start_write()` 导致首包异常；且缺少 `usbd_audio_{get,set}_sampling_freq*` 回调。
- **解法**：`usbd_audio_open()` 仅置标志并通知 `usb_mic_task` 任务发包，完成回调内通过 `vTaskNotifyGiveFromISR` 唤醒；补齐采样率回调。

### 3.6 `usbd_audio_set_volume()` 参数为有符号 dB 而非百分比
- **现象**：PipeWire 默认 40% 音量（`-23.88 dB`）时扬声器完全无声。
- **根因**：CherryUSB 传入的 `volume_db` 是有符号 dB 值（如 `-24`）。原代码误按 `0..100` 百分比截断成 `0`，进而将 DAC 增益设到 `-60 dB`。
- **解法**：在 `firmware/usb/usb_audio.c` 直接保存有符号 `s_spk_vol_db`（限幅 `[-60, 0]`，默认 `-6 dB`），在 `usb_spk_task` 中预留 `-10 dB` 数字余量后调用 `audio_hw_set_play_gain()`。

### 3.7 `spsc_rb_t` 奇数字节溢出导致 16-bit PCM 永久字节错位炸音
- **现象**：麦克风前 0.9 s 波形正常（`rms ~ 1000..2200`），随后瞬间跳变到满幅白噪声（`rms ~ 16000`）且不再恢复；扬声器破音严重。
- **根因**：`rb_space()` 返回 `(rb->size - 1U) - rb_avail(rb)`，由于 `size - 1` 是**奇数**，写满截断会写入奇数字节，导致后续所有 16-bit S16_LE 样本高低字节永久互换。
- **解法**：
  - `rb_write()` / `rb_read()` / `usb_spk_iso_out_cb()` 强制偶字节对齐（`& ~1U`），新增 `rb_drop_even()` 按整样本丢弃漂移旧帧；
  - 统一升级到原生 **48 kHz mono 16-bit**（与 PipeWire 零重采样直通，`USB_AUDIO_EP_MPS=128`，Mic/Spk 预缓冲 30 ms / 50 ms）；
  - 扬声器 `analog_gain` 对齐原厂功放标定设为 `-2 dB`。

### 3.8 `event->record_samples` 是双声道总采样点数而非立体声帧数
- **现象**：修复字节错位后麦克风仍收不到正常语音，底噪偏高（`rms ~ 1808`）。
- **根因**：`lisa_audio_record.c` 中 `priv->buffer_samples = 256 * 2 = 512`，即 `event->record_samples` 为左右双声道**总 `int16_t` 采样点数**。原回调按 `frames = event->record_samples` 取 `stereo[i * 2U]`，越界读取 DMA 缓冲 1024 字节并以 **2 倍速（96 kHz）** 灌入 48 kHz 缓冲。
- **解法**：改为 `uint32_t frames = event->record_samples / 2U;`，模拟增益设为 `30 dB` 并提供 `micgain` 在线调参。

### 3.9 USB ISR 直接调用 `rb_reset()` 与音频任务并发竞态
- **根因**：`usb_audio_on_disconnect()` / `usbd_audio_open()` / `usbd_audio_close()` 在 ISR 中直接复位 `head`/`tail`，同时 `usb_mic_task` 的 `s_mic_ep_busy` 检查与置位缺少临界区。
- **解法**：ISR 仅置位 `s_mic_reset_req` / `s_spk_reset_req`，复位期间回调跳过 `rb_write()`，由任务在 `taskENTER_CRITICAL()` 内安全执行 `rb_reset()` 与 PA 静音；`s_mic_ep_busy` 读写与回滚同样用短临界区保护。

---

## 4. ADB Shell（letter-shell）

### 4.1 `adb shell <cmd>` 返回 `password error`
- **根因**：自定义 `shell_cfg_user.h` 中定义了 `SHELL_DEFAULT_USER` 且 `SHELL_TASK_WHILE 1` / `SHELL_ENTER_LF 1`，与 SDK `adb_shell` 适配冲突。
- **解法**：对齐 `arcs-sdk/samples/subsys/usb/device/cherryusb_adb/src/shell_cfg_user.h`（`SHELL_TASK_WHILE 0`、`SHELL_ENTER_CR 1`、不自定义用户名，`SHELL_SHOW_INFO 0`）。

### 4.2 `printf()` 输出未回显到 `adb shell`
- **现象**：命令执行返回 0，但 `adb shell` stdout 为空。
- **解法**：在 `firmware/sys/sys_cmds.c` 封装 `sh_printf()`，优先调用 `shellPrint(shellGetCurrent(), "%s", buf)`。

---

## 5. ST7789P3 屏幕与 LVGL 8

### 5.1 症状与 5 个叠加根因
早期初始化屏幕导致黑屏甚至整机卡死，根因共有 5 项叠加：
1. **缺少 LVGL 16-bit 配置**：漏了 `CONFIG_LV_CONF_SKIP=y`、`CONFIG_LV_COLOR_DEPTH=16`，导致色深按 32-bit 编译。
2. **未开启 `CONFIG_LISA_SPI0=y`**：ST7789P3 挂载在 **`spi0`**（非 `spi1`）。
3. **未调用 `lisa_display_attach_bus()`**：`lisa_display_arcs.c` 启动时不会自动绑定总线与面板驱动，直接调 `lv_port_disp_init()` 会解引用空指针 `panel->panel_dev->api` 崩溃。
4. **未开启 `CONFIG_LISA_GPIOA=y` 和 `CONFIG_LISA_GPIOB=y`**：导致屏幕 CS/DC/TE/RST 依赖未就绪（`diag` 显示 `gpioa=0 gpiob=0 attach_ret=-1`），UI 初始化直接退出黑屏。
5. **未覆盖 ST7789P3 分辨率**：Kconfig 默认 `170×320` + `X_OFFSET=35`，而 `arcs_mini3` 实际面板为 **`240×240` + `X/Y_OFFSET=0`**（且关闭 `CONFIG_LISA_DISPLAY_SOFTWARE_ROTATE`）。

### 5.2 解法与验证
- `prj.conf` 已补齐上述全部选项；`firmware/ui/ui_herdr.c` 对齐原厂 `service_brightness.c` 先调用 `ui_attach_display_bus()` 再初始化 LVGL。
- 通过 `ADB_LIBUSB=0 adb shell diag` 可一键确认 `ui_ready=1 disp=1 spi0=1 gpioa=1 gpiob=1 pwm0=1 attach_ret=0 blank_off_ret=0 bright_ret=0 caps=240x240 ticks>0`。
