# v85x-sdk 修改记录

> 记录本 SDK 的本地修改，便于回溯和回退。
> 日期格式：`YYYY-MM-DD`；`out/` 下为构建产物，仅在与源码同步修改时备注，不作为修改依据。

---

## 2026-12-22 V853 SC1718V NOR 的 TF 卡热插拔修复复盘

板上 `/proc/sys/kernel/hotplug` 指向 `/sbin/mdev`。提交 `7e886342d` 启用了 udev 规则，但板级 `/usr/bin/hotplug.sh` 仍可直接挂载，绕过文件系统检查。以下记录适用于本板的 FAT 分区 `/dev/mmcblk0p1`。

| 固件 | 现场现象与原因 | 处理结果 |
| --- | --- | --- |
| V1 · `5ba3850ef` | mdev 的分区 add 事件已转交 `/etc/udev/hotplug-tf.sh`，但脚本在加锁时退出。固件有 `flock` 命令，内核却关闭了 `CONFIG_FILE_LOCKING`，`System.map` 中 `sys_flock` 与 `sys_ni_syscall` 同址。 | 未执行检查和挂载。能进入 `/mnt/extsd` 只说明目录存在。 |
| V2 · `tf-fix2` | 改用原子 `mkdir` 后，锁目录依赖的 `/run` 在镜像中缺失。串口报告 tmpfs 挂载失败，脚本等待最多 30 秒后退出。 | 模拟测试替换了锁路径，漏掉了这一启动条件。 |
| V3 · `tf-fix3` | 锁改用 `pseudo_init` 已挂载的 `/tmp/.tf-hotplug.lock`，同时在 rootfs 中创建 `/run`。 | ADB 确认首次检查修正了 FSInfo 空闲簇提示，返回 0，VFAT 读写挂载成功。间隔 12 秒采样，前后摄录像文件均持续增长。 |

### 当前行为

重复 add 遇到设备已挂载或挂载点已占用时直接跳过，避免打断录像。首次执行 `fsck_msdos -pfS`，返回 4 表示有修改，最多强制复查两次，最终只有返回 0 才挂载。挂载成功后才创建 `/tmp/.tf_fsck_done`，本次开机后续插卡使用 `-pS`。该标记按本次启动共享，不区分不同卡。

### V5 · FAT 写回及无卡调试

旧版低内存实现把 FAT32 表项数当成写入字节数，复查仍会在相同簇号报错。V5 以 12 KiB 为一块读写，保留 FAT32 高四位、末尾填充及非镜像模式的非活动 FAT。历史故障镜像中，交叉链修复后第二轮才发现新的丢失簇，第三轮返回 0。自动修复可能清除丢失簇，有重要录像的卡先做整卡备份。

主机安装 dosfstools 和 mtools 后，可执行 `python3 package/allwinner/fsck_msdos/tests/writeback.py qemu-arm-static -L ROOTFS FSCK_BINARY`，将最后两个路径替换成解包的根目录和 ARM 版检查工具。测试仅操作临时镜像。

普通 `pack` 不附带无线调试包。开发板可在 `out/v853-sc1718v_nor/wifi-adb-kit/board/` 放置已验证的 adbd、公钥 adb_keys 和 start.sh、join.sh、stop.sh，执行 `V853_WIFI_ADB_DEBUG=1 pack`。调试版在可信网络中通过串口执行 `sh /opt/work/wifi-adb/start.sh`，按提示连接 wlan1。使用板载热点时追加参数 `wlan0`。执行 `sh /opt/work/wifi-adb/stop.sh` 停止。调试版提供 root shell，不用于量产。

### 板载分区

本板的 app 分区交给 `rc.local` 以 JFFS2 挂到 `/opt/work`。UDISK 仅有两个 64 KiB 擦除块，低于内核 JFFS2 要求的五个。挂载失败时保留数据并继续扫描 TF 卡，未修改分区表。

### 验收方法

先核对目标内核配置、镜像中的目录和启动时序。插卡冷启动后在板上执行以下只读检查。

```sh
cat /proc/sys/kernel/hotplug
cat /tmp/hotplug-tf.log
ls -l /tmp/.tf_fsck_done
grep ' /mnt/extsd ' /proc/mounts
ls -l /mnt/extsd/recorder/*/
```

