#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ads1256.h"
#include "board_config.h"
#include "hardware/gpio.h"
#include "hardware/uart.h"
#include "meter_protocol.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"
#include "pico/stdio_usb.h"
#include "tusb.h"

#define USB_RING_CAPACITY 32768u
#define USB_RING_MASK (USB_RING_CAPACITY - 1u)
#define CONTROL_QUEUE_CAPACITY 8u
#define CONTROL_RX_CAPACITY 64u
#define ADS1256_FULL_SCALE_CODE 8388607.0

typedef struct {
    uint32_t window_samples;
    uint8_t increase_windows;
    uint8_t cooldown_windows;
    double headroom;
    double increase_peak_fraction;
    double decrease_peak_fraction;
} auto_gain_profile_t;

typedef struct {
    uint32_t peak_code;
    uint32_t samples;
    uint8_t increase_candidate;
    uint8_t increase_windows;
    uint8_t cooldown_windows;
} auto_gain_state_t;

static const auto_gain_profile_t auto_gain_profiles[] = {
    [METER_GAIN_PROFILE_CONSERVATIVE] =
        {
            .window_samples = 4096u,
            .increase_windows = 5u,
            .cooldown_windows = 4u,
            .headroom = 1.30,
            .increase_peak_fraction = 0.50,
            .decrease_peak_fraction = 0.88,
        },
    [METER_GAIN_PROFILE_BALANCED] =
        {
            .window_samples = 2048u,
            .increase_windows = 3u,
            .cooldown_windows = 2u,
            .headroom = 1.15,
            .increase_peak_fraction = 0.65,
            .decrease_peak_fraction = 0.92,
        },
    [METER_GAIN_PROFILE_AGGRESSIVE] =
        {
            .window_samples = 1024u,
            .increase_windows = 2u,
            .cooldown_windows = 1u,
            .headroom = 1.05,
            .increase_peak_fraction = 0.75,
            .decrease_peak_fraction = 0.97,
        },
};

static uint8_t usb_ring[USB_RING_CAPACITY];
static volatile uint32_t usb_ring_head;
static volatile uint32_t usb_ring_tail;
static volatile bool usb_stream_active;

static meter_command_t control_queue[CONTROL_QUEUE_CAPACITY];
static volatile uint32_t control_queue_head;
static volatile uint32_t control_queue_tail;

static uint8_t control_rx[CONTROL_RX_CAPACITY];
static size_t control_rx_length;

static void board_uart_init(void) {
    uart_init(BOARD_UART_PORT, BOARD_UART_BAUD_RATE);
    gpio_set_function(BOARD_UART_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(BOARD_UART_RX_PIN, GPIO_FUNC_UART);
}

static void uart_log(const char *format, ...) {
    char text[192];
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);

    if (length < 0) {
        return;
    }
    if ((size_t)length >= sizeof(text)) {
        length = (int)sizeof(text) - 1;
    }
    uart_write_blocking(BOARD_UART_PORT, (const uint8_t *)text, (size_t)length);
}

static bool usb_tx_push(const void *frame, size_t length) {
    if (length == 0u || length > USB_RING_CAPACITY ||
        usb_ring_head - usb_ring_tail > USB_RING_CAPACITY - length) {
        return false;
    }

    const uint8_t *bytes = (const uint8_t *)frame;
    for (uint32_t index = 0; index < length; ++index) {
        usb_ring[(usb_ring_head + index) & USB_RING_MASK] = bytes[index];
    }
    __dmb();
    usb_ring_head += (uint32_t)length;
    return true;
}

static bool usb_tx_push_sample(uint32_t sequence, int32_t raw_code,
                               uint32_t config_generation) {
    const meter_sample_t sample = {
        .magic = METER_SAMPLE_MAGIC,
        .version = METER_PROTOCOL_VERSION,
        .flags = METER_SAMPLE_FLAG_NONE,
        .sequence = sequence,
        .raw_code = raw_code,
        .config_generation = config_generation,
    };
    return usb_tx_push(&sample, sizeof(sample));
}

