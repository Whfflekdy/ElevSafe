# Host model and device protocol v1

The Backend's opt-in shadow experiment accepts `--model-virtual` or, on Windows, `--model-serial COM3`. Each requires `--emulator-door-sim`. Local and remote requests pass through the existing manual arbitration. Automatic decisions pass through the existing frame arbitration. A new approved motion is offered once to the bridge. A change of owner for the same motion generates no device command. B estimates, the simulated door used by C/D, and the device state have separate lifetimes. The Dashboard displays the simulated door. Device submission can fail independently.

## Wire contract

One UTF-8 JSON object per LF (384 bytes maximum before LF). The v1 vocabulary uses ASCII keys and literal ASCII enum names; escapes, nested values, extra and duplicate fields are rejected. The decoder discards an oversized record through the next LF. Every object has all fields shown here. Field order is independent.

```json
{"v":1,"type":"COMMAND","boot":1,"session":42,"id":1,"cmd":"OPEN","source":"LOCAL","state":"UNKNOWN","opened":false,"closed":false,"stop":false,"fault":false,"active":0,"reason":"NONE"}
```

| Message | Direction | Meaning |
|---|---|---|
| HELLO | Device then host | Device advertises its nonzero boot ID, session zero. Host echoes boot and selects a nonzero session. Device returns STATUS. |
| COMMAND | Host → device | Increasing nonzero uint32 request ID, OPEN/CLOSE/HOLD, source LOCAL/REMOTE/AUTO. |
| ACK | Device → host | Validated and accepted. HOLD requests the open endpoint and retains it. ACK reports acceptance; subsequent STATUS reports HELD after the open limit qualifies. |
| DONE | Device → host | Corresponding OPEN/CLOSE target limit is stable. |
| EVENT | Device → host | State/button observation or cancellation of a superseded request. |
| FAULT | Device → host | Request rejection or inhibited device. Inspect the fault/stop flags and reason. |
| PING / STATUS | Host → device / device → host | Heartbeat and current sampled state. |
| RECOVER | Virtual service input → device | Explicit test recovery with drive off, STOP released and exactly one stable limit. |

IDs are unsigned 32-bit values. Unused IDs are zero. Unused command, source and reason are NONE. Device states are UNKNOWN, OPEN, CLOSED, OPENING, CLOSING, HELD, STOPPED and FAULT. Reasons are NONE, INVALID, UNSYNCED, STALE, CONFLICT, LIMIT_CONFLICT, TIMEOUT, LINK_LOST, STOP, BLOCKED and CANCELLED. Only the active session and boot accept requests. The most recent eight result slots support identical-ID replay. Older evicted IDs are rejected. Conflicting reuse cannot start a second motion. Device-originated records with a request ID echo command and source. Counters and sessions are correlation mechanisms for a local device link.

## Device state and transport

A single stable endpoint establishes the initial position. OPEN/CLOSE change the drive intent and an opposite command cancels the old request. A stable target limit completes travel. HOLD at an open limit enters HELD immediately. HOLD while opening continues opening, while HOLD during closing reverses to opening. HOLD from a closed position opens when permitted by A. HOLD does not emit DONE. STOP immediately inhibits drive and requires explicit recovery. Two qualified limits, a travel timeout or a link loss inhibit further commands. Reconnection by itself does not clear an inhibit. Open/close button edges are observations pending agreement on local priority. The virtual motor moves in permille of travel, using the same controller as the intended firmware. Host test settings are 25 ms debounce, 5 s travel deadline and 1.2 s heartbeat watchdog.

The bridge worker owns I/O, a 16-entry ingress queue and up to 16 pending requests. Unavailable/full submissions are reported. Queued commands older than 500 ms expire. Missing ACK permits one retry with the original ID after 250 ms. Lack of ACK after 600 ms or result after 6.5 s ends the device session. Disconnection discards outstanding work. Radar callbacks only submit requests. Replies are consumed on the worker. Read the Backend's `[model]` diagnostics for the device session, request ID, state, limits, position in the virtual transport and outcome. Radar timestamps and tracking outputs are independent of this stream. Source values in the log are 0 NONE, 1 LOCAL, 2 REMOTE and 3 AUTO. Unchanged STATUS records are omitted from the log; heartbeat and STATUS still run. ACK, DONE and FAULT remain visible.

## Limits of the experiment

The arbitration clock and Dashboard follow DoorSimulation. The reference door can complete before the device and return to AUTO while the device is still moving. A later accepted command may cancel or reverse the device's pending motion. If the device stops responding, stalls or faults, the reference door continues to change and the Dashboard may still display OPEN. The bridge discards queued commands when the device is inhibited. A Radar session ending invalidates its queue; a serial write already handed to the driver can complete before the worker closes the port. The device's independent heartbeat watchdog remains essential.