确认日志先检查再挂载，挂载记录包含 `/dev/mmcblk0p1 /mnt/extsd vfat rw`，间隔数秒复查两路录像文件大小。重复事件和挂载失败后重试已做模拟测试。反复物理拔插、异常断电及录像回放仍待实机验证。

---

## 2026-12-24 ACC 深睡与恢复验证

V853_MOTO_V0.5_改板-0615.sch 上 ACC 分两路。D12、R57、Q10、R70 接 ACC_DET（PE5），D20、R29、Q15、R62 接 AP-NMI，R62 标注 100 Ω，R56 通往 PWR-ON 但标注 NC。PWR_EN0 经 Q7、R63、Q6 控制 PS。PWR-EN1 经 RS36 控制 US8，DCDC3 经 RP7 供 VCC-DRAM。实装以板上测量为准。

SC1718V NOR 的 sunxi-acc.c 在运行时用 PE5，挂起时检查 PMC 模式、IRQ 唤醒使能和启动顺序，满足条件时注册 AP-NMI（SPI 136）。条件不满足时回退到 PE5。回退无法处理已注册但物理线路不通的情况。固件 optee_sun8iw21p1-monitor.bin 的待机路径按四项参数的按位或取反再与 0x1c0，当前 board.dts 设为 0x140，pmc_boot_seq 为 0，保留 SEQ1。更换 monitor 或调整电源时序需要重新核对。

本次用户重新打包上板测得 1.5–1.6 mA。另存的 ACC-PMC-recovery-test.img 配套应用采用 8 秒宽限和无线恢复重试，尚未上板。再次打包前核对 SDK app/app/carplay/runcarplay 与应用发布目录。隔离打包时同步本次内核生成的 .board.dtb.dts.tmp，检查 boot_package_nor.fex 内实际 DTB。

联调时可检查内核日志 ACC wake=AP-NMI 和唤醒后 /sys/class/pmc/powon_status 的 IRQ_WAKE。记录 TP19 低、TP20 高、TP23 低及 TP56 的 DRAM 电压，测量稳定输入电流。快速来电、正常休眠、恢复中再次断 ACC 分别测试。检查进程连续、前后录像文件增长和可播放性、触摸、自动亮度、GPS 数据、蓝牙与手机实际投屏回连。应用仓库 tests/check_acc_recovery.py 可按从旧到新排列的 app 日志筛查异常轮次，进程存在不能证明功能正常。

## 2026-12-24 ACC 休眠外设供电

适用图纸为 V853_MOTO_V0.5_改板-0615.sch。应用配套版本为 viidure 的 6e5a377。测试镜像 ACC-Power-test.img 使用独立打包目录中的配套程序。重新打包时核对 app/app/carplay/runcarplay 与应用发布目录一致。仅更新应用不会更新内核和设备树。

| 对象 | 图纸网络及器件 | 休眠行为及检查点 |
|---|---|---|
| 前后摄像头 | UU1-D P23 PH2 → USB-DRVVBUS → R22 → F_CAM_POWER → Q1、R45、Q4 → F2 → CAM_FORESIGHT_5V | gpio_pin_4 拉低。以 J18 的 2 脚地为参考，1 脚正常约 5V，休眠应降至接近 0V。3、4 脚分别为后、前视频 |
| 视频解码 | PA18/PA20 复位，PA19/PA21 接 PWDN 网络和 R90/R159 上拉 | VIN 关闭采集链路时压低 RESET、PWDN 并关闭 MCLK。TP2804 的供电还有共享电源，单看 PWDN 无法判断插座 5V |
| GPS 和触摸 | UU1-D AA2 PG7 → DC1SW_ON → Q3、Q2 → DC1SW。RP50、B3 通向 J18 第 6 脚，RP47 通向 VCC-CTP | gpio_pin_2 拉低。图上 RP26 也从 DCDC1 接向 VCC-CTP。核对实装，若 RP26 和 RP47 同时导通，触摸和 GPS 都可能经此路径继续取电 |
| 无线与存储 | PH15 控制 WL_REG_ON，PE8 控制 BT_RST_N。RP95 供无线，RP18 供 TF 卡，均接 DCDC1 | 停服务、解绑 SDC1 并撤销无线使能。SDC0 保持原存储流程，保留共享电源 |
| 显示和功放 | PD20 控制背光，PH4 控制 PA-SHDN | 沿用显示和音频驱动的休眠处理。功放还通过 B5 接 5VIN |

