#!/usr/bin/env bash
# Records market data for days, one self-contained file per hour.
#
#   tools/record_loop.sh [DAYS] [CONFIG]      defaults: 7 days, config/record.toml
#
# Each hour is a separate `trade --mode record` run, so every file starts from
# a fresh REST snapshot and can be backtested on its own. Files are
# data/<SYMBOL>_<YYYYmmdd_HHMMSS>.bin, about 100 MB an hour for BTCUSDT.
#
# Stop it:   touch data/STOP_RECORDING    (the current file is closed cleanly)
# It also stops after DAYS, or when less than MIN_FREE_GB is free on the data disk.
# Progress:  tail logs/record_loop.log
set -u
cd "$(dirname "$0")/.."

DAYS=${1:-7}
CONFIG=${2:-config/record.toml}
MIN_FREE_GB=${MIN_FREE_GB:-20}
STOP=data/STOP_RECORDING
LOG=logs/record_loop.log
BIN_SRC=${TRADE_BIN:-$HOME/build/trade/release/trade}
BIN=$HOME/.local/bin/trade-recorder   # private copy: rebuilding the project cannot swap it mid-run

mkdir -p data logs "$(dirname "$BIN")"
cp "$BIN_SRC" "$BIN" || { echo "cannot copy $BIN_SRC" >&2; exit 1; }
rm -f "$STOP"

log() { echo "$(date '+%F %T') $*" >> "$LOG"; }
free_gb() { df --output=avail -BG data | tail -1 | tr -dc '0-9'; }

end=$(( $(date +%s) + DAYS * 86400 ))
log "start: $DAYS days, config $CONFIG, binary copied from $BIN_SRC"

while :; do
  [ -e "$STOP" ] && { log "stop file found"; break; }
  [ "$(date +%s)" -ge "$end" ] && { log "reached $DAYS days"; break; }
  if [ "$(free_gb)" -lt "$MIN_FREE_GB" ]; then log "less than ${MIN_FREE_GB} GB free, stopping"; break; fi

  "$BIN" --mode record --config "$CONFIG" --duration 3600 > /dev/null 2>&1 &
  pid=$!
  while kill -0 "$pid" 2> /dev/null; do
    if [ -e "$STOP" ]; then kill -INT "$pid"; fi
    sleep 2
  done
  wait "$pid"
  rc=$?
  last=$(ls -t data/*.bin 2> /dev/null | head -1)
  log "hour done: rc=$rc file=$last size=$(du -h "$last" 2> /dev/null | cut -f1) free=$(free_gb)G"
  [ "$rc" -ne 0 ] && sleep 10   # do not spin if something is wrong
done
rm -f "$STOP"
log "recording loop ended"
