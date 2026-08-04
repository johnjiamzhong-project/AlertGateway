#!/usr/bin/env bash
# Run an isolated 2- or 4-channel 4K scheduler candidate.
# The current build and a generated channel subset are copied to board /tmp;
# the board's production binary/config are never overwritten.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT_DIR"

CHANNEL_COUNT="${CHANNEL_COUNT:-2}"
RUN_SEC="${RUN_SEC:-60}"
BOARD_HOST="${BOARD_HOST:-firefly@192.168.0.200}"
BOARD_DIR="${BOARD_DIR:-\$HOME/AlertGateway}"
TEMPLATE_CONFIG="${TEMPLATE_CONFIG:-config/config_multi_4ch_scheduler_4k_candidate.json}"
SRS_API="${SRS_API:-http://192.168.0.168:1985/api/v1/streams/}"
SRS_HOST="${SRS_HOST:-192.168.0.168}"
SRS_RTMP_PORT="${SRS_RTMP_PORT:-1935}"
SRS_CURL_NOPROXY="${SRS_CURL_NOPROXY:-}"
PUBLISH_URL_BASE="${PUBLISH_URL_BASE:-rtmp://192.168.0.168:1935}"
MODEL_REL="model/yolov8s_4k_photos_head_20e_20260718_finaltest_int8.rknn"

SOURCE_NAMES=(
  alertgateway_4k_source_a
  alertgateway_4k_source_b
  alertgateway_4k_source_c
  alertgateway_4k_source_d
)
VIDEOS=(
  runs/input_videos/4k/VID_20260712_131214.mp4
  runs/input_videos/4k/VID_20260712_131410.mp4
  runs/input_videos/4k/VID_20260712_131214.mp4
  runs/input_videos/4k/VID_20260712_131410.mp4
)

RUN_ID="${EPOCHSECONDS:-0}_$$"
LOG_DIR="${LOG_DIR:-/tmp/alertgateway_4k_multi_${CHANNEL_COUNT}_${RUN_ID}}"
LOCAL_CONFIG="$LOG_DIR/config_multi.json"
BOARD_LOG_COPY="$LOG_DIR/board.log"
API_BEFORE="$LOG_DIR/srs_before.json"
SRS_WATCH_LOG="$LOG_DIR/srs_watch.jsonl"
SRS_WATCH_TMP="$LOG_DIR/srs_watch_current.json"

REMOTE_BINARY="/tmp/AlertGateway.multi4k_${CHANNEL_COUNT}_${RUN_ID}"
REMOTE_CONFIG="/tmp/alertgateway.multi4k_${CHANNEL_COUNT}_${RUN_ID}.json"
REMOTE_LOG="/tmp/alertgateway.multi4k_${CHANNEL_COUNT}_${RUN_ID}.log"

declare -a PUBLISH_PIDS=()
BOARD_SSH_PID=""
SRS_WATCH_PID=""
BOARD_STARTED=0

mkdir -p "$LOG_DIR"

log() { printf '[%(%F %T)T] %s\n' -1 "$*"; }
fail() { log "ERROR: $*" >&2; exit 1; }

fetch_srs() {
  local curl_args=()
  if [[ -n "$SRS_CURL_NOPROXY" ]]; then
    curl_args+=(--noproxy "$SRS_CURL_NOPROXY")
  fi
  curl "${curl_args[@]}" --connect-timeout 3 --max-time 5 --fail --silent --show-error \
    "$SRS_API" >"$1"
}

stream_active() {
  local stream_name="$1" api_file="$2"
  python3 - "$api_file" "$stream_name" <<'PY'
import json
import sys

with open(sys.argv[1], encoding="utf-8") as handle:
    data = json.load(handle)
streams = data if isinstance(data, list) else data.get("streams", [])
sys.exit(0 if any(
    item.get("name") == sys.argv[2]
    and (item.get("active") or item.get("publish", {}).get("active"))
    for item in streams
) else 1)
PY
}

wait_stream() {
  local stream_name="$1" timeout_sec="$2" api_file="$3"
  local deadline=$((SECONDS + timeout_sec))
  while (( SECONDS < deadline )); do
    if fetch_srs "$api_file" && stream_active "$stream_name" "$api_file"; then
      return 0
    fi
    sleep 2
  done
  return 1
}

start_srs_watch() {
  (
    while true; do
      if fetch_srs "$SRS_WATCH_TMP"; then
        printf '%(%FT%T%z)T\t' -1 >>"$SRS_WATCH_LOG"
        tr -d '\n' <"$SRS_WATCH_TMP" >>"$SRS_WATCH_LOG"
        printf '\n' >>"$SRS_WATCH_LOG"
      fi
      sleep 10
    done
  ) &
  SRS_WATCH_PID=$!
}

