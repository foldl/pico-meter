#ifndef METER_PROTOCOL_H
#define METER_PROTOCOL_H

#include <stdint.h>

#define METER_PROTOCOL_VERSION 5u

#define METER_SAMPLE_MAGIC 0xA55Au
#define METER_STATUS_MAGIC 0x5354u
#define METER_COMMAND_MAGIC 0x434Du

#define METER_SAMPLE_FLAG_NONE 0u
#define METER_STATUS_FLAG_PICO_AUTO_GAIN 0x01u

#define METER_GAIN_CODE_VALUE_MASK 0x07u
#define METER_GAIN_PROFILE_SHIFT 4u
#define METER_GAIN_PROFILE_MASK 0x30u
#define METER_GAIN_CODE_PICO_AUTO 0x80u

#define METER_SINGLE_CHANNEL_COUNT 8u
#define METER_DIFFERENTIAL_CHANNEL_COUNT 4u

typedef enum {
    METER_MODE_SINGLE = 0,
    METER_MODE_DIFFERENTIAL = 1,
    METER_MODE_DIFFERENTIAL_REVERSED = 2,
    METER_MODE_SINGLE_REVERSED = 3,
} meter_mode_t;

typedef enum {
    METER_GAIN_CODE_1 = 0,
    METER_GAIN_CODE_2 = 1,
    METER_GAIN_CODE_4 = 2,
    METER_GAIN_CODE_8 = 3,
    METER_GAIN_CODE_16 = 4,
    METER_GAIN_CODE_32 = 5,
    METER_GAIN_CODE_64 = 6,
} meter_gain_code_t;

typedef enum {
    METER_GAIN_PROFILE_CONSERVATIVE = 0,
    METER_GAIN_PROFILE_BALANCED = 1,
    METER_GAIN_PROFILE_AGGRESSIVE = 2,
} meter_gain_profile_t;

#define METER_GAIN_VALUE(gain_code) (1u << (gain_code))

typedef enum {
    METER_COMMAND_CONFIGURE = 1,
    METER_COMMAND_START = 2,
    METER_COMMAND_STOP = 3,
    METER_COMMAND_PING = 4,
} meter_command_type_t;

typedef enum {
    METER_STATE_STOPPED = 0,
    METER_STATE_STREAMING = 1,
    METER_STATE_CONFIGURING = 2,
    METER_STATE_ERROR = 3,
} meter_state_t;

typedef enum {
    METER_ERROR_NONE = 0,
    METER_ERROR_INVALID_CONFIG = 1,
    METER_ERROR_ADC_CONFIG = 2,
    METER_ERROR_ADC_READ = 3,
} meter_error_t;

typedef struct {
    uint16_t magic;
    uint8_t version;
    uint8_t flags;
    uint32_t sequence;
    int32_t raw_code;
    uint32_t config_generation;
} meter_sample_t;

typedef struct {
    uint16_t magic;
    uint8_t version;
    uint8_t command_type;
    uint32_t request_id;
    uint8_t mode;
    uint8_t gain_code;
    uint8_t buffer_enabled;
    uint8_t channel;
} meter_command_t;

typedef struct {
    uint16_t magic;
    uint8_t version;
    uint8_t command_type;
    uint32_t request_id;
    uint8_t state;
    uint8_t mode;
    uint8_t gain_code;
    uint8_t buffer_enabled;
    uint8_t error;
    uint8_t channel;
    uint8_t reserved[2];
    uint32_t config_generation;
} meter_status_t;

#if defined(__cplusplus)
static_assert(sizeof(meter_sample_t) == 16u, "meter sample frame must be 16 bytes");
static_assert(sizeof(meter_command_t) == 12u, "meter command frame must be 12 bytes");
static_assert(sizeof(meter_status_t) == 20u, "meter status frame must be 20 bytes");
#else
_Static_assert(sizeof(meter_sample_t) == 16u, "meter sample frame must be 16 bytes");
_Static_assert(sizeof(meter_command_t) == 12u, "meter command frame must be 12 bytes");
_Static_assert(sizeof(meter_status_t) == 20u, "meter status frame must be 20 bytes");
#endif

#endif
