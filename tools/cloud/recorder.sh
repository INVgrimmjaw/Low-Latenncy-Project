#!/usr/bin/env bash
# Records market data on a cloud VM (Google Cloud, Azure, or any Ubuntu 24.04
# x86-64 server), so a multi-day recording does not depend on this laptop
# staying on. Run it from WSL in the project folder. The VM needs no Binance
# keys: the market-data streams are public. README.md has the steps to create
# the VM.
#
#   tools/cloud/recorder.sh deploy USER@HOST [DAYS]  check the VM, build, copy, start recording
#                                                   (DAYS, default 7, applies to a new period;
#                                                   a period already in progress carries on)
#   tools/cloud/recorder.sh fresh  USER@HOST [DAYS]  the same, but always starts a new period
#   tools/cloud/recorder.sh status USER@HOST         service state, period end, disk, recent logs
#   tools/cloud/recorder.sh pull   USER@HOST         download finished hours, unpack them into data/
#   tools/cloud/recorder.sh stop   USER@HOST         stop for good (the current hour is kept)
#
# SSH key: $SSH_KEY, default ~/.ssh/trade_vm; the VM must have been created
# with its public half (~/.ssh/trade_vm.pub). USER is the VM's login name; on
# Google Cloud that is the last word of the public key line.
set -euo pipefail
cd "$(dirname "$0")/../.."

usage() {
  sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'
  exit 2
}
[ $# -ge 2 ] || usage
cmd=$1 host=$2 days=${3:-7}
case $days in '' | *[!0-9]* | 0) echo "DAYS must be a whole number of days" >&2; exit 2 ;; esac
case $cmd in deploy | fresh | status | pull | stop) ;; *) usage ;; esac
KEY=${SSH_KEY:-$HOME/.ssh/trade_vm}
[ -f "$KEY" ] || { echo "no SSH key at $KEY (set SSH_KEY)" >&2; exit 2; }
SSH_OPTS=(-i "$KEY" -o StrictHostKeyChecking=accept-new -o ServerAliveInterval=30 -o ConnectTimeout=15)
remote() { ssh "${SSH_OPTS[@]}" "$host" "$@"; }

RDIR=$(remote 'printf %s "$HOME"')/trade   # the project's home on the VM
RUSER=$(remote 'id -un')

deploy() {
  local fresh=$1
  echo "== checking the VM"
  local arch os code room need
  arch=$(remote uname -m)
  if [ "$arch" != x86_64 ]; then
    echo "the VM is $arch, but the build is for x86_64: use an x86-64 machine type (Google Cloud e2-small, Azure B1s), not an Arm one" >&2
    exit 1
  fi
  os=$(remote '. /etc/os-release && echo "$ID $VERSION_ID"')
  if [ "$os" != "ubuntu 24.04" ]; then   # Google Cloud offers Debian by default
    echo "the VM runs $os, but the build needs Ubuntu 24.04: recreate the VM with the Ubuntu 24.04 LTS image (x86-64)" >&2
    exit 1
  fi
  # A day is at most about 1.5 GB compressed, and the loop stops at 3 GB free.
  # Data already recorded counts as room, so a redeploy mid-period passes.
  need=$((days * 3 / 2 + 3))
  room=$(remote "mkdir -p '$RDIR/data' && echo \$(( (\$(df --output=avail -k '$RDIR/data' | tail -1) + \$(du -sk '$RDIR/data' | cut -f1)) / 1048576 ))")
  if [ "$room" -lt "$need" ]; then
    echo "the VM has ${room} GB for recordings, but $days days need about ${need} GB: use a bigger boot disk (30 GB is enough for 7 days) or fewer DAYS" >&2
    exit 1
  fi
  code=$(remote "curl -s -o /dev/null -w '%{http_code}' --max-time 15 https://api.binance.com/api/v3/ping" || true)
  case $code in
    200) echo "Binance API reachable from the VM" ;;
    451) echo "Binance refuses this VM's region (HTTP 451): recreate the VM in another region outside the US, e.g. Mumbai or Tokyo" >&2; exit 1 ;;
    *) echo "Binance API check failed from the VM (HTTP ${code:-no answer})" >&2; exit 1 ;;
  esac
  remote "command -v rsync > /dev/null || { sudo apt-get update -qq && sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq rsync; }"

  echo "== building the portable binary (runs on any x86-64 CPU)"
  cmake --preset portable > /dev/null
  cmake --build --preset portable
  local bin=$HOME/build/trade/portable/trade

  echo "== copying to $host:$RDIR"
  remote "mkdir -p '$RDIR/bin' '$RDIR/config' '$RDIR/tools' '$RDIR/data' '$RDIR/logs'"
  scp "${SSH_OPTS[@]}" -q "$bin" "$host:$RDIR/bin/trade.new"
  scp "${SSH_OPTS[@]}" -q config/record_cloud.toml "$host:$RDIR/config/"
  scp "${SSH_OPTS[@]}" -q tools/record_loop.sh "$host:$RDIR/tools/"
  local missing
  missing=$(remote "ldd '$RDIR/bin/trade.new' | grep 'not found' || true")
  if [ -n "$missing" ]; then
    echo "libraries missing on the VM (is it Ubuntu 24.04?):" >&2
    echo "$missing" >&2
    exit 1
  fi

  echo "== installing and starting the service"
  sed -e "s|@USER@|$RUSER|g" -e "s|@DIR@|$RDIR|g" -e "s|@DAYS@|$days|g" tools/cloud/trade-recorder.service |
    remote "sudo tee /etc/systemd/system/trade-recorder.service > /dev/null"
  remote "RDIR='$RDIR' FRESH=$fresh bash -s" << 'EOF'
