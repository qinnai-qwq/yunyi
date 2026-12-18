#!/usr/bin/env bash
# 手动验证：P2P 打洞失败 → 房主自动回退到中继建房
# 用法：bash tools/p2p_fallback_check.sh
set -u
cd "$(dirname "$0")/.."
EXE="./x64/Release/云驿.exe"
WORK="./tools/smoke/out/p2pcheck"
PSK="yunyi-test-key-16bytes-min!"
CTRL=43010; POOL_A=43011; POOL_B=43020; RELAY_HTTP=43021; HOST_HTTP=43031; MC_PORT=43030

rm -rf "$WORK"; mkdir -p "$WORK/relay" "$WORK/host"

"$EXE" --relay --public-ip 127.0.0.1 --psk "$PSK" \
  --control-port $CTRL --port-start $POOL_A --port-end $POOL_B \
  --http-port $RELAY_HTTP --log-level 4 \
  > "$WORK/relay.out" 2>&1 &
RELAY_PID=$!
sleep 2

"$EXE" --host --no-auto-connect --public-ip 127.0.0.1 --psk "$PSK" \
  --control-port $CTRL --local-mc-port $MC_PORT --http-port $HOST_HTTP --log-level 4 \
  > "$WORK/host.out" 2>&1 &
HOST_PID=$!
sleep 2

echo "== 启动 P2P（房主，回退中继指向本地 127.0.0.1:$CTRL）=="
curl -s -X POST "http://127.0.0.1:$HOST_HTTP/api/v1/p2p/start" \
  -H "Content-Type: application/json" \
  -d "{\"roomId\":\"fallbackcheck\",\"isHost\":true,\"localIp\":\"127.0.0.1\",\"localMcPort\":$MC_PORT,\"fallbackRelayIp\":\"127.0.0.1\",\"fallbackRelayPort\":$CTRL}"
echo

FOUND=""
for i in $(seq 1 60); do
  sleep 1
  ROOMS=$(curl -s "http://127.0.0.1:$RELAY_HTTP/api/v1/rooms")
  if echo "$ROOMS" | grep -q "云驿P2P-fallbackcheck"; then
    FOUND=yes
    echo "[$i s] 中继上出现回退房间："
    echo "$ROOMS"
    break
  fi
done

echo "== P2P 状态 =="
curl -s "http://127.0.0.1:$HOST_HTTP/api/v1/p2p/status"
echo

kill $HOST_PID $RELAY_PID 2>/dev/null
wait 2>/dev/null
[ -n "$FOUND" ] && echo "P2P FALLBACK OK" || echo "P2P FALLBACK FAILED"
