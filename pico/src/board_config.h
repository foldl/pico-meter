#ifndef ADS1256_CH0_BOARD_CONFIG_H
#define ADS1256_CH0_BOARD_CONFIG_H

#include "hardware/spi.h"
#include "hardware/uart.h"

// Required serial port. UART0 is always initialized even when COM12 is USB CDC.
#define BOARD_UART_PORT uart0
#define BOARD_UART_TX_PIN 0
#define BOARD_UART_RX_PIN 1
#define BOARD_UART_BAUD_RATE 921600u

// ADS1256 SPI wiring.
#define ADS1256_SPI_PORT spi0
#define ADS1256_PIN_SCK 18
#define ADS1256_PIN_MOSI 19
#define ADS1256_PIN_MISO 20
#define ADS1256_PIN_CS 21
#define ADS1256_SPI_HZ 1920000u

// DRDY is intentionally not connected. Acquisition is paced from CLKIN/DRATE.
#define ADS1256_CLKIN_HZ 7680000u
#define ADS1256_DATA_RATE_SPS 30000u

#endif

