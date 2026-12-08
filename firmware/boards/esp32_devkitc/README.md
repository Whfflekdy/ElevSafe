# ESP32 DevKitC tabletop door model

The Exhibit profile targets an ESP32 DevKitC with USB UART and a positional servo driving a tabletop door. Door position is estimated from the issued PWM and elapsed time. The model has no position sensors.

| Connection | Pin |
|---|---|
| 50 Hz servo signal | GPIO25 |
| OPEN, normally open switch to GND | GPIO26 |
| CLOSE, normally open switch to GND | GPIO27 |
| Servo supply | Separate 5 V supply with common ground to ESP32 |

Keep the external servo positive supply separate from the ESP32 USB supply. Disconnect both supplies before changing wiring. The Exhibit profile is a two-button tabletop configuration. An installed, cable-break-detecting emergency stop is outside its design.

## Build and Flash

Activate ESP-IDF **v5.5.6** and use a fresh build directory. From this board directory:

~~~powershell
$exhibitConfig = Join-Path (Get-Location) 'build-exhibit/sdkconfig'
idf.py -B build-exhibit -D "SDKCONFIG=$exhibitConfig" -D 'SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.exhibit' -D ELEVSAFE_UART_DIAGNOSTICS=ON -D ELEVSAFE_UART_OTHER_CORE=ON build
Select-String -Path build-exhibit/sdkconfig -Pattern '^CONFIG_ELEVSAFE_EXHIBIT_DEMO=y','^CONFIG_UART_ISR_IN_IRAM=y','^CONFIG_ESP_MAIN_TASK_STACK_SIZE=6144$'
~~~

Use ESP32 target and the supplied Exhibit defaults. The shared [door timing header](../../common/door_timing.h) sets CLOSED 1000µs, OPEN 2500µs, 2680ms opening and 2350ms closing. Legacy `CONFIG_ELEVSAFE_TIMED_*` pulse and travel values apply to the separate timed bench profile. The unmodified default profile keeps servo output disabled. The Exhibit profile uses a 6144-byte main-task stack. With UART diagnostics enabled, the out-of-session IDENTITY record after a successful INHIBITED reply reports the main task’s lifetime minimum free stack in its active field, in bytes.

Disconnect external servo power and its GPIO25 signal before attaching USB for Flash. Replace COM5 with the port for the board:

~~~powershell
Push-Location build-exhibit
try {
    python -m esptool --chip esp32 --port COM5 write_flash '@flash_args'
    if ($LASTEXITCODE) { throw "Flash failed" }
    python -m esptool --chip esp32 --port COM5 verify_flash '@flash_args'
    if ($LASTEXITCODE) { throw "Flash verification failed" }
} finally { Pop-Location }
~~~

Confirm boot, the expected IDENTITY version, and no motion permission before restoring wiring. The original measured-follow Exhibit build identifies as `0x000203` with CanMeasuredFollow. The preplay build identifies as `0x000204` and adds CanStageStart. Pair it with the staging-capable Backend. Use the matching Windows Backend. Keep the original `0x000202` image and its Backend together for rollback. Ordinary open dwell and HOLD retain the open pulse; ordinary CLOSE releases PWM after the terminal pulse settles. Link loss or an INHIBIT request removes output. With the door visibly closed and the Backend connected, hold OPEN and CLOSE together for about three seconds, then release both. The declaration sends no movement. An explicit initial OPEN can use the 1300 ms profile when it speeds up the remaining motion. Initial CLOSE uses the regular 2350 ms setting. S3-7 physical trials confirmed initial OPEN and ordinary C CLOSE. The 1150 ms virtual CLOSE candidate has model coverage only. The physical trials used an image with that candidate configured. The release build limits physical CLOSE to 2350 ms. Normal travel and the Backend-owned dwell keep their original values.

See the [Backend model guide](../../../backend/README.md#esp32-문-모형) and [device protocol](../../README.md). Keep hands clear of the mechanism during tests. Disconnect the external servo supply on unexpected movement, binding, sustained noise or heat.

## Optional calibration

The repository also contains the separate local calibration source, gated by `ELEVSAFE_SERVO_CALIBRATION_ONLY`. Use it with the mechanism disengaged. It has no Exhibit motion session and its defaults differ from the Stage 21 local trial images.
