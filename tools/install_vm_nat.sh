#!/bin/bash
# install_vm_nat.sh - 在虚拟机 Ubuntu 里执行一次, 安装开机自动 NAT 转发服务
# 用法: bash /mnt/hgfs/share/geosample-terminal/tools/install_vm_nat.sh
set -e
SRC="$(cd "$(dirname "$0")" && pwd)/vm_nat_up.sh"
NAT_IF="${NAT_IF:-ens36}"
LAN_IF="${LAN_IF:-ens33}"

sudo cp "$SRC" /usr/local/sbin/vm-nat-up.sh
sudo chmod +x /usr/local/sbin/vm-nat-up.sh

sudo tee /etc/systemd/system/vm-nat.service >/dev/null <<EOF
[Unit]
Description=Auto NAT forwarding for FS6818 board
After=network-online.target
Wants=network-online.target

[Service]
Type=oneshot
Environment=NAT_IF=$NAT_IF LAN_IF=$LAN_IF
ExecStart=/usr/local/sbin/vm-nat-up.sh
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF

sudo systemctl daemon-reload
sudo systemctl enable vm-nat.service
sudo systemctl start vm-nat.service
sudo systemctl status vm-nat.service --no-pager | head -8
echo "[OK] vm-nat.service enabled"
