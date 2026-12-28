#!/bin/sh
# board_init.sh - GTMT 开发板上板初始化（加载驱动 / 建节点 / 设默认路由）
# 可重复执行；每次上电手动执行，或由 /etc/init.d/rcS 开机自动调用。
# 用法: sh /root/boot_init.sh
DRV=${DRV:-/root/drv}
GW=${GW:-192.168.1.102}

log() { echo "[board_init] $*"; }

# 1) 按顺序加载驱动模块（已加载的会失败，忽略即可）
for m in fs6818_led beep_driver relay_driver light_electric_driver key-zlg72128; do
    ko="$DRV/$m.ko"
    if [ ! -f "$ko" ]; then
        log "缺少驱动文件: $ko"
        continue
    fi
    if insmod "$ko" 2>/dev/null; then
        log "已加载 $m.ko"
    else
        log "$m.ko 加载失败或已加载"
    fi
done

# 2) LED 驱动不自动创建节点，手工创建 /dev/led（主 500，次 0）
if [ ! -c /dev/led ] && command -v mknod >/dev/null 2>&1; then
    mknod /dev/led c 500 0 && log "已创建 /dev/led"
fi

# 3) 设备节点权限：允许非 root 访问
chmod 666 /dev/led /dev/beep /dev/relay /dev/light_E 2>/dev/null

# 4) 等 eth0 就绪（开机时网络配置可能还没执行完），最多等 20 秒
i=0
while [ $i -lt 20 ]; do
    ifconfig eth0 2>/dev/null | grep -q 'inet ' && break
    sleep 1
    i=$((i + 1))
done

# 5) 默认路由指向虚拟机（板子出外网 / 连平台用）；已有默认路由则跳过
i=0
while [ $i -lt 5 ]; do
    route -n 2>/dev/null | grep -q '^0\.0\.0\.0' && break
    route add default gw "$GW" 2>/dev/null && break
    sleep 1
    i=$((i + 1))
done

# 6) 结果检查
echo "--- 设备节点 ---"
for n in /dev/led /dev/beep /dev/relay /dev/light_E /dev/i2c-2 /dev/ttyUSB1 /dev/ttyUSB2; do
    if [ -e "$n" ]; then
        echo "  OK    $n"
    else
        echo "  MISS  $n"
    fi
done

echo "--- 默认路由 ---"
route -n 2>/dev/null | grep '^0\.0\.0\.0' || echo "  未设置默认路由（检查网关 $GW 是否可达）"

echo "--- 已加载驱动 ---"
lsmod 2>/dev/null | grep -E 'fs6818_led|beep_driver|relay_driver|light_electric|zlg72128' || echo "  无"

exit 0
