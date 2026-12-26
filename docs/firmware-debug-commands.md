# 固件调试命令手册（v853_sc1718v_nor）

适用固件：`out/v853-sc1718v_nor/tina_v853-sc1718v_nor_uart0_nor.img`
2026-12-08 打包，29,643,776 B，md5 `9bc6724633c7184241240e7f71a71d42`。

**本文所有命令均已从该固件解包核对过**（rootfs 273 个文件、usr 149 个文件），
并核对了 busybox 包实际生成的 applet 链接、内核开关、驱动 proc 节点、日志路径。
给现场命令前必须按第 0 节复核；**不要凭 Linux 通用经验假设命令存在**。

---

## 0. 给命令前的复核规则（强制）

1. **命令是否存在**——按优先级：
   - **busybox applet 的权威来源**：`out/v853-sc1718v_nor/compile_dir/target/busybox-1.27.2/ipkg-install/`
     下的符号链接（97 个），这是打包时真正安装进 rootfs 的 applet 清单。
   - **最终镜像的实际情况**：解包 rootfs/usr 后，对 `/bin`、`/sbin`、`/usr/bin`、`/usr/sbin`
     做 `find -type l -exec readlink {} \;`，`-> busybox` 的才是 applet，其余是独立程序或指向别的链接。
   - **不要用 `strings busybox | grep -qx <cmd>` 判断**：`strings` 默认最短 4 字符，
     `wc`/`od` 这类两字母 applet 即使存在也查不到；反过来也不能证明存在。
   - shell 内建（`echo`/`printf`/`test`/`cd`/`read`/`export`/`unset`）不需要文件。
2. **内核功能是否编译**：查 `device/config/chips/v853/configs/sc1718v_nor/linux/config-4.9`。
   本固件 `CONFIG_DEBUG_FS` 未开、`CONFIG_FTRACE` 未开 → `/sys/kernel/debug/` 不存在。
3. **打印是否编进内核**：`DISP2_DEBUG_LEVEL=0` → 没有 `[DISP]` 打印。
4. **驱动调试节点**：从驱动源码确认。RTL8733BS 的 proc handler 由 `RTW_PROC_HDL_*` 注册。
5. **日志路径**：从 `run.config` 和 app 二进制的字符串确认，别猜。

---

## 1. 固件里实际存在的命令（权威清单）

### 1.1 busybox applet（95 个，软链指向 `/bin/busybox`）

**`/bin`（rootfs，38 个）**
```
ash bash cat chmod chown cp date dd df dmesg echo fgrep grep kill ln lock login
ls mkdir mount mv passwd pidof ping ping6 ps pwd rm sed sh sleep sync touch
traceroute6 umount uname usleep vi
```

**`/sbin`（rootfs，26 个）**
```
getty hwclock ifconfig init insmod ip ipaddr iplink iproute losetup lsmod mdev
mkfs.vfat modprobe pivot_root poweroff reboot rmmod route start-stop-daemon
sysctl syslogd udhcpc watchdog
```

**`/usr/bin`（extend 分区，25 个）**
```
[ [[ awk basename cksum crontab cut dirname du env expr flock hexdump killall
less lsof md5sum seq setsid sha1sum sha3sum tail time top tr xargs
```

**`/usr/sbin`（extend 分区，4 个）**
```
chroot crond i2cdump i2cset rfkill udhcpd
```

> `ifdown`/`ifup` 在 busybox 包里有 applet，但最终镜像里被 Tina 网络脚本覆盖：
> `/sbin/ifup` 是独立脚本（1285 B），`/sbin/ifdown -> ifup`。
> 所以镜像里实际 busybox 链接是 **95 个**，而包里有 97 个。

### 1.2 非 busybox 的独立程序 / 其它链接（48 个）

**`/bin`**
```
busybox(353568B)  getprop(1849B, 我们加的垫片)  jshn(9368B)  mtop(17220B)  ubus(13516B)
```
`getprop` 只实现了 `persist.zj.BTmac`，其它 key 输出空 → hostapd 补丁走默认值。

**`/sbin`**
```
acc-daemon(2166B)  devstatus(200B)  fw_printenv(22520B)  fw_setenv->fw_printenv
hostapd->wpad  ifdown->ifup  ifstatus(273B)  ifup(1285B)  mkfs.jffs2(34612B)
netifd(108716B)  ubusd(21788B)  udevadm(234956B)  udevd(226816B)
wpa_cli(81560B)  wpa_supplicant->wpad  wpad(1601464B)
```