static void usb_tx_push_status(const meter_command_t *command,
                               meter_state_t state, meter_error_t error,
                               const ads1256_config_t *config,
                               bool pico_auto_gain,
                               meter_gain_profile_t gain_profile,
                               uint32_t config_generation) {
    const meter_status_t status = {
        .magic = METER_STATUS_MAGIC,
        .version = METER_PROTOCOL_VERSION,
        .command_type = command == NULL ? METER_COMMAND_PING : command->command_type,
        .request_id = command == NULL ? 0u : command->request_id,
        .state = (uint8_t)state,
        .mode = (uint8_t)config->input_mode,
        .gain_code = config->gain_code,
        .buffer_enabled = config->buffer_enabled ? 1u : 0u,
        .error = (uint8_t)error,
        .channel = config->channel,
        .reserved = {
            pico_auto_gain ? METER_STATUS_FLAG_PICO_AUTO_GAIN : 0u,
            (uint8_t)gain_profile,
        },
        .config_generation = config_generation,
    };
    (void)usb_tx_push(&status, sizeof(status));
}

static void usb_tx_drain(void) {
    bool wrote = false;
    uint32_t available = tud_cdc_write_available();
    uint32_t pending = usb_ring_head - usb_ring_tail;

    while (pending > 0u && available > 0u) {
        uint32_t offset = usb_ring_tail & USB_RING_MASK;
        uint32_t contiguous = USB_RING_CAPACITY - offset;
        if (contiguous > pending) {
            contiguous = pending;
        }
        if (contiguous > available) {
            contiguous = available;
        }

        uint32_t written = tud_cdc_write(&usb_ring[offset], contiguous);
        if (written == 0u) {
            break;
        }

        __dmb();
        usb_ring_tail += written;
        pending -= written;
        available -= written;
        wrote = true;
    }

    if (wrote) {
        tud_cdc_write_flush();
    }
}

static bool control_queue_push(const meter_command_t *command) {
    if (control_queue_head - control_queue_tail >= CONTROL_QUEUE_CAPACITY) {
        return false;
    }

    control_queue[control_queue_head % CONTROL_QUEUE_CAPACITY] = *command;
    __dmb();
    ++control_queue_head;
    return true;
}

static bool control_queue_pop(meter_command_t *command) {
    if (control_queue_tail == control_queue_head) {
        return false;
    }

    *command = control_queue[control_queue_tail % CONTROL_QUEUE_CAPACITY];
    __dmb();
    ++control_queue_tail;
    return true;
}

static void control_rx_parse(void) {
    while (control_rx_length >= 2u) {
        if (control_rx[0] != (uint8_t)(METER_COMMAND_MAGIC & 0xFFu) ||
            control_rx[1] != (uint8_t)(METER_COMMAND_MAGIC >> 8)) {
            memmove(control_rx, control_rx + 1, --control_rx_length);
            continue;
        }
        if (control_rx_length < sizeof(meter_command_t)) {
            return;
        }

        meter_command_t command;
        memcpy(&command, control_rx, sizeof(command));
        if (command.magic == METER_COMMAND_MAGIC &&
            command.version == METER_PROTOCOL_VERSION) {
            (void)control_queue_push(&command);
        }

        control_rx_length -= sizeof(meter_command_t);
        memmove(control_rx, control_rx + sizeof(meter_command_t),
                control_rx_length);
    }
}

static void usb_control_service(void) {
    while (tud_cdc_available() > 0u) {
        if (control_rx_length == sizeof(control_rx)) {
            memmove(control_rx, control_rx + 1, --control_rx_length);
        }

        uint32_t available = tud_cdc_available();
        size_t room = sizeof(control_rx) - control_rx_length;
        uint32_t wanted = available < room ? available : room;
        uint32_t read = tud_cdc_read(control_rx + control_rx_length, wanted);
        if (read == 0u) {
            break;
        }
        control_rx_length += read;
        control_rx_parse();
    }
}