A device-authoritative mode needs team agreement on completion/timeout feedback to arbitration, stale device state, readiness, recovery authorization, and the UI's display of faults and disagreement. Current direction intents do not specify a physical reversal dead time. Windows overlapped operations are cancelled and drained before buffers die. Drivers can delay completion of cancellation, so live unplug and shutdown timing require actual COM hardware.

## STM32 integration boundary

Compile only the common sources in a CubeG4 C++20 build. They use fixed-capacity decoder and replay storage, integer charconv and snprintf. The HAL adapter must extend the hardware tick into monotonic uint64 milliseconds, sample GPIO limits and STOP before processing UART input, call Controller::sample and Controller::receive, publish emitted records through a bounded UART TX buffer, and implement drive/indicator intent with a board-specific PWM and power-stage interlock. Use a non-throwing adapter callback and keep UART TX from blocking the control loop. Measure RAM/Flash using the target ELF, linker map, arm-none-eabi-size and stack usage reports with the target newlib configuration. The host build does not establish target binary size or pin assignments.

Windows serial uses exclusive overlapped COM I/O at 115200 8N1. Firmware must periodically announce its boot ID until the host handshake on a new link and service the heartbeat independently of the host. Physical board startup must supply a fresh boot identity, sample inputs before accepting commands, pass the watchdog reset cause to the controller constructor, and translate drive and indicator intents using verified wiring. NUCLEO-G474RE is the first proposed target. Pin allocation, timers, power, motor calibration, safe reversal intervals, local recovery authorization and physical timing limits require board-specific design and measurement.

## Local GUI demo

Use `backend/tools/ModelDemo.ps1 Views -FrontendBuild <production-build>` and `Backend -BackendExe <Release-exe> -SignalConfig <cfg>` in separate Windows PowerShell processes. Build the Dashboard with REACT_APP_WS_URL=ws://127.0.0.1:8080/radar. Open http://127.0.0.1:3000/ in Chrome. Start the Radar Emulator GUI separately, select the PCR folder, choose 20 FPS and Restart from beginning, then play. The Backend launcher waits for the local Radar listener before starting. Use Ctrl+C to end a launcher. To start an independent virtual-device experiment after disconnection or a fault, stop the Backend and run the Backend command again. Serial field recovery is a separate board integration task.

## Device protocol extension

Firmware 0.2.0 retains all v1 records and adds four explicitly queried v2 record types
using the same 384-byte JSONL limit. V2 records require the base fields plus integer
`device`, `fw` and `flags`. Device IDs are 0 unspecified, 1 Virtual MCU, 2 NUCLEO-G474RE and 3 ESP32-WROOM-32E.
Firmware is packed major/minor/patch (0.2.0 = 512). Flags are bit values 1 INHIBIT supported,
2 PWM included in this build, 4 local recovery/arming established, 8 PWM output allowed,
16 motion ready and 32 host inhibit latched. These describe the controller and build.

IDENTIFY with id=0 queries IDENTITY on an established boot/session. A v1-only device
can still participate in the existing legacy diagnostic mode. Missing or unsupported
identity cannot enable Feedback. The device does not send unsolicited v2 messages to
an old host. Legacy COMMAND/ACK/DONE/STATUS remain v1.

An INHIBIT carries the current boot, session and next nonzero request ID from the
same outbound sequence. It stops drive intent, cancels active motion, fences older
sequence numbers and blocks further motion. INHIBITED echoes the ID, reports the
latch and confirms the output gate is off. On the board the PWM signal is set low
before queuing INHIBITED. STOP and an existing fault are preserved. A duplicate
returns confirmation while latched. Recovery requires the existing explicit local
gesture with a stable endpoint. A replay of the same INHIBIT cannot re-latch after
recovery in that session. Neither confirmation nor output permission measures
motor motion or proves physical stopping.

The virtual-only Feedback host blocks ingress immediately, drops queued work, stops
ordinary retries and sends INHIBIT outside the normal queue. It retries that same
request once after 250 ms, with a 600 ms response window. Silence or link failure is
unconfirmed, and the host keeps motion blocked. The Feedback process requires a
restart before allowing new submissions after requesting protection. The physical
device still requires local recovery. Normal Radar EOF keeps its existing policy.
Legacy Serial is a parallel diagnostic mode; device identification there grants no
permission to enable Serial Feedback.

## NUCLEO-G474RE target

See [target build and bench commissioning](boards/nucleo_g474re/README.md).

## Optional timed estimate capability

The device protocol keeps the existing v1 packets and v2 field layout. A timed
ESP32 image advertises capability bit `64` (`TimedEstimate`) in v2 IDENTITY,
INHIBITED and STATUS. A Virtual MCU can opt in for software tests. Only tagged
v2 STATUS reports the estimated endpoint or direction. Its `opened` and
`closed` are both false, `id=0`, and `cmd` and `source` are NONE. With
`active=0`, the endpoint may come from a local declaration, an already-estimated
endpoint, or a completed ramp. A client correlates the estimate with its own ACK
and current session. The estimate cannot establish physical arrival or detect a jam.
The firmware version remains 0.2.0. Bit 64 distinguishes this optional policy.