**`/usr/bin`**
```
HYACCOFF alsamixer amixer aplay arecord check_stream.sh eyesee-mpp fsck_msdos
getevent hotplug.sh ldd->../../lib/libc.so monitor-selfboot.sh setusbconfig
tinycap tinymix tinypcminfo tinyplay
ts_calibrate ts_finddev ts_harvest ts_print ts_print_mt ts_print_raw ts_test
ts_test_mt ts_verify
```

**`/usr/sbin`**
```
alsactl blkid i2cdetect i2cget i2ctransfer iw
```

### 1.3 shell 内建（无需文件）
```
cd echo printf test [ ] export unset set read exit ...
```
`printf`、`test` 没有对应文件，但 `ash` 内建可用。

---

## 2. 明确不存在的命令（禁止使用）

以下结论来自 97 个 applet 链接 + 镜像实际文件列表的双重核对：

| 不存在的命令 | 替代 |
|---|---|
| `head` | `sed -n '1p'`（sed 在 `/bin`） |
| `logread` | `dmesg` + 日志文件（见第 4 节） |
| `find` / `wc` / `sort` / `uniq` / `base64` | 设备上没有，拿到 PC 上处理 |
| `od` / `xxd` | `hexdump -C`（`/usr/bin`） |
| `strace` / `tcpdump` / `netstat` / `ss` | 没有，别给 |
| `iwconfig` | `iw`（`/usr/sbin`） |
| `hostapd_cli` | 没有。看 `/tmp/hostapd_wlan0.log` + `ps \| grep hostapd` |
| `timeout` | 没有。`cat /dev/acc` 可能阻塞，只能 Ctrl-C |
| `curl` / `wget` / `nohup` / `logger` / `zcat` | 没有 |

---

## 3. 已编译进固件的调试能力

| 能力 | 状态 |
|---|---|
| `CONFIG_LOG_BUF_SHIFT=18` | 内核日志缓冲 256 KB，`dmesg` 可保留较多内容 |
| `CONFIG_DEBUG_FS` | **未开** → 没有 `/sys/kernel/debug/`，不要给 `clk_summary` 之类命令 |
| `CONFIG_FTRACE` | **未开** → 无 ftrace/tracefs |
| `CONFIG_PROC_FS` / `SYSFS` / `DEVTMPFS` | 已开 |
| `DISP2_DEBUG_LEVEL` | **0** → 没有 `[DISP]` 打印，不要给 `dmesg \| grep DISP` |
| `CONFIG_SUNXI_MPP` | y（debugfs 桩，但 DEBUG_FS 未开，实际不可用） |
| RTL8733BS proc | `/proc/net/rtl8733bs/wlan0/<node>`，节点包括 `chan_plan`、`chplan_ver`、`chplan_id_list`、`country_code`、`country_code_map`、`btcoex`、`btcoex_dbg`、`btinfo_evt`、`btreg_read/write`、`chan_info`、`ch_utilization`、`best_channel`、`all_sta_info`、`adapters_status`、`bb_reg_dump` 等 |
| hostapd 日志 | `/etc/hostapd.conf` 里 `logger_stdout_level=0`、`logger_syslog_level=0`；启动期 IE 打印（`zj_hostapd_config_fill`）写入 `/tmp/hostapd_wlan0.log`。`-B` 后 stdout 关闭，运行中日志有限 |
| syslogd | 二进制存在，但开机启用的 `S??*` 里没有日志脚本（`back-S01logging` 前缀不会执行）→ **默认没跑 syslog**，hostapd 的 syslog 输出可能丢失 |
| app 日志 | E 版标记 `tf_ring=3`，查 `TF app.log ready` 等三行，卡上为 `/mnt/extsd/log/{app/app.log,bt/bt.log,link/link.log}`。D 版为 `tf_ring=1` 和根目录 `V853.LOG`，两版都支持 tools/read_tf_log.py 导出。C 版为 `ram_only=1`。三路内存日志在 `/tmp/log/{app,bt,link}`，开机和退出快照在 `/tmp/log/app/`，断电前导出。 |
| 蓝牙 MAC | `/data/vendor/bluetooth/btmac.txt`、`/tmp/bluetoothaddress`（app 写入）；垫片 `/bin/getprop persist.zj.BTmac` 可读 |
| ACC | 驱动 `/dev/acc`（读状态/写 1 触发断电），dmesg 打印含 `sunxi-acc`、`ACC off`、`ACC on` |
| 音频 | `amixer` / `alsamixer` / `aplay` / `arecord` / `tiny*` / `alsactl` 均存在 |

