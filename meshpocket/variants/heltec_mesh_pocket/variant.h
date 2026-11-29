// Heltec MeshPocket pin map for the Adafruit nRF52 Arduino core.
// Pin numbers follow the Meshtastic firmware variant (heltec_mesh_pocket).
// Arduino pin N is nRF pin N: P0.x = x, P1.x = 32 + x.
#ifndef _VARIANT_HELTEC_MESH_POCKET_
#define _VARIANT_HELTEC_MESH_POCKET_

#define VARIANT_MCK (64000000ul)
#define USE_LFXO  // 32.768 kHz crystal on board

#include "WVariant.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PINS_COUNT (48)
#define NUM_DIGITAL_PINS (48)
#define NUM_ANALOG_INPUTS (1)
#define NUM_ANALOG_OUTPUTS (0)

// Single red LED, active low
#define PIN_LED1 (13)
#define LED_BUILTIN PIN_LED1
#define LED_RED PIN_LED1
#define LED_BLUE PIN_LED1
#define LED_GREEN PIN_LED1
#define LED_STATE_ON 0

// User button, active low
#define PIN_BUTTON1 (32 + 10)

// I2C (not used on the stock board, kept for the core)
#define WIRE_INTERFACES_COUNT 1
#define PIN_WIRE_SDA (32 + 15)
#define PIN_WIRE_SCL (32 + 13)

// UART pads (GPS footprint, not populated)
#define PIN_SERIAL1_RX (32 + 5)
#define PIN_SERIAL1_TX (32 + 7)

// SPI0: LoRa SX1262
#define SPI_INTERFACES_COUNT 2
#define PIN_SPI_MISO (32 + 9)
#define PIN_SPI_MOSI (0 + 5)
#define PIN_SPI_SCK (0 + 4)
#define PIN_SPI_SS (0 + 26)
static const uint8_t SS = PIN_SPI_SS;
static const uint8_t MOSI = PIN_SPI_MOSI;
static const uint8_t MISO = PIN_SPI_MISO;
static const uint8_t SCK = PIN_SPI_SCK;

#define LORA_CS (0 + 26)
#define LORA_DIO1 (0 + 16)
#define LORA_BUSY (0 + 15)
#define LORA_RESET (0 + 12)
// DIO2 drives the RF switch, DIO3 powers the 1.8 V TCXO

// SPI1: e-ink 2.13" 250x122 (SSD1680-class, GxEPD2_213_B74)
#define PIN_SPI1_MISO (-1)
#define PIN_SPI1_MOSI (20)
#define PIN_SPI1_SCK (22)

#define PIN_EINK_CS (24)
#define PIN_EINK_DC (31)
#define PIN_EINK_RES (32 + 4)
#define PIN_EINK_BUSY (32 + 6)

// Battery: divider switched by ADC_CTRL, read on P0.29 (AIN5)
#define ADC_CTRL (32 + 2)
#define ADC_CTRL_ENABLED HIGH
#define BATTERY_PIN (29)
#define PIN_A0 BATTERY_PIN
#define ADC_RESOLUTION 14
#define BATTERY_ADC_MULTIPLIER (4.6425f)

#ifdef __cplusplus
}
#endif

#endif
