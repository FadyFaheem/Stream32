/*
 * Freenove FNK0104N BSP implementation.
 *
 * The ST77922 cannot be relied on to swap its axes over QSPI, so the display
 * is registered with sw_rotate and LVGL turns each flushed buffer. LVGL also
 * turns every touch sample, so nothing here rotates touch.
 */
#include "bsp/esp-bsp.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_st77922.h"
#include "esp_lcd_touch_st7123.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "st77922_init_cmds.h"

#define BSP_LCD_SPI_HOST SPI2_HOST
/* Two draw buffers and the rotation buffer, each this many panel lines, take
   77 KB of internal DMA-capable RAM. */
#define BSP_LCD_DRAW_LINES 40
#define BSP_BACKLIGHT_PWM_HZ 12000
#define BSP_BACKLIGHT_DUTY_MAX 1023
#define BSP_TOUCH_I2C_HZ 400000
#define BSP_TOUCH_ATTEMPTS 5
/* How long the glass has to be clear before a touch counts as released. */
#define BSP_TOUCH_RELEASE_MS 50
/* Landscape, because that is the shape a desk deck is used in. */
#define BSP_DEFAULT_ROTATION 270

static const char *TAG = "freenove_bsp";

static esp_lcd_panel_io_handle_t s_panel_io;
static esp_lcd_panel_handle_t s_panel;
static esp_lcd_touch_handle_t s_touch;
static lv_display_t *s_display;
static uint32_t s_brightness_percent = 100;
static bool s_display_awake;
static uint16_t s_rotation;

static esp_err_t backlight_init(void)
{
    const ledc_timer_config_t timer_config = {
        .clk_cfg = LEDC_AUTO_CLK,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .freq_hz = BSP_BACKLIGHT_PWM_HZ,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = LEDC_TIMER_0,
    };
    const ledc_channel_config_t channel_config = {
        .gpio_num = BSP_LCD_BACKLIGHT,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
    };

    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer_config), TAG, "ledc timer");
    return ledc_channel_config(&channel_config);
}

static esp_err_t backlight_set(uint32_t brightness_percent)
{
    const uint32_t duty = brightness_percent * BSP_BACKLIGHT_DUTY_MAX / 100;

    ESP_RETURN_ON_ERROR(
        ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty),
        TAG,
        "ledc duty"
    );
    return ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static esp_err_t panel_init(void)
{
    const spi_bus_config_t bus_config = ST77922_PANEL_BUS_QSPI_CONFIG(
        BSP_LCD_QSPI_SCLK,
        BSP_LCD_QSPI_D0,
        BSP_LCD_QSPI_D1,
        BSP_LCD_QSPI_D2,
        BSP_LCD_QSPI_D3,
        BSP_LCD_H_RES * BSP_LCD_DRAW_LINES * sizeof(uint16_t)
    );
    const esp_lcd_panel_io_spi_config_t io_config =
        ST77922_PANEL_IO_QSPI_CONFIG(BSP_LCD_QSPI_CS, NULL, NULL);
    st77922_vendor_config_t vendor_config = {
        .init_cmds = BSP_ST77922_INIT_CMDS,
        .init_cmds_size =
            sizeof(BSP_ST77922_INIT_CMDS) / sizeof(BSP_ST77922_INIT_CMDS[0]),
        .flags = {
            .use_qspi_interface = 1,
        },
    };
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = GPIO_NUM_NC,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = &vendor_config,
    };

    ESP_RETURN_ON_ERROR(
        spi_bus_initialize(BSP_LCD_SPI_HOST, &bus_config, SPI_DMA_CH_AUTO),
        TAG,
        "lcd spi bus"
    );
    ESP_RETURN_ON_ERROR(
        esp_lcd_new_panel_io_spi(
            (esp_lcd_spi_bus_handle_t)BSP_LCD_SPI_HOST,
            &io_config,
            &s_panel_io
        ),
        TAG,
        "lcd panel io"
    );
    ESP_RETURN_ON_ERROR(
        esp_lcd_new_panel_st77922(s_panel_io, &panel_config, &s_panel),
        TAG,
        "st77922"
    );
    /* No reset GPIO on this board, so the driver issues a software reset. */
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "panel reset");
    return esp_lcd_panel_init(s_panel);
}

