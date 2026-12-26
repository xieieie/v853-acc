# v853-acc

V853S 车机 ACC（点火）检测、休眠/唤醒恢复的应用逻辑与底层驱动代码整理。

本仓库从 V853S 应用工程与 V853 SDK 中摘取与 ACC 相关的自研代码、板级配置、测试程序和调试文档，按原相对路径组织，便于对照与回贴。

## 目录结构

| 目录 | 对应来源 | 说明 |
| --- | --- | --- |
| `app/lvgl-gui/` | 应用工程 `lvgl-gui/` | ACC 状态机、休眠宽限与收尾、无线关闭/恢复、GPADC/GPIO 按键灯与光感驱动、MPP 工作线程 |
| `app/runcarplay/` | 应用工程 `runcarplay/` | 主接口、投屏显示、蓝牙串口、Linux 板级/RTC 驱动 |
| `app/tests/` | 应用工程 `tests/` | ACC 休眠、无线、按键灯、后视投屏的仿真测试与日志校验脚本 |
| `sdk/lichee/linux-4.9/drivers/misc/` | SDK 同路径 | 内核 ACC 驱动 `sunxi-acc.c` 及 `Kconfig`/`Makefile` |
| `sdk/device/config/chips/v853/configs/sc1718v_nor/` | SDK 同路径 | `board.dts` 与 `linux/config-4.9` |
| `sdk/target/allwinner/v853-sc1718v_nor/` | SDK 同路径 | `wifi_funcs.sh` |
| `docs/` | 应用工程与 SDK 文档 | ACC 热启动实施计划、固件调试命令、SDK ACC 记录 |

## 核心链路

- **内核驱动**：`sdk/lichee/linux-4.9/drivers/misc/sunxi-acc.c` 占用 PE5，双边沿中断 + 50 ms 去抖，向用户态提供只读 `/dev/acc`（字符 `'1'` 表示 ON，`'0'` 表示 OFF；首次读取返回当前状态，后续 `poll`/`read` 等待变化）。挂起时检查 PMC 模式、IRQ 唤醒使能与启动顺序，满足条件时注册 AP-NMI（SPI 136）用于深睡唤醒，否则回退 PE5；恢复后重采样。
- **应用逻辑**：`app/lvgl-gui/ui/generated/PcmStandby/PcmStandby.c` 持续监听 `/dev/acc`，OFF 后进入 8 秒宽限期，来电则取消收尾；持续 OFF 时串行执行回首页、停预览/录像、异步刷盘、关闭无线、请求 `mem` 休眠。唤醒后由 `wlanPrepare.c` 恢复 GPADC2、SDC1/无线、蓝牙，并恢复录像与互联服务。
- **底层驱动**：`app/lvgl-gui/ui/generated/gpadc_gpio/` 实现按键、GPIO、按键灯、光感与触摸锁；`app/runcarplay/src/drivers/linux/` 为板级与 RTC 驱动。

## 测试与验证

主机侧仿真测试（需从应用工程根目录运行，以便脚本定位源码）：

```sh
sh tests/test_acc_standby.sh
sh tests/test_acc_wireless.sh
sh tests/test_acc_light.sh
sh tests/test_acc_rear_projection.sh
python3 tests/check_acc_recovery.py <app日志目录>
```

上板调试命令与判据见 `docs/firmware-debug-commands.md`，实施与验证记录见 `docs/ACC热启动实施计划.md` 和 `docs/sdk-README.md`。

## 说明

`sdk/` 下的 `board.dts`、`config-4.9`、`Kconfig`、`Makefile` 及 `wifi_funcs.sh` 为 SDK 原始文件的完整副本，用于保留 ACC 相关配置上下文；`sunxi-acc.c` 为本项目在 SDK 上新增/修改的驱动。SDK 原厂文件遵循其原有许可（内核部分为 GPL-2.0）。