应用保留 10 秒宽限期。内核 vin_core.c 的挂起和恢复流程负责关、开采集链路，tp2804_mipi.c 的 sensor_power 配对管理时钟。gpio-sunxi.c 在 suspend_late 保存输出并拉低板级指定引脚，resume_early 仅恢复原先为高的输出，每路等待 20 ms。ACC 输入 PE5 保持唤醒能力。无线关闭有异常会记录日志并继续尝试挂起。来电取消或挂起失败后收到来电也会恢复已停服务。

联调时在相同输入电压和相同外设条件下，记录双摄、单摄、无摄的稳定休眠电流及 J18 的 1、6 脚电压。检查 PH2、PG7 的 suspend level 和 resume level、两路 VIN power、wireless off、mem write end 以及 recovery done。验证短时断 ACC、收尾时来电、连续休眠唤醒，检查双路画面及录像文件、触摸、GPS、蓝牙、热点和投屏。若 PH2 已低而 J18 第 1 脚仍有 5V，按 R22、Q1、Q4、F2 顺序查实装和电平。

## 2026-12-15 ACC 热启动

### 接口和分工

- `lichee/linux-4.9/drivers/misc/sunxi-acc.c` 和同目录 Kconfig 保留内置 ACC 监测，移除定时关机和写设备关机。`/dev/acc` 只读，首读返回当前状态，之后通过 poll/read 获取变化。字符 `0` 为 OFF，`1` 为 ON。
- `device/config/chips/v853/configs/sc1718v_nor/board.dts` 使用 PE5，高电平为 OFF，双边沿去抖 50 ms，启用 wakeup-source。驱动挂起前检查 ACC，ON 时拒绝挂起，恢复时重采样。
- `target/allwinner/v853-sc1718v_nor/busybox-init-base-files` 移除 S14acc-daemon、acc-daemon 和 acc.conf，避免关机或卸载分区。wifi_funcs.sh 用 sed 读取第一个国家码，兼容没有 head 的固件。
- `app/app/carplay/runcarplay` 负责熄屏、10 秒取消窗口、回首页、媒体收尾、会话重启、请求 mem 和唤醒恢复。应用未运行时不再有 ACC 定时关机保护。

### 构建与核验

1. 从独立应用工程全量构建并更新 app 分区程序。板型为 v853_sc1718v_nor-tina，宿主机用 GNU awk。重建 busybox-init-base-files 和 rootfs，重编内核和 DTB 后 pack。仅更新应用无法停用旧关机逻辑。
2. 核对 System.map 有 sunxi_acc_suspend、sunxi_acc_resume，无 acc_poweroff_work。核对打包的 sunxi.fex 中 acc 节点有 wakeup-source，rootfs 无旧守护和启动项，app.fex 的程序与应用工程一致。
3. 上板确认 ACC OFF 后立即熄屏，10 秒内来电保持原页面、录像与投屏。持续 OFF 时核对应用日志中的 prepare、MPP stop、enter mem，测量电流并确认仅靠 ACC ON 能唤醒。检查内核 ACC resume state 和应用 recovery done，验证双路文件、AUTO、AP/STA、投屏、蓝牙和 GPS。
4. 回退时将内核、DTB、rootfs 和应用一起恢复到本次改动前的完整镜像。基线为 `55e7eace8`。旧协议的 shutdown_at_start 只控制守护首读，不能取消内核上电时的关机任务。

---

## 2026-12-15 合并同事 SDK（hostapd 静态补丁 / 内核配置 / 分区表）

> 来源：`v85x-sdk_hostapd_BT_newlib_wifi_CC_CH_camera_hos_swap`（同事 SDK）。按用户要求"全部照同事的改动来"。

### 本次改动

1. **hostapd CarPlay 厂商 IE 补丁**：采用同事静态版，固定 IE `DD0800A0400000020021`。
   - 文件：[`package/network/services/hostapd/patches/999-zj-hostapd-config-fill.patch`](package/network/services/hostapd/patches/999-zj-hostapd-config-fill.patch)
   - 我方原 getprop 动态版保留在 `package/network/services/hostapd/999-zj-hostapd-config-fill.patch.bak-dynamic-20261215`。
   - 已编译验证：`make package/network/services/hostapd/compile` 通过，`wpad` 二进制含 `DD0800A0400000020021`、无 `getprop persist` 残留。

