# 4 寸 480×800 2-Lane MIPI DSI 屏驱动（Raspberry Pi 5）

适用于 **Raspberry Pi 5（BCM2712 / RP1-DSI）** 的 4 寸 `480×800` 2-lane MIPI DSI 显示、背光与触摸（AXS15260D）参考驱动。

- **已验证环境**：Raspberry Pi 5，Raspberry Pi OS（Linux 6.18，`rpi-2712`）
- **驱动内核兼容**：驱动源码兼容 **Linux 5.10 ~ 6.18**，便于移植到不同发行版或内核版本
- **主要特性**：
  - 显示：`480×800 @ 60 Hz`，2-lane MIPI DSI，RGB888，Non-Burst Sync Pulse 模式
  - 背光与复位：板载控制 MCU（I2C `0x45`），支持 `0 ~ 100` 亮度调节与 `LCD_RST` / `TP_RST` 控制
  - 触摸：AXS15260D（I2C `0x3B`），支持 5 点电容触控、CAM_GPIO 下降沿中断（无中断脚时自动轮询）及息屏触摸唤醒（`gesture_wakeup=1`）
  - 接口支持：同时支持 `CAM/DISP 0`（`dsi0`）与 `CAM/DISP 1`（`dsi1`），安装脚本自动识别

---

## 目录说明

| 文件 | 说明 |
| --- | --- |
| `dsi-4inch-480x800-overlay.dts` | Raspberry Pi 5 设备树 overlay（支持 `dsi0` / `dsi1`、`disable_touch`、`invx` / `invy` / `swapxy`） |
| `panel-dsi-4inch-480x800.c` | 4 寸 480×800 2-lane MIPI DSI 面板驱动 |
| `axs-panel-mcu.c` | 背光与复位控制 MCU（I2C `0x45`）驱动 |
| `axs15260-ts.c` | AXS15260 / AXS15260D 触摸与唤醒驱动（兼容 Linux 5.10 ~ 6.18） |
| `Makefile` | 外部内核模块编译脚本 |
| `install.sh` | 自动探测接口并一键编译、安装、卸载脚本 |
| `tools/multitouch_test.py` | 全屏 5 点触控可视化测试工具（SDL2 / pygame） |
| `docs/AXS15260D_Datasheet_V1.2.pdf` | AXS15260D 芯片手册 |
| `docs/panel-init-2lane-60hz.txt` | 2-lane 60 Hz 初始化参数参考 |

---

## 接口映射（Raspberry Pi 5）

| 排线接口 | Overlay 参数 | DSI 节点 | I2C 总线 | 触摸中断（FPC Pin 17） |
| --- | --- | --- | --- | --- |
| `CAM/DISP 0` | `dtoverlay=dsi-4inch-480x800,dsi0` | `dsi0` | `i2c-10`（`0x3B` / `0x45`） | `RP1 GPIO34` |
| `CAM/DISP 1` | `dtoverlay=dsi-4inch-480x800` | `dsi1` | `i2c-11`（`0x3B` / `0x45`） | `RP1 GPIO46` |

---

## 快速安装

### 方式一：Raspberry Pi 5（Raspberry Pi OS，一键安装）

**前提条件**：
```bash
sudo apt update
sudo apt install -y build-essential device-tree-compiler linux-headers-rpi-2712
```

**安装并生效**（自动探测 `CAM/DISP 0` 或 `CAM/DISP 1`，也可手动指定 `--dsi0` / `--dsi1`）：
```bash
chmod +x install.sh
./install.sh
sudo reboot
```

**常用选项与卸载**：
```bash
# 手动指定接口或关闭触摸
./install.sh --dsi0
./install.sh --dsi1 --disable-touch

# 卸载
./install.sh --uninstall
sudo reboot
```

---

### 方式二：其它系统 / 不同内核版本（推荐使用 AI 移植）

如果你的系统不是上述已验证镜像（例如其它 Linux 发行版、内核版本不同、或需要适配其它硬件配置），本仓库已整理好完整的参考驱动（兼容 Linux 5.10 ~ 6.18）、设备树（`dsi-4inch-480x800-overlay.dts`）以及芯片手册和初始化参数（`docs/`），建议直接使用 AI 编程工具（如 Cursor、Claude Code、Codex、Antigravity 等）协助完成适配。

将本仓库下载到本地后，让 AI 读取仓库文件，并按下面模板补充你的目标环境信息即可：

```text
请参考当前仓库的 panel-dsi-4inch-480x800.c、axs-panel-mcu.c、axs15260-ts.c、
dsi-4inch-480x800-overlay.dts 以及 docs/ 下的资料，将这块 4 寸 480x800 2-lane
MIPI DSI 屏和 AXS15260D 触摸驱动移植到我的目标环境中：

- 系统与内核版本：<例如 Ubuntu / Debian，Linux 6.6 / 6.12 / 6.18>
- 内核源码或头文件目录：<例如 /lib/modules/$(uname -r)/build 或内核源码路径>
- 硬件引脚（如与默认不同）：<DSI 接口、LCD RST/背光、触摸 I2C/RST/INT>
- 是否需要息屏触摸唤醒：<是 / 否>

请结合我的目标内核源码与设备树生成对应的驱动适配、设备树修改和编译安装步骤。
```

---

## 安装后验证

```bash
# 1. 确认显示已连接
cat /sys/class/drm/card*-DSI-*/status

# 2. 查看驱动加载日志（MCU ID、触摸固件版本）
dmesg | grep -Ei 'dsi-4inch|axs|rp1.?dsi'

# 3. 查看背光控制（0~100）
cat /sys/class/backlight/axs-panel-bl/brightness

# 4. 查看输入设备（axs15260-touch 与 axs15260-wakeup）及中断计数
grep -A5 -i axs /proc/bus/input/devices
grep -i axs /proc/interrupts

# 5. 可选：全屏 5 点触控测试（需 python3-pygame）
python3 tools/multitouch_test.py
```

### 模块参数
- `gesture_wakeup`（默认 `1`）：启用/关闭息屏触摸唤醒（`axs15260_ts.gesture_wakeup=0` 可关闭；需配合支持唤醒的触摸固件版本，如 `0x0014` / `0x0031`）。

---

## 移植要点速查

1. **显示时序与模式**：`480×800 @ 60 Hz`，像素时钟 `36 MHz`，`HFP/HSW/HBP = 70/10/70`，`VFP/VSW/VBP = 125/2/20`，2-lane RGB888，Non-Burst Sync Pulse + LPM。
2. **息屏触摸唤醒**：`panel-dsi-4inch-480x800.c` 在 `disable()` 阶段（V-Sync 仍在运行时）依次发送 `0x28`（+ 40 ms）和 `0x10`（+ 500 ms），并在 `unprepare()` 保持复位脚不拉低；`axs15260-ts.c` 息屏前写 `[0x10, 0x01]` 并在独立按键节点 `axs15260-wakeup` 上报 `KEY_WAKEUP`。
3. **屏幕方向调整**：可在 `config.txt` 的 `dtoverlay=dsi-4inch-480x800` 后追加 `,invx`、`,invy`、`,swapxy` 调整触摸坐标方向。

---

## License

GPL-2.0（详见 `LICENSE`）。
