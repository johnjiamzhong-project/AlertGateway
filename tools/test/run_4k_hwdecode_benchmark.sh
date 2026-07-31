#!/usr/bin/env bash
# Four H.264 4K@30 publishers -> manually started SRS -> four board h264_rkmpp decoders.
# This is a decode-only benchmark: it never starts AlertGateway and never manages SRS.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT_DIR"

export NO_PROXY="192.168.0.168,192.168.0.200${NO_PROXY:+,$NO_PROXY}"
export no_proxy="$NO_PROXY"

VIDEO_A="${VIDEO_A:-runs/input_videos/4k/VID_20260712_131214.mp4}"
VIDEO_B="${VIDEO_B:-runs/input_videos/4k/VID_20260712_131410.mp4}"
BASELINE_SEC="${BASELINE_SEC:-30}"
RUN_SEC="${RUN_SEC:-60}"
CHANNELS="${CHANNELS:-4}"
BOARD_HOST="${BOARD_HOST:-firefly@192.168.0.200}"
BOARD_FFMPEG="${BOARD_FFMPEG:-/opt/ffmpeg-rockchip/bin/ffmpeg}"
SRS_API="${SRS_API:-http://192.168.0.168:1985/api/v1/streams/}"
SRS_HOST="${SRS_HOST:-192.168.0.168}"
SRS_RTMP_PORT="${SRS_RTMP_PORT:-1935}"
RUN_ID="$(date +%Y%m%d_%H%M%S)"
LOG_DIR="${LOG_DIR:-/tmp/alertgateway_4k_hwdecode_${RUN_ID}}"
REMOTE_DIR="/tmp/alertgateway_4k_hwdecode_${RUN_ID}"

INPUT_NAMES=(
  alertgateway_4k_source_a
  alertgateway_4k_source_b
  alertgateway_4k_source_c
  alertgateway_4k_source_d
)
INPUT_URLS=(
  "rtmp://192.168.0.168/live/${INPUT_NAMES[0]}"
  "rtmp://192.168.0.168/live/${INPUT_NAMES[1]}"
  "rtmp://192.168.0.168/live/${INPUT_NAMES[2]}"
  "rtmp://192.168.0.168/live/${INPUT_NAMES[3]}"
)
VIDEOS=("$VIDEO_A" "$VIDEO_B" "$VIDEO_A" "$VIDEO_B")
PUBLISH_PIDS=()
REMOTE_PIDS=()
SRS_WATCH_PID=""

mkdir -p "$LOG_DIR"

log() { printf '[%(%F %T)T] %s\n' -1 "$*"; }
fail() { log "ERROR: $*" >&2; exit 1; }

fetch_srs() {
  curl --connect-timeout 3 --max-time 5 --fail --silent --show-error "$SRS_API" >"$1"
}

stream_active() {
  python3 - "$1" "$2" <<'PY'
import json
import sys

with open(sys.argv[1], encoding="utf-8") as handle:
    data = json.load(handle)
streams = data if isinstance(data, list) else data.get("streams", [])
name = sys.argv[2]
raise SystemExit(0 if any(
    item.get("name") == name and
    (item.get("active") or item.get("publish", {}).get("active"))
    for item in streams
) else 1)
PY
}

wait_stream() {
  local name="$1" timeout_sec="$2" snapshot="$3"
  local deadline=$((SECONDS + timeout_sec))
  while (( SECONDS < deadline )); do
    if fetch_srs "$snapshot" && stream_active "$snapshot" "$name"; then return 0; fi
    sleep 2
  done
  return 1
}

