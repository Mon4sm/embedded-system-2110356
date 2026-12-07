# Test Plan: AI-Based Cooling System Fault Detection

Team: The Wired, Embedded System (2110356), Final Project 2026

This plan covers marking section **IV. Testing and Analysis (10 points)**. It also produces the
evidence for **III. Field Testing** (24-hour run) and **III. Robustness** (self-recovery after power
or Wi-Fi loss).

| Rubric item | Points | Covered by |
|---|---|---|
| Test plan and procedure | 3 | Section 3: normal (N), edge (E) and failure (F) cases, each with setup, steps, expected result, observed result and pass/fail |
| Quantitative metrics | 4 | Section 4: five metrics (M1–M5) with real data and a stated method, each repeated and reported as mean and min/max |
| Analysis and comparison | 3 | Section 5: targets set before testing, compared with our results, a fixed-speed fan baseline and published systems |

Every expected result below comes from the firmware constants in `src/sensor/sensor.ino` and
`src/gateway/gateway.ino`. If a constant changes, update this plan.

---

## 1. Test setup

### 1.1 Equipment

| Item | Use |
|---|---|
| Sensor node (ESP32-S3) with KY-028, MPU6050 and the fan tachometer | Device under test |
| Gateway (ESP32-S3) with DHT11 and INA226 | Device under test |
| Nidec G1238C12B8ZP-C1 12 V PWM fan on the heatsink | Actuator |
| Power resistors on the heatsink with an adjustable DC supply | Controllable heat load |
| Reference thermometer: digital probe thermometer or a thermocouple on a multimeter | Ground truth for M3. Write its model and accuracy in the report. |
| Laptop A on the sensor USB port and laptop B on the gateway USB port (one laptop with two ports also works) | Serial logs |
| Phone that films the bench and the dashboard screen in the same frame, with a visible stopwatch | Latency (M1) and recovery times |
| Mobile hotspot whose power we can switch | Wi-Fi loss tests |
| Small adhesive weight (e.g. a coin and tape), and a plastic tie or card to block the blades | Fault fixtures for `imbalance` and `fan_stall` |

**Safety (M7):** the fan is a high-speed server fan. Never block it with a finger. Use a plastic tie
or card, and only for the few seconds the test needs. Turn off the heat-load supply whenever the
fan is stopped for longer than the test requires. No mains wiring is used. The 12 V supply is
enclosed.

### 1.2 Logging

Before every test session, start both logs and leave them running:

```bash
# Gateway: CSV row per sensor packet plus '#' status lines (heartbeat every 10 s)
PORT=COM5 ./src/gateway/record.sh <label>          # Git Bash on Windows; /dev/ttyACM0 on Linux
# Sensor: one status line per second
arduino-cli monitor -p COM6 --config baudrate=115200 | tee sensor_<label>_<time>.log
```

The logs show the following:

| Source | Line | Fields used |
|---|---|---|
| Sensor | `Temp .. C (AO .. mV) \| Vibration .. mg \| RPM .. \| Duty ..% \| Gateway online/offline \| Mode gateway/PID \| seq N \| acked A/S` | Temperature, applied duty, control mode, sequence number, link-layer ACKs |
| Sensor | `Gateway reachable` / `Gateway unreachable: local PID control` | Gateway loss and recovery events |
| Gateway CSV | `uptime_ms,utc,node_id,temperature_c,vibration_mg,rpm,duty_pct,ambient_c,humidity_pct,bus_voltage_v,predicted,confidence` | Raw prediction for each packet |
| Gateway | `# control node 1: <class> -> duty ..` and `# ALERT node 1: <class>` | Confirmed class change and the command sent to the fan |
| Gateway | `# rx node 1: seq= unique= dup= missed=` | Packet delivery (M2) |
| Gateway | `# cloud down ...: buffering` / `# cloud back: flushing N buffered snapshot(s)` / `# backlog=..` | Store-and-forward |
| Gateway | `# override node 1: ..%` / `# override node 1: cleared, back to auto` | Dashboard override |
| Gateway | `# reset reason: N` | Reboots and their cause (1 = power-on, 4 = panic, 6 = watchdog, 9 = brownout) |