---

## 4. 按场景的验签命令

### 系统状态
```sh
cat /proc/version
cat /etc/openwrt_release
dmesg
ps
top
df -h
cat /proc/meminfo
cat /proc/uptime
cat /proc/mounts
ifconfig
ip addr
route
fw_printenv
```

### WiFi / AP（wlan0=AP，wlan1=OTA/联网 STA）
```sh
iw dev wlan0 info
iw dev wlan1 info
iw dev wlan1 link
cat /proc/net/rtl8733bs/wlan0/chan_plan
wpa_cli -i wlan1 status
wpa_cli -i wlan1 scan
cat /tmp/hostapd_wlan0.log
cat /tmp/wpa_wlan1.log
cat /tmp/udhcpd_wlan0.log
cat /tmp/udhcpc_wlan1.log
ps | grep hostapd
```

### 蓝牙 / 手机互联
```sh
cat /data/vendor/bluetooth/btmac.txt
cat /tmp/bluetoothaddress
/bin/getprop persist.zj.BTmac
ls /mnt/extsd/log/bt
ls /mnt/extsd/log/link
```

### ACC（点火）
```sh
dmesg | grep -i acc
cat /dev/acc          # 可能阻塞，Ctrl-C 退出
ps | grep acc-daemon
cat /etc/acc.conf
```

### 音频
```sh
amixer -D hw:audiocodec cget name='DAC volume'
amixer -D hw:audiocodec cget name='LINEOUT Output Select'
tinymix
```

### 应用日志 / 现场快照
```sh
ls /mnt/extsd/log/app
cat /mnt/extsd/log/app/boot-*.txt
cat /mnt/extsd/log/app/exit-*.txt
ls /tmp/log/app
```

### I2C / 触控
```sh
i2cdetect -y 0
i2cget -y 0 0x50 0x00
ts_print
```

---

## 5. 显示（disp）特别说明

当前内核 `DISP2_DEBUG_LEVEL=0`，**没有 `[DISP]` 打印**；
历史上用于抓 `dmesg | sed -n '/DISP/{p;n;p;}'` 的调试版本并未编译进这版固件。

如需排查显示问题，只能用：
- app 日志（`/mnt/extsd/log/app/`）
- `dmesg` 里的其它关键词（如 fb / hdmi / layer）
- 上层 API 的返回值打印

不要直接给 `dmesg | grep DISP` 这类命令。

---

## 6. 复核方法（以后照做）

```bash
# 1. busybox applet 权威清单（包安装时生成的 97 个链接）
find out/v853-sc1718v_nor/compile_dir/target/busybox-1.27.2/ipkg-install -type l -printf '%f\n' | sort

# 2. 从整包抽 rootfs/usr 分区（hsqs magic）
python3 -c "d=open('固件.img','rb').read();print(d.find(b'hsqs'),d.find(b'hsqs',d.find(b'hsqs')+4))"

# 3. 解包并列出命令，区分 busybox 链接与独立程序
unsquashfs4 -d /tmp/rfs rootfs.fex
for d in /tmp/rfs/bin /tmp/rfs/sbin /tmp/rfs/usr/bin /tmp/rfs/usr/sbin; do
  for f in "$d"/*; do
    [ -L "$f" ] && printf '%s -> %s\n' "$(basename "$f")" "$(readlink "$f")"
  done
done

# 4. 内核开关
grep -E 'CONFIG_(DEBUG_FS|FTRACE|LOG_BUF_SHIFT|PROC_FS)' config-4.9

# 5. 打印开关
grep 'DISP2_DEBUG_LEVEL' lichee/linux-4.9/drivers/video/fbdev/sunxi/disp2/disp/de/include.h

# 6. 驱动 proc 节点
grep -o 'RTW_PROC_HDL_[A-Z_]*("[^"]*"' drivers/net/wireless/rtl8733bs/os_dep/linux/rtw_proc.c
```