stop_srs_watch() {
  if [[ -n "$SRS_WATCH_PID" ]] && kill -0 "$SRS_WATCH_PID" 2>/dev/null; then
    kill "$SRS_WATCH_PID" 2>/dev/null || true
    wait "$SRS_WATCH_PID" 2>/dev/null || true
  fi
  SRS_WATCH_PID=""
}

stop_local() {
  local pid="$1"
  if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
    kill -INT "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
  fi
}

stop_publishers() {
  local pid
  for pid in "${PUBLISH_PIDS[@]}"; do
    stop_local "$pid"
  done
  PUBLISH_PIDS=()
}

cleanup() {
  local code=$?
  trap - EXIT INT TERM
  stop_srs_watch
  stop_publishers
  if (( BOARD_STARTED )); then
    log "请求板端本次多路候选进程退出"
    ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
      "pkill -INT -f '$REMOTE_BINARY $REMOTE_CONFIG' || true" >/dev/null 2>&1 || true
    if [[ -n "$BOARD_SSH_PID" ]] && kill -0 "$BOARD_SSH_PID" 2>/dev/null; then
      wait "$BOARD_SSH_PID" 2>/dev/null || true
    fi
  fi
  ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
    "test -f '$REMOTE_LOG' && cat '$REMOTE_LOG'" >"$BOARD_LOG_COPY" 2>/dev/null || true
  # Remove only the unique files created by this invocation.
  ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
    "rm -f '$REMOTE_BINARY' '$REMOTE_CONFIG' '$REMOTE_LOG'" >/dev/null 2>&1 || true
  if (( code != 0 )); then
    local index=0
    for index in "${!SOURCE_NAMES[@]}"; do
      [[ -s "$LOG_DIR/publisher_${index}.log" ]] || continue
      show_tail "发布端 ${SOURCE_NAMES[$index]} 日志" "$LOG_DIR/publisher_${index}.log"
    done
    show_tail "板端日志" "$BOARD_LOG_COPY"
    log "调试文件保留在：$LOG_DIR"
  fi
  exit "$code"
}

show_tail() {
  local title="$1" file="$2"
  [[ -s "$file" ]] || return 0
  log "$title（末尾 50 行）："
  tail -n 50 "$file" || true
}

trap cleanup EXIT INT TERM

[[ "$CHANNEL_COUNT" == 2 || "$CHANNEL_COUNT" == 4 ]] || fail "CHANNEL_COUNT 目前只支持 2 或 4"
[[ "$RUN_SEC" =~ ^[1-9][0-9]*$ ]] || fail "运行秒数必须为正整数，当前值：$RUN_SEC"
[[ -f "$TEMPLATE_CONFIG" ]] || fail "找不到多路 4K 配置模板：$TEMPLATE_CONFIG"
[[ -x build/AlertGateway ]] || fail "找不到可执行的交叉编译程序：build/AlertGateway"
for index in "${!SOURCE_NAMES[@]}"; do
  [[ -f "${VIDEOS[$index]}" ]] || fail "找不到输入视频：${VIDEOS[$index]}"
done
for command in ffmpeg ffprobe curl python3 ssh scp timeout; do
  command -v "$command" >/dev/null || fail "缺少命令：$command"
done

python3 - "$TEMPLATE_CONFIG" "$LOCAL_CONFIG" "$CHANNEL_COUNT" <<'PY'
import json
import sys

template, output, count_text = sys.argv[1:]
count = int(count_text)
with open(template, encoding="utf-8") as handle:
    config = json.load(handle)
channels = config.get("channels", [])
if len(channels) < count:
    raise SystemExit(f"模板只有 {len(channels)} 路，不能生成 {count} 路配置")
config["channels"] = channels[:count]
for index, channel in enumerate(config["channels"], 1):
    source = channel.setdefault("source", {})
    if not source.get("hardware_decode", False):
        raise SystemExit(f"channel {index} 未启用 hardware_decode")
    expected = f"rtmp://192.168.0.168/live/alertgateway_channel_{index}"
    actual = channel.get("stream", {}).get("rtmp_url")
    if actual != expected:
        raise SystemExit(f"channel {index} 输出地址错误：{actual!r} != {expected!r}")
with open(output, "w", encoding="utf-8") as handle:
    json.dump(config, handle, ensure_ascii=False, indent=2)
    handle.write("\n")
PY