For every test, save the raw log files, a screenshot of the dashboard and any video in
`docs/test-evidence/<test-id>/`.

### 1.3 Firmware behaviour under test

| Parameter | Value | Where |
|---|---|---|
| Sensor sampling and send period | 1 s | `SAMPLE_INTERVAL_MS` |
| PI setpoint | 40 °C. Kp = 10 %/°C, Ki = 0.2 %/(°C·s), duty clamped to 20–100 % | `PID_*` |
| Failsafe duty when the temperature is invalid | 100 %, applied when AO < 20 mV or > 3050 mV | `FAILSAFE_DUTY`, `readTemperature()` |
| Gateway command timeout at the sensor | 5 s, then the sensor falls back to local PI | `GATEWAY_TIMEOUT_MS` |
| ESP-NOW retries / channel hop | 2 retries per packet; hop to the next channel after 3 failures in a row | `SEND_RETRIES`, `HOP_AFTER_FAILURES` |
| Model debounce | 3 identical predictions in a row before the command changes | `CONFIRM_COUNT` |
| Class → fan command | normal → PI, imbalance → 0 %, overload → 100 %, fan_stall → PI + alert, closed → PI + alert | `CLASS_DUTY`, `CLASS_ALERT` |
| Cloud upload period | 5 s over HTTPS | `UPLOAD_INTERVAL_MS` |
| Store-and-forward buffer | 360 snapshots (30 min); the oldest is dropped when full | `BACKLOG_SIZE` |
| Node marked dead | 10 s without packets | `NODE_TIMEOUT_MS` |
| Overload gate | An `overload` prediction is acted on only if the component is ≥ 5 °C hotter than the room (DHT11). Otherwise it is treated as `normal` and the gateway logs `overload rejected node 1: dT=..`. With no room reading, the model is trusted. | `OVERLOAD_MIN_DELTA_C`, `check_overload()` |
| Dashboard override | Lasts 5 min. It is dropped if the dashboard is unreachable for 15 s. | `OVERRIDE_CONTACT_TIMEOUT_MS` |
| Wi-Fi reconnect attempt | Every 15 s | `loop()` |

---

## 2. Targets (fixed before testing)

These targets come from the objectives in report Section 1.2. Write them in the report **before** we
run the tests, and do not change them afterwards.

| ID | Objective | Target |
|---|---|---|
| T1 | Keep the component in its operating range | Peak heatsink temperature ≤ 45 °C at the highest bench heat load. Settles within ±2 °C of 40 °C within 5 min after a load step. |
| T2 | Data visible on the dashboard | Sensor → dashboard latency: mean ≤ 10 s, max ≤ 15 s |
| T3 | Reliable node → gateway link | ESP-NOW delivery rate ≥ 98 % per trial |
| T4 | Trustworthy sensor | Temperature mean absolute error ≤ 2 °C against the reference |
| T5 | Detect faults | Live classification accuracy ≥ 90 % on our own labelled sessions. Every fault alert raised within 10 s of the fault. |
| T6 | Robust to communication loss | Local PI control within 6 s of losing the gateway. No snapshot lost for a cloud outage shorter than 30 min. Both boards recover without a human after power or Wi-Fi loss. |
| T7 | Continuous operation | ≥ 24 h run. ≥ 99 % of expected readings logged. 0 unplanned resets. |

---

## 3. Test cases

Before each case, fill in **Observed**, **Recovery time** and **Pass/Fail** in a copy of the
results table (Section 6). A case passes only if every expected result holds.

### 3.1 Normal operation

