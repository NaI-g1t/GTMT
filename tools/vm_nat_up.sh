#!/bin/sh
# vm_nat_up.sh - 虚拟机开机自动开启到开发板(192.168.1.0/24 -> NAT)的转发
# 由 systemd 服务 vm-nat.service 调用; 也可手动: sudo sh /usr/local/sbin/vm-nat-up.sh
NAT_IF=${NAT_IF:-ens36}
LAN_IF=${LAN_IF:-ens33}

# 1) 等 NAT 网卡出现并确保拿到 IP(开机时网卡可能还没就绪, 重试最多 20 秒)
i=0
while [ ! -d "/sys/class/net/$NAT_IF" ] && [ $i -lt 20 ]; do
    sleep 1
    i=$((i + 1))
done
ip link set "$NAT_IF" up 2>/dev/null
i=0
while ! ip -4 addr show "$NAT_IF" 2>/dev/null | grep -q 'inet '; do
    dhclient "$NAT_IF" 2>/dev/null
    ip -4 addr show "$NAT_IF" 2>/dev/null | grep -q 'inet ' && break
    sleep 1
    i=$((i + 1))
    [ $i -ge 20 ] && break
done

# 2) 开启 IP 转发
sysctl -w net.ipv4.ip_forward=1 >/dev/null 2>&1

# 3) iptables 规则(已存在则不重复添加)
iptables -t nat -C POSTROUTING -o "$NAT_IF" -j MASQUERADE 2>/dev/null || \
    iptables -t nat -A POSTROUTING -o "$NAT_IF" -j MASQUERADE
iptables -C FORWARD -i "$LAN_IF" -o "$NAT_IF" -j ACCEPT 2>/dev/null || \
    iptables -A FORWARD -i "$LAN_IF" -o "$NAT_IF" -j ACCEPT
iptables -C FORWARD -i "$NAT_IF" -o "$LAN_IF" -m state --state ESTABLISHED,RELATED -j ACCEPT 2>/dev/null || \
    iptables -A FORWARD -i "$NAT_IF" -o "$LAN_IF" -m state --state ESTABLISHED,RELATED -j ACCEPT
exit 0