static esp_err_t touch_init(void)
{
    const gpio_config_t reset_config = {
        .pin_bit_mask = 1ULL << BSP_TOUCH_RST,
        .mode = GPIO_MODE_OUTPUT,
    };
    const i2c_master_bus_config_t bus_config = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = BSP_TOUCH_SDA,
        .scl_io_num = BSP_TOUCH_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    const esp_lcd_touch_config_t touch_config = {
        .x_max = BSP_LCD_H_RES,
        .y_max = BSP_LCD_V_RES,
        .rst_gpio_num = GPIO_NUM_NC,
        .int_gpio_num = GPIO_NUM_NC,
    };
    esp_lcd_panel_io_i2c_config_t io_config =
        ESP_LCD_TOUCH_IO_I2C_ST7123_CONFIG();
    i2c_master_bus_handle_t bus = NULL;
    esp_lcd_panel_io_handle_t io = NULL;

    io_config.scl_speed_hz = BSP_TOUCH_I2C_HZ;

    /* Reset by hand: the driver waits only 10 ms after its own reset, and
       this controller does not answer on I2C that early. */
    ESP_RETURN_ON_ERROR(gpio_config(&reset_config), TAG, "touch reset pin");
    ESP_RETURN_ON_ERROR(gpio_set_level(BSP_TOUCH_RST, 0), TAG, "touch reset");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(gpio_set_level(BSP_TOUCH_RST, 1), TAG, "touch reset");
    vTaskDelay(pdMS_TO_TICKS(100));

    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_config, &bus), TAG, "touch i2c");
    ESP_RETURN_ON_ERROR(
        esp_lcd_new_panel_io_i2c(bus, &io_config, &io),
        TAG,
        "touch io"
    );

    esp_err_t error = ESP_FAIL;

    for (int attempt = 0; attempt < BSP_TOUCH_ATTEMPTS; attempt++) {
        error = esp_lcd_touch_new_i2c_st7123(io, &touch_config, &s_touch);

        if (error == ESP_OK) {
            break;
        }

        vTaskDelay(pdMS_TO_TICKS(100));
    }

    return error;
}

/* A lifting finger bounces: measured on hardware, the controller drops the
   contact, reports it again about 18 ms later, then drops it for good. Passed
   straight through, that second contact wakes a display the Sleep action just
   blanked, or presses the key under a touch that was only meant to wake it.
   Presses are still reported at once; only the release waits. */
static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    static lv_point_t last_point;
    static uint32_t last_contact;
    static bool pressed;
    esp_lcd_touch_point_data_t point[1];
    uint8_t count = 0;

    (void)indev;

    if (esp_lcd_touch_read_data(s_touch) == ESP_OK &&
        esp_lcd_touch_get_data(s_touch, point, &count, 1) == ESP_OK &&
        count > 0) {
        last_point.x = point[0].x;
        last_point.y = point[0].y;
        last_contact = lv_tick_get();
        pressed = true;
    } else if (pressed && lv_tick_elaps(last_contact) >= BSP_TOUCH_RELEASE_MS) {
        pressed = false;
    }

    /* Left unrotated: LVGL turns pointer samples by the display rotation. */
    data->point = last_point;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

/* The controller addresses columns in groups of four. Either logical axis can
   be the panel's column axis depending on rotation, so both are aligned. */
static void align_area(lv_event_t *event)
{
    lv_area_t *area = lv_event_get_param(event);

    if (area == NULL) {
        return;
    }

    area->x1 &= ~3;
    area->y1 &= ~3;
    area->x2 |= 3;
    area->y2 |= 3;
}

static esp_err_t lvgl_init(void)
{
    const lvgl_port_cfg_t lvgl_config = ESP_LVGL_PORT_INIT_CONFIG();
    const lvgl_port_display_cfg_t display_config = {
        .io_handle = s_panel_io,
        .panel_handle = s_panel,
        .buffer_size = BSP_LCD_H_RES * BSP_LCD_DRAW_LINES,
        .double_buffer = true,
        .hres = BSP_LCD_H_RES,
        .vres = BSP_LCD_V_RES,
        .color_format = LV_COLOR_FORMAT_RGB565,
        .flags = {
            .buff_dma = true,
            .sw_rotate = true,
            /* The panel takes RGB565 big-endian; LVGL renders little-endian. */
            .swap_bytes = true,
        },
    };

    ESP_RETURN_ON_ERROR(lvgl_port_init(&lvgl_config), TAG, "lvgl");

    /* Held across registration so no frame is flushed before the alignment
       callback is in place. The lock is recursive. */
    lvgl_port_lock(0);
    s_display = lvgl_port_add_disp(&display_config);

    if (s_display != NULL) {
        lv_display_add_event_cb(
            s_display,
            align_area,
            LV_EVENT_INVALIDATE_AREA,
            NULL
        );
        /* A stored orientation replaces this from deck_settings_apply. */
        bsp_display_set_rotation(BSP_DEFAULT_ROTATION);
        /* Panel memory is random after power-on, so one frame is drawn before
           the backlight shows it. */
        lv_refr_now(s_display);
    }

    lvgl_port_unlock();
    return s_display == NULL ? ESP_ERR_NO_MEM : ESP_OK;
}

