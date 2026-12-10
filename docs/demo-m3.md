# M3 checkpoint demo

**Video:** `term.mp4`, at the top level of this submission.
**Terminal log of the recording:** `docs/demo-terminal.txt`

## The data in this demo is synthetic

Our Raspberry Pi broke on Oct 25 (see DESIGN.md, section 5) and does
not boot, so the demo runs our real capture and store programs on synthetic
readings from `capture --fake`. Every synthetic record carries the
`REC_SYNTHETIC` flag, and every line of output and log says SYNTHETIC. The same commands run on live
sensors once the replacement Pi arrives; only `--fake` is dropped.

## What the video shows

1. The broken Raspberry Pi and the wired sensors.
2. `make && make test`: every test passes.
3. Both sensors into storage at once: two `capture | store` pipelines, 20
   records each, files of 672 bytes (32-byte header + 20 x 32-byte records).
4. A sensor failure: `--fake-drop 6:5` gives `sensor LOST at #6`,
   READ_ERR records, then `sensor RECOVERED at #11`.
5. Mechanism D, process crash: `kill -9` of store mid-run; capture logs
   `Broken pipe ... exit=3`; on restart every earlier record is still there.
6. Mechanism D, torn write: 10 bytes cut off the end of a segment; on
   restart store logs `removed a torn tail of 22 bytes` and keeps every
   complete record.

## Commands

```
make clean && make && make test 2>/dev/null | grep passed

rm -rf demo-data && mkdir demo-data
./build/capture --sensor bme280 --fake --binary --interval-ms 500 --count 20 | ./build/store --sensor bme280 --dir demo-data &
./build/capture --sensor mlx90614 --fake --binary --interval-ms 500 --count 20 | ./build/store --sensor mlx90614 --dir demo-data &
wait
ls -l demo-data

./build/capture --sensor bme280 --fake --interval-ms 300 --count 18 --fake-drop 6:5

./build/capture --sensor bme280 --fake --binary --interval-ms 200 | ./build/store --sensor bme280 --dir demo-data &
sleep 3; pkill -9 -x store; wait
./build/capture --sensor bme280 --fake --binary --count 2 | ./build/store --sensor bme280 --dir demo-data

truncate -s -10 demo-data/bme280.000001.mwlog
./build/capture --sensor bme280 --fake --binary --count 2 | ./build/store --sensor bme280 --dir demo-data
```

## Not shown yet (waiting on the replacement Pi)

- `i2cdetect` showing both sensors (0x76 and 0x5A)
- Live BME280 and MLX90614 readings into storage
- A real power-pull test during writes
