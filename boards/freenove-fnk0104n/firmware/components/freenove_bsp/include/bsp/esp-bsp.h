/*
 * Freenove FNK0104N BSP: ESP32-S3 N16R8 with a 3.5" 320x480 ST77922 panel on
 * QSPI, its integrated capacitive touch on I2C, and a PWM backlight.
 *
 * The other FNK0104 variants use different display controllers and pins.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"

/* The panel's own orientation. Landscape is a rotation on top of it. */
#define BSP_LCD_H_RES (320)
#define BSP_LCD_V_RES (480)

/* Panel. Its reset line is tied to the chip's EN, so there is no GPIO. */
#define BSP_LCD_QSPI_CS (10)
#define BSP_LCD_QSPI_SCLK (12)
#define BSP_LCD_QSPI_D0 (11)
#define BSP_LCD_QSPI_D1 (13)
#define BSP_LCD_QSPI_D2 (14)
#define BSP_LCD_QSPI_D3 (9)
#define BSP_LCD_BACKLIGHT (41)

/* Touch. The interrupt line is on GPIO47 but unused: LVGL polls instead. */
#define BSP_TOUCH_SDA (38)
#define BSP_TOUCH_SCL (39)
#define BSP_TOUCH_RST (48)

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Power the panel, start LVGL, attach the touch input, and turn the
 *        backlight on. Returns NULL when the display cannot be started; a
 *        touch failure is logged and leaves the display running.
 */
lv_display_t *bsp_display_start(void);

/**
 * @brief Take the LVGL lock before touching any LVGL object from a task.
 */
bool bsp_display_lock(uint32_t timeout_ms);

void bsp_display_unlock(void);

/**
 * @brief Blank or restore the backlight without stopping touch or the panel.
 */
esp_err_t bsp_display_set_awake(bool awake);

/**
 * @brief Set and remember the backlight brightness from 0 to 100 percent.
 */
esp_err_t bsp_display_set_brightness(uint32_t brightness_percent);

/**
 * @brief Rotate the display by 0, 90, 180 or 270 degrees. Touch follows.
 */
esp_err_t bsp_display_set_rotation(uint16_t degrees);

uint16_t bsp_display_rotation(void);

/* Part of the contract with the shared deck component. This board has one
   known panel and factory-calibrated touch, so the setters decline. */
esp_err_t bsp_display_set_invert(bool invert);
bool bsp_display_invert(void);
esp_err_t bsp_display_set_flip(bool flip_x, bool flip_y);
void bsp_display_flip(bool *flip_x, bool *flip_y);
bool bsp_touch_read_raw(uint16_t *raw_x, uint16_t *raw_y);
esp_err_t bsp_touch_set_calibration(const float *coefficients);

#ifdef __cplusplus
}
#endif
