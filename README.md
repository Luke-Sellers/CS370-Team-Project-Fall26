# moldwatch

A bathroom mold-risk monitor. It sits on a shelf, touches nothing, and
answers one question its user cannot answer today: how many hours a day
does the bathroom ceiling stay wet enough for mold, and is the exhaust
fan actually doing anything about it.

See PROBLEM.md for the user and the problem. DESIGN.md carries the
architecture.

## Status

Capture, storage, analysis CLI and supervisor are built and tested on
synthetic data; live-sensor runs are pending hardware.

## Hardware

| Part | Interface | Role |
|---|---|---|
| Raspberry Pi (40-pin header) | -- | host |
| BME280 | I2C (0x76/0x77) | room air temperature + relative humidity |
| MLX90614 | I2C (0x5A) | non-contact ceiling surface temperature |

Both sensors are 3.3V and share one I2C bus at different addresses.
Wire with the board powered off; check voltages with a meter first.

## Build

    make            # build everything into build/
    make test       # unit tests
    make asan       # build and test under AddressSanitizer + UBSan
    make memcheck   # tests and a fake capture under valgrind

## Run capture

One process per sensor. Records go to stdout; the timestamped log
(startup, heartbeats, sensor lost/recovered, shutdown) goes to stderr.

    ./build/capture --sensor bme280                 # live, on the Pi
    ./build/capture --sensor mlx90614
    ./build/capture --sensor bme280 --binary        # raw records for storage

Without hardware, `--fake` produces synthetic readings. Every fake record
carries the REC_SYNTHETIC flag and is printed with SYNTHETIC, and the log
says mode=SYNTHETIC. `--fake-drop START:LEN` simulates the sensor failing
for LEN samples, to rehearse fault handling:

    ./build/capture --sensor bme280 --fake --interval-ms 500 --fake-drop 10:5

## Run the supervisor locally

The supervisor runs one capture | store pipeline per sensor and restarts
a pipeline that dies. With `--fake` both pipelines record synthetic data:

    mkdir -p data
    ./build/supervisor --dir data --fake --interval-ms 500

## Install on the Pi (systemd)

`deploy/moldwatch.service` runs the supervisor, which runs capture | store
for both sensors and restarts a pipeline that dies. systemd restarts the
supervisor itself if it ever exits. Data goes to /var/lib/moldwatch;
every log line goes to the journal.

I2C must be enabled first, which also creates the `i2c` group that the
service runs in. Check that both sensors answer:

    sudo raspi-config nonint do_i2c 0    # enable I2C (or: raspi-config, Interface Options)
    ls -l /dev/i2c-1                     # group should be i2c
    i2cdetect -y 1                       # expect 76 or 77 (BME280) and 5a (MLX90614)

Build and install. The supervisor finds capture and store next to itself,
so all three go in one directory:

    make
    sudo install -d /usr/local/lib/moldwatch
    sudo install -m 0755 build/supervisor build/capture build/store /usr/local/lib/moldwatch/
    sudo useradd --system --no-create-home --shell /usr/sbin/nologin moldwatch
    sudo install -m 0644 deploy/moldwatch.service /etc/systemd/system/
    sudo systemctl daemon-reload
    sudo systemctl enable --now moldwatch

Check it and follow the log:

    systemctl status moldwatch
    journalctl -u moldwatch -f           # supervisor, capture and store lines, with heartbeats

To upgrade, rebuild, run the `install -m 0755` line again, then
`sudo systemctl restart moldwatch`. To stop: `sudo systemctl stop moldwatch`
(the supervisor stops both pipelines cleanly; recorded data is kept).

## Network

The product makes no network calls. Nothing under src/ opens a socket.

## Layout

    src/capture/     sensor sampling processes
    src/store/       append-only crash-consistent log (mechanism D)
    src/analysis/    dew point, surface RH, wet hours, shower detection
    src/supervisor/  process supervision and restart (mechanism E)
    src/ui/          CLI query interface
    tools/           dev tooling, replay harness
    tests/           unit tests
    docs/            design notes
    transcripts/     per-partner raw Claude Code .jsonl files
