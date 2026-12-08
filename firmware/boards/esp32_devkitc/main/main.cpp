#include "board_logic.h"
#include "door_timing.h"
#include "sdkconfig.h"
#include <algorithm>
#if CONFIG_ELEVSAFE_SERVO_CALIBRATION_ONLY
#include "calibration_pulse.h"
#include <cstdio>
#endif
#include "bootloader_random.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/uart.h"
#if ELEVSAFE_UART_OTHER_CORE
#include "esp_ipc.h"
#endif
#include "esp_random.h"
#include "esp_rom_gpio.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "soc/gpio_sig_map.h"

static_assert(__cplusplus == 202002L, "ESP32 model code must use C++20");

namespace
{
using namespace elevsafe::model;
using elevsafe::model::esp32::InitialGesture;
using elevsafe::model::esp32::Servo;
using elevsafe::model::esp32::ServoProfile;
using elevsafe::model::esp32::stopPressed;
using elevsafe::model::esp32::requestedDrive;

constexpr gpio_num_t pwmPin = GPIO_NUM_25, ledPin = GPIO_NUM_21;
constexpr gpio_num_t openLimit = GPIO_NUM_18, closeLimit = GPIO_NUM_19;
constexpr gpio_num_t openButton = GPIO_NUM_26, closeButton = GPIO_NUM_27;
constexpr gpio_num_t stopInput = GPIO_NUM_32, recoverButton = GPIO_NUM_33;
#if CONFIG_ELEVSAFE_EXHIBIT_DEMO
constexpr bool exhibitDemo = true;
#else
constexpr bool exhibitDemo = false;
#endif
constexpr uart_port_t port = UART_NUM_0;
constexpr int eventDepth = 20;
#if CONFIG_ELEVSAFE_EXHIBIT_DEMO
constexpr ServoProfile profile{elevsafe::door_timing::exhibitOpenUs, elevsafe::door_timing::exhibitClosedUs,
                               elevsafe::door_timing::openMs, elevsafe::door_timing::closeMs};
static_assert(profile.rampMs + 140 < Settings{}.travelTimeout &&
              profile.closeRampMs + 140 < Settings{}.travelTimeout);
#elif CONFIG_ELEVSAFE_TIMED_DEMO
constexpr ServoProfile profile{CONFIG_ELEVSAFE_TIMED_OPEN_US, CONFIG_ELEVSAFE_TIMED_CLOSE_US,
                               CONFIG_ELEVSAFE_TIMED_TRAVEL_MS};
static_assert(profile.openUs != profile.closeUs && profile.rampMs + 100 < Settings{}.travelTimeout);
#else
constexpr ServoProfile profile{};
#endif
#if CONFIG_ELEVSAFE_TIMED_CALIBRATED
constexpr bool calibrated = true;
#else
constexpr bool calibrated = false;
#endif
#if CONFIG_ELEVSAFE_TIMED_NO_STOP
constexpr bool normallyOpenStop = true;
#else
constexpr bool normallyOpenStop = false;
#endif

Millis nowMs()
{
    return static_cast<Millis>(esp_timer_get_time() / 1000);
}

#if ELEVSAFE_UART_DIAGNOSTICS
struct UartTiming
{
    int64_t previousLoop{}, loopGap{}, pwmTime{}, rxTime{};
    std::size_t buffered{};
};
UartTiming timing;

struct Measure
{
    int64_t& peak;
    const int64_t start = esp_timer_get_time();

