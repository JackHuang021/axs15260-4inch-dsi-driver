# 4 寸 480×800 2-Lane MIPI DSI 屏驱动（Orange Pi Zero 3W）

适用于 **Orange Pi Zero 3W（Allwinner A733 / sun60iw2）** 的 4 寸 `480×800` 2-lane MIPI DSI 显示与触摸（AXS15260D）参考驱动。

- **已验证环境**：Orange Pi Zero 3W，Linux 6.6 vendor 内核（Armbian / Ubuntu）
- **驱动内核兼容**：`axs15260-ts.c` 源码兼容 **Linux 5.10 ~ 6.18**，便于移植到不同发行版或内核版本
- **主要特性**：
  - 显示：`480×800 @ 60 Hz`，2-lane MIPI DSI，RGB888，Non-Burst Sync Pulse 模式
  - 背光：PWM1 通道 7（`PJ25`）
  - 触摸：AXS15260D（I2C `0x3B`），支持 5 点电容触控、中断/轮询自适应、息屏触摸唤醒（`gesture_wakeup=1`）

---

## 目录说明

| 文件 | 说明 |
| --- | --- |
| `dsi-4inch-480x800-overlay.dts` | Orange Pi Zero 3W 设备树 overlay（DSI1、背光、面板初始化与时序、触摸） |
| `axs15260-ts.c` | AXS15260 / AXS15260D 触摸与唤醒驱动（兼容 Linux 5.10 ~ 6.18） |
| `Makefile` | 外部内核模块编译脚本（生成 `axs15260-ts.ko`） |
| `install.sh` | 一键编译、安装、卸载脚本 |
| `tools/touch_test.py` | 全屏 `480×800` 触摸网格测试工具（GTK4 / Wayland） |
| `docs/AXS15260D_Datasheet_V1.2.pdf` | AXS15260D 芯片手册 |
| `docs/panel-init-2lane-60hz.txt` | 2-lane 60 Hz 初始化参数参考 |

---

## 硬件引脚（Orange Pi Zero 3W）

| 功能 | 接口 / 引脚 |
| --- | --- |
| MIPI DSI | `DSI1`（2 lanes: `D0±`, `D1±`, `CLK±`） |
| LCD 复位 | `PJ23` |
| 面板使能 | `PJ22`（常高，支持息屏触摸唤醒） |
| 背光 PWM | `PWM1_7`（`PJ25`） |
| 触摸 I2C | `TWI12`（`PK24` / `PK25`，从机地址 `0x3B`） |
| 触摸复位 | `PK22` |
| 触摸中断 | `PK23`（下降沿触发） |

---

## 快速安装

### 前提条件
- 已安装对应运行内核的头文件：`/lib/modules/$(uname -r)/build`
- 已安装编译工具：`make`、`gcc`、`dtc`（`device-tree-compiler`）、`depmod`
- 引导配置为 `/boot/armbianEnv.txt` 或 `/boot/orangepiEnv.txt`，支持 `user_overlays`

### 安装并生效
```bash
chmod +x install.sh
sudo ./install.sh
sudo reboot
```

### 卸载
```bash
sudo ./install.sh --uninstall
sudo reboot
```

---

## 安装后验证

```bash
# 1. 确认显示已连接
cat /sys/class/drm/card0-DSI-1/status

# 2. 确认触摸驱动加载正常并读到固件版本
dmesg | grep -i axs15260

# 3. 查看输入设备（axs15260-touch 与 axs15260-wakeup）
cat /proc/bus/input/devices | grep -A4 axs15260

# 4. 可选：在 Wayland 桌面运行全屏触摸网格测试
python3 tools/touch_test.py
```

### 模块参数
- `gesture_wakeup`（默认 `1`）：启用/关闭息屏触摸唤醒（`axs15260_ts.gesture_wakeup=0` 可关闭；需配合支持唤醒的触摸固件版本，如 `0x0014` / `0x0031`）。

---

## 移植到其它系统 / 内核版本参考

如果你的目标系统内核版本或发行版不同，可按以下清单适配：

1. **驱动编译（Linux 5.10 ~ 6.18）**
   - 直接使用 `make KDIR=/path/to/kernel/build` 编译 `axs15260-ts.c`；
   - `>= 6.6` 内核若设备树在触摸节点配置了 `panel = <&panel>;`，自动启用 `drm_panel_follower` 与面板电源同步；
   - `< 6.6` 内核自动回退到标准 I2C 独立模式与 PM suspend/resume 回调；
   - 若不接中断引脚（省略 `interrupts` 属性），驱动自动切换为轮询模式（默认 20 ms，可通过 `poll-interval-ms` 调整）。
2. **显示时序与初始化**
   - 分辨率：`480×800`，像素时钟 `36 MHz`，`HFP/HSW/HBP = 70/10/70`，`VFP/VSW/VBP = 125/2/20`；
   - 模式：2-lane RGB888、Non-Burst Sync Pulse、LPM 初始化；
   - 完整初始化命令见 `dsi-4inch-480x800-overlay.dts` 与 `docs/panel-init-2lane-60hz.txt`。
3. **触摸设备树要点**
   - I2C 地址 `0x3B`，需要控制器支持 32 字节无寄存器地址直接读（全志平台需设 `twi_drv_used = <0>`）；
   - 如需息屏触摸唤醒，息屏期间请保持面板供电、LCD 复位与触摸复位为高电平；全志平台在触摸节点保留 `allwinner,dsi-reg = <0x05508000>;` 即可，非全志平台直接删除该属性。

---

## License

GPL-2.0（详见 `LICENSE`）。