lv_display_t *bsp_display_start(void)
{
    ESP_RETURN_ON_FALSE(backlight_init() == ESP_OK, NULL, TAG, "backlight");
    ESP_RETURN_ON_FALSE(panel_init() == ESP_OK, NULL, TAG, "panel");
    ESP_RETURN_ON_FALSE(lvgl_init() == ESP_OK, NULL, TAG, "display");
    ESP_RETURN_ON_FALSE(
        bsp_display_set_awake(true) == ESP_OK,
        NULL,
        TAG,
        "backlight on"
    );

    /* A deck without touch still shows live state, so keep going. */
    if (touch_init() != ESP_OK) {
        ESP_LOGW(TAG, "Touch init failed; continuing without touch");
        return s_display;
    }

    /* Not lvgl_port_add_touch: that path has no release debounce. */
    lvgl_port_lock(0);
    lv_indev_t *input = lv_indev_create();

    if (input != NULL) {
        lv_indev_set_type(input, LV_INDEV_TYPE_POINTER);
        lv_indev_set_display(input, s_display);
        lv_indev_set_read_cb(input, touch_read_cb);
    }

    lvgl_port_unlock();

    if (input == NULL) {
        ESP_LOGW(TAG, "Could not register touch with LVGL");
    }

    return s_display;
}

bool bsp_display_lock(uint32_t timeout_ms)
{
    return lvgl_port_lock(timeout_ms);
}

void bsp_display_unlock(void)
{
    lvgl_port_unlock();
}

esp_err_t bsp_display_set_awake(bool awake)
{
    if (s_display == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Blank with the backlight alone and leave the panel and touch polling
       running, so the first touch after an idle timeout still wakes it. */
    ESP_RETURN_ON_ERROR(
        backlight_set(awake ? s_brightness_percent : 0),
        TAG,
        "backlight"
    );
    s_display_awake = awake;
    return ESP_OK;
}

esp_err_t bsp_display_set_brightness(uint32_t brightness_percent)
{
    if (brightness_percent > 100) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_display == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_display_awake) {
        ESP_RETURN_ON_ERROR(
            backlight_set(brightness_percent),
            TAG,
            "backlight brightness"
        );
    }

    s_brightness_percent = brightness_percent;
    return ESP_OK;
}

esp_err_t bsp_display_set_rotation(uint16_t degrees)
{
    static const lv_display_rotation_t ROTATIONS[] = {
        LV_DISPLAY_ROTATION_0,
        LV_DISPLAY_ROTATION_90,
        LV_DISPLAY_ROTATION_180,
        LV_DISPLAY_ROTATION_270,
    };

    if (degrees % 90 != 0 || degrees > 270) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_display == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    lvgl_port_lock(0);
    lv_display_set_rotation(s_display, ROTATIONS[degrees / 90]);
    s_rotation = degrees;
    lvgl_port_unlock();
    return ESP_OK;
}

uint16_t bsp_display_rotation(void)
{
    return s_rotation;
}

/* The init table already turns on the inversion this glass needs. */
esp_err_t bsp_display_set_invert(bool invert)
{
    (void)invert;
    return ESP_ERR_NOT_SUPPORTED;
}

bool bsp_display_invert(void)
{
    return false;
}

esp_err_t bsp_display_set_flip(bool flip_x, bool flip_y)
{
    (void)flip_x;
    (void)flip_y;
    return ESP_ERR_NOT_SUPPORTED;
}

void bsp_display_flip(bool *flip_x, bool *flip_y)
{
    if (flip_x != NULL) {
        *flip_x = false;
    }

    if (flip_y != NULL) {
        *flip_y = false;
    }
}

/* The touch controller reports screen coordinates directly, so there is
   nothing to calibrate and no raw sample to expose. */
bool bsp_touch_read_raw(uint16_t *raw_x, uint16_t *raw_y)
{
    (void)raw_x;
    (void)raw_y;
    return false;
}

esp_err_t bsp_touch_set_calibration(const float *coefficients)
{
    (void)coefficients;
    return ESP_ERR_NOT_SUPPORTED;
}