ACK remains command acceptance. Timed ACK never carries an estimated position.
The timed policy does not emit DONE. It accepts LOCAL movement requests only.
A new local declaration is required after boot, STOP, timeout, link loss or
INHIBIT. A serial RECOVER cannot supply an endpoint declaration. No feedback
permission bits are advertised for timed devices. The Hardware Bridge excludes
tagged STATUS from readiness and feedback, including the legacy shadow path.
Diagnostic/bench clients must understand bit 64. Older clients reject these
extended records and cannot use the estimate as a confirmed state.

## ESP32-WROOM-32E target

See [ESP-IDF build and bench commissioning](boards/esp32_devkitc/README.md).
An older host that only recognizes device IDs 1 and 2 will reject ESP32 IDENTITY and INHIBITED records. The updated diagnostic CLI recognizes ID 3 without enabling Serial Feedback.

## Opt-in ESP32 feedback bench protocol

A timed ESP32 build can opt into `ELEVSAFE_INTEGRATED_DEMO`, which defaults
to OFF and requires the PWM and calibration settings with NC STOP. After
local position declaration the host must send v2 ENABLE_DEMO for the
current boot/session. The additive v2 BUTTON record carries a device-side
sequence and OPEN/CLOSE. APPLIED and ESTIMATED carry the associated
command ID and source. ACK means device receipt. ESTIMATED is a timed
endpoint and the two limit flags stay false. DONE keeps its
sensor-confirmed meaning. See the [ESP32 board guide](boards/esp32_devkitc/README.md).

### Stage 22 tabletop exhibit profile

The ESP32 exhibit image uses the calibrated 1000 µs CLOSED and 2500 µs OPEN targets. The shared door timing profile specifies 2680 ms opening and 2350 ms closing. The ESP32 interpolates from its last applied target using elapsed time; the Backend uses matching device estimates for the state and owns the normal 4-second dwell. The Exhibit identity version is 0x000202. Pair it with a matching Backend. An explicitly armed emulator session can send INIT_SYNC or INIT_SYNC_FAST under the same boot, session and request protections. The physical Exhibit uses 1300 ms for initial OPEN and the normal 2350 ms for initial CLOSE. The virtual Exhibit exercises a 1150 ms initial CLOSE candidate. Physical S3-7 trials confirmed initial OPEN and ordinary C-driven CLOSE twice. The 1150 ms initial CLOSE has model coverage only. Calibration-only firmware and the normal bench safety profiles remain separate.

A CLOSED declaration confirms the visual starting position without powering the servo. Position after a move is an open-loop estimate. The Stage 22 exhibit retains the open pulse during normal open dwell and HOLD, and releases PWM after the closing target settles. Mid-motion reversal, inhibit and connection loss preserve their output protections.

### Exhibit Serial measured follow

The original measured-follow Exhibit ESP32 build advertises firmware 0x000203 and CanMeasuredFollow (bit 1024).
The compatible Backend includes ArmMeasuredFollow (bit 2048) in ENABLE_DEMO when
measured following is configured. The arm may accompany ArmInitialSync, and INHIBIT,
STOP or a lost device session clears it. The MEASURED_FOLLOW source uses existing
COMMAND/ACK/APPLIED/ESTIMATED records and is accepted only for OPEN/CLOSE on a
ready, explicitly armed Exhibit ESP32 session. Ordinary AUTO OPEN stays blocked.

The Backend owns the Radar approval, epoch, lease and safety decision. It checks
these before queueing and writing. The ESP32 validates the negotiated arm and its
own boot, session and request IDs. Serial PING only maintains the device link.
The new Backend accepts 0x000202 in independent mode. The new measured mode
accepts 0x000203 or the stage-capable 0x000204. Keep the original Backend and firmware together for rollback.

### Managed replay on the physical Exhibit

Exhibit 0x000204 adds CanStageStart (4096). The Backend requests ArmStageStart (8192)
only for managed Serial preplay. The first position still requires the local CLOSED declaration.
After alignment the Backend sends STAGE_ARM for the current endpoint and request ID.
Only a fresh two-button chord generates STAGE_START with the same boot, session, endpoint
and ID. The launcher checks the corresponding Radar session and full selection epoch
before releasing playback. Ordinary button operation resumes after release.

A planned, stationary transition can recover an endpoint after confirmed INHIBIT
using STAGE_RESUME. A profile change also requires a fresh STAGE_HANDOFF acknowledgement
before the previous Backend closes the port. The checkpoint is single use, expires
15 seconds after inhibition and cannot survive a reboot. Stop or unknown position
requires local recovery. See [the Exhibit runbook](../deploy/exhibit/RUNBOOK.md).