| ID | Setup | Steps | Expected result |
|---|---|---|---|
| **N1** Cold start, end to end | Both boards unpowered. Hotspot on. Dashboard open. | 1. Power the gateway, then the sensor. 2. Note the time each step below happens. | Gateway logs `Gateway MAC .. Wi-Fi channel ..`. Sensor logs `Gateway reachable`. The CSV gets 1 row/s. After NTP sync, the dashboard shows node 1 as alive, with temperature, RPM, duty, humidity, room temperature and voltage. Record the time from power-on to the first dashboard update. |
| **N2** Heat-load step up | N1 running. Heat load off. Heatsink at ambient. | 1. Set the heat-load supply to the medium level. 2. Log for 10 min. 3. Set the high level and log for 10 min. | Duty rises with temperature (PI, `Mode PID`). Temperature settles near 40 °C (±2 °C) and never exceeds 45 °C (T1). RPM rises with duty. The model predicts `normal`, or `overload` with duty 100 % at the high level. |
| **N3** Heat-load step down | End of N2 | 1. Turn the heat load off. 2. Log for 10 min. | Duty falls but never below 20 %. The fan never stops under PI. Temperature falls towards ambient. |
| **N4** Manual override and expiry | N1 running, model state `normal` | 1. On the dashboard, set node 1 to 80 %. 2. Wait 1 min. 3. Wait for the 5-min override to expire, or clear it. | Gateway logs `override node 1: 80%`. Within about 5 s the sensor shows `Mode gateway`, `Duty 80%`, and RPM rises. After expiry or clear, the gateway logs `override node 1: cleared, back to auto` and the sensor returns to `Mode PID`. The dashboard shows both changes. |
| **N5** Dashboard data matches the device | N1 running | Compare 10 dashboard readings with the gateway CSV rows that have the same timestamp. | The values match. The dashboard timestamp is within one upload period (5 s) of the CSV `utc`. |

### 3.2 Edge cases

| ID | Setup | Steps | Expected result |
|---|---|---|---|
| **E1** Around the setpoint | Heat load adjusted so the heatsink sits at 39–41 °C | Log for 10 min | Duty changes smoothly. It does not jump between 20 % and 100 % (anti-windup). Temperature stays within ±2 °C. |
| **E2** Short abnormal prediction is ignored | `normal`, no override | Tape the imbalance weight on for **2 s** only (less than 3 samples), then remove it. | The CSV may show 1–2 `imbalance` predictions, but the gateway logs **no** `control node 1: imbalance` line. Duty is unchanged. No alert. |
| **E3** Sustained fault is acted on (imbalance) | `normal`, no override | Tape the imbalance weight on and leave it for 30 s. Then remove it. | After 3 consecutive `imbalance` predictions (about 3 s), the gateway logs `control node 1: imbalance -> duty 0%`. The sensor shows `Mode gateway`, `Duty 0%`, and the fan stops. After removing the weight, the fan stays stopped (RPM ≈ 0), so expect the model to report `fan_stall` next, which hands control back to PI. Record what actually happens. **Note:** if the fan cannot restart by itself, that is a limitation for the report. |
| **E4** Sustained fault: overload | `normal`. Note the room temperature (DHT11). | 1. Set the heat load to maximum until the model predicts `overload` 3 times in a row **and** the heatsink is ≥ 5 °C above the room. 2. Separately, check the gate: if the model predicts `overload` while the heatsink is < 5 °C above the room, it must be rejected. | Step 1: the gateway logs `overload -> duty 100%` and the sensor shows `Duty 100%`. Note the time from the first `overload` prediction to 100 % duty. Step 2: the gateway logs `overload rejected node 1: dT=.. -> normal` and the duty does not go to 100 %. |
| **E5** Sustained fault: fan_stall | `normal`, heat load low | Block the blades with the plastic tie for 10 s, then release. | RPM drops to about 0. After 3 predictions the gateway logs `ALERT node 1: fan_stall` and the dashboard and notification show the alert. After release, the class returns to `normal`. |
| **E6** Sustained fault: closed (fan power lost) | `normal` | Disconnect the fan's 12 V supply (INA226 bus voltage drops to 0) for 15 s, then reconnect. | Voltage ≈ 0 and RPM 0. The gateway logs `ALERT node 1: closed`. After reconnecting, it returns to `normal`. |
| **E7** Override beats the model | Overload condition from E4 | Set a dashboard override of 50 %. | The applied duty is 50 % even though the model says `overload`. When the override is cleared, duty returns to 100 %. |
| **E8** MPU6050 unplugged | `normal` | Unplug the MPU6050 I²C cable for 20 s, then reconnect. | Vibration is NaN, so the gateway makes no prediction and keeps the last command. No crash. After reconnecting, vibration readings resume within a few seconds (the address is detected again). |

