#pragma once
#define KIT_NAME "ESP-Mosaico"
#define FLASH_MIB 16
#define LCD_RESET 44
#define LCD_POWER_N 60
#define LCD_CLK 42
#define LCD_CS 50
#define LCD_D0 36
#define LCD_D1 51
#define LCD_D2 35
#define LCD_D3 9
/* ES8311 microphone codec, CoreBoard V1.2. Names are from the S31 side. */
#define MIC_SDA 56
#define MIC_SCL 3
#define MIC_MCLK 54
#define MIC_BCLK 37
#define MIC_WS 49
#define MIC_DIN 40
#define SPEAKER_ENABLE 45
/* UART1 for the gdb server, right slot: pins 6 and 8 of its header. */
#define DEBUG_TX 11
#define DEBUG_RX 10
/* Camera module in the left slot, 8-bit DVP. */
#define CAM_DATA {16, 15, 33, 4, 14, 12, 18, 13}
#define CAM_VSYNC 55
#define CAM_DE 19
#define CAM_PCLK 17
#define CAM_RESET_N 53
#define CAM_SLEEP 48
#define CAM_FLASH_N 34
#define CAM_SDA 0
#define CAM_SCL 1
