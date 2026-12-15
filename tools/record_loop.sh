#!/usr/bin/env bash
# Records market data for days, one self-contained file per hour.
#
#   tools/record_loop.sh [DAYS] [CONFIG]      defaults: 7 days, config/record.toml
#
# Each hour is a separate `trade --mode record` run, so every file starts from
# a fresh REST snapshot and can be backtested on its own. Files are
# data/<SYMBOL>_<YYYYmmdd_HHMMSS>.bin, 100 to 250 MB an hour for BTCUSDT.
#
# Stop it:   touch data/STOP_RECORDING    (the current file is closed cleanly)
# It also stops after DAYS, or when less than MIN_FREE_GB is free on the data disk.
# Progress:  tail logs/record_loop.log
#
# Optional environment:
#   TRADE_BIN    the binary to record with (default ~/build/trade/release/trade)
#   MIN_FREE_GB  stop when less than this is free on the data disk (default 20)
#   COMPRESS=1   gzip each finished hour to <file>.bin.gz, about 4x smaller
#                (gunzip before backtesting; tools/cloud/recorder.sh pull does)
#   UNTIL_FILE   a file that keeps the end time: a loop restarted after a reboot
#                carries on to the same end instead of starting DAYS again.
#                Delete the file to start a new recording period.
#   HOUR_S       seconds per file (default 3600; shorter for tests)
set -u
cd "$(dirname "$0")/.."

DAYS=${1:-7}
CONFIG=${2:-config/record.toml}
MIN_FREE_GB=${MIN_FREE_GB:-20}
COMPRESS=${COMPRESS:-0}
UNTIL_FILE=${UNTIL_FILE:-}
HOUR_S=${HOUR_S:-3600}
STOP=data/STOP_RECORDING
LOG=logs/record_loop.log
BIN_SRC=${TRADE_BIN:-$HOME/build/trade/release/trade}
BIN=$HOME/.local/bin/trade-recorder   # private copy: rebuilding the project cannot swap it mid-run
SYMBOL=$(sed -n 's/^[[:space:]]*symbol[[:space:]]*=[[:space:]]*"\([^"]*\)".*/\1/p' "$CONFIG" | head -1 | tr '[:lower:]' '[:upper:]')
SYMBOL=${SYMBOL:-MD}

mkdir -p data logs "$(dirname "$BIN")"
# copy, then rename: replaces the file even if an old recorder still runs it
cp "$BIN_SRC" "$BIN.new" && mv -f "$BIN.new" "$BIN" || { echo "cannot copy $BIN_SRC" >&2; exit 1; }
rm -f "$STOP"

log() { echo "$(date '+%F %T') $*" >> "$LOG"; }
free_gb() { df --output=avail -BG data | tail -1 | tr -dc '0-9'; }
when() { date -d "@$1" '+%F %T'; }

# Compresses one finished file in the background. The .gz appears only when
# complete, so a copy taken meanwhile (pull) never sees half a file.
compress() {
  local f=$1
  ( nice -n 19 gzip -c "$f" > "$f.gz.part" && mv -f "$f.gz.part" "$f.gz" && rm -f "$f" ) &
}

# hours left uncompressed by an interrupted run (e.g. the VM rebooted mid-compression)
if [ "$COMPRESS" = 1 ]; then
  rm -f data/*.gz.part
  for f in data/"${SYMBOL}"_*.bin; do
    [ -s "$f" ] && compress "$f"
  done
fi

now=$(date +%s)
end=$((now + DAYS * 86400))
if [ -n "$UNTIL_FILE" ]; then
  saved=$(cat "$UNTIL_FILE" 2> /dev/null || true)
  case $saved in
    '' | *[!0-9]*) echo "$end" > "$UNTIL_FILE" ;;   # no period in progress: start one
    *)
      if [ "$now" -ge "$saved" ]; then
        log "the recording period ended at $(when "$saved"); delete $UNTIL_FILE to start a new one"
        wait
        exit 0
      fi
      end=$saved
      log "resuming the recording period that ends at $(when "$end")"
      ;;
  esac
fi
log "start: until $(when "$end"), config $CONFIG, binary copied from $BIN_SRC"

while :; do
  [ -e "$STOP" ] && { log "stop file found"; break; }
  [ "$(date +%s)" -ge "$end" ] && { log "reached the end of the recording period"; break; }
  if [ "$(free_gb)" -lt "$MIN_FREE_GB" ]; then log "less than ${MIN_FREE_GB} GB free, stopping"; break; fi

  file=data/${SYMBOL}_$(date +%Y%m%d_%H%M%S).bin
  "$BIN" --mode record --config "$CONFIG" --duration "$HOUR_S" --data "$file" > /dev/null 2>&1 &
  pid=$!
  while kill -0 "$pid" 2> /dev/null; do
    if [ -e "$STOP" ]; then kill -INT "$pid"; fi
    sleep 2
  done
  wait "$pid"
  rc=$?
  log "hour done: rc=$rc file=$file size=$(du -h "$file" 2> /dev/null | cut -f1) free=$(free_gb)G"
  [ "$COMPRESS" = 1 ] && [ -s "$file" ] && compress "$file"
  [ "$rc" -ne 0 ] && sleep 10   # do not spin if something is wrong
done
wait   # for compressions still running
rm -f "$STOP"
log "recording loop ended"