log "=== ${CHANNEL_COUNT} 路 4K 全局 NPU 调度候选验证（隔离部署） ==="
log "模板：$TEMPLATE_CONFIG"
log "板端：$BOARD_HOST"
log "候选配置：$LOCAL_CONFIG"
log "发布端 RTMP 基址：$PUBLISH_URL_BASE"
log "日志目录：$LOG_DIR"
for index in "${!SOURCE_NAMES[@]}"; do
  (( index < CHANNEL_COUNT )) || break
  log "channel=$((index + 1)) ${VIDEOS[$index]} -> ${SOURCE_NAMES[$index]} -> alertgateway_channel_$((index + 1))"
done

log "检查 SRS 前置条件；SRS 只允许手动启动，测试脚本不会启动或重启它。"
SRS_CURL_NOPROXY="$SRS_CURL_NOPROXY" \
  bash tools/test/check_srs_manual.sh "$SRS_API" "$SRS_HOST" "$SRS_RTMP_PORT" "$API_BEFORE" \
  || fail "SRS 未就绪，未启动本次测试。"

log "检查板端 SSH、候选模型，以及是否已有 AlertGateway 进程。"
ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
  "cd $BOARD_DIR && test -f '$MODEL_REL'" \
  || fail "板端缺少候选 RKNN 或 SSH 不可达：$BOARD_HOST"
if ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" "pgrep -x AlertGateway"; then
  fail "板端已有 AlertGateway 在运行。为避免中断其他测试，本脚本不会自动杀进程。"
fi

log "将当前 build/AlertGateway 和生成的多路配置复制到板端 /tmp 唯一路径。"
scp build/AlertGateway "$BOARD_HOST:$REMOTE_BINARY" >/dev/null
scp "$LOCAL_CONFIG" "$BOARD_HOST:$REMOTE_CONFIG" >/dev/null
ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
  "chmod +x '$REMOTE_BINARY' && test -x '$REMOTE_BINARY' && test -f '$REMOTE_CONFIG'"

log "启动 ${CHANNEL_COUNT} 路 4K stream-copy 发布，等待 SRS 输入流。"
for index in "${!SOURCE_NAMES[@]}"; do
  (( index < CHANNEL_COUNT )) || break
  timeout --preserve-status --signal=INT "$((RUN_SEC + 30))s" \
    env SRS_PREFLIGHT_ALREADY_CHECKED=1 \
    bash tools/test/push_testsrc2_4k_to_srs.sh "${VIDEOS[$index]}" \
    "$PUBLISH_URL_BASE/live/${SOURCE_NAMES[$index]}" 0 \
    >"$LOG_DIR/publisher_${index}.log" 2>&1 &
  PUBLISH_PIDS+=("$!")
done
for index in "${!SOURCE_NAMES[@]}"; do
  (( index < CHANNEL_COUNT )) || break
  wait_stream "${SOURCE_NAMES[$index]}" 25 "$LOG_DIR/srs_input_${index}.json" \
    || fail "channel=$((index + 1)) 输入流 ${SOURCE_NAMES[$index]} 未 active"
done

log "输入流全部 active，启动板端硬解→RGA→全局 NPU→MPP→独立 RTMP 输出。"
ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
  "cd $BOARD_DIR && timeout --preserve-status --signal=INT --kill-after=5s \
   '${RUN_SEC}s' '$REMOTE_BINARY' '$REMOTE_CONFIG' >'$REMOTE_LOG' 2>&1" &
BOARD_SSH_PID=$!
BOARD_STARTED=1

for index in "${!SOURCE_NAMES[@]}"; do
  (( index < CHANNEL_COUNT )) || break
  wait_stream "alertgateway_channel_$((index + 1))" 45 "$LOG_DIR/srs_result_${index}.json" \
    || fail "channel=$((index + 1)) 结果流未 active"
  log "channel=$((index + 1)) 结果可观看：rtmp://192.168.0.168/live/alertgateway_channel_$((index + 1))"
done
start_srs_watch
log "已开始每 10 秒记录 SRS 快照：$SRS_WATCH_LOG"
log "运行 ${RUN_SEC} 秒；按 Ctrl+C 可提前结束，脚本只清理本次启动的进程。"

wait "$BOARD_SSH_PID" || fail "板端多路候选进程异常退出"
BOARD_STARTED=0
stop_srs_watch
stop_publishers
fetch_srs "$LOG_DIR/srs_final.json" || true
ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
  "test -f '$REMOTE_LOG' && cat '$REMOTE_LOG'" >"$BOARD_LOG_COPY" || true

log "=== 运行完成 ==="
log "板端日志副本：$BOARD_LOG_COPY"
log "SRS 观看快照：$SRS_WATCH_LOG"
grep -E 'Decoder:|MqttThread|NpuScheduler|PullStats|EncodeStats|StreamStats|ERROR|Error|failed|Failed' \
  "$BOARD_LOG_COPY" | tail -n 80 || true