static void usb_core_main(void) {
    while (true) {
        // Core 1 is dedicated to USB. Polling TinyUSB without a software delay
        // keeps the CDC endpoint ahead of the 480 kB/s ADS1256 sample stream.
        tud_task();

        bool connected = tud_cdc_connected();
        if (!connected) {
            usb_stream_active = false;
            __dmb();
            usb_ring_tail = usb_ring_head;
            control_queue_tail = control_queue_head;
            control_rx_length = 0u;
            tud_cdc_read_flush();
            continue;
        }

        usb_stream_active = true;
        usb_control_service();
        usb_tx_drain();
    }
}

static void wait_for_usb_host(void) {
    uint64_t next_message_us = 0;

    while (!usb_stream_active) {
        uint64_t now = time_us_64();
        if (now >= next_message_us) {
            uart_log("Waiting for USB CDC host; COM number is dynamic\r\n");
            next_message_us = now + 2000000u;
        }
        sleep_us(500);
    }
}

static bool command_to_config(const meter_command_t *command,
                              ads1256_config_t *config,
                              bool *pico_auto_gain,
                              meter_gain_profile_t *gain_profile) {
    const uint8_t gainControl =
        command->gain_code &
        (uint8_t)~(METER_GAIN_CODE_VALUE_MASK |
                   METER_GAIN_PROFILE_MASK |
                   METER_GAIN_CODE_PICO_AUTO);
    const uint8_t gainCode =
        command->gain_code & METER_GAIN_CODE_VALUE_MASK;
    const uint8_t profileCode =
        (uint8_t)((command->gain_code & METER_GAIN_PROFILE_MASK) >>
                  METER_GAIN_PROFILE_SHIFT);

    if (command->mode > METER_MODE_SINGLE_REVERSED ||
        gainControl != 0u ||
        gainCode > METER_GAIN_CODE_64 ||
        profileCode > METER_GAIN_PROFILE_AGGRESSIVE ||
        command->buffer_enabled > 1u) {
        return false;
    }

    switch (command->mode) {
        case METER_MODE_SINGLE:
            if (command->channel >= METER_SINGLE_CHANNEL_COUNT) {
                return false;
            }
            config->input_mode = ADS1256_INPUT_SINGLE_ENDED;
            break;
        case METER_MODE_DIFFERENTIAL:
            if (command->channel >= METER_DIFFERENTIAL_CHANNEL_COUNT) {
                return false;
            }
            config->input_mode = ADS1256_INPUT_DIFFERENTIAL;
            break;
        case METER_MODE_DIFFERENTIAL_REVERSED:
            if (command->channel >= METER_DIFFERENTIAL_CHANNEL_COUNT) {
                return false;
            }
            config->input_mode = ADS1256_INPUT_DIFFERENTIAL_REVERSED;
            break;
        case METER_MODE_SINGLE_REVERSED:
            if (command->channel >= METER_SINGLE_CHANNEL_COUNT) {
                return false;
            }
            config->input_mode = ADS1256_INPUT_SINGLE_ENDED_REVERSED;
            break;
        default:
            return false;
    }
    config->channel = command->channel;
    config->gain_code = gainCode;
    config->buffer_enabled = command->buffer_enabled != 0u;
    *pico_auto_gain =
        (command->gain_code & METER_GAIN_CODE_PICO_AUTO) != 0u;
    *gain_profile = (meter_gain_profile_t)profileCode;
    return true;
}

static uint32_t absolute_code(int32_t code) {
    return code < 0 ? (uint32_t)(-(int64_t)code) : (uint32_t)code;
}

static void reset_auto_gain(auto_gain_state_t *state) {
    *state = (auto_gain_state_t){};
}

static void observe_auto_gain(auto_gain_state_t *state, int32_t raw_code) {
    const uint32_t peak = absolute_code(raw_code);
    if (peak > state->peak_code) {
        state->peak_code = peak;
    }
    ++state->samples;
}

