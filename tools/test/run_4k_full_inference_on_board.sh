#!/usr/bin/env bash
# Run the single-channel 4K full-inference candidate in an isolated board path.
# The board's production AlertGateway binary/config are never overwritten.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT_DIR"

VIDEO="${VIDEO:-runs/input_videos/4k/VID_20260712_131214.mp4}"
RUN_SEC="${RUN_SEC:-60}"
BOARD_HOST="${BOARD_HOST:-firefly@192.168.0.200}"
# Keep the default remote path expandable by the remote shell, while allowing
# callers to provide an absolute path through BOARD_DIR.
BOARD_DIR="${BOARD_DIR:-\$HOME/AlertGateway}"
CONFIG="${CONFIG:-config/config_4k_full_inference_candidate.json}"
INPUT_URL="${INPUT_URL:-rtmp://192.168.0.168/live/testsrc2}"
PUBLISH_URL="${PUBLISH_URL:-$INPUT_URL}"
RESULT_URL="${RESULT_URL:-rtmp://192.168.0.168/live/alertgateway}"
SRS_API="${SRS_API:-http://192.168.0.168:1985/api/v1/streams/}"
SRS_HOST="${SRS_HOST:-192.168.0.168}"
SRS_RTMP_PORT="${SRS_RTMP_PORT:-1935}"
SRS_CURL_NOPROXY="${SRS_CURL_NOPROXY:-}"
MODEL_REL="${MODEL_REL:-model/yolov8s_4k_photos_head_20e_20260718_finaltest_int8.rknn}"
MODEL_LOCAL="${MODEL_LOCAL:-}"

RUN_ID="${EPOCHSECONDS:-0}_$$"
LOG_DIR="${LOG_DIR:-/tmp/alertgateway_4k_full_${RUN_ID}}"
PUSH_LOG="$LOG_DIR/publisher.log"
BOARD_LOG_COPY="$LOG_DIR/board.log"
API_BEFORE="$LOG_DIR/srs_before.json"
API_INPUT="$LOG_DIR/srs_input.json"
API_OUTPUT="$LOG_DIR/srs_output.json"
SRS_WATCH_LOG="$LOG_DIR/srs_watch.jsonl"
SRS_WATCH_TMP="$LOG_DIR/srs_watch_current.json"

REMOTE_BINARY="/tmp/AlertGateway.full4k_${RUN_ID}"
REMOTE_CONFIG="/tmp/alertgateway.full4k_${RUN_ID}.json"
REMOTE_LOG="/tmp/alertgateway.full4k_${RUN_ID}.log"
REMOTE_MODEL="/tmp/alertgateway.full4k_model_${RUN_ID}.rknn"

PUSH_PID=""
BOARD_SSH_PID=""
SRS_WATCH_PID=""
BOARD_STARTED=0
MODEL_UPLOADED=0

mkdir -p "$LOG_DIR"

log() { printf '[%(%F %T)T] %s\n' -1 "$*"; }
fail() { log "ERROR: $*" >&2; exit 1; }

show_tail() {
  local title="$1" file="$2"
  [[ -s "$file" ]] || return 0
  log "$title（末尾 60 行）："
  tail -n 60 "$file" || true
}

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

cleanup() {
  local code=$?
  trap - EXIT INT TERM
  stop_srs_watch
  stop_local "$PUSH_PID"
  if (( BOARD_STARTED )); then
    log "请求板端本次候选进程退出"
    ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
      "pkill -INT -f '$REMOTE_BINARY $REMOTE_CONFIG' || true" >/dev/null 2>&1 || true
    if [[ -n "$BOARD_SSH_PID" ]] && kill -0 "$BOARD_SSH_PID" 2>/dev/null; then
      wait "$BOARD_SSH_PID" 2>/dev/null || true
    fi
  fi
  ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
    "test -f '$REMOTE_LOG' && cat '$REMOTE_LOG'" >"$BOARD_LOG_COPY" 2>/dev/null || true
  # Remove only the three unique files created by this invocation.
  ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
    "rm -f '$REMOTE_BINARY' '$REMOTE_CONFIG' '$REMOTE_LOG' '$REMOTE_MODEL'" >/dev/null 2>&1 || true
  if (( MODEL_UPLOADED )); then
    ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
      "cd $BOARD_DIR && rm -f '$MODEL_REL'" >/dev/null 2>&1 || true
  fi
  if (( code != 0 )); then
    show_tail "发布端日志" "$PUSH_LOG"
    show_tail "板端日志" "$BOARD_LOG_COPY"
    log "调试文件保留在：$LOG_DIR"
  fi
  exit "$code"
}
trap cleanup EXIT INT TERM

[[ "$RUN_SEC" =~ ^[1-9][0-9]*$ ]] || fail "运行秒数必须是正整数，当前值：$RUN_SEC"
[[ -f "$VIDEO" ]] || fail "找不到输入视频：$VIDEO"
[[ -x build/AlertGateway ]] || fail "找不到可执行的交叉编译程序：build/AlertGateway"
[[ -f "$CONFIG" ]] || fail "找不到候选配置：$CONFIG"
for command in ffmpeg ffprobe curl python3 ssh scp timeout; do
  command -v "$command" >/dev/null || fail "缺少命令：$command"
done

