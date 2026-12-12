#include "ads1256.h"

#include <stddef.h>

#include "board_config.h"
#include "hardware/gpio.h"
#include "hardware/spi.h"
#include "pico/stdlib.h"

#define ADS1256_REG_STATUS 0x00u
#define ADS1256_REG_MUX 0x01u
#define ADS1256_REG_ADCON 0x02u
#define ADS1256_REG_DRATE 0x03u

#define ADS1256_CMD_RDATA 0x01u
#define ADS1256_CMD_SDATAC 0x0Fu
#define ADS1256_CMD_WREG 0x50u
#define ADS1256_CMD_RREG 0x10u
#define ADS1256_CMD_SELFCAL 0xF0u
#define ADS1256_CMD_SYNC 0xFCu
#define ADS1256_CMD_RESET 0xFEu
#define ADS1256_CMD_WAKEUP 0xFFu

#define ADS1256_MUX_AINCOM 0x08u
#define ADS1256_DRATE_30K 0xF0u
#define ADS1256_STATUS_BUFFER_ENABLE 0x02u

#define ADS1256_FIRST_CONVERSION_US 208u
#define ADS1256_DATA_READ_DELAY_US 7u

#if ADS1256_CLKIN_HZ != 7680000u || ADS1256_DATA_RATE_SPS != 30000u
#error This timed acquisition schedule requires 7.68 MHz CLKIN and 30 kSPS.
#endif

static bool acquisition_active;
static uint32_t next_sample_us;
static uint8_t period_phase;

static const uint32_t period_additions_us[3] = {33u, 33u, 34u};

static inline void cs_assert(void) {
    gpio_put(ADS1256_PIN_CS, 0);
}

static inline void cs_release(void) {
    // t10 is 8 CLKIN periods, about 1.04 us at 7.68 MHz.
    busy_wait_us_32(1);
    __asm volatile("nop; nop; nop; nop; nop; nop; nop; nop;");
    gpio_put(ADS1256_PIN_CS, 1);
}

static void send_command(uint8_t command) {
    cs_assert();
    spi_write_blocking(ADS1256_SPI_PORT, &command, 1);
    cs_release();
}

static uint32_t send_command_timed(uint8_t command) {
    cs_assert();
    spi_write_blocking(ADS1256_SPI_PORT, &command, 1);
    uint32_t command_end_us = time_us_32();
    cs_release();
    return command_end_us;
}

static void write_registers(uint8_t address, const uint8_t *values, size_t count) {
    uint8_t command[2] = {
        (uint8_t)(ADS1256_CMD_WREG | (address & 0x0Fu)),
        (uint8_t)(count - 1u),
    };

    cs_assert();
    spi_write_blocking(ADS1256_SPI_PORT, command, sizeof(command));
    spi_write_blocking(ADS1256_SPI_PORT, values, count);
    cs_release();
}

static bool read_registers(uint8_t address, uint8_t *values, size_t count) {
    uint8_t command[2] = {
        (uint8_t)(ADS1256_CMD_RREG | (address & 0x0Fu)),
        (uint8_t)(count - 1u),
    };

    cs_assert();
    spi_write_blocking(ADS1256_SPI_PORT, command, sizeof(command));
    busy_wait_us_32(8);
    bool ok = spi_read_blocking(ADS1256_SPI_PORT, 0, values, count) == count;
    cs_release();
    return ok;
}

static void wait_until_us(uint32_t deadline_us) {
    while ((int32_t)(time_us_32() - deadline_us) < 0) {
        tight_loop_contents();
    }
}

static bool config_is_valid(const ads1256_config_t *config) {
    if (config == NULL || config->gain_code > 6u) {
        return false;
    }

    switch (config->input_mode) {
        case ADS1256_INPUT_SINGLE_ENDED:
        case ADS1256_INPUT_SINGLE_ENDED_REVERSED:
            return config->channel < 8u;
        case ADS1256_INPUT_DIFFERENTIAL:
        case ADS1256_INPUT_DIFFERENTIAL_REVERSED:
            return config->channel < 4u;
        default:
            return false;
    }
}

static uint8_t mux_value(const ads1256_config_t *config) {
    if (config->input_mode == ADS1256_INPUT_SINGLE_ENDED) {
        return (uint8_t)((config->channel << 4u) | ADS1256_MUX_AINCOM);
    }
    if (config->input_mode == ADS1256_INPUT_SINGLE_ENDED_REVERSED) {
        return (uint8_t)((ADS1256_MUX_AINCOM << 4u) | config->channel);
    }

    const uint8_t even_pin = (uint8_t)(config->channel * 2u);
    const uint8_t odd_pin = (uint8_t)(even_pin + 1u);
    const bool reversed =
        config->input_mode == ADS1256_INPUT_DIFFERENTIAL_REVERSED;
    const uint8_t positive_pin = reversed ? odd_pin : even_pin;
    const uint8_t negative_pin = reversed ? even_pin : odd_pin;
    return (uint8_t)((positive_pin << 4u) | negative_pin);
}