2. **内核配置**：`config-4.9` 与 `lichee/linux-4.9/.config` 整体采用同事版本。
   - 文件：[`device/config/chips/v853/configs/sc1718v_nor/linux/config-4.9`](device/config/chips/v853/configs/sc1718v_nor/linux/config-4.9)、`lichee/linux-4.9/.config`
   - 差异（我方 → 同事）：
     - `CONFIG_LOG_BUF_SHIFT` 18 → 14
     - `CONFIG_SUNXI_MPP` y → not set
     - `CONFIG_VIDEO_GOOGLE_VP9_DECODER_SUNXI` y → not set
     - `CONFIG_PIPELINE_RESET=y`（两边一致，用于 TP2802 摄像头重插恢复）
     - 删去我方注释块（合并修复说明、ACC/DEBUG_FS 说明），新增 `DYNAMIC_DEBUG/GCOV_KERNEL/IRQ_DOMAIN_DEBUG/LKDTM/USB_GADGET_DEBUG_FS` 显式关闭项（默认值，无功能变化）
   - 备份：`device/config/chips/v853/configs/sc1718v_nor/linux/config-4.9.bak-20261215-ours`、`lichee/linux-4.9/.config.bak-20261215-ours`（后者受 `.gitignore` 忽略，仅本地磁盘保留）。

3. **分区表**：`sys_partition_nor.fex` 采用同事版本。
   - 文件：[`device/config/chips/v853/configs/sc1718v_nor/linux/sys_partition_nor.fex`](device/config/chips/v853/configs/sc1718v_nor/linux/sys_partition_nor.fex)
   - 差异（我方 → 同事）：
     - `app` 39168 → 38912 扇区（−128KB）
     - `private` `keydata = 1` → `keydata = 0x8000`
     - `boot-resource` 512 → 768 扇区（+128KB）
   - 备份：`device/config/chips/v853/configs/sc1718v_nor/linux/sys_partition_nor.fex.bak-20261215-ours`。

4. **12-14 已合并的同事改动**（详见下方对应日期章节）：
   - TP2802 摄像头 I2C 轮询热插拔 + 蓝屏 + 重插恢复（`tp2804_mipi.c`，三方合并保留我方 11-06 改动）
   - WiFi 国家码从 `/etc/hostapd.conf` 写入驱动（`wifi_funcs.sh`，保留我方 hostapd/udhcpd 去重）
   - TF 卡热插拔 fsck/挂载（`10-tf.rules`、`hotplug-tf.sh`）

5. **CarPlay 二进制替换**（2026-12-15 补充）：按用户要求将 app 区二进制替换为同事版本。
   - `app/app/carplay/runcarplay`：我方 12-07（6,743,400B，md5 `88161f6c...`）→ 同事 12-14（6,764,048B，md5 `74e9f644...`）
   - `app/app/carplay/gocsdk`：我方 11-24（579,640B，md5 `ffae86d0...`）→ 同事 12-09（579,640B，md5 `207df532...`）
   - 我方旧版备份：`app/app/carplay/runcarplay.bak-20261215-ours`、`app/app/carplay/gocsdk.bak-20261215-ours`

### 风险（已确认采用，后续可回退）