log "=== 4K 完整推理候选验证（隔离部署） ==="
log "视频：$VIDEO"
log "板端：$BOARD_HOST"
log "候选配置：$CONFIG"
log "候选模型：$MODEL_REL${MODEL_LOCAL:+（本地上传：$MODEL_LOCAL）}"
log "板端输入：$INPUT_URL"
log "发布端输入：$PUBLISH_URL"
log "结果：$RESULT_URL"
log "本地调试目录：$LOG_DIR"
log "板端临时文件：$REMOTE_BINARY / $REMOTE_CONFIG / $REMOTE_LOG / $REMOTE_MODEL"
ffprobe -v error -select_streams v:0 \
  -show_entries stream=codec_name,width,height,r_frame_rate \
  -of default=noprint_wrappers=1 "$VIDEO" \
  || fail "ffprobe 无法读取输入视频"

log "检查 SRS 前置条件；SRS 只允许手动启动，测试脚本不会启动或重启它。"
SRS_CURL_NOPROXY="$SRS_CURL_NOPROXY" \
  bash tools/test/check_srs_manual.sh "$SRS_API" "$SRS_HOST" "$SRS_RTMP_PORT" "$API_BEFORE" \
  || fail "SRS 未就绪，未启动本次测试。"

log "检查板端 SSH、候选模型，以及是否已有 AlertGateway 进程。"
if [[ -n "$MODEL_LOCAL" ]]; then
  [[ -f "$MODEL_LOCAL" ]] || fail "找不到本地候选 RKNN：$MODEL_LOCAL"
  ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
    "cd $BOARD_DIR && test ! -e '$MODEL_REL'" \
    || fail "板端已有同名候选模型，为避免覆盖本次测试拒绝继续：$MODEL_REL"
  scp "$MODEL_LOCAL" "$BOARD_HOST:$REMOTE_MODEL" >/dev/null
  ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
    "cd $BOARD_DIR && cp '$REMOTE_MODEL' '$MODEL_REL' && test -f '$MODEL_REL'" \
    || fail "候选 RKNN 上传到板端失败：$MODEL_REL"
  MODEL_UPLOADED=1
else
  ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
    "cd $BOARD_DIR && test -f '$MODEL_REL'" \
    || fail "板端缺少候选 RKNN 或 SSH 不可达：$BOARD_HOST"
fi
if ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
  "pgrep -x AlertGateway"; then
  fail "板端已有 AlertGateway 在运行。为避免中断其他测试，本脚本不会自动杀进程。"
fi

log "将当前 build/AlertGateway 和候选配置复制到板端 /tmp 唯一路径。"
scp build/AlertGateway "$BOARD_HOST:$REMOTE_BINARY" >/dev/null
scp "$CONFIG" "$BOARD_HOST:$REMOTE_CONFIG" >/dev/null
ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
  "chmod +x '$REMOTE_BINARY' && test -x '$REMOTE_BINARY' && test -f '$REMOTE_CONFIG'"

log "启动输入发布，等待 SRS 出现 live/testsrc2。"
timeout --preserve-status --signal=INT "$((RUN_SEC + 30))s" \
  env SRS_PREFLIGHT_ALREADY_CHECKED=1 \
  bash tools/test/push_testsrc2_4k_to_srs.sh "$VIDEO" "$PUBLISH_URL" 0 \
  >"$PUSH_LOG" 2>&1 &
PUSH_PID=$!
if ! wait_stream "testsrc2" 20 "$API_INPUT"; then
  fail "输入流 live/testsrc2 在 20 秒内未变为 active；优先查看发布端日志和 SRS。"
fi

log "输入流已 active，启动板端硬解→RGA→RKNN→MPP→RTMP 全链路。"
ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
  "cd $BOARD_DIR && timeout --preserve-status --signal=INT --kill-after=5s \
   '${RUN_SEC}s' '$REMOTE_BINARY' '$REMOTE_CONFIG' >'$REMOTE_LOG' 2>&1" &
BOARD_SSH_PID=$!
BOARD_STARTED=1

if ! wait_stream "alertgateway" 35 "$API_OUTPUT"; then
  fail "结果流 live/alertgateway 在 35 秒内未变为 active；请检查板端 Decoder、RGA、RKNN、MPP 或 RTMP 日志。"
fi
log "结果流已 active，可在播放器拉取：$RESULT_URL"
start_srs_watch
log "已开始每 10 秒记录 SRS 客户端与吞吐快照：$SRS_WATCH_LOG"
log "运行 ${RUN_SEC} 秒；按 Ctrl+C 可提前结束，脚本只清理本次启动的进程。"

wait "$BOARD_SSH_PID" || fail "板端候选进程异常退出"
BOARD_STARTED=0
stop_srs_watch
stop_local "$PUSH_PID"
PUSH_PID=""
fetch_srs "$LOG_DIR/srs_final.json" || true
ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
  "test -f '$REMOTE_LOG' && cat '$REMOTE_LOG'" >"$BOARD_LOG_COPY" || true

log "=== 运行完成 ==="
log "发布端日志：$PUSH_LOG"
log "板端日志副本：$BOARD_LOG_COPY"
log "SRS 观看快照：$SRS_WATCH_LOG"
log "关键板端记录："
grep -E 'Decoder:|PullStats|\[Infer\]|EncodeStats|StreamStats|MQTT|ERROR|Error|failed|Failed' \
  "$BOARD_LOG_COPY" | tail -n 40 || true
