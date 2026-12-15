# Trade: low-latency market maker for Binance Spot (C++20)

A single-symbol market-making engine. Market data, engine and order gateway
each run on a pinned thread and talk through lock-free SPSC queues. Prices
are exact int64 fixed-point, and nothing on the hot path locks or allocates.

| Mode | Market data | Orders | Keys |
|---|---|---|---|
| `record` | live Binance mainnet | none, saved to `data/*.bin` | no |
| `backtest` | a recording | simulated exchange, event-time clock | no |
| `sim` | live Binance mainnet | simulated exchange (paper trading) | no |
| `testnet` | Binance Spot Testnet | real testnet orders (fake money) | testnet |

There is no real-money mode.

## Build (Ubuntu 24.04 / WSL2)

```bash
sudo apt install build-essential cmake ninja-build libboost-dev libssl-dev python3-matplotlib
cd /mnt/d/Projects/Trade
cmake --preset release            # build dir: ~/build/trade/release
cmake --build --preset release
ctest --preset release            # unit tests
~/build/trade/release/bench/trade_bench
```

## Run

```bash
T=~/build/trade/release/trade
$T --mode record   --config config/record.toml --duration 3600       # 1 h of BTCUSDT data
$T --mode backtest --config config/backtest.toml --data data/BTCUSDT_<stamp>.bin --out out/bt1
python3 tools/report.py out/bt1                                       # PnL / inventory chart
$T --mode sim      --config config/sim.toml --duration 3600           # paper trade live
$T --mode testnet  --config config/testnet.toml --duration 600        # needs testnet keys
```

To stop a run, press Ctrl+C. To trip the kill switch while it runs, run
`touch KILL` in the working directory: this cancels all orders and blocks
new ones. The files are watched by a separate sleeping thread, never by the
trading threads: under WSL a file check on `/mnt/d` takes 0.5 to 11 ms.

### Recording for days

```bash
nohup tools/record_loop.sh 7 &        # one self-contained file per hour, for up to 7 days
tail logs/record_loop.log             # one line per finished hour
touch data/STOP_RECORDING             # stop; the current file is closed cleanly
```

Each hour is a separate run, so every file starts from a fresh REST snapshot
and can be backtested alone. BTCUSDT takes 100 to 250 MB an hour depending on
how busy the market is (7 days is roughly 25 to 40 GB). The loop stops
by itself if less than 20 GB is free. To keep it running after the terminal
closes, start it from Windows with
`Start-Process wsl.exe -ArgumentList "-d","Ubuntu-24.04","--","bash","/mnt/d/Projects/Trade/tools/record_loop.sh","7" -WindowStyle Hidden`,
and keep the laptop awake: sleep pauses WSL, and the recording resyncs afterwards with a gap.

### Recording on a cloud VM (Google Cloud)

To record for days without keeping the laptop on, run the same loop on a small
cloud VM. It needs no Binance keys: the market-data streams are public.

1. Create the SSH key in WSL (once): `ssh-keygen -t ed25519 -N "" -C trader -f ~/.ssh/trade_vm`.
   The last word of `~/.ssh/trade_vm.pub`, `trader`, becomes the login name on the VM.
2. In the Google Cloud console, select the project, open Cloud Shell (the `>_`
   button) and create the VM, with the line from `~/.ssh/trade_vm.pub` in place of `<PUBLIC KEY>`:

```bash
gcloud services enable compute.googleapis.com
gcloud compute instances create trade-recorder --zone=asia-south1-a \
  --machine-type=e2-small --image-family=ubuntu-2404-lts-amd64 --image-project=ubuntu-os-cloud \
  --boot-disk-size=30GB --boot-disk-type=pd-balanced --no-service-account --no-scopes \
  --metadata=enable-oslogin=FALSE,ssh-keys="trader:<PUBLIC KEY>"
```

3. From WSL, in the project folder, with the `EXTERNAL_IP` the command printed:

```bash
tools/cloud/recorder.sh deploy trader@<external-ip>   # check the VM, build, copy, start a 7-day recording
tools/cloud/recorder.sh status trader@<external-ip>   # progress, disk, recent log lines
tools/cloud/recorder.sh pull   trader@<external-ip>   # download finished hours into data/ (only new ones)
tools/cloud/recorder.sh stop   trader@<external-ip>   # stop for good; the current hour is kept
```