- **`CONFIG_SUNXI_MPP` 关闭**：全志 MPP 多媒体框架关闭，录像硬件编码 / 硬件解码可能失效或退回软解，直接影响录制与播放。**风险高**。
- **`CONFIG_VIDEO_GOOGLE_VP9_DECODER_SUNXI` 关闭**：VP9 硬解关闭，VP9 内容退化到软解或无法硬解。
- **`CONFIG_LOG_BUF_SHIFT` 18→14**：dmesg 日志缓冲区从 256KB 降到 16KB，录像卡死、LVGL 卡死等排障时日志容易丢失，排障能力下降；功能本身不受影响。
- **`private` 分区 `keydata=1`→`0x8000`**：SDK 说明 `keydata=1` 表示"重新量产数据不丢失"。`0x8000` 是 `user_type` 的典型值，若量产工具按非 1 解析，刷机/量产会清空 `private` 分区，密钥、证书等不可恢复数据可能丢失。**风险最高**，量产前务必验证。
- **`app` 分区缩小 128KB**：app.fex 可用空间减少 128KB，后续应用二进制增大时更易撞容量上限（`boot-resource` 同步 +128KB，总分区大小不变）。
- **hostapd 补丁改为静态 IE**：厂商 IE 固定为 `DD0800A0400000020021`，不再随设备 BT MAC / AP MAC / 型号动态变化；如 CarPlay 发现逻辑依赖这些动态字段，可能受影响。
- **CarPlay 二进制替换**：`runcarplay`/`gocsdk` 直接采用同事 12-14 / 12-09 的二进制，无法确认是否包含我方 12-07 版本的录像修复（如 muxer SwitchFd 双工 fd 泄漏、`SendVideoStreamSync` 500ms 超时、StopChn 顺序等）；若同事版本未包含这些修复，录像建文件失败/空 `.ts`/删文件卡死等问题可能回归，需实机回归验证录像链路。

### 回退方法

- **内核配置 / 分区**：用同目录备份覆盖即可回退：
  ```bash
  cp device/config/chips/v853/configs/sc1718v_nor/linux/config-4.9.bak-20261215-ours \
     device/config/chips/v853/configs/sc1718v_nor/linux/config-4.9
  cp device/config/chips/v853/configs/sc1718v_nor/linux/sys_partition_nor.fex.bak-20261215-ours \
     device/config/chips/v853/configs/sc1718v_nor/linux/sys_partition_nor.fex
  cp lichee/linux-4.9/.config.bak-20261215-ours lichee/linux-4.9/.config
  ```
- **hostapd 补丁**：恢复到动态版：
  ```bash
  cp package/network/services/hostapd/999-zj-hostapd-config-fill.patch.bak-dynamic-20261215 \
     package/network/services/hostapd/patches/999-zj-hostapd-config-fill.patch
  ```
- **CarPlay 二进制**：恢复我方旧版：
  ```bash
  cp app/app/carplay/runcarplay.bak-20261215-ours app/app/carplay/runcarplay
  cp app/app/carplay/gocsdk.bak-20261215-ours app/app/carplay/gocsdk
  ```
- **整套合并**：`git revert <本次合并提交>` 或 `git checkout <合并前提交> -- <文件>`。

---

## 2026-12-12 TP2802 热插拔（方案A）+ 蓝屏 + 重新插入恢复

文件：[`tp2804_mipi.c`](lichee/linux-4.9/drivers/media/platform/sunxi-vin/modules/sensor/tp2804_mipi.c)

### 方案A：I2C 轮询热插拔

- 每 200ms 轮询 `0x01` 的 `VDLOSS`（bit7，0=有视频，1=丢失）；单轮约 4ms I2C 事务，CPU 占用 <1%。
- 先读 `0x40` 判断 page（`0x00`=decoder，`0x08`=MIPI），非 decoder page 跳过本轮。
- 状态变化时在对应 i2c client 上发 uevent（`SENSOR_RAVAL`、`SENSOR_INDEX`）。
- sysfs：`tp2802_vdloss`、`tp2802_present`（`-1` 未知、`0` 无、`1` 有）。

### 蓝屏输出

`sensor_reg_init()` 在回到 decoder page 后写 `0x2A=0x34`（AUTO：无信号 free-run 出蓝屏，有信号正常透传），保证摄像头拔出后 VI 不断流、录像继续。

### 重新插入恢复（VIN pipeline reset）

实测重新插入后 TP2802 侧重新初始化无法恢复：VIN 的 CSIC DMA 已经没有中断，持续报 `scalerX frame lost`，说明卡在 VIN 接收侧，必须重启整个采集 pipeline。因此启用内核已有的 pipeline reset 机制：

- 配置文件：[`config-4.9`](device/config/chips/v853/configs/sc1718v_nor/linux/config-4.9)
  `CONFIG_PIPELINE_RESET=y`（原为 not set）。
