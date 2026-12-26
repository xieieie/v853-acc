#!/bin/sh
# ============================================================
# WiFi 管理函数库（start_wifi / stop_wifi）
# 适配 busybox ash（全志V853 Tina SDK 默认 shell）
#
# 2026-12-10：新增"从 /etc/hostapd.conf 读取 country_code 并写驱动"逻辑，
# 并删除写死 0x3E 到 chan_plan 的逻辑；其余保持原样（hostapd 启动方式等未改）。
# ============================================================

# PATH 必须包含所有二进制路径
export PATH="/usr/sbin:/usr/bin:/sbin:/bin:/usr/local/sbin:/usr/local/bin:$PATH"

# ---- 可调参数 ----
WIFI_AP_IFACE="wlan0"
WIFI_STA_IFACE="wlan1"
WIFI_AP_IP="192.168.1.1"
WIFI_AP_NETMASK="255.255.255.0"
WIFI_COUNTRY="CN"
WIFI_COUNTRY_PROC="/proc/net/rtl8733bs/${WIFI_AP_IFACE}/country_code"

# ---- 日志 ----
WIFI_LOG_TAG="[WiFi]"
log_info()  { echo "$WIFI_LOG_TAG $*"; }
log_warn()  { echo "$WIFI_LOG_TAG [WARN] $*" >&2; }
log_error() { echo "$WIFI_LOG_TAG [ERROR] $*" >&2; }

# 接口存在性检查
_iface_exists() { [ -d "/sys/class/net/$1" ]; }

