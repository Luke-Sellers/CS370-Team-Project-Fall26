# moldwatch
#   make            build everything into build/
#   make test       build and run the unit tests
#   make asan       same, under AddressSanitizer + UBSan (into build/asan)
#   make memcheck   run tests and a fake capture under valgrind
#   make clean

CC       ?= gcc
BUILD    ?= build
EXTRA    ?=
CFLAGS   := -std=c17 -Wall -Wextra -Werror -O2 -g $(EXTRA)
CPPFLAGS := -Iinclude -D_POSIX_C_SOURCE=200809L

CAPTURE_SRC := src/capture/capture.c src/capture/i2c.c src/capture/bme280.c \
               src/capture/mlx90614.c src/capture/fake.c src/capture/log.c
CAPTURE_HDR := include/record.h $(wildcard src/capture/*.h)

.PHONY: all test asan memcheck soakcheck clean

all: $(BUILD)/capture

$(BUILD)/capture: $(CAPTURE_SRC) $(CAPTURE_HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/capture $(CFLAGS) -o $@ $(CAPTURE_SRC)

$(BUILD)/test_record: tests/test_record.c src/capture/fake.c $(CAPTURE_HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/capture $(CFLAGS) -o $@ tests/test_record.c src/capture/fake.c

test: $(BUILD)/test_record
	./$(BUILD)/test_record

asan:
	$(MAKE) BUILD=build/asan EXTRA="-fsanitize=address,undefined -fno-omit-frame-pointer" all test

memcheck: $(BUILD)/capture $(BUILD)/test_record
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_record
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/capture --sensor bme280 --fake \
		--interval-ms 10 --count 20 --fake-drop 5:3 > /dev/null

soakcheck:
	@echo "soakcheck needs storage and the supervisor; not built yet"

clean:
	rm -rf build

# --- storage (src/store); see docs/store-plan.md ---
STORE_HDR := include/record.h $(wildcard src/store/*.h)

.PHONY: test-store-crc

$(BUILD)/test_store_crc: tests/test_store_crc.c src/store/crc32.c $(STORE_HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/store $(CFLAGS) -o $@ tests/test_store_crc.c src/store/crc32.c

test: test-store-crc
test-store-crc: $(BUILD)/test_store_crc
	./$(BUILD)/test_store_crc

# store.c logs through capture's log.c, compiled in unmodified.
STORE_LIB := src/store/store.c src/store/crc32.c src/capture/log.c

.PHONY: test-store-header

$(BUILD)/test_store_header: tests/test_store_header.c $(STORE_LIB) $(STORE_HDR) src/capture/log.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/store -Isrc/capture $(CFLAGS) -o $@ tests/test_store_header.c $(STORE_LIB)

test: test-store-header
test-store-header: $(BUILD)/test_store_header
	./$(BUILD)/test_store_header

# store.c rebuilt with a boot-id path the test controls, so the unknown and
# malformed boot-id cases actually run.
.PHONY: test-store-bootid

$(BUILD)/test_store_bootid: tests/test_store_bootid.c $(STORE_LIB) $(STORE_HDR) src/capture/log.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -DBOOT_ID_PATH='"/tmp/mw_test_boot_id"' -Isrc/store -Isrc/capture $(CFLAGS) -o $@ tests/test_store_bootid.c $(STORE_LIB)

test: test-store-bootid
test-store-bootid: $(BUILD)/test_store_bootid
	./$(BUILD)/test_store_bootid

.PHONY: test-store-append memcheck-store

$(BUILD)/test_store_append: tests/test_store_append.c $(STORE_LIB) $(STORE_HDR) src/capture/log.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/store -Isrc/capture $(CFLAGS) -o $@ tests/test_store_append.c $(STORE_LIB)

test: test-store-append
test-store-append: $(BUILD)/test_store_append
	./$(BUILD)/test_store_append

# Every store test under valgrind; runs as part of `make memcheck`.
memcheck: memcheck-store
memcheck-store: $(BUILD)/test_store_crc $(BUILD)/test_store_header $(BUILD)/test_store_bootid \
                $(BUILD)/test_store_append
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_store_crc
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_store_header
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_store_bootid
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_store_append

.PHONY: test-store-recovery memcheck-store-recovery

$(BUILD)/test_store_recovery: tests/test_store_recovery.c $(STORE_LIB) $(STORE_HDR) src/capture/log.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/store -Isrc/capture $(CFLAGS) -o $@ tests/test_store_recovery.c $(STORE_LIB)

test: test-store-recovery
test-store-recovery: $(BUILD)/test_store_recovery
	./$(BUILD)/test_store_recovery

memcheck: memcheck-store-recovery
memcheck-store-recovery: $(BUILD)/test_store_recovery
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_store_recovery

.PHONY: test-store-reader memcheck-store-reader

$(BUILD)/test_store_reader: tests/test_store_reader.c $(STORE_LIB) $(STORE_HDR) src/capture/log.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/store -Isrc/capture $(CFLAGS) -o $@ tests/test_store_reader.c $(STORE_LIB)

test: test-store-reader
test-store-reader: $(BUILD)/test_store_reader
	./$(BUILD)/test_store_reader

memcheck: memcheck-store-reader
memcheck-store-reader: $(BUILD)/test_store_reader
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_store_reader

# The store daemon: capture --binary | store --sensor S --dir D
.PHONY: test-stored memcheck-stored

all: $(BUILD)/store

$(BUILD)/store: src/store/stored.c $(STORE_LIB) $(STORE_HDR) src/capture/log.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/store -Isrc/capture $(CFLAGS) -o $@ src/store/stored.c $(STORE_LIB)

$(BUILD)/test_stored: tests/test_stored.c $(STORE_LIB) $(STORE_HDR) src/capture/log.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/store -Isrc/capture $(CFLAGS) -o $@ tests/test_stored.c $(STORE_LIB)

# Spawns the capture and store binaries from this same build dir.
test: test-stored
test-stored: $(BUILD)/test_stored $(BUILD)/store $(BUILD)/capture
	./$(BUILD)/test_stored $(BUILD)

# The test itself, then the daemon under valgrind in a real fake pipeline.
memcheck: memcheck-stored
memcheck-stored: $(BUILD)/test_stored $(BUILD)/store $(BUILD)/capture
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_stored $(BUILD)
	d=$$(mktemp -d) && \
	./$(BUILD)/capture --sensor bme280 --fake --binary --interval-ms 1 --count 50 2>/dev/null | \
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/store --sensor bme280 --dir $$d; \
	rc=$$?; rm -rf $$d; exit $$rc

# The supervisor: one capture | store pipeline per sensor. It execs the
# capture and store binaries that sit beside it in $(BUILD).
all: $(BUILD)/supervisor

$(BUILD)/supervisor: src/supervisor/supervisor.c src/capture/log.c src/capture/log.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/capture $(CFLAGS) -o $@ src/supervisor/supervisor.c src/capture/log.c

.PHONY: test-supervisor

$(BUILD)/test_supervisor: tests/test_supervisor.c
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ tests/test_supervisor.c

test: test-supervisor
test-supervisor: $(BUILD)/test_supervisor $(BUILD)/supervisor $(BUILD)/capture $(BUILD)/store
	./$(BUILD)/test_supervisor $(BUILD)

# The supervisor under valgrind inside its own test (the children run
# natively), and the test itself under valgrind.
.PHONY: memcheck-supervisor
memcheck: memcheck-supervisor
memcheck-supervisor: $(BUILD)/test_supervisor $(BUILD)/supervisor $(BUILD)/capture $(BUILD)/store
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_supervisor $(BUILD) --valgrind

# --- sensor readouts (src/capture): pure decoding, no hardware ---
.PHONY: test-mlx90614 memcheck-mlx90614

$(BUILD)/test_mlx90614: tests/test_mlx90614.c tests/i2c_stub.c tests/i2c_stub.h src/capture/mlx90614.c $(CAPTURE_HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/capture -Itests $(CFLAGS) -o $@ tests/test_mlx90614.c tests/i2c_stub.c src/capture/mlx90614.c

test: test-mlx90614
test-mlx90614: $(BUILD)/test_mlx90614
	./$(BUILD)/test_mlx90614

memcheck: memcheck-mlx90614
memcheck-mlx90614: $(BUILD)/test_mlx90614
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_mlx90614

.PHONY: test-bme280 memcheck-bme280

$(BUILD)/test_bme280: tests/test_bme280.c tests/i2c_stub.c tests/i2c_stub.h src/capture/bme280.c $(CAPTURE_HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/capture -Itests $(CFLAGS) -o $@ tests/test_bme280.c tests/i2c_stub.c src/capture/bme280.c

test: test-bme280
test-bme280: $(BUILD)/test_bme280
	./$(BUILD)/test_bme280

memcheck: memcheck-bme280
memcheck-bme280: $(BUILD)/test_bme280
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_bme280

# Both drivers on one scripted bus: every row of the failure-mode table.
.PHONY: test-sensor-faults memcheck-sensor-faults

$(BUILD)/test_sensor_faults: tests/test_sensor_faults.c tests/i2c_stub.c tests/i2c_stub.h \
                             src/capture/bme280.c src/capture/mlx90614.c $(CAPTURE_HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/capture -Itests $(CFLAGS) -o $@ tests/test_sensor_faults.c \
		tests/i2c_stub.c src/capture/bme280.c src/capture/mlx90614.c

test: test-sensor-faults
test-sensor-faults: $(BUILD)/test_sensor_faults
	./$(BUILD)/test_sensor_faults

memcheck: memcheck-sensor-faults
memcheck-sensor-faults: $(BUILD)/test_sensor_faults
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_sensor_faults
# --- analysis (src/analysis); see docs/analysis-plan.md ---
ANALYSIS_HDR := include/record.h $(wildcard src/analysis/*.h)

.PHONY: test-analysis-psychro memcheck-analysis-psychro checkmath

$(BUILD)/test_analysis_psychro: tests/test_analysis_psychro.c src/analysis/psychro.c $(ANALYSIS_HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/analysis $(CFLAGS) -o $@ tests/test_analysis_psychro.c src/analysis/psychro.c -lm

test: test-analysis-psychro
test-analysis-psychro: $(BUILD)/test_analysis_psychro
	./$(BUILD)/test_analysis_psychro

memcheck: memcheck-analysis-psychro
memcheck-analysis-psychro: $(BUILD)/test_analysis_psychro
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_analysis_psychro

# Independent check of the psychro expected values (Python oracle, not in `make test`).
checkmath:
	python3 tools/check_psychro.py

.PHONY: test-analysis-wet memcheck-analysis-wet

$(BUILD)/test_analysis_wet: tests/test_analysis_wet.c src/analysis/wet.c $(ANALYSIS_HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/analysis $(CFLAGS) -o $@ tests/test_analysis_wet.c src/analysis/wet.c -lm

test: test-analysis-wet
test-analysis-wet: $(BUILD)/test_analysis_wet
	./$(BUILD)/test_analysis_wet

memcheck: memcheck-analysis-wet
memcheck-analysis-wet: $(BUILD)/test_analysis_wet
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_analysis_wet

.PHONY: test-analysis-pair memcheck-analysis-pair

ANALYSIS_PAIR := src/analysis/pair.c src/analysis/psychro.c

$(BUILD)/test_analysis_pair: tests/test_analysis_pair.c $(ANALYSIS_PAIR) $(ANALYSIS_HDR) $(STORE_HDR)
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/analysis -Isrc/store $(CFLAGS) -o $@ tests/test_analysis_pair.c $(ANALYSIS_PAIR) -lm

test: test-analysis-pair
test-analysis-pair: $(BUILD)/test_analysis_pair
	./$(BUILD)/test_analysis_pair

memcheck: memcheck-analysis-pair
memcheck-analysis-pair: $(BUILD)/test_analysis_pair
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_analysis_pair

# The analysis CLI: mwanalyze --dir DIR (reads both sensors through the store reader).
.PHONY: test-analysis-cli memcheck-analysis-cli

ANALYSIS_SRC := src/analysis/analyze.c src/analysis/pair.c src/analysis/psychro.c src/analysis/wet.c

all: $(BUILD)/mwanalyze

$(BUILD)/mwanalyze: $(ANALYSIS_SRC) $(STORE_LIB) $(ANALYSIS_HDR) $(STORE_HDR) src/capture/log.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/analysis -Isrc/store -Isrc/capture $(CFLAGS) -o $@ $(ANALYSIS_SRC) $(STORE_LIB) -lm

$(BUILD)/test_analysis_cli: tests/test_analysis_cli.c $(STORE_LIB) $(STORE_HDR) src/capture/log.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/store -Isrc/capture $(CFLAGS) -o $@ tests/test_analysis_cli.c $(STORE_LIB)

# Spawns capture, store and mwanalyze from this same build dir.
test: test-analysis-cli
test-analysis-cli: $(BUILD)/test_analysis_cli $(BUILD)/mwanalyze $(BUILD)/store $(BUILD)/capture
	./$(BUILD)/test_analysis_cli $(BUILD)

# The test itself, then mwanalyze under valgrind over a real fake pipeline (MLX missing).
memcheck: memcheck-analysis-cli
memcheck-analysis-cli: $(BUILD)/test_analysis_cli $(BUILD)/mwanalyze $(BUILD)/store $(BUILD)/capture
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/test_analysis_cli $(BUILD)
	d=$$(mktemp -d) && \
	./$(BUILD)/capture --sensor bme280 --fake --binary --interval-ms 1 --count 50 2>/dev/null | \
	./$(BUILD)/store --sensor bme280 --dir $$d 2>/dev/null && \
	valgrind --error-exitcode=1 --leak-check=full -q ./$(BUILD)/mwanalyze --dir $$d > /dev/null; \
	rc=$$?; rm -rf $$d; exit $$rc

# log_msg: each line reaches stderr in one write, so processes sharing one
# stderr (the supervisor and its children) never split each other's lines.
.PHONY: test-log memcheck-log

$(BUILD)/test_log: tests/test_log.c src/capture/log.c src/capture/log.h
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -Isrc/capture $(CFLAGS) -o $@ tests/test_log.c src/capture/log.c

test: test-log
test-log: $(BUILD)/test_log
	./$(BUILD)/test_log

memcheck: memcheck-log
memcheck-log: $(BUILD)/test_log
	valgrind --error-exitcode=1 --leak-check=full --trace-children=yes -q ./$(BUILD)/test_log

# Soak-log check (tools/soakcheck.py): start, hourly heartbeats with RSS and
# counts, an injected fault detected and recovered, an orderly stop.
#   make soakcheck-log LOG=soak/run.log      (e.g. journalctl -u moldwatch -o cat)
# Its tests run on generated SYNTHETIC logs plus one real --fake run.
.PHONY: test-soakcheck soakcheck-log

test: test-soakcheck
test-soakcheck: $(BUILD)/supervisor $(BUILD)/capture $(BUILD)/store
	python3 -I tools/test_soakcheck.py $(BUILD)

soakcheck-log:
	@test -n "$(LOG)" || { echo "usage: make soakcheck-log LOG=<soak log>"; exit 2; }
	python3 -I tools/soakcheck.py $(LOG)