assert_4k_h264_30() {
  local input="$1" description="$2" output="$3"
  ffprobe -v error -select_streams v:0 \
    -show_entries stream=codec_name,width,height,r_frame_rate -of json "$input" >"$output" \
    || fail "无法读取 ${description}：${input}"
  python3 - "$output" "$description" <<'PY'
import json
import sys

path, description = sys.argv[1:]
with open(path, encoding="utf-8") as handle:
    streams = json.load(handle).get("streams", [])
if len(streams) != 1:
    raise SystemExit(f"{description}: 未找到唯一视频流")
stream = streams[0]
rate = stream.get("r_frame_rate", "0/1")
try:
    numerator, denominator = (int(value) for value in rate.split("/", 1))
    fps = numerator / denominator
except (ValueError, ZeroDivisionError):
    raise SystemExit(f"{description}: 无法解析帧率 {rate}")
if stream.get("codec_name") != "h264" or stream.get("width") != 3840 or stream.get("height") != 2160 or not 29.9 <= fps <= 30.1:
    raise SystemExit(
        f"{description}: 期望 H.264 3840x2160@30，实际 "
        f"{stream.get('codec_name')} {stream.get('width')}x{stream.get('height')} @{rate}"
    )
print(f"{description}: H.264 3840x2160 @{rate}")
PY
}

assert_srs_4k_active() {
  local snapshot="$1" name="$2"
  python3 - "$snapshot" "$name" <<'PY'
import json
import sys

path, name = sys.argv[1:]
with open(path, encoding="utf-8") as handle:
    data = json.load(handle)
streams = data if isinstance(data, list) else data.get("streams", [])
stream = next((item for item in streams if item.get("name") == name), None)
if not stream or not (stream.get("active") or stream.get("publish", {}).get("active")):
    raise SystemExit(f"SRS 输入 {name} 未 active")
video = stream.get("video", {})
if video.get("width") != 3840 or video.get("height") != 2160:
    raise SystemExit(f"SRS 输入 {name}: 期望 3840x2160，实际 {video.get('width')}x{video.get('height')}")
print(f"SRS 输入 {name}: active, 3840x2160")
PY
}

record_rtmp_probe() {
  local url="$1" description="$2" output="$3"
  if ffprobe -v error -rw_timeout 5000000 -select_streams v:0 \
    -show_entries stream=codec_name,width,height,r_frame_rate -of json "$url" >"$output"; then
    python3 - "$output" "$description" <<'PY'
import json
import sys

path, description = sys.argv[1:]
with open(path, encoding="utf-8") as handle:
    streams = json.load(handle).get("streams", [])
print(f"{description}: {streams[0] if streams else '未返回视频流'}")
PY
  else
    rm -f "$output"
    log "WARN: ${description} 的主机 ffprobe 失败；已保留 SRS active/分辨率快照，继续纯硬解测试"
  fi
}

stop_publishers() {
  local pid
  for pid in "${PUBLISH_PIDS[@]}"; do
    if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
      kill -INT "$pid" 2>/dev/null || true
      wait "$pid" 2>/dev/null || true
    fi
  done
  PUBLISH_PIDS=()
}