### 3.3 Failure conditions

For each case, record the **exact steps**, **expected**, **observed**, **recovery time** (from
restoring the fault to normal operation) and whether recovery needed a human.

| ID | Setup | Steps | Expected result |
|---|---|---|---|
| **F1** Gateway lost → local PI takeover | Override 80 % active (so the sensor is under gateway control) | 1. Unplug the gateway's power. 2. Wait 60 s. 3. Power it again. | Within ≤ 6 s the sensor logs `Gateway unreachable: local PID control` and `Mode PID`, and duty moves to the PI output. The temperature stays controlled. After power returns, the sensor logs `Gateway reachable` again (possibly after a channel hop, `Trying gateway on channel N`). Record the takeover time and the time to reconnect. |
| **F2** Wi-Fi / Internet loss → store-and-forward | N1 running | 1. Turn off the hotspot for 5 min. 2. Turn it back on. 3. Repeat once with a 15-min outage. | The gateway logs `cloud down (no Wi-Fi): buffering` and `backlog=` grows by about 12/min. **Fan control continues normally** (sensor stays `Gateway online`). When the hotspot returns, Wi-Fi reconnects within ≤ 15 s, the gateway logs `cloud back: flushing N buffered snapshot(s)` and the backlog drains to 0. The dashboard history has **no gap** for the outage period. |
| **F3** Cloud server unreachable (Wi-Fi up) | N1 running | Block the server for 2 min, e.g. by stopping the dashboard server or pointing the hotspot DNS elsewhere. Then restore it. | The gateway logs `cloud down (status <0 or 5xx>): buffering`, then `cloud back: flushing ..`. No data gap on the dashboard. |
| **F4** Invalid temperature → 100 % failsafe | Gateway **off**, so the sensor is under local PI | Unplug the KY-028 AO wire for 20 s, then reconnect. | The sensor prints `Temp nan` and duty goes to **100 %** on the next sample (≤ 1 s). After reconnecting, the PI resumes from 100 % without a jump. |
| **F5** Invalid temperature under gateway control | Gateway on, override 60 % | Repeat F4. | The gateway receives NaN, so it makes no prediction and keeps commanding 60 %. Record this behaviour. The failsafe applies only under local PI, which is a limitation to discuss in the report. |
| **F6** Sensor power cycle | N1 running | 1. Unplug the sensor for 5 s, then plug it back in. 2. Repeat with a 30-s outage. | 1: the outage is shorter than 10 s, so the dashboard keeps node 1 alive and the gateway logs `node 1 restarted (seq .. -> ..)`. 2: the dashboard marks node 1 **not alive** (`alive: false`, null readings) about 10 s after power is lost, and alive again after it returns. Record the time to `not alive` and the recovery time. |
| **F7** Gateway power cycle | N1 running | Unplug the gateway for 10 s, then plug it back in. | The gateway logs `reset reason: 1`. It reconnects to Wi-Fi, syncs NTP and resumes uploads. Readings before NTP sync are skipped (`Reading skipped: NTP clock not synchronized`). Record the time to the first dashboard update. |
| **F8** Whole system power loss | N1 running | Cut power to both boards and the fan supply together for 10 s, then restore it. | Everything returns to N1 state with no human action. Record the time to the first dashboard update. |

---

## 4. Quantitative metrics

Each metric is repeated, and we report mean, min and max. That earns the extra point for reporting
variation.

### M1 End-to-end latency (sensor → dashboard), 10 repetitions

- **Start event:** the video frame in which the fan TACH wire is disconnected. With `INPUT_PULLUP`,
  RPM reads 0 on the next 1-s sample. This is an instant, visible physical change.