4. When you have pulled the data, delete the VM, in Cloud Shell:
   `gcloud compute instances delete trade-recorder --zone=asia-south1-a`.

Why these settings:

- **Region:** `asia-south1` is Mumbai. Binance refuses US regions (HTTP 451),
  and Google's always-free VM exists only in US regions, so this VM uses the
  free-trial credit. Deploy checks that Binance answers first.
- **Image and machine:** Ubuntu 24.04 on x86-64, which the build needs. Not an Arm machine type.
- **Disk:** the image's default is 10 GB, too small. Each finished hour is
  gzipped, about 4 times smaller, so 7 days take roughly 10 GB. Deploy checks the free space.
- **OS Login off:** with it on, the VM ignores SSH keys given in its metadata.
- **No service account:** the VM gets no access to the Google Cloud project.

Deploy builds the `portable` preset (no `-march=native`, so it runs on any
x86-64 CPU) and installs the loop as a systemd service with `config/record_cloud.toml`.
After a reboot the service carries on to the end of the same 7-day period
(kept in `data/RECORD_UNTIL` on the VM); `fresh` instead of `deploy` starts a
new one.

`recorder.sh` works with any other Ubuntu 24.04 x86-64 server outside the US.
On Azure: size B1s or B2ats v2 (not B2pts v2, which is Arm), a 64 GB disk, the
same public key, and only SSH (22) open.

### Research: many recordings, parameter grids, markouts

```bash
$T --mode backtest --config config/backtest.toml --data data/ --out out/all   # every recording, in time order
python3 tools/research.py --grid engine.requote_ticks=1,2,3 --grid strategy.min_half_spread_ticks=1,10,100
```

A backtest takes `--data` more than once, or a directory, whose files are
replayed in the order the recordings started; a gap between two files is
replayed as a book reset, like a reconnect. A file still being recorded is
replayed up to its last complete event. `tools/research.py`
backtests each recording separately for every parameter combination, in
parallel, splits the hours in time order into training and test sets, and
writes `out/research/<name>/summary.csv` and `hours.csv`.

Every run reports markouts (also in `fills.csv`): for each fill, the mid when
it was processed and 1 s, 5 s and 30 s later. `spread` is fill price against
that mid, and `drift` is how the mid moved afterwards; both are in bps per
fill, and negative means the market moved against the fill.

### Disconnects on the testnet

If the order connection drops, the engine trips its kill switch. On
reconnect the gateway cancels all open orders and fetches the trades it
missed (`myTrades`, from the last trade id it saw), replaying them as fills.
It then reads the account balance, and the engine checks it against
starting balance + position − fees paid in the base asset. A mismatch is
logged as `POSITION MISMATCH`. To test this on purpose, run
`touch DROP_GATEWAY` while trading: the gateway drops its connection once.
This assumes the testnet account is used by this program only.

## Testnet keys

1. Generate an Ed25519 key pair (`mkdir -p ~/.trade` first):
   `openssl genpkey -algorithm ed25519 -out ~/.trade/test-prv-key.pem`
   then `openssl pkey -in ~/.trade/test-prv-key.pem -pubout -out ~/.trade/test-pub-key.pem`
2. Register the public key at https://testnet.binance.vision to get an API key.
3. Create `~/.trade/keys.env` with `chmod 600`:
   ```
   BINANCE_API_KEY=...
   BINANCE_ED25519_KEY=/home/<you>/.trade/test-prv-key.pem
   ```

Keys never go in the repo or the config files.

## Layout

- `src/core`: fixed-point types, SPSC queue, pool, TSC clock, histogram, logging
- `src/marketdata`: Binance parser (simdjson), book sync, order book, WebSocket client
- `src/oms`, `src/risk`, `src/strategy`: order state machine, PnL, pre-trade risk, market maker
- `src/gateway`: simulated exchange, Binance WebSocket API gateway, signing
- `src/engine`: the event loop that ties them together
- `src/backtest`: recorder and replayer
- `tests`, `bench`: unit tests and micro-benchmarks

The full system design is kept in `D:\Claude artifacts\Trade\system-design.html`.