static uint8_t recommended_gain_code(uint8_t current_gain_code,
                                     double peak_code, double headroom) {
    const double current_gain =
        (double)(1u << current_gain_code);
    for (int gain_code = (int)METER_GAIN_CODE_64;
         gain_code >= (int)METER_GAIN_CODE_1; --gain_code) {
        const double candidate_gain = (double)(1u << gain_code);
        const double scaled_peak =
            peak_code * candidate_gain / current_gain;
        if (scaled_peak * headroom <= ADS1256_FULL_SCALE_CODE) {
            return (uint8_t)gain_code;
        }
    }
    return METER_GAIN_CODE_1;
}

static bool configure_and_start(const ads1256_config_t *config) {
    ads1256_registers_t registers;
    if (!ads1256_configure(config, &registers)) {
        return false;
    }

    uart_log("ADS1256: STATUS=%02X MUX=%02X ADCON=%02X DRATE=%02X\r\n",
             registers.status, registers.mux, registers.adcon, registers.drate);
    return ads1256_start();
}

int main(void) {
    stdio_init_all();
    board_uart_init();
    ads1256_bus_init();

    uart_log("Meter ADC: SPI0 GP%u/%u/%u CS=GP%u, UART0 GP%u/%u\r\n",
             ADS1256_PIN_SCK, ADS1256_PIN_MOSI, ADS1256_PIN_MISO,
             ADS1256_PIN_CS, BOARD_UART_TX_PIN, BOARD_UART_RX_PIN);
    uart_log("Magic reset baud is 1200; protocol version %u\r\n",
             METER_PROTOCOL_VERSION);

    multicore_launch_core1(usb_core_main);

    while (true) {
        wait_for_usb_host();

        ads1256_config_t config = {
            .input_mode = ADS1256_INPUT_SINGLE_ENDED,
            .channel = 0u,
            .gain_code = METER_GAIN_CODE_1,
            .buffer_enabled = true,
        };
        uint32_t config_generation = 1u;
        uint32_t sequence = 0u;
        uint32_t dropped_frames = 0u;
        bool pico_auto_gain = false;
        meter_gain_profile_t gain_profile =
            METER_GAIN_PROFILE_BALANCED;
        auto_gain_state_t auto_gain_state;
        reset_auto_gain(&auto_gain_state);
        bool streaming = configure_and_start(&config);

        usb_tx_push_status(NULL,
                           streaming ? METER_STATE_STREAMING : METER_STATE_ERROR,
                           streaming ? METER_ERROR_NONE : METER_ERROR_ADC_CONFIG,
                           &config, pico_auto_gain, gain_profile,
                           config_generation);

        while (usb_stream_active) {
            meter_command_t command;
            while (control_queue_pop(&command)) {
                meter_state_t state = streaming ? METER_STATE_STREAMING
                                                : METER_STATE_STOPPED;
                meter_error_t error = METER_ERROR_NONE;

                switch (command.command_type) {
                    case METER_COMMAND_CONFIGURE: {
                        ads1256_config_t requested;
                        bool requestedPicoAutoGain = false;
                        meter_gain_profile_t requestedGainProfile =
                            METER_GAIN_PROFILE_BALANCED;
                        ads1256_stop();
                        streaming = false;

                        if (!command_to_config(
                                &command, &requested,
                                &requestedPicoAutoGain,
                                &requestedGainProfile)) {
                            state = METER_STATE_ERROR;
                            error = METER_ERROR_INVALID_CONFIG;
                            break;
                        }

                        config = requested;
                        pico_auto_gain = requestedPicoAutoGain;
                        gain_profile = requestedGainProfile;
                        reset_auto_gain(&auto_gain_state);
                        ++config_generation;
                        if (configure_and_start(&config)) {
                            streaming = true;
                            state = METER_STATE_STREAMING;
                        } else {
                            state = METER_STATE_ERROR;
                            error = METER_ERROR_ADC_CONFIG;
                        }
                        break;
                    }
                    case METER_COMMAND_START:
                        if (!streaming) {
                            if (configure_and_start(&config)) {
                                streaming = true;
                                state = METER_STATE_STREAMING;
                            } else {
                                state = METER_STATE_ERROR;
                                error = METER_ERROR_ADC_CONFIG;
                            }
                        }
                        break;
                    case METER_COMMAND_STOP:
                        ads1256_stop();
                        streaming = false;
                        state = METER_STATE_STOPPED;
                        break;
                    case METER_COMMAND_PING:
                        break;
                    default:
                        state = METER_STATE_ERROR;
                        error = METER_ERROR_INVALID_CONFIG;
                        break;
                }

                usb_tx_push_status(&command, state, error, &config,
                                   pico_auto_gain, gain_profile,
                                   config_generation);
            }

            if (!streaming) {
                sleep_us(200);
                continue;
            }

            int32_t raw_code;
            if (!ads1256_read(&raw_code)) {
                ads1256_stop();
                streaming = false;
                usb_tx_push_status(NULL, METER_STATE_ERROR,
                                   METER_ERROR_ADC_READ, &config,
                                   pico_auto_gain, gain_profile,
                                   config_generation);
                continue;
            }
            const uint32_t sample_generation = config_generation;

            if (pico_auto_gain) {
                const auto_gain_profile_t *profile =
                    &auto_gain_profiles[gain_profile];
                observe_auto_gain(&auto_gain_state, raw_code);
                if (auto_gain_state.samples >= profile->window_samples) {
                    bool gain_changed = false;
                    if (auto_gain_state.cooldown_windows > 0u) {
                        --auto_gain_state.cooldown_windows;
                        auto_gain_state.increase_candidate = 0u;
                        auto_gain_state.increase_windows = 0u;
                    } else {
                        const double peak =
                            (double)auto_gain_state.peak_code;
                        const uint8_t recommended =
                            recommended_gain_code(
                                config.gain_code, peak,
                                profile->headroom);
                        const bool clipped =
                            peak >= ADS1256_FULL_SCALE_CODE * 0.995;
                        const bool decrease =
                            recommended < config.gain_code &&
                            (clipped ||
                             peak >= ADS1256_FULL_SCALE_CODE *
                                           profile->decrease_peak_fraction);
                        const bool increaseCandidate =
                            recommended > config.gain_code &&
                            peak <= ADS1256_FULL_SCALE_CODE *
                                         profile->increase_peak_fraction;

                        if (increaseCandidate) {
                            if (auto_gain_state.increase_candidate ==
                                recommended) {
                                ++auto_gain_state.increase_windows;
                            } else {
                                auto_gain_state.increase_candidate =
                                    recommended;
                                auto_gain_state.increase_windows = 1u;
                            }
                        } else {
                            auto_gain_state.increase_candidate = 0u;
                            auto_gain_state.increase_windows = 0u;
                        }

                        const bool increase =
                            increaseCandidate &&
                            auto_gain_state.increase_windows >=
                                profile->increase_windows;
                        if (decrease || increase) {
                            const uint32_t next_generation =
                                config_generation + 1u;
                            if (ads1256_change_gain(recommended)) {
                                config.gain_code = recommended;
                                config_generation = next_generation;
                                reset_auto_gain(&auto_gain_state);
                                auto_gain_state.cooldown_windows =
                                    profile->cooldown_windows;
                                gain_changed = true;
                                usb_tx_push_status(
                                    NULL, METER_STATE_STREAMING,
                                    METER_ERROR_NONE, &config,
                                    pico_auto_gain, gain_profile,
                                    config_generation);
                            } else {
                                ads1256_stop();
                                streaming = false;
                                usb_tx_push_status(
                                    NULL, METER_STATE_ERROR,
                                    METER_ERROR_ADC_CONFIG, &config,
                                    pico_auto_gain, gain_profile,
                                    config_generation);
                            }
                        }
                    }

                    if (!gain_changed) {
                        auto_gain_state.peak_code = 0u;
                        auto_gain_state.samples = 0u;
                    }
                }
            }

            if (!usb_tx_push_sample(sequence++, raw_code,
                                    sample_generation)) {
                ++dropped_frames;
            }
        }

        ads1256_stop();
        uart_log("USB host disconnected; dropped frames=%lu\r\n",
                 (unsigned long)dropped_frames);
    }
}
