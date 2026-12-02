#!/bin/bash
# usage: runner.sh <job> <command...>   (detached, crash-retrying)
HW="$(cd "$(dirname "$0")/.." && pwd)"
JOB="$1"; shift
[ -z "$JOB" ] || [ $# -eq 0 ] && { echo "usage: $0 <job> <command...>"; exit 2; }
mkdir -p "$HW/runs" "$HW/reports/crash"
if [ "$RUNNER_INNER" != 1 ]; then
  export RUNNER_INNER=1
  echo "queued $(date -Is)" > "$HW/runs/$JOB.status"
  setsid nohup "$0" "$JOB" "$@" > /dev/null 2>&1 < /dev/null &
  echo $! > "$HW/runs/$JOB.pid"
  echo "launched $JOB pid $! ; status: cat $HW/runs/$JOB.status ; log: $HW/runs/$JOB.log"
  exit 0
fi
LOG="$HW/runs/$JOB.log"; ST="$HW/runs/$JOB.status"
echo $$ > "$HW/runs/$JOB.pid"
THREADS="${THREADS:-4}"; MAXRETRY=2; attempt=0
if systemd-run --user --scope -q true >/dev/null 2>&1; then
  WRAP=(systemd-run --user --scope -q -p MemoryHigh=10G -p MemoryMax=13G); echo "[runner] using systemd-run scope" >> "$LOG"
else
  WRAP=(); echo "[runner] systemd-run --user failed; running plain" >> "$LOG"
fi
while :; do
  export THREADS
  echo "running $(date -Is) threads=$THREADS attempt=$attempt" > "$ST"
  echo "[runner] $(date -Is) attempt $attempt THREADS=$THREADS: $*" >> "$LOG"
  START=$(wc -l < "$LOG")
  "${WRAP[@]}" "$@" >> "$LOG" 2>&1; rc=$?
  crash=0
  [ $rc -ne 0 ] && crash=1
  tail -n +$((START+1)) "$LOG" | grep -qE "Abnormal program termination|Segmentation fault|hs_err_pid|Killed|std::bad_alloc|out of memory" && crash=1
  if [ $crash -eq 0 ]; then echo "done $(date -Is)" > "$ST"; exit 0; fi
  TS=$(date +%Y%m%d-%H%M%S); CD="$HW/reports/crash/$JOB-$TS"; mkdir -p "$CD"
  tail -n 200 "$LOG" > "$CD/log_tail.txt"
  find "$HW/hls_work" "$HW/vivado" "$PWD" -maxdepth 6 \( -name 'hs_err_pid*.log' -o -name 'vivado_pid*.str' -o -name '*.backup.log' \) -newermt "-1 day" -exec cp -n {} "$CD/" \; 2>/dev/null
  echo "[runner] crash rc=$rc, report in $CD" >> "$LOG"
  if [ $attempt -ge $MAXRETRY ]; then echo "failed $rc $(date -Is)" > "$ST"; exit $rc; fi
  attempt=$((attempt+1)); THREADS=$((THREADS/2)); [ $THREADS -lt 1 ] && THREADS=1
  echo "retrying $attempt $(date -Is)" > "$ST"; sleep 5
done