- **End event:** the video frame in which the dashboard first shows RPM = 0 for node 1.
- **Method:** film the TACH connector and the dashboard screen in the same shot at ≥ 30 fps. Use
  the video timestamps (one clock, ±33 ms). Reconnect the wire and wait for RPM to recover before
  each repetition. Space the repetitions at random within the 5-s upload cycle.
- **Expected:** about 1–7 s (≤ 1 s sampling + ≤ 5 s upload period + HTTPS + dashboard refresh). If
  the dashboard polls slower than 5 s, state its refresh period.
- **Optional second latency (sensor → actuator, local):** with the gateway off, time from unplugging
  the KY-028 AO wire to the fan reaching full speed. Use the sensor log `Duty 100%` timestamp, or
  video of the fan.

### M2 ESP-NOW packet delivery rate, 3 trials × 5 min

- Normal setup, fan running, boards about 1 m apart (record the distance and any obstacles).
- At the start and end of each trial, note from the **sensor** log `seq` and `acked A/S`, and from
  the **gateway** heartbeat `rx node 1: unique= dup= missed=`.
- **Application delivery rate** = Δunique (gateway) ÷ Δseq (sensor). This counts readings that
  reached the gateway after retries.
- **Link-level ACK rate** = ΔA ÷ ΔS from the sensor's `acked A/S`. This counts every transmission
  attempt, including retries.
- Optional: repeat one trial at 5 m or through a wall to show the effect of distance.
- The reverse link (gateway → sensor commands) is the gateway heartbeat
  `cmd: queued= acked= no_ack=`. Report it separately.

### M3 Temperature accuracy, 3 temperatures × 10 paired readings

- Tape the reference probe against the heatsink next to the KY-028, with thermal paste if possible.
- Three stable points: heat load off (ambient), medium and high. Use an override at a fixed duty so
  that the temperature is stable. Wait until the reference changes by < 0.2 °C per minute.
- Take 10 pairs per point, 10 s apart. Read the KY-028 value from the sensor log line at the same
  second.
- Report the error `KY-028 − reference` per point: mean absolute error, min and max error. Name the
  reference instrument and its stated accuracy.
- Note: KY-028 was calibrated at one point (21.7 °C against the DHT11). A larger error at high
  temperatures is a finding to discuss, and it can be fixed with a second calibration point.

### M4 AI accuracy on our own live test data, 5 classes × 3 sessions × 2 min

