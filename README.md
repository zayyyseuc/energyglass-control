# Energyglass · BLE 舵机控制

**控制页：https://zayyyseuc.github.io/energyglass-control/**

用 Seeed Studio XIAO MG24 通过蓝牙控制 MG90S 舵机，驱动 Energyglass 沙漏的扭转结构：舵机在 0° 时结构完全打开（精力满），转到 180° 时结构拧紧（精力耗尽或到达边界）。旋转动作由固件在板子上执行，网页只发送简短指令，所以即使蓝牙中途断开，舵机也会把当前动作走完。

```
firmware/EnergyGlassServo/   烧录到 XIAO MG24 的 Arduino 程序
docs/index.html              控制页（Web Bluetooth，通过 GitHub Pages 发布）
```

## 硬件

- Seeed Studio XIAO MG24
- Miuzei MG90S 舵机
- USB-C 数据线 + USB 充电头（5V，1A 以上）或电脑 USB 口
- 470–1000µF 电解电容（建议加；如果只是短时间测试，可以先不加）

## 接线

| XIAO MG24 | MG90S |
|---|---|
| VBUS（5V） | 红线（电源 +） |
| GND | 棕线（地） |
| D1 | 橙线（信号） |

```
USB 充电头 ── USB-C 线 ── XIAO MG24
                          ├─ VBUS ── 舵机红线
                          ├─ GND  ── 舵机棕线
                          ├─ D1   ── 舵机橙线
                          └─ VBUS 和 GND 之间并 470–1000µF 电容
                             （长脚接 VBUS，带白色条纹的短脚接 GND）
```

**找引脚**：板子正面朝上、USB 口朝上放好。

- 紧挨 USB 口的一侧依次是 **VBUS → GND → 3V3**（红线**不要**接到 3V3）
- 紧挨 USB 口的另一侧，第 1 个是 D0，第 2 个是 **D1**（舵机信号线接这里）

从背面看，左右是反过来的。不确定时以板子背面的丝印为准。

### 不焊接的临时测试接法

XIAO 的焊盘上有通孔。用 3 根**公对公杜邦线**：一头插进舵机线头的母口，另一头直接插进 XIAO 焊盘的小孔，插进去后稍微往一边掰一下，让针抵住孔壁，接触就会稳。用胶带把板子和线固定在桌面上。**VBUS 和 GND 是相邻的两个孔，注意两根针不要碰在一起。**

第一次测试时，先别把舵机装到齿轮结构上，让舵机空转，确认方向和角度都正确后再装回去。

### 供电说明

- VBUS 直接连着 USB 的 5V，不经过板载稳压芯片，所以从这里给一个 MG90S 供电没问题。
- 用充电宝供电时，要注意小电流自动断电的问题：舵机静止时整套系统耗电很小，有些充电宝会自己关机。演示时优先用插墙的 USB 充电头。
- 如果舵机一转板子就重启（Serial Monitor 里又出现 `boot angle`），就加上电容。

## 烧录

1. 在 Arduino IDE 的 Preferences → Additional boards manager URLs 中添加：
   `https://siliconlabs.github.io/arduino/package_arduinosilabs_index.json`
2. Boards Manager 搜索 **Silicon Labs**，安装（已用 5.0.0 版本测试）
3. Library Manager 搜索 **ArduinoBLE**，安装
4. 选择开发板 **Seeed Studio XIAO MG24 (Sense)**，端口选 `/dev/cu.usbmodem…`（Windows 上是 `COMx`）
5. **Tools → Protocol stack → BLE (Arduino)**（必须选这一项，否则编译失败）
6. 打开 `firmware/EnergyGlassServo/EnergyGlassServo.ino`，点 Upload
7. 打开 Serial Monitor（115200，换行符选 Newline），能看到 `advertising as Energyglass` 就说明运行起来了

## 使用控制页

打开 https://zayyyseuc.github.io/energyglass-control/ ，点「连接 Energyglass」。

- 电脑或安卓：**Chrome / Edge**
- iPhone：需要安装 **Bluefy** 浏览器（iOS 上所有浏览器都用 Safari 内核，不支持 Web Bluetooth）
- 同一时间只能有一台设备连接。要换人控制，前一个人先点「断开」。

## 指令

| 按钮 / 键盘 | 指令 | 动作 |
|---|---|---|
| 1 | `P1` | 开场 → 35° |
| 2 | `D75` | 缓慢收紧到 75°（4°/s） |
| 3 | `D180` | 缓慢收紧到 180° |
| 4 | `NUDGE` | 到 180° 后做两次 170↔180 的小幅来回 |
| 5 | `RECHARGE` | 4 秒平滑展开回到 0° |
| H | `HOME` | 平滑回正到 0° |
| S | `SWEEP` | 先回正，再 0→180→0（运动中会被禁用） |
| B | `BREATHE` | 在当前角度附近 ±5° 往复，直到收到下一条指令 |
| 空格 | `STOP` | 停在当前位置 |
| 滑杆 | `A<角度>` | 平滑走到指定角度 |
| — | `P0`–`P3` | 档位：满电 0° / 充足 35° / 疲惫 75° / 边界 180° |

在 Serial Monitor 里直接输入同样的指令也能控制，调试时不需要蓝牙。

## 保护机制

- **不会跳变**：每个动作都从当前角度开始插值。新指令会直接替换正在执行的动作，并从舵机当前所在的位置接着走。
- **软限位**：所有角度都被限制在 `MIN_ANGLE`–`MAX_ANGLE`（0–180°）之间。
- **断电记忆**：每次动作结束后把角度存进 flash。开机时先输出上次存下的角度，所以上电不会突然甩动（前提是断电期间没人用手拧过结构）。
- **空闲断开 PWM**：静止 0.8 秒后停止输出脉冲，舵机不再嗡嗡响。

## 可调参数（`EnergyGlassServo.ino` 文件顶部）

| 现象 | 改什么 |
|---|---|
| 0° 或 180° 时结构位置不对 | `PULSE_MIN_US` / `PULSE_MAX_US`（MG90S 一般在 500–2500µs 之间） |
| 到端点时舵机嗡嗡响、发烫（顶住了机械死点） | `MIN_ANGLE = 2`，`MAX_ANGLE = 178` |
| 舵机静止断开 PWM 后，杆子自己弹回去 | `DETACH_WHEN_IDLE = false` |
| 档位角度看起来区别不明显 | `PRESETS[4]` |
| 收紧太快或太慢 | `DRAIN_SPEED`（°/s），`MOVE_SPEED` |

舵机信号由 MG24 的硬件定时器 TIMER1 直接产生（`ServoPwm.h`），因为板子自带的 `analogWrite` 只有 1% 的占空比精度，不够驱动舵机。以后加其他功能时，别再占用 TIMER1。

## 蓝牙协议

| | UUID | 说明 |
|---|---|---|
| Service | `a3c10001-6d7e-4f2b-9b1a-2e5f0c8e4b10` | 设备名 `Energyglass` |
| CMD | `a3c10002-6d7e-4f2b-9b1a-2e5f0c8e4b10` | Write，ASCII 指令（见上表） |
| STATE | `a3c10003-6d7e-4f2b-9b1a-2e5f0c8e4b10` | Read / Notify，`角度,目标,是否运动,当前动作`，例如 `62.4,180,1,D180` |