- VIN 每个帧中断都会 `vin_timer_update(vinc, 2000)` 重置 2 秒定时器；只有连续 2 秒没有 CSIC DMA 中断时，`vin_time_handle()` 才会调度 `__vin_pipeline_reset_handle()`。
- 该处理会按顺序执行整条 pipeline 的 `s_stream(0)` → `close` → `open` → `s_stream(1)`，其中 sensor 的 `s_stream(1)` 会重新调用 `sensor_reg_init()`，从而同时恢复 CSI 接收和 TP2802 输出。
- 正常出流时每帧都会重置定时器，不会触发复位；拔出时蓝屏帧持续存在，也不会触发。

驱动侧不再做重新插入后的 `sensor_reg_init()`，避免与 pipeline reset 重复初始化；只在拔出事件时重写 `0x2A=0x34` 保持蓝屏。

### 回退

- 原始驱动：`tp2804_mipi.c.orig-20261212`
- 仅方案A（无蓝屏/恢复）：`tp2804_mipi.c.bak-20261212` 或 `tp2804_mipi.i2c-detect-20261212.patch`

---

## ACC 接口

现行协议和验证步骤见本文件顶部的 ACC 热启动记录。旧关机协议可从提交 `49ae026c8` 查看。

---

## 2026-12-10 wifi_funcs.sh 启动时读取 hostapd.conf 国家码

### 背景

- RTL8733BS 驱动为 `REGULATORY_WIPHY_SELF_MANAGED`，`iw reg set` 和 hostapd 的 `country_code` 不会下发到驱动。
- App 层把国家码/信道保存在 `/etc/hostapd.conf`；驱动国家码需写到 `/proc/net/rtl8733bs/wlan0/country_code`。
- 新增“读取并设置国家码”逻辑，并删除写死 `0x3E` 到 `chan_plan` 的逻辑；其余（hostapd 启动方式、STA 流程、hostapd.conf 内容）保持不变。

### 修改文件

- `target/allwinner/v853-sc1718v_nor/busybox-init-base-files/etc/init.d/wifi_funcs.sh`

### 修改内容

- 新增变量 `WIFI_COUNTRY_PROC`。
- `start_wifi()` 配置 `wlan0` 时：
  - 从 `/etc/hostapd.conf` 读取 `country_code=`；
  - 写入 `/proc/net/rtl8733bs/wlan0/country_code`；
  - 同步 `WIFI_COUNTRY`，供 wpa_supplicant 兜底配置使用。
- 删除 `WIFI_CHAN_PLAN` 变量和 `echo 0x3E > chan_plan` 代码，信道计划改由驱动按国家码映射。
- 其余逻辑未改。

### 注意

- 已删除 `0x3E` 写入，驱动信道计划现在完全由 `country_code` 映射决定（例如 CN → `0x06`）。
- `hostapd.conf` 未修改。

### 回退

```bash
cp target/allwinner/v853-sc1718v_nor/wifi_backup/wifi_funcs.sh.orig \
   target/allwinner/v853-sc1718v_nor/busybox-init-base-files/etc/init.d/wifi_funcs.sh
```

### 验证

- `sh -n` 通过；
- 与原始 `wifi_funcs.sh.orig` 的 diff 仅包含新增的国家码读取/设置块。

### 历史

- 12-09/12-10 早期的 `wifi_custom.conf` 方案、hostapd.conf 模板化改动均已回退，备份见 `target/allwinner/v853-sc1718v_nor/wifi_backup/`（`wifi_funcs.sh.v1/v2/v3`）。

---

## 2026-12-08 TF(SD) 卡上电/热插拔自动修复与挂载

> 本节记录早期 udev 方案。V853 SC1718V NOR 当前的挂载入口、返回值处理和验收方法见文首 2026-12-22 复盘。

### 背景

主板 TF 卡走 `sdc0`（DTS 中 `cd-gpios`、4-bit、可移除），对应 `/dev/mmcblk0p1`。原 SDK 中已存在 udev 修复脚本，但调用它的规则全部被注释，且脚本写死了设备路径、每次强制全盘 fsck，实际不会在上电时修复/挂载 TF 卡。

### 修改文件

- `package/busybox-init-base-files/files/etc/udev/rules.d/10-tf.rules`
- `package/busybox-init-base-files/files/etc/udev/hotplug-tf.sh`

### 修改内容