stop_remote_decoders() {
  ((${#REMOTE_PIDS[@]})) || return 0
  local pid_list
  pid_list="${REMOTE_PIDS[*]}"
  ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
    "for pid in $pid_list; do kill -INT \"\$pid\" 2>/dev/null || true; done" \
    >/dev/null 2>&1 || true
}

collect_remote_artifacts() {
  ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
    "test -d '$REMOTE_DIR' && tar -C '$REMOTE_DIR' -czf - ." \
    >"$LOG_DIR/board_artifacts.tar.gz" 2>/dev/null || return 0
  tar -xzf "$LOG_DIR/board_artifacts.tar.gz" -C "$LOG_DIR" 2>/dev/null || true
}

start_srs_watch() {
  (
    while true; do
      if fetch_srs "$LOG_DIR/srs_watch_current.json"; then
        printf '%(%FT%T%z)T\t' -1 >>"$LOG_DIR/srs_watch.jsonl"
        tr -d '\n' <"$LOG_DIR/srs_watch_current.json" >>"$LOG_DIR/srs_watch.jsonl"
        printf '\n' >>"$LOG_DIR/srs_watch.jsonl"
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

sample_board_resources() {
  local pid_list="$1"
  pid_list="${pid_list// /,}"
  ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
    "date '+%F %T'; \
     ps -o pid,ppid,pcpu,pmem,rss,etime,args -p $pid_list; \
     for parent in ${pid_list//,/ }; do \
       for child in \$(pgrep -P \"\$parent\" 2>/dev/null || true); do \
         ps -o pid,ppid,pcpu,pmem,rss,etime,args -p \"\$child\"; \
       done; \
     done" \
    >>"$LOG_DIR/board_resources.txt" 2>&1 || true
}

capture_board_media_state() {
  ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
    'printf "=== CPU governors ===\\n";
     for f in /sys/devices/system/cpu/cpufreq/policy*/scaling_governor; do
       printf "%s=" "$f"; cat "$f";
     done;
     printf "=== devfreq ===\\n";
     for d in /sys/class/devfreq/*; do
       printf "%s " "$(basename "$d")";
       test -f "$d/governor" && printf "gov=%s " "$(cat "$d/governor")";
       test -f "$d/cur_freq" && printf "freq=%s" "$(cat "$d/cur_freq")";
       printf "\\n";
     done;
     printf "=== performance service ===\\n";
     systemctl is-active rockchip-performance.service 2>/dev/null || true' \
    2>&1 || true
}

wait_remote_pids() {
  local deadline=$((SECONDS + RUN_SEC + 20))
  local pid pid_list
  pid_list="${REMOTE_PIDS[*]}"
  while (( SECONDS < deadline )); do
    sample_board_resources "$pid_list"
    local running=0
    for pid in "${REMOTE_PIDS[@]}"; do
      if ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" "kill -0 '$pid' 2>/dev/null"; then
        running=1
        break
      fi
    done
    (( running )) || return 0
    sleep 10
  done
  return 1
}

cleanup() {
  local code=$?
  trap - EXIT INT TERM
  stop_srs_watch
  stop_remote_decoders
  stop_publishers
  collect_remote_artifacts
  ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" "rm -rf '$REMOTE_DIR'" >/dev/null 2>&1 || true
  if (( code != 0 )); then
    log "测试失败；已保留日志目录：$LOG_DIR"
  fi
  exit "$code"
}
trap cleanup EXIT INT TERM

[[ "$BASELINE_SEC" =~ ^[1-9][0-9]*$ ]] || fail "BASELINE_SEC 必须为正整数"
[[ "$RUN_SEC" =~ ^[1-9][0-9]*$ ]] || fail "RUN_SEC 必须为正整数"
[[ "$CHANNELS" =~ ^[1-4]$ ]] || fail "CHANNELS 必须是 1 至 4"
for video in "${VIDEOS[@]}"; do [[ -f "$video" ]] || fail "找不到输入视频：$video"; done
for command in ffmpeg ffprobe curl python3 ssh timeout tar; do
  command -v "$command" >/dev/null || fail "缺少命令：$command"
done

log "=== 四路 4K H.264 纯硬解基准 ==="
log "日志目录：$LOG_DIR"
log "单路基线：${BASELINE_SEC}s；${CHANNELS} 路并发：${RUN_SEC}s"
assert_4k_h264_30 "$VIDEO_A" "视频 A" "$LOG_DIR/input_a_ffprobe.json" | tee -a "$LOG_DIR/summary.txt"
assert_4k_h264_30 "$VIDEO_B" "视频 B" "$LOG_DIR/input_b_ffprobe.json" | tee -a "$LOG_DIR/summary.txt"

log "检查用户手动启动的 SRS；脚本不会启动、重启或停止 SRS。"
bash tools/test/check_srs_manual.sh "$SRS_API" "$SRS_HOST" "$SRS_RTMP_PORT" \
  "$LOG_DIR/srs_before.json" || fail "SRS 未就绪，未启动测试"
ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
  "test -x '$BOARD_FFMPEG' && '$BOARD_FFMPEG' -hide_banner -decoders 2>&1 | grep -q h264_rkmpp" \
  || fail "板端缺少可用的 h264_rkmpp FFmpeg：$BOARD_FFMPEG"

ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" "mkdir -p '$REMOTE_DIR'" \
  || fail "无法创建板端临时日志目录"
capture_board_media_state >"$LOG_DIR/board_media_state_before.txt"

for ((index = 0; index < CHANNELS; index++)); do
  timeout --preserve-status --signal=INT "$((RUN_SEC + BASELINE_SEC + 90))s" \
    ffmpeg -hide_banner -loglevel info -re -stream_loop -1 -i "${VIDEOS[$index]}" \
    -map 0:v:0 -an -c:v copy -f flv "${INPUT_URLS[$index]}" \
    >"$LOG_DIR/publisher_$((index + 1)).log" 2>&1 &
  PUBLISH_PIDS+=("$!")
done

for ((index = 0; index < CHANNELS; index++)); do
  wait_stream "${INPUT_NAMES[$index]}" 35 "$LOG_DIR/srs_input_$((index + 1)).json" \
    || fail "输入流未 active：${INPUT_NAMES[$index]}"
  assert_srs_4k_active "$LOG_DIR/srs_input_$((index + 1)).json" "${INPUT_NAMES[$index]}" \
    | tee -a "$LOG_DIR/summary.txt"
  record_rtmp_probe "${INPUT_URLS[$index]}" "RTMP 输入 $((index + 1))" \
    "$LOG_DIR/rtmp_input_$((index + 1))_ffprobe.json" | tee -a "$LOG_DIR/summary.txt"
done

log "开始单路 ${BASELINE_SEC}s 基线（A / h264_rkmpp -> null）。"
ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
  "timeout --preserve-status --signal=INT --kill-after=5s '${BASELINE_SEC}s' '$BOARD_FFMPEG' \
   -hide_banner -loglevel info -c:v h264_rkmpp -i '${INPUT_URLS[0]}' \
   -map 0:v:0 -an -f null - >'$REMOTE_DIR/baseline_a.log' 2>&1 || true" \
  || fail "板端单路基线命令无法启动"

log "开始 ${CHANNELS} 路 ${RUN_SEC}s 并发硬解。"
for ((index = 0; index < CHANNELS; index++)); do
  pid="$(ssh -o BatchMode=yes -o ConnectTimeout=5 "$BOARD_HOST" \
    "nohup timeout --preserve-status --signal=INT --kill-after=5s '${RUN_SEC}s' '$BOARD_FFMPEG' \
     -hide_banner -loglevel info -c:v h264_rkmpp -i '${INPUT_URLS[$index]}' \
     -map 0:v:0 -an -f null - >'$REMOTE_DIR/decode_$((index + 1)).log' 2>&1 & echo \$!")" \
    || fail "无法启动板端第 $((index + 1)) 路硬解"
  [[ "$pid" =~ ^[0-9]+$ ]] || fail "板端第 $((index + 1)) 路未返回有效 PID：$pid"
  REMOTE_PIDS+=("$pid")
done

start_srs_watch
wait_remote_pids || fail "板端四路硬解在预期时间内未结束"
stop_srs_watch
fetch_srs "$LOG_DIR/srs_final.json" || true
capture_board_media_state >"$LOG_DIR/board_media_state_after.txt"
collect_remote_artifacts

{
  printf '\n=== h264_rkmpp 与进度摘录 ===\n'
  for log_file in "$LOG_DIR"/baseline_a.log "$LOG_DIR"/decode_*.log; do
    [[ -f "$log_file" ]] || continue
    printf '\n-- %s --\n' "$(basename "$log_file")"
    grep -E 'h264_rkmpp|Stream mapping|frame=.*fps=|Error|error|failed|Invalid|Connection' "$log_file" | tail -n 30 || true
  done
} | tee -a "$LOG_DIR/summary.txt"

log "=== 测试完成 ==="
log "请依据 $LOG_DIR/summary.txt、四份 decode_*.log 和 board_resources.txt 判定每路是否稳定 >=30 FPS。"
