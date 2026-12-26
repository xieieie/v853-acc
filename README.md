# v853-acc

V853S 车机 ACC（点火）检测、休眠/唤醒恢复的应用逻辑与底层驱动代码整理。

本仓库从**独立应用工程**和**全志官方 Tina-Linux SDK** 中摘取与 ACC 相关的自研代码、板级配置、测试程序和调试文档，按原相对路径组织，便于对照、回贴与移植到其他 V853 / Tina-Linux 板型。

> 说明：本仓库是代码摘录，不是可直接 `make` 的完整工程。源码需按「目录结构」中的映射回贴到完整应用工程与 SDK 对应路径后编译。

## 目录结构与来源映射

| 本仓库目录 | 来源 | 说明 |
| --- | --- | --- |
| `app/lvgl-gui/` | 应用工程 `lvgl-gui/` | ACC 状态机、休眠宽限与收尾、无线关闭/恢复、GPADC/GPIO 按键灯与光感驱动、MPP 工作线程、GPS/状态栏等关联模块，以及 `Makefile` |
| `app/runcarplay/` | 应用工程 `runcarplay/` | 主程序入口、投屏显示、蓝牙串口、`drivers/linux/` 板级与 RTC 驱动 |
| `app/tests/` | 应用工程 `tests/` | ACC 休眠、无线、按键灯、后视投屏的主机仿真测试与日志校验脚本 |
| `sdk/lichee/linux-4.9/drivers/misc/` | Tina-Linux SDK 同路径 | 内核 ACC 驱动 `sunxi-acc.c` 及 `Kconfig`/`Makefile` |
| `sdk/device/config/chips/v853/configs/sc1718v_nor/` | Tina-Linux SDK 同路径 | 板级设备树 `board.dts` 与内核配置 `linux/config-4.9` |
| `sdk/target/allwinner/v853-sc1718v_nor/` | Tina-Linux SDK 同路径 | rootfs 启动脚本 `wifi_funcs.sh` |
| `docs/` | 应用工程与 SDK 文档 | ACC 热启动实施计划、固件调试命令、SDK 的 ACC 验证记录 |

`sdk/` 下的 `Kconfig`、`Makefile`、`board.dts`、`config-4.9`、`wifi_funcs.sh` 为 SDK 原始文件的完整副本（用于保留 ACC 配置上下文）；`sunxi-acc.c` 为本项目在 SDK 上新增并迭代的内核驱动。

## 平台与交叉编译工具链

| 项目 | 实际配置 |
| --- | --- |
| 芯片 / 平台 | 全志 V853（sun8iw21p1），Cortex-A7 |
| 系统 SDK | **全志官方 Tina-Linux SDK**（buildroot/OpenWrt 体系，SDK 根目录含 `build/envsetup.sh`、`lichee/linux-4.9`、`device/config/chips/v853/`、`target/allwinner/`） |
| 板型 | `v853_sc1718v_nor-tina`（NOR 启动，设备树目录 `sc1718v_nor`） |
| 内核 | Linux 4.9，ACC 驱动内置 `CONFIG_SUNXI_ACC=y` |
| 交叉工具链 | `arm-openwrt-linux-muslgnueabi-`（OpenWrt/Linaro GCC 6.4.1，musl libc） |
| 工具链来源 | Tina SDK `prebuilt/gcc/linux-x86/arm/toolchain-sunxi-musl`，应用工程复制到 `toolchain/toolchain-sunxi-musl` |
| 架构编译选项 | `-march=armv7-a -mtune=cortex-a7 -mfpu=neon -mfloat-abi=hard`（硬浮点 NEON， musl ABI） |
| MPP 芯片宏 | `-DAWCHIP=0x1886`（主程序 `Makefile_sub`，全志 MPP 头文件依赖） |

**工具链一致性**：内核、MPP 库、LVGL GUI 和主程序必须使用同一套 musl 硬浮点工具链，不能与 glibc 工具链（如 `prebuilt/gcc/linux-x86/arm/toolchain-sunxi-glibc`）混用，否则运行期会出现 ABI / 符号不匹配。

## 编译链与打包流程

代码分为**应用层**和**SDK 整机层**两条独立的构建链：

### 1. 应用工程（ARM musl 交叉编译）

在完整应用工程根目录执行：

```sh
./autoPackall-gui      # 全量构建 GUI + 主程序，生成 AppUpdateCarplay.tgz
```

调用链如下：

- `lvgl-gui/Makefile`：`CC = ../toolchain/toolchain-sunxi-musl/toolchain/bin/arm-openwrt-linux-muslgnueabi-gcc`，编译 LVGL 与 `ui/generated/**`（含 `PcmStandby/`、`gpadc_gpio/`、`mppManager/`），`-O3 -g0`；`CONFIG_CARPLAY ?= 1` 控制 `-DENABLE_CARPLAY=1`
- `runcarplay/prj/linux/build.sh` → `make clean; make`（`Makefile` + `Makefile_sub` + `makeconfig`）：编译主程序 `runcarplay`，`-O2 -g -std=gnu++11 -DAWCHIP=0x1886`，产出拷贝到 `AppUpdateCarplay/carplay/`
- `arm-openwrt-linux-muslgnueabi-strip` 瘦身主程序，最后用 `tar cvf AppUpdateCarplay.tgz ./*` 打包（后缀是 `.tgz`，实际为**未压缩 tar**，核对清单用 `tar -tf`）