1. `10-tf.rules`
   - 保留原始三条注释规则用于回退；
   - 新增启用的规则：
     - `ACTION=="add", SUBSYSTEM=="block", KERNEL=="mmcblk0p1", RUN+="/etc/udev/hotplug-tf.sh %k add"`
     - `ACTION=="remove", SUBSYSTEM=="block", KERNEL=="mmcblk0p1", RUN+="/etc/udev/hotplug-tf.sh %k remove"`
   - 开机时 `/etc/init.d/S10udev` 会执行 `udevadm trigger --action=add`，因此已插卡的情况下上电即触发一次修复和挂载。

2. `hotplug-tf.sh`
   - 设备路径由硬编码 `/dev/mmcblk0p1` 改为使用 udev 传入的 `/dev/$1`；
   - fsck 参数由固定 `-pfS` 改为：
     - 每次上电首次：`-pfS`（全量检查）；
     - 之后热插拔：`-pS`（仅检查 dirty 文件系统）；
     - 用 `/tmp/.tf_fsck_done`（tmpfs）区分，重启自动失效；
   - fsck 前若已挂载先 `umount /mnt/extsd`，禁止在挂载状态下 fsck；
   - 校验 `fsck_msdos` 返回值：`0`/`4`（已修复）继续挂载，其它视为失败并跳过挂载；
   - 日志统一追加到 `/tmp/hotplug-tf.log`；
   - 校验参数、动作以及只处理 `mmcblk*p*` 分区节点。

### 回退方法

- `10-tf.rules`：删除新增的两条 `ACTION==...` 规则，或重新注释。
- `hotplug-tf.sh`：文件末尾保留了完整原始版本注释块，恢复该块并删除新实现即可。

### 编译/验证

```bash
make package/busybox-init-base-files/compile
make package/install target/install
pack
```

板上验证：

```sh
udevadm control --reload-rules
udevadm trigger --action=add --sysname-match=mmcblk0p1
cat /tmp/hotplug-tf.log
mount | grep extsd
```

说明：`fsck_msdos` 仅支持 FAT12/16/32；exFAT/ext4 卡不适用。

---

## 2026-12-07 hostapd 增加 CarPlay 厂商自定义 IE（vendor_elements）

### 背景

CarPlay / AirPlay 无线投屏发现需要在 Beacon / Probe Response 中携带 Apple 厂商自定义元素（Vendor Specific IE，0xDD）。板上实际运行的是 `wpad-basic-openssl` 提供的 `/sbin/wpad`（`/sbin/hostapd` 为其软链），原 `wpa_supplicant_rtk` 包中的 hostapd 代码不会被编译，因此以补丁形式打入 wpad 使用的 hostapd 源码（hostapd-2020-06-08）。

### 修改文件

- 新增：`package/network/services/hostapd/patches/999-zj-hostapd-config-fill.patch`
- 参考备份：`package/network/services/hostapd/999-zj-hostapd-config-fill.patch.bak`（更完整的 Android 风格实现，读取 getprop 动态拼 IE）

### 修改内容

- 目标文件：`hostapd/config_file.c`
- 在 `hostapd_config_fill()` 之后新增 `zj_hostapd_config_fill(struct hostapd_bss_config *bss)`：
  - 构造厂商元素 `DD0800A0400000020021`；
  - 转为二进制后写入 `bss->vendor_elements`，供 Beacon / Probe Response 携带。
- 在 `hostapd_config_read()` 配置解析循环结束后、`fclose(f)` 之前调用：
  - `zj_hostapd_config_fill(conf->last_bss);`
- 补丁编号 `999-`，保证在已有补丁之后应用。

### 生效方式

该补丁编译进 `wpad-basic-openssl`，需重新编译并重装 rootfs：

```bash
make package/network/services/hostapd/compile
make package/install target/install
pack
```

验证：抓包或查看 Beacon 中是否带有 `DD 08 00 A0 40 00 00 02 00 21` 厂商元素。

---

## 2026-08-08 BSD 功能：内核开启 NNA VIP driver

来源：原 `readme.txt` 记录。

- 修改内容：`kernel menuconfig` 中开启 `nna vip driver`。

---

## 记录约定

- 每次修改 SDK 时，在本文件顶部按日期新增一节（最新在上）。
- 每节至少包含：背景、修改文件、修改内容、回退方法、编译/验证方式。
- 源码修改必须保留可回退信息（原始内容注释或 `.bak`），不要只改 `out/` 生成目录。