    ~Measure()
    {
        const auto elapsed = esp_timer_get_time() - start;
        if (elapsed > peak) peak = elapsed;
    }
};
#endif

void detachPwm()
{
    // Preload the GPIO latch before routing the pad away from LEDC.
    gpio_set_level(pwmPin, 0);
    esp_rom_gpio_connect_out_signal(pwmPin, SIG_GPIO_OUT_IDX, false, false);
}

[[noreturn]] void restartDisarmed()
{
    detachPwm();
    esp_restart();
}

void require(esp_err_t error)
{
    if (error != ESP_OK) restartDisarmed();
}

void configureGpio()
{
    require(gpio_set_level(pwmPin, 0));
    require(gpio_set_level(ledPin, 0));
    gpio_config_t io{};
    io.pin_bit_mask = (1ULL << pwmPin) | (1ULL << ledPin);
    io.mode = GPIO_MODE_OUTPUT;
    require(gpio_config(&io));
    io.pin_bit_mask = (1ULL << openButton) | (1ULL << closeButton) |
        (1ULL << stopInput) | (1ULL << recoverButton);
    if (!profile.rampMs) io.pin_bit_mask |= (1ULL << openLimit) | (1ULL << closeLimit);
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    require(gpio_config(&io));
}

#if CONFIG_ELEVSAFE_SERVO_OUTPUT
constexpr bool pwmBuild = true;
constexpr auto mode = LEDC_LOW_SPEED_MODE;
constexpr auto channel = LEDC_CHANNEL_0;
constexpr uint32_t periodUs = 20000;
constexpr uint32_t dutyCounts = 1U << 14;

void configureServo()
{
    ledc_timer_config_t timer{};
    timer.speed_mode = mode;
    timer.duty_resolution = LEDC_TIMER_14_BIT;
    timer.timer_num = LEDC_TIMER_0;
    timer.freq_hz = 50;
    timer.clk_cfg = LEDC_AUTO_CLK;
    require(ledc_timer_config(&timer));

    ledc_channel_config_t config{};
    config.gpio_num = pwmPin;
    config.speed_mode = mode;
    config.channel = channel;
    config.timer_sel = LEDC_TIMER_0;
    require(ledc_channel_config(&config));
}

bool writePulse(unsigned widthUs)
{
#if ELEVSAFE_UART_DIAGNOSTICS
    const Measure elapsed{timing.pwmTime};
#endif
    if (!widthUs)
    {
        detachPwm();
        return ledc_stop(mode, channel, 0) == ESP_OK;
    }
    const auto duty = (widthUs * dutyCounts + periodUs / 2) / periodUs;
    return ledc_set_duty(mode, channel, duty) == ESP_OK &&
           ledc_update_duty(mode, channel) == ESP_OK &&
           ledc_set_pin(pwmPin, mode, channel) == ESP_OK;
}
#else
constexpr bool pwmBuild = false;
void configureServo() {}
bool writePulse(unsigned) { return true; }
#endif

bool low(gpio_num_t pin)
{
    return gpio_get_level(pin) == 0;
}

class Serial
{
public:
    void configure()
    {
        uart_config_t config{};
        config.baud_rate = 115200;
        config.data_bits = UART_DATA_8_BITS;
        config.parity = UART_PARITY_DISABLE;
        config.stop_bits = UART_STOP_BITS_1;
        config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
        config.source_clk = UART_SCLK_DEFAULT;
        require(uart_param_config(port, &config));
        require(uart_set_pin(port, GPIO_NUM_1, GPIO_NUM_3, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
        // RX is buffered by the driver. TX progress uses only the nonblocking hardware FIFO API.
#if ELEVSAFE_UART_OTHER_CORE
        // ESP-IDF allocates the UART interrupt on the core that installs the driver.
        // This comparison separates it from the task that services the PWM updates.
        struct Install { QueueHandle_t* events; esp_err_t result; };
        Install setup{&events_, ESP_FAIL};
        require(esp_ipc_call_blocking(1 - xPortGetCoreID(), [](void* data) {
            auto& setup = *static_cast<Install*>(data);
            setup.result = uart_driver_install(port, 1024, 0, eventDepth, setup.events, 0);
        }, &setup));
        require(setup.result);
#else
        require(uart_driver_install(port, 1024, 0, eventDepth, &events_, 0));
#endif
    }

    bool healthy()
    {
        if (fault_ != UartFault::None) return false;
        if (uxQueueSpacesAvailable(events_) == 0) return fail(UartFault::EventQueueFull);
        uart_event_t event;
        for (int i = 0; i < eventDepth && xQueueReceive(events_, &event, 0) == pdTRUE; ++i)
        {
            switch (event.type)
            {
            case UART_FIFO_OVF: return fail(UartFault::RxFifoOverflow);
            case UART_BUFFER_FULL: return fail(UartFault::RxBufferFull);
            case UART_FRAME_ERR: return fail(UartFault::Framing);
            case UART_PARITY_ERR: return fail(UartFault::Parity);
            case UART_BREAK: return fail(UartFault::Break);
            default: break;
            }
        }
        return true;
    }

    void clear(bool discardTail)
    {
        require(uart_flush_input(port));
        xQueueReset(events_);
        decoder_ = {};
        discardTail_ = discardTail;
        // UART has already sent the prefix at offset_. Terminate it before any new reply.
        txBoundaryPending_ |= offset_ != 0;
        head_ = count_ = offset_ = 0;
        fault_ = UartFault::None;
#if ELEVSAFE_UART_DIAGNOSTICS
        lastPing_.reset();
        timing = {};
#endif
    }

    void enqueue(const Message& message)
    {
        if (fault_ != UartFault::None) return;
        if (count_ == pending_.size())
        {
            fail(UartFault::TxQueueFull);
            return;
        }
        auto& line = pending_[(head_ + count_) % pending_.size()];
        line = encode(message);
        if (line.size) ++count_;
        else fail(UartFault::Encode);
#if ELEVSAFE_UART_DIAGNOSTICS
        if (count_ > highWater_) highWater_ = count_;
#endif
    }

    bool receive(Millis now, Controller& controller)
    {
#if ELEVSAFE_UART_DIAGNOSTICS
        const Measure elapsed{timing.rxTime};
#endif
        // Measured PWM calls can take about 40 ms. Read more than one
        // FIFO of pending bytes per pass without waiting for a complete line.
        const auto size = uart_read_bytes(port, rxBytes_.data(), rxBytes_.size(), 0);
        if (size < 0) return fail(UartFault::Read);
        if (!healthy()) return false;
        std::string_view data(rxBytes_.data(), static_cast<std::size_t>(size));
        if (discardTail_)
        {
            const auto boundary = data.find('\n');
            if (boundary == data.npos) return true;
            discardTail_ = false;
            data.remove_prefix(boundary + 1);
        }
        decoder_.feed(data, [&](auto message) {
            if (message && fault_ == UartFault::None)
            {
#if ELEVSAFE_UART_DIAGNOSTICS
                if (message->type == Type::Ping)
                {
                    const auto current = controller.status();
                    if (current.session && message->boot == current.boot && message->session == current.session)
                        lastPing_ = now;
                }
#endif
                elevsafe::model::esp32::receiveBench(controller, now, *message,
                    [&](const Message& reply) { enqueue(reply); });
            }
        });
        return healthy();
    }

    bool transmit()
    {
        if (txBoundaryPending_)
        {
            const auto sent = uart_tx_chars(port, "\n", 1);
            if (sent < 0) return fail(UartFault::Write);
            if (!sent) return true;
            txBoundaryPending_ = false;
        }
        if (!count_) return true;
        const auto& line = pending_[head_];
        const auto sent = uart_tx_chars(port, line.data.data() + offset_, line.size - offset_);
        if (sent < 0) return fail(UartFault::Write);
        offset_ += sent;
        if (offset_ == line.size)
        {
            offset_ = 0;
            head_ = (head_ + 1) % pending_.size();
            --count_;
        }
        return true;
    }

#if ELEVSAFE_UART_DIAGNOSTICS
    void captureDiagnostic(Millis now, const Message& status, Id firmware)
    {
        if (diagnostic_) return;
        // Out-of-session IDENTITY is valid on the wire and ignored by the production Backend.
        // id: marker:4, last accepted PING age:16, high-water:4, current count:4, fault:4.
        const auto age = lastPing_ && now - *lastPing_ < 0xffff ? Id(now - *lastPing_) : 0xffffu;
        diagnostic_ = status;
        auto& row = *diagnostic_;
        row.type = Type::Identity;
        row.session = 0;
        row.id = 0xa0000000u | (age << 12) | (Id(highWater_) << 8) | (Id(count_) << 4) | Id(fault_);
        row.command = Command::None;
        row.source = Source::None;
        row.device = Device::Esp32Wroom32E;
        row.firmware = firmware;
        row.flags = 0;
        if (exhibitDemo && status.type == Type::Inhibited && fault_ == UartFault::None)
            row.active = uxTaskGetStackHighWaterMark(nullptr); // ESP-IDF reports bytes.
        if (fault_ == UartFault::None) return;

        // Timing uses 100-us units. Keep the original fault record intact.
        const auto units = [](int64_t elapsed, Id limit) {
            return static_cast<Id>(std::min<int64_t>(elapsed / 100, limit));
        };
        timingDiagnostic_ = row;
        timingDiagnostic_->id = 0xb0000000u | (units(timing.loopGap, 0x3fff) << 14) |
                                units(timing.pwmTime, 0x3fff);
        timingDiagnostic_->active = (Id(timing.buffered) << 16) | units(timing.rxTime, 0xffff);
    }

    void sampleTiming()
    {
        const auto now = esp_timer_get_time();
        if (timing.previousLoop) timing.loopGap = std::max(timing.loopGap, now - timing.previousLoop);
        timing.previousLoop = now;
        std::size_t buffered{};
        if (uart_get_buffered_data_len(port, &buffered) == ESP_OK)
            timing.buffered = std::max(timing.buffered, buffered);
    }

    void queueDiagnosticWhenIdle()
    {
        if (count_ || fault_ != UartFault::None) return;
        if (diagnostic_)
        {
            enqueue(*diagnostic_);
            diagnostic_.reset();
        }
        else if (timingDiagnostic_)
        {
            enqueue(*timingDiagnostic_);
            timingDiagnostic_.reset();
        }
    }
#endif

private:
    enum class UartFault : unsigned
    {
        None, TxQueueFull, Encode, EventQueueFull, RxFifoOverflow, RxBufferFull,
        Framing, Parity, Break, Read, Write
    };
    bool fail(UartFault fault)
    {
        if (fault_ == UartFault::None) fault_ = fault;
        return false;
    }
    QueueHandle_t events_{};
    Decoder decoder_;
    std::array<char, 256> rxBytes_{};
    bool txBoundaryPending_{};
    std::array<Line, 6> pending_{};
    std::size_t head_{}, count_{}, offset_{};
    UartFault fault_{};
    bool discardTail_{};
#if ELEVSAFE_UART_DIAGNOSTICS
    std::size_t highWater_{};
    std::optional<Millis> lastPing_;
    std::optional<Message> diagnostic_, timingDiagnostic_;
#endif
};

#if CONFIG_ELEVSAFE_SERVO_CALIBRATION_ONLY
[[noreturn]] void runCalibration()
{
    elevsafe::model::esp32::CalibrationPulse calibration;
    Serial serial;
    serial.configure();
    if (!writePulse(0)) restartDisarmed();
    constexpr std::string_view banner = "CALIBRATION_ONLY GPIO25 50 Hz; first press neutral; release between steps\n";
    if (uart_tx_chars(port, banner.data(), banner.size()) != int(banner.size())) restartDisarmed();
    unsigned previous{};
    for (;;)
    {
        if (!serial.healthy()) restartDisarmed();
        const auto pulse = calibration.sample(nowMs(), low(openButton), low(closeButton),
                                              stopPressed(low(stopInput), normallyOpenStop));
        if (pulse != previous)
        {
            if (!writePulse(pulse)) restartDisarmed();
            char line[32];
            const auto size = std::snprintf(line, sizeof(line), "CALIBRATION pulse_us=%u\n", pulse);
            if (size <= 0 || std::size_t(size) >= sizeof(line) || uart_tx_chars(port, line, size) != size)
                restartDisarmed();
            previous = pulse;
        }
        require(esp_task_wdt_reset());
        vTaskDelay(1);
    }
}
#endif

struct DeviceIo
{
    Serial serial;
    Servo servo{writePulse, profile};

    static void send(void* context, const Message& message)
    {
        auto& io = *static_cast<DeviceIo*>(context);
        if (!elevsafe::model::esp32::sendWithGate(nowMs(), io.servo, message,
            [&](const Message& reply) {
                io.serial.enqueue(reply);
#if ELEVSAFE_UART_DIAGNOSTICS
                if (reply.type == Type::Inhibited) io.serial.captureDiagnostic(nowMs(), reply, reply.firmware);
#endif
            })) restartDisarmed();
    }
};

Id bootIdentity()
{
    // The ADC entropy source is exclusive here. Release it before configuring other peripherals.
    bootloader_random_enable();
    const Id boot = esp_random();
    bootloader_random_disable();
    if (!boot) restartDisarmed();
    return boot;
}

void signalState(Millis now, const Message& status)
{
    const unsigned period = status.stopped ? 150 : status.fault ? 250 :
        !status.session || status.state == State::Unknown ? 1000 : status.active ? 400 : 0;
    gpio_set_level(ledPin, !period || now % period < period / 2);
}

void configureWatchdog()
{
    esp_task_wdt_config_t watchdog{};
    watchdog.timeout_ms = 2000;
    watchdog.trigger_panic = true;
    require(esp_task_wdt_init(&watchdog));
    require(esp_task_wdt_add(nullptr));
}
} // namespace

extern "C" void app_main()
{
    configureGpio();
    configureServo();
#if CONFIG_ELEVSAFE_SERVO_CALIBRATION_ONLY
    configureWatchdog();
    runCalibration();
#endif
    const auto boot = bootIdentity();
    static DeviceIo io;
    if (!io.servo.stop(nowMs())) restartDisarmed();
    io.serial.configure();
    configureWatchdog();
    static Controller controller(boot, {.integratedDemo =
#if CONFIG_ELEVSAFE_INTEGRATED_DEMO || (CONFIG_ELEVSAFE_EXHIBIT_DEMO && CONFIG_ELEVSAFE_TIMED_CALIBRATED)
                                     true,
#else
                                     false,
#endif
                                     .estimatedTravel = profile.rampMs, .exhibitDemo = exhibitDemo,
                                     .estimatedCloseTravel = profile.closeRampMs,
                                     .syncOpenTravel = exhibitDemo ? elevsafe::door_timing::initialSyncOpenMs : 0,
                                     .syncCloseTravel = exhibitDemo ? elevsafe::door_timing::closeMs : 0,
                                     .measuredFollow = exhibitDemo, .stageStart = exhibitDemo},
                                 DeviceIo::send, &io,
                                 true, Device::Esp32Wroom32E, pwmBuild);
#if ELEVSAFE_UART_DIAGNOSTICS
    // This reports the application reset reason before the first HELLO on a reboot.
    Message startup{Type::Identity, boot, 0, 0xc0000000u | Id(esp_reset_reason())};
    startup.device = Device::Esp32Wroom32E;
    startup.firmware = controller.reportedFirmwareVersion();
    io.serial.enqueue(startup);
#endif
    InitialGesture gesture;
    Millis nextHello{};
    std::optional<Millis> recoverySince;
    Id recoverySession{};
    bool recoveryEnabled{};
    const auto disconnect = [&](Millis now, bool uartFault) {
        if (!io.servo.stop(now)) restartDisarmed();
#if ELEVSAFE_UART_DIAGNOSTICS
        if (uartFault) io.serial.captureDiagnostic(now, controller.status(), controller.reportedFirmwareVersion());
#endif
        io.serial.clear(uartFault);
        if (uartFault) controller.disconnect();
        recoveryEnabled = false;
        recoverySince.reset();
        recoverySession = 0;
        gesture = {};
        nextHello = now;
    };

    for (;;)
    {
        const auto now = nowMs();
        const bool stopped = stopPressed(low(stopInput), normallyOpenStop);
        const bool openingButton = low(openButton), closingButton = low(closeButton);
#if ELEVSAFE_UART_DIAGNOSTICS
        io.serial.sampleTiming();
#endif
        const auto previousSession = controller.status().session;
        controller.sample(now, {!profile.rampMs && low(openLimit), !profile.rampMs && low(closeLimit),
                                stopped, openingButton, closingButton, !exhibitDemo && low(recoverButton)});
        if (requestedDrive(controller, stopped) == Drive::Off &&
            !io.servo.service(now, Drive::Off)) restartDisarmed();
        if (!io.serial.healthy())
        {
            disconnect(now, true);
        }
        else if (previousSession && !controller.status().session)
        {
            // The shared Controller expired the heartbeat. Drop queued replies from the old session.
            disconnect(now, false);
        }
        else
        {
            const auto session = controller.status().session;
            if (profile.rampMs)
            {
                // At startup only, a two-button chord declares the manually positioned CLOSED endpoint.
                // The gesture itself sends no PWM and ordinary controls require releasing both buttons.
                const auto selected = exhibitDemo
                    ? (!controller.integratedDemoEnabled() && controller.localDeclarationAllowed(now)
                        ? gesture.poll(now, session, stopped, openingButton && closingButton, false,
                                       openingButton && closingButton)
                        : Drive::Off)
                    : gesture.poll(now, session, stopped, low(recoverButton), openingButton, closingButton);
                if (calibrated && pwmBuild && selected != Drive::Off && controller.declareInitialPosition(selected))
                    io.servo.reference(selected);
            }
            else if (session != recoverySession)
            {
                recoverySession = session;
                recoveryEnabled = false;
                recoverySince.reset();
            }
            if (!profile.rampMs && session && !low(recoverButton))
            {
                recoveryEnabled = true;
                recoverySince.reset();
            }
            else if (!profile.rampMs && recoveryEnabled)
            {
                if (!recoverySince) recoverySince = now;
                if (now - *recoverySince >= 1000)
                {
                    recoveryEnabled = false;
                    controller.recover();
                }
            }

            if (!io.serial.receive(now, controller))
                disconnect(now, true);
        }

        // Fill the hardware TX FIFO before PWM work so it can shift replies
        // while the output update runs. The end-of-loop transmit still services
        // replies generated by the output update itself.
        if (!io.serial.transmit()) disconnect(nowMs(), true);

        const auto outputAt = nowMs();
        if (!io.servo.service(outputAt, requestedDrive(controller, stopPressed(low(stopInput), normallyOpenStop)), controller.motionDuration()))
            restartDisarmed();
        if (profile.rampMs)
        {
            controller.timedDriveApplied(outputAt, io.servo.applied(), io.servo.targetSettled(outputAt));
            if (!io.servo.service(outputAt, requestedDrive(controller, stopPressed(low(stopInput), normallyOpenStop)), controller.motionDuration()))
                restartDisarmed();
        }
        if (!controller.status().session && now >= nextHello)
        {
            io.serial.enqueue(controller.status(Type::Hello));
            nextHello = now + 250;
        }
#if ELEVSAFE_UART_DIAGNOSTICS
        io.serial.queueDiagnosticWhenIdle();
#endif
        if (!io.serial.transmit()) disconnect(now, true);
        signalState(now, controller.status());
        require(esp_task_wdt_reset());
        vTaskDelay(1);
    }
}