单独构建：`cd lvgl-gui && make`；`cd runcarplay/prj/linux && ./build.sh`。性能探针开关见 `makeconfig` 的 `CP_PERF_COMPILE` 与运行时 `CP_PERF_ENABLE`。

### 2. Tina-Linux SDK（内核 + 设备树 + rootfs + 整机镜像）

在 SDK 根目录执行（板型以实际 `lunch` 菜单为准）：

```sh
source build/envsetup.sh
lunch v853_sc1718v_nor-tina
make                       # 或按需 make kernel / make package/busybox-init-base-files/compile
make package/install target/install
pack                       # 生成 NOR 整机固件
```

与 ACC 相关的 SDK 改动点：

- `lichee/linux-4.9/drivers/misc/sunxi-acc.c`：`config SUNXI_ACC` 内置编译（`CONFIG_SUNXI_ACC=y`）
- `device/config/chips/v853/configs/sc1718v_nor/board.dts`：新增 `acc` 节点
- `device/config/chips/v853/configs/sc1718v_nor/linux/config-4.9`：打开 `CONFIG_SUNXI_ACC=y`
- `target/allwinner/v853-sc1718v_nor/busybox-init-base-files/`：移除旧 `acc-daemon`/`S14acc-daemon`/`acc.conf`，避免用户态关机与内核驱动争抢 PE5；`wifi_funcs.sh` 适配恢复流程
- 应用二进制集成到 SDK `app/app/carplay/runcarplay`。**只升级应用不会更新内核与设备树**，需分别验证应用升级包与整机镜像

## 硬件与接口协议

适用原理图 `V853_MOTO_V0.5_改板-0615.sch`：

- **ACC_DET → PE5**：高电平为 OFF，低电平为 ON（板级 `acc-off-level = <1>`）
- **AP-NMI 唤醒**：D20/Q15/R62 独立于 PE5 接入 AP-NMI（SPI 136）；驱动挂起时检查 PMC 模式、IRQ 唤醒使能与启动顺序，满足条件注册 AP-NMI 深睡唤醒，否则回退 PE5；恢复后重采样状态
- **`/dev/acc` 协议**：只读 misc 设备，字符 `'1'` 为 ON、`'0'` 为 OFF；首次读取返回当前缓存状态，之后 `poll`/`read` 等待变化；PE5 双边沿中断 + 50 ms 软件去抖
- **设备树节点**（`board.dts`）：

```dts
acc: acc {
    compatible = "allwinner,sunxi-acc";
    acc-gpios = <&pio PE 5 0 1 0 0>;
    acc-off-level = <1>;
    allwinner,acc-pmc = <&pmu0>;
    allwinner,acc-nmi = <&nmi_intc>;
    debounce-ms = <50>;
    wakeup-source;
    status = "okay";
};
```

- **用户态策略**：`app/lvgl-gui/ui/generated/PcmStandby/PcmStandby.c` 常开 `/dev/acc`，OFF 后进入 8 秒宽限期（`ACC_GRACE_MS`），期间来电取消收尾；持续 OFF 时串行回首页、停预览/录像、异步刷盘、关闭无线、请求 `mem` 休眠。唤醒后由 `wlanPrepare.c` 恢复 GPADC2、SDC1/无线、蓝牙、录像与互联服务

## 移植到其他板型检查清单

1. 确认 Tina SDK 版本与板型目录，核对 `lunch` 项、内核版本和 `prebuilt/gcc/linux-x86/arm/toolchain-sunxi-musl` 是否与当前 GCC 6.4.1 / musl 工具链一致
2. 将 `sdk/lichee/linux-4.9/drivers/misc/sunxi-acc.c` 与 `Kconfig`/`Makefile` 放入目标 SDK 同路径，开启 `CONFIG_SUNXI_ACC=y`（内置）
3. 按实际原理图核对 ACC 检测 GPIO、`acc-off-level`、去抖时间，以及独立唤醒源（AP-NMI）的硬件连接；若仅用普通 GPIO 唤醒，确认 `wakeup-source` 与 PMC 配置是否真正支持深睡唤醒
4. 删除或禁用原厂 `acc-daemon`/`S14acc-daemon`/`acc.conf`，避免与 `/dev/acc` 争抢同一 GPIO 或触发定时关机
5. 回贴 `app/` 下文件到应用工程对应路径，确认 `Makefile` 的 `COMPILE_PREX`、`-DAWCHIP=0x1886`、`CONFIG_CARPLAY` 与 `makeconfig` 一致
6. 上板核对 `/dev/acc` 首读与电平变化、内核日志 `sunxi-acc`/`ACC resume state`、应用日志 `[acc] OFF`→`prepare` 的 8 秒宽限、`enter mem` 与 `recovery done`，以及仅靠 ACC ON 能否唤醒

## 测试与验证

主机侧仿真测试（在完整应用工程根目录运行，以便脚本定位源码）：

```sh
sh tests/test_acc_standby.sh
sh tests/test_acc_wireless.sh
sh tests/test_acc_light.sh
sh tests/test_acc_rear_projection.sh
python3 tests/check_acc_recovery.py <app日志目录>
```

上板调试命令、休眠电流与录像/互联判据见 `docs/firmware-debug-commands.md`，完整实施与验证记录见 `docs/ACC热启动实施计划.md` 和 `docs/sdk-README.md`。

## 许可说明

`sdk/` 中来自全志官方 Tina-Linux SDK 的文件遵循其原有许可（内核驱动 `sunxi-acc.c` 为 GPL-2.0，见文件头 SPDX 标识）；`app/`、`app/tests/` 与 `docs/` 为本项目业务代码与文档。
