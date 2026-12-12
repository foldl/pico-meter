#ifndef ADS1256_H
#define ADS1256_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    ADS1256_INPUT_SINGLE_ENDED = 0,
    ADS1256_INPUT_DIFFERENTIAL = 1,
    ADS1256_INPUT_DIFFERENTIAL_REVERSED = 2,
    ADS1256_INPUT_SINGLE_ENDED_REVERSED = 3,
} ads1256_input_mode_t;

typedef struct {
    ads1256_input_mode_t input_mode;
    uint8_t channel;
    uint8_t gain_code;
    bool buffer_enabled;
} ads1256_config_t;

typedef struct {
    uint8_t status;
    uint8_t mux;
    uint8_t adcon;
    uint8_t drate;
} ads1256_registers_t;

void ads1256_bus_init(void);
bool ads1256_configure(const ads1256_config_t *config, ads1256_registers_t *registers);
bool ads1256_start(void);
bool ads1256_change_gain(uint8_t gain_code);
bool ads1256_read(int32_t *raw_code);
void ads1256_stop(void);

#endif

