#pragma once
// Waveshare ESP32-S3-Touch-AMOLED-1.75 (see the vendor HARDWARE_REFERENCE.md)
#define LCD_SDIO0 4
#define LCD_SDIO1 5
#define LCD_SDIO2 6
#define LCD_SDIO3 7
#define LCD_SCLK 38
#define LCD_CS 12
#define LCD_RESET 39
#define LCD_WIDTH 466
#define LCD_HEIGHT 466

#define IIC_SDA 15
#define IIC_SCL 14
#define TP_INT 11
#define TP_RESET 40

#define BOOT_PIN 0          // BOOT button, active low
#define TCA9554_ADDR 0x20   // I/O expander
#define TCA_PWR_BIT 4       // EXIO4 = conditioned PWR button, high while pressed