- For each class, record a labelled session with `./record.sh <class>` while creating that
  condition: `normal` (medium load), `imbalance` (weight), `overload` (max load at a fixed low-duty
  override, with the heatsink ≥ 5 °C above the room so that the gateway's overload gate passes), `fan_stall` (blades blocked; keep sessions short), `closed` (fan 12 V removed).
- Compare the CSV `predicted` column with the session label. It is the raw model output for each packet,
  before the overload gate and the 3-in-a-row debounce. Ignore the first
  5 s of each session, which is the transition.
- Report accuracy, per-class precision and recall, a confusion matrix, and the mean and min/max of
  accuracy across the 3 sessions. Also report the time from fault start to the `ALERT` line.
- These are recordings separate from `src/model/dataset.csv`, so this is a real held-out test.

### M5 Uptime over a continuous run (≥ 24 h)

This run also earns **Field Testing 2/3**. If it runs on a real PC, it may earn 3/3.

- Run the full system for ≥ 24 h with both logs and the dashboard on. During the run, do F2 once
  (Wi-Fi off for 10 min) to show recovery in the field.
- **Uptime** = gateway CSV rows ÷ expected rows (1 per second × run time). Also report snapshots
  stored on the server ÷ expected snapshots (1 per 5 s).
- Count the `reset reason` lines (target 0 unplanned resets).
- From the heartbeat, report the min free heap and the min stack high-water mark at the start and
  end of the run. Steady values show there is no memory leak.
- Report the uptime per 6-hour block (mean, min/max) to show variation.

---

## 5. Analysis and comparison

### 5.1 Baseline experiment: fixed-speed fan vs our system

Same heatsink, same heat-load steps (low → high → low, 10 min each), same ambient temperature
(record it with the DHT11):

| Run | Fan control |
|---|---|
| B1 | Fixed 30 % duty (dashboard override, renewed every 5 min) |
| B2 | Fixed 100 % duty |
| S | Our system (PI with the AI fault layer) |

For each run, measure the **peak temperature**, the **settling time** after the high-load step
(time to stay within ±2 °C of its final value), the **mean duty** (a proxy for fan energy and
noise), and the **fan power**: the INA226 bus voltage × the fan current from the datasheet or a
meter. Expected outcome: B1 overheats, B2 holds the temperature but runs at full power all the
time, and S holds about 40 °C at a lower mean duty.

### 5.2 Comparison with existing systems

Compare these with cited sources:
- **Motherboard fan curves (BIOS fan control):** these map temperature to fan speed, but they cannot
  tell a stalled or imbalanced fan from a normal one. Most only alarm when RPM is 0.
- **Server BMC/IPMI fan monitoring:** threshold alarms on RPM and temperature.
- **Mebratu et al. (iTherm 2021):** AI fan-failure prediction from workload fingerprints. We
  compare scope (prediction vs real-time detection and control) and detection results where their
  published numbers allow.

Only compare numbers that a source actually publishes, and cite it. Otherwise, compare
capabilities.

### 5.3 Results table (fill in after testing)

| Target | Goal | Measured (mean, min/max) | Baseline B1 / B2 | Met? | Comment |
|---|---|---|---|---|---|
| T1 Peak temperature / settling time | ≤ 45 °C / ≤ 5 min | | | | |
| T2 Latency | mean ≤ 10 s, max ≤ 15 s | | n/a | | |
| T3 Delivery rate | ≥ 98 % | | n/a | | |
| T4 Temperature MAE | ≤ 2 °C | | n/a | | |
| T5 AI accuracy / alert time | ≥ 90 % / ≤ 10 s | | Threshold alarm: detects only RPM = 0 | | |
| T6 PI takeover / data loss / recovery | ≤ 6 s / 0 lost / no human | | n/a | | |
| T7 Uptime | ≥ 99 %, 0 resets | | n/a | | |
| Mean duty under the load profile | lower than B2 | | | | |

In the discussion, explain which targets were met, where we did better or worse than the baseline
and why, and what the failure tests revealed. For example: the failsafe does not apply under
gateway control (F5), the fan may not restart after `imbalance` (E3), and readings are dropped
until NTP sync after a gateway reboot (F7).

---

## 6. Results recording template

Copy this table for each test session.

| Test ID | Date / time | Tester | Steps performed | Expected | Observed | Recovery time | Evidence file | Pass / Fail |
|---|---|---|---|---|---|---|---|---|
| N1 | | | | | | | | |
| … | | | | | | | | |

Metric raw-data sheets:

**M1 latency**

| # | Start (video s) | End (video s) | Latency (ms) |
|---|---|---|---|
| 1–10 | | | |
| **Mean / min / max** | | | |

**M2 delivery rate**

| Trial | Δseq sent | Δunique received | dup | missed | Delivery % | ΔA/ΔS link ACK % |
|---|---|---|---|---|---|---|
| 1–3 | | | | | | |
| **Mean / min / max** | | | | | | |

**M3 temperature accuracy**

| Point | # | Reference (°C) | KY-028 (°C) | Error (°C) |
|---|---|---|---|---|
| Ambient / Medium / High | 1–10 | | | |
| **MAE, min / max error per point** | | | | |

**M4 AI accuracy:** confusion matrix (rows = true label, columns = predicted) and accuracy per
session.

**M5 uptime**

| 6-h block | Expected rows | Logged rows | Uptime % | Resets | Min free heap |
|---|---|---|---|---|---|
| 0–6 h / 6–12 / 12–18 / 18–24 | | | | | |
