#!/usr/bin/env bash
# 一键：重启 hub（加载 screen-relay 转发器 + cameras ACL）+ 把 esp32s3-screen 设备类型改成 screen
# 在主机上运行（需要 sudo 重启 systemd 服务）：
#   bash /home/zhuww/work/ESP-32-Projects/boards/esp32s3-camview/setup-hub.sh
# 设备已由 agent 提前注册（type=generic，MQTT 密码已写进 src/secrets.h），
# 这里只做两件事：重启 hub + 把 type 改成 screen。
set -euo pipefail

HUB_URL="${HUB_URL:-http://127.0.0.1:3000}"
ADMIN_USER="${ADMIN_USER:-admin}"
ADMIN_PASS="${ADMIN_PASS:-admin123}"
DEVICE_ID="esp32s3-screen"

echo "==> 1/3 重启 mqtt-hub ..."
sudo systemctl restart mqtt-hub || {
  echo "!! systemctl 失败；若 hub 非 systemd 托管请手动重启，然后继续"
}
for i in $(seq 1 20); do
  if curl -s -m 2 -o /dev/null "$HUB_URL/"; then break; fi
  sleep 1
done

echo "==> 2/3 登录 ..."
TOKEN=$(curl -s -m 5 -X POST "$HUB_URL/api/auth/login" \
  -H 'Content-Type: application/json' \
  -d "{\"username\":\"$ADMIN_USER\",\"password\":\"$ADMIN_PASS\"}" \
  | python3 -c "import sys,json;print(json.load(sys.stdin)['token'])")

echo "==> 3/3 设备 type -> screen ..."
RESP=$(curl -s -m 5 -X PATCH "$HUB_URL/api/devices/$DEVICE_ID" \
  -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' \
  -d '{"type":"screen"}')
echo "$RESP" | python3 -c "
import sys,json
r=json.load(sys.stdin)
if 'id' in r:
    print('OK: 设备', r['id'], 'type =', r.get('type'), '| 在线状态', r.get('status'))
elif 'error' in r:
    print('注意:', r['error'])
else:
    print(json.dumps(r, ensure_ascii=False, indent=2))
"
echo "==> 完成。现在可以烧录固件了（先确保串口可见）："
echo "    pio run -d boards/esp32s3-camview -t upload --upload-port /dev/ttyUSB0"