# ============================================================
# start_wifi —— 启动 WiFi
# ============================================================
start_wifi() {
    log_info "--- WiFi 启动开始 ---"

    # 1. 创建运行目录
    mkdir -p /var/run /var/lib /var/lib/misc /var/run/hostapd /var/run/wpa_supplicant 2>/dev/null

    # 2. lo 回环必须 up
    ifconfig lo up 2>/dev/null || {
        log_error "lo 启动失败"
        return 1
    }

    # 3. AP 接口（wlan0）
    if _iface_exists "$WIFI_AP_IFACE"; then
        log_info "配置 $WIFI_AP_IFACE ..."

        # 2026-12-10 新增：从 /etc/hostapd.conf 读取国家码并写驱动
        # RTL8733BS 为自管理监管域，hostapd 的 country_code 不会下发到驱动
        if [ -f /etc/hostapd.conf ]; then
            _cc=$(sed -n '/^[[:space:]]*country_code=/{s/^[[:space:]]*country_code=//;p;q;}' /etc/hostapd.conf | tr -d '\r" ')
            if [ -n "$_cc" ]; then
                WIFI_COUNTRY="$_cc"
                if [ -w "$WIFI_COUNTRY_PROC" ]; then
                    echo "$_cc" > "$WIFI_COUNTRY_PROC" 2>/dev/null \
                        && log_info "驱动国家码设置为 $_cc" \
                        || log_warn "驱动国家码设置失败：$_cc"
                else
                    log_warn "$WIFI_COUNTRY_PROC 不存在，跳过国家码设置"
                fi
            fi
        fi

        ifconfig "$WIFI_AP_IFACE" up 2>/dev/null
        ifconfig "$WIFI_AP_IFACE" "$WIFI_AP_IP" netmask "$WIFI_AP_NETMASK" 2>/dev/null
        iw dev "$WIFI_AP_IFACE" set power_save off 2>/dev/null || true
    else
        log_error "接口 $WIFI_AP_IFACE 不存在"
        return 1
    fi

    # 4. STA 接口（wlan1，存在才配）
    if _iface_exists "$WIFI_STA_IFACE"; then
        log_info "配置 $WIFI_STA_IFACE ..."
        ifconfig "$WIFI_STA_IFACE" up 2>/dev/null
        iw dev "$WIFI_STA_IFACE" set power_save off 2>/dev/null || true
    else
        log_info "$WIFI_STA_IFACE 不存在，跳过 STA 接口初始化"
    fi

    # 5. 启动 AP 服务（hostapd + udhcpd，后台并行）
    log_info "启动 hostapd + udhcpd ..."
    {
        if [ -f /etc/hostapd.conf ]; then
            # -B：hostapd 在 setup-complete（AP-ENABLED）回调里才 daemonize 并返回，
            #     既不会永久阻塞调用者，也保证返回时 AP 已就绪。
            # 重复调用时避免多个 hostapd 争用 ctrl_iface。
            if [ -z "$(pidof hostapd)" ]; then
                hostapd -B /etc/hostapd.conf >/tmp/hostapd_wlan0.log 2>&1 || \
                    log_warn "hostapd 失败（/tmp/hostapd_wlan0.log）"
            else
                log_info "hostapd 已在运行，跳过"
            fi
        fi
        if [ -f /etc/udhcpd.conf ]; then
            # 重复调用时避免争用同一个 leases 文件和端口。
            if [ -z "$(pidof udhcpd)" ]; then
                touch /var/lib/misc/udhcpd.leases 2>/dev/null
                udhcpd -f /etc/udhcpd.conf "$WIFI_AP_IFACE" >/tmp/udhcpd_wlan0.log 2>&1 &
            else
                log_info "udhcpd 已在运行，跳过"
            fi
        fi
    } &

    # 6. 启动 STA 服务（接口存在才启）
    if _iface_exists "$WIFI_STA_IFACE"; then
        log_info "启动 wpa_supplicant + dhcp ..."

        # wpa 配置
        local wpa_cfg
        if [ -f /etc/wpa_supplicant.conf ]; then
            wpa_cfg=/etc/wpa_supplicant.conf
        else
            wpa_cfg=/tmp/wpa_supplicant.conf
            cat > "$wpa_cfg" <<EOF
ctrl_interface=/var/run/wpa_supplicant
ctrl_interface_group=0
ap_scan=1
update_config=1
country=$WIFI_COUNTRY
fast_reauth=1
EOF
        fi

        # wpa_supplicant：nl80211 优先，wext 兜底
        wpa_supplicant -B -i "$WIFI_STA_IFACE" -D nl80211 -c "$wpa_cfg" \
            >/tmp/wpa_wlan1.log 2>&1 || \
        wpa_supplicant -B -i "$WIFI_STA_IFACE" -D wext -c "$wpa_cfg" \
            >/tmp/wpa_wlan1.log 2>&1 || \
            log_warn "wpa_supplicant 失败（/tmp/wpa_wlan1.log）"

        # 后台扫描 + DHCP
        {
            wpa_cli -i "$WIFI_STA_IFACE" scan 2>/dev/null || true
            udhcpc -b -i "$WIFI_STA_IFACE" -q >/tmp/udhcpc_wlan1.log 2>&1 || true
        } &
    fi

    log_info "--- WiFi 启动请求已发出 ---"
    return 0
}

# ============================================================
# stop_wifi —— 停止 WiFi
# ============================================================
stop_wifi() {
    log_info "--- WiFi 停止开始 ---"

    for p in udhcpc wpa_cli wpa_supplicant udhcpd hostapd; do
        killall "$p" 2>/dev/null || true
    done

    # 强杀兜底
    sleep 0.5
    for p in udhcpc wpa_supplicant udhcpd hostapd; do
        killall -9 "$p" 2>/dev/null || true
    done

    # 接口 down
    for iface in "$WIFI_STA_IFACE" "$WIFI_AP_IFACE"; do
        _iface_exists "$iface" && ifconfig "$iface" down 2>/dev/null || true
    done

    rm -f /tmp/wpa_supplicant.conf /tmp/hostapd_wlan0.log /tmp/udhcpd_wlan0.log 2>/dev/null
    rm -f /tmp/wpa_wlan1.log /tmp/udhcpc_wlan1.log 2>/dev/null

    log_info "--- WiFi 停止完成 ---"
    return 0
}

# ============================================================
# 独立调用入口
# ============================================================
case "${1:-start}" in
    start)  start_wifi ;;
    stop)   stop_wifi ;;
    *)      echo "用法: $0 {start|stop}" >&2; exit 1 ;;
esac
