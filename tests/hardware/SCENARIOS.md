# Hardware validation: HTTP while the heater bus is busy

These checks need a real board. They compare the firmware before and after the
non-blocking HTTP work, built from the same configuration. Record every result
in the table at the end; mark what was not run as "not run", never guess.

## What is expected

- `/JL` and `/JV` answer during every long bus wait: reply wait, retries,
  the 10 s device discovery window, `/Q` and `/QD`.
- Other requests are queued and handled in arrival order by the existing code.
  When the queue is full, or a request waited more than 30 s, it gets
  `503 Service Unavailable` with `Retry-After: 5` and is never executed.
- MQTT stays connected; logging reads one parameter per loop pass.
- Latency budget for an authenticated `/JL`, 300 requests at 1 per second:
  **p95 < 500 ms and max < 1.5 s** in scenarios S1 to S4.

## Firmwares

Use the same `BSB_LAN_config.h` (the board's own: network, credentials,
logged parameters) for both builds. It never goes into the repository:
`compile.sh` copies the sketch and the given configuration to a build
directory.

```sh
FQBN='esp32:esp32:esp32-poe-iso:PartitionScheme=min_spiffs'
CONF=/path/to/your/BSB_LAN_config.h

# Baseline: upstream 5.1.54, before this work.
mkdir -p "$HOME/bsb-build/baseline-src"
git archive 92843113 BSB_LAN | tar -x -C "$HOME/bsb-build/baseline-src"
tests/build/compile.sh "$FQBN" --src "$HOME/bsb-build/baseline-src/BSB_LAN" --config "$CONF" --build-dir "$HOME/bsb-build/baseline"

# Candidate: this branch.
tests/build/compile.sh "$FQBN" --config "$CONF" --build-dir "$HOME/bsb-build/candidate"

# Flash over USB (or use the web OTA update if it is enabled in the configuration).
arduino-cli upload -p /dev/ttyUSB0 --fqbn "$FQBN" --input-dir "$HOME/bsb-build/candidate/build"
```

For the Arduino Due, use `arduino:sam:arduino_due_x`.

## Setup common to all scenarios

- Authentication on (`USER_PASS` set). Run once with `PASSKEY` set as well.
- MQTT logging on, 37 logged parameters, `log_interval` 10 s (the
  configuration that showed 18–24 s on `/JL` before this work).
- Debug output on telnet or serial, captured to a file for the whole run.
- Latency measurement, from a host on the same LAN, using the board's IP
  address (not a host name: DNS/mDNS time would be counted):

  ```sh
  tests/hardware/measure_http_latency.py --url http://<ip>/JL \
    --user <user> --password <password> --count 300 --interval 1 --csv s1-candidate.csv
  ```

## Scenarios

| Id | Heater | Extra load during the measurement |
|----|--------|-----------------------------------|
| S0 | connected | none (idle reference) |
| S1 | **disconnected** | logging only (37 parameters every 10 s, MQTT) |
| S2 | connected | logging only |
| S3 | connected | logging + a client reading 10 parameters in a loop: `while true; do curl -s -u <user>:<password> 'http://<ip>/JQ=8700,8740,8743,8310,8314,8830,8700,700,710,1600' >/dev/null; done` (use parameters your heater supports) |
| S4 | disconnected | logging + a full category page in a loop: `curl -u ... http://<ip>/K0` |

Run every scenario on both firmwares and compare p50, p95, p99, max and the
failure count.

## Additional checks

1. **MQTT stability**: 30 min of S2 without a broker disconnection (watch
   `<prefix>/status` with `mosquitto_sub -v -t '<prefix>/#'`, or the broker log).
2. **Memory**: `freeram` from `/JI` at start and after 30 min of S2: stable.
3. **Bus errors**: count "query failed" lines in the debug output during
   S2 and S3; not higher than on the baseline.
4. **Identical outputs**: capture `/JL`, `/JQ=<list>` and a `/JS` POST on both
   firmwares and `diff` them. Expected difference: in `/JL`, the
   `possibleValues` of configuration enums no longer depend on the last
   parameter read (see 5).
5. **`/JL` and the last telegram**: read a disableable enum parameter with
   `/JQ`, then `/JL`; on the candidate the first `possibleValues` entries of
   the configuration options are the same as after a reboot.
6. **Destination restored**: log one parameter with an explicit destination
   (`<number>!<dest>`); after a logging cycle, `/JI` shows the default
   destination in `busdest`.
7. **Queue overflow and expiry** (candidate only):
   - ESP32: start 4 slow requests at once (e.g. 4 × `/K0` with the heater
     disconnected), then a 5th: it gets `503` at once.
   - Expiry: with the heater disconnected, queue `/S<number>=<value>` behind
     long requests so that it waits more than 30 s: it gets `503` and the
     debug output shows no SET for it.
8. **`/QD` from the browser** (`/Q` page, then the dump link): the progress
   appears within the first second, "complete" is shown at the end, the
   browser console shows no `503`. Run once with a long dump and once with a
   device that does not support it.
9. **`/JL` during specific waits**: during a `/QD`, during the 10 s device
   discovery window (heater disconnected, right after boot), during a long
   `/JQ`. `/JL` answers within the budget; the body is identical
   (`sha256sum`) to the one served when idle.
10. **Queued POST requests**: `/JS` and `/JQ` with a JSON body, queued behind
    a long request, with `USER_PASS` and `PASSKEY` set: same result as when
    idle. From an address outside the trusted IPs: rejected.
11. **ESP32 under load**: 4 parallel `curl` loops plus the `/JL` measurement
    during S2 for 10 min: no reset (no watchdog or stack canary message in
    the debug output).
12. **Stack margin (optional, ESP32)**: temporarily add at the end of
    `busWaitService()` in `include/http_reception.h`
    `printFmtToDebug("hook stack free %u heap min %u\r\n", uxTaskGetStackHighWaterMark(NULL), ESP.getMinFreeHeap());`
    — do not commit it. Free stack must stay above 1 KB during checks 9 and 11.
13. **Arduino Due** (if a board is available): S1, S2, checks 7 and 8, and the
    duration of a `/JL` served during a bus wait (compare with the ~290 ms the
    128-byte UART buffer holds at 4800 baud).
14. **LPB and PPS** (if a bench is available): S2 on each bus type.

## Results

| Check | Baseline | Candidate | Run by / date | Notes |
|-------|----------|-----------|---------------|-------|
| S0 `/JL` p50 / p95 / max (ms) | | | | |
| S1 `/JL` p50 / p95 / max (ms) | | | | |
| S2 `/JL` p50 / p95 / max (ms) | | | | |
| S3 `/JL` p50 / p95 / max (ms) | | | | |
| S4 `/JL` p50 / p95 / max (ms) | | | | |
| 1 MQTT 30 min | | | | |
| 2 Memory | | | | |
| 3 Bus errors | | | | |
| 4 Identical outputs | | | | |
| 5 `/JL` independent of last telegram | | | | |
| 6 Destination restored | | | | |
| 7 Overflow / expiry 503 | n/a | | | |
| 8 `/QD` progress | | | | |
| 9 `/JL` during waits | | | | |
| 10 Queued POST | | | | |
| 11 ESP32 under load | | | | |
| 12 Stack margin | n/a | | | |
| 13 Due | | | | |
| 14 LPB / PPS | | | | |