set -e
sudo systemctl stop trade-recorder 2> /dev/null || true
mv -f "$RDIR/bin/trade.new" "$RDIR/bin/trade"
chmod +x "$RDIR/bin/trade" "$RDIR/tools/record_loop.sh"
if [ "$FRESH" = 1 ]; then rm -f "$RDIR/data/RECORD_UNTIL"; fi
touch "$RDIR/logs/.deployed"
sudo systemctl daemon-reload
sudo systemctl enable -q --now trade-recorder
EOF

  echo "== waiting for the first order-book sync"
  remote "RDIR='$RDIR' bash -s" << 'EOF'
for _ in $(seq 45); do
  f=$(find "$RDIR/logs" -name 'trade_record_*.log' -newer "$RDIR/logs/.deployed" 2> /dev/null | head -1)
  if [ -n "$f" ] && grep -q 'book synced' "$f"; then
    echo "recording: book synced from a REST snapshot"
    exit 0
  fi
  sleep 2
done
echo "no book sync after 90 s; check tools/cloud/recorder.sh status" >&2
EOF
  status
}

status() {
  remote "RDIR='$RDIR' bash -s" << 'EOF'
cd "$RDIR" 2> /dev/null || { echo "not deployed yet"; exit 0; }
echo "service:  $(systemctl is-active trade-recorder) ($(systemctl is-enabled trade-recorder 2> /dev/null || echo not installed) at boot)"
if [ -s data/RECORD_UNTIL ]; then echo "period:   ends $(date -d "@$(cat data/RECORD_UNTIL)" '+%F %T %Z')"; fi
echo "disk:     $(df -h --output=avail data | tail -1 | tr -d ' ') free; data uses $(du -sh data | cut -f1)"
echo "hours:    $(ls data/*.bin.gz 2> /dev/null | wc -l) finished (compressed); now writing $(ls -t data/*.bin 2> /dev/null | head -1 || true)"
echo "--- loop log"
tail -n 4 logs/record_loop.log 2> /dev/null || echo "(none yet)"
f=$(ls -t logs/trade_record_*.log 2> /dev/null | head -1 || true)
if [ -n "$f" ]; then
  echo "--- recorder ($f)"
  grep -E 'recorder:|md: frames|MISMATCH|error' "$f" | tail -n 2 | cut -c1-240
fi
EOF
}

pull() {
  mkdir -p data/gz
  echo "== downloading finished hours into data/gz"
  rsync -a --info=progress2 -e "ssh ${SSH_OPTS[*]}" --include='*.bin.gz' --exclude='*' "$host:$RDIR/data/" data/gz/
  local n=0 f out
  for f in data/gz/*.bin.gz; do
    [ -e "$f" ] || continue
    out=data/$(basename "${f%.gz}")
    [ -e "$out" ] && continue
    gunzip -c "$f" > "$out.part"
    mv -f "$out.part" "$out"
    n=$((n + 1))
  done
  echo "unpacked $n new recording(s) into data/ (data/gz keeps the downloads, so the next pull fetches only new hours)"
}

stop() {
  remote "RDIR='$RDIR' bash -s" << 'EOF'
cd "$RDIR"
touch data/STOP_RECORDING   # the loop closes the current hour and compresses it, then exits
for _ in $(seq 90); do
  systemctl is-active -q trade-recorder || break
  sleep 2
done
if systemctl is-active -q trade-recorder; then sudo systemctl stop trade-recorder; fi
sudo systemctl disable -q trade-recorder
echo "service: $(systemctl is-active trade-recorder), disabled at boot"
tail -n 2 logs/record_loop.log
EOF
  echo "The VM is still running. Pull the data, then delete the VM in the cloud console so it stops using credit."
}

case $cmd in
  deploy) deploy 0 ;;
  fresh) deploy 1 ;;
  status) status ;;
  pull) pull ;;
  stop) stop ;;
esac