void ads1256_bus_init(void) {
    spi_init(ADS1256_SPI_PORT, ADS1256_SPI_HZ);
    spi_set_format(ADS1256_SPI_PORT, 8, SPI_CPOL_0, SPI_CPHA_1, SPI_MSB_FIRST);

    gpio_set_function(ADS1256_PIN_SCK, GPIO_FUNC_SPI);
    gpio_set_function(ADS1256_PIN_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(ADS1256_PIN_MISO, GPIO_FUNC_SPI);

    gpio_init(ADS1256_PIN_CS);
    gpio_put(ADS1256_PIN_CS, 1);
    gpio_set_dir(ADS1256_PIN_CS, GPIO_OUT);

    acquisition_active = false;
    period_phase = 0;
}

bool ads1256_configure(const ads1256_config_t *config, ads1256_registers_t *registers) {
    if (registers == NULL || !config_is_valid(config)) {
        return false;
    }

    const uint8_t status =
        config->buffer_enabled ? ADS1256_STATUS_BUFFER_ENABLE : 0x00u;
    const uint8_t mux = mux_value(config);
    const uint8_t register_values[4] = {
        status,
        mux,
        config->gain_code,
        ADS1256_DRATE_30K,
    };

    send_command(ADS1256_CMD_RESET);
    sleep_ms(5);
    send_command(ADS1256_CMD_SDATAC);
    write_registers(ADS1256_REG_STATUS, register_values, sizeof(register_values));
    send_command(ADS1256_CMD_SELFCAL);
    sleep_ms(5);

    if (!read_registers(ADS1256_REG_STATUS, &registers->status, 1) ||
        !read_registers(ADS1256_REG_MUX, &registers->mux, 1) ||
        !read_registers(ADS1256_REG_ADCON, &registers->adcon, 1) ||
        !read_registers(ADS1256_REG_DRATE, &registers->drate, 1)) {
        return false;
    }

    return (registers->status & 0x0Eu) == status &&
           registers->mux == mux &&
           registers->adcon == config->gain_code &&
           registers->drate == ADS1256_DRATE_30K;
}

bool ads1256_start(void) {
    send_command(ADS1256_CMD_SYNC);
    busy_wait_us_32(8);

    // Synchronization occurs on the first CLKIN edge after WAKEUP starts.
    // The timer anchor is taken after the byte is shifted out, then the
    // first conversion is given its full 210 us settling time.
    uint32_t wakeup_end_us = send_command_timed(ADS1256_CMD_WAKEUP);

    acquisition_active = true;
    // The first RDATA command starts just after the first DRDY-low edge.
    next_sample_us = wakeup_end_us + ADS1256_FIRST_CONVERSION_US;
    period_phase = 0;
    return true;
}

bool ads1256_change_gain(uint8_t gain_code) {
    if (!acquisition_active || gain_code > 6u) {
        return false;
    }

    acquisition_active = false;
    gpio_put(ADS1256_PIN_CS, 1);

    const uint8_t value = gain_code;
    write_registers(ADS1256_REG_ADCON, &value, 1);

    uint8_t readback = 0u;
    if (!read_registers(ADS1256_REG_ADCON, &readback, 1) ||
        readback != gain_code) {
        return false;
    }
    return ads1256_start();
}

bool ads1256_read(int32_t *raw_code) {
    if (!acquisition_active || raw_code == NULL) {
        return false;
    }

    wait_until_us(next_sample_us);

    uint8_t command = ADS1256_CMD_RDATA;
    cs_assert();
    spi_write_blocking(ADS1256_SPI_PORT, &command, 1);
    busy_wait_us_32(ADS1256_DATA_READ_DELAY_US);

    uint8_t data[3];
    size_t read_count =
        spi_read_blocking(ADS1256_SPI_PORT, 0, data, sizeof(data));
    cs_release();
    if (read_count != sizeof(data)) {
        return false;
    }

    int32_t value = ((int32_t)data[0] << 16) |
                    ((int32_t)data[1] << 8) |
                    (int32_t)data[2];
    if (value & 0x00800000) {
        value |= (int32_t)0xFF000000;
    }
    *raw_code = value;

    next_sample_us += period_additions_us[period_phase];
    period_phase = (uint8_t)((period_phase + 1u) % 3u);
    return true;
}

void ads1256_stop(void) {
    if (!acquisition_active) {
        gpio_put(ADS1256_PIN_CS, 1);
        return;
    }

    gpio_put(ADS1256_PIN_CS, 1);
    acquisition_active = false;
}

