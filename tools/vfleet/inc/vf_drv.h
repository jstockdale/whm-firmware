/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
/* THE VIRTUAL FLEET: the board - driver/gpio.h, driver/gptimer.h,
 * driver/i2c_master.h, driver/i2s_std.h, driver/sdmmc_host.h,
 * sdmmc_cmd.h, esp_vfs_fat.h, esp_codec_dev.h (+ _defaults), qmi8658.h,
 * shtc3.h, pcf85063a.h, driver/usb_serial_jtag*.h, esp32s3/rom/tjpgd.h
 * (rt/vf_board.c, rt/vf_fs.c).
 *
 * The board the bench knows: on the I2C bus 0x18 (ES8311), 0x40
 * (ES7210), 0x51 (PCF85063A), 0x6B (QMI8658), 0x70 (SHTC3). The IMU lies
 * flat and still (gravity on Z, a small gyro bias, a little noise); the
 * room is 22.5 C at 45 % RH, drifting slowly; the RTC keeps the time it
 * was set to across virtual reboots and power-offs (the panel's folder).
 * The SD card is the panel's folder's sd/ (30 GB card). The speaker takes
 * samples at the I2S rate, no faster (writes block as DMA would); the mic
 * hears a quiet room. BOOT reads released. The general-purpose timer
 * counts microseconds and fires its alarm from a thread of its own, in
 * "ISR" context (the FromISR calls are legal there, the blocking ones
 * assert). */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include "esp_err.h"
#include "vf_rtos.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- driver/gpio.h */
typedef enum {
    GPIO_NUM_NC = -1, GPIO_NUM_0 = 0, GPIO_NUM_1, GPIO_NUM_2, GPIO_NUM_3, GPIO_NUM_4,
    GPIO_NUM_5, GPIO_NUM_6, GPIO_NUM_7, GPIO_NUM_8, GPIO_NUM_9, GPIO_NUM_10, GPIO_NUM_11,
    GPIO_NUM_12, GPIO_NUM_13, GPIO_NUM_14, GPIO_NUM_15, GPIO_NUM_16, GPIO_NUM_17,
    GPIO_NUM_18, GPIO_NUM_19, GPIO_NUM_20, GPIO_NUM_21, GPIO_NUM_26 = 26, GPIO_NUM_27,
    GPIO_NUM_28, GPIO_NUM_29, GPIO_NUM_30, GPIO_NUM_31, GPIO_NUM_32, GPIO_NUM_33,
    GPIO_NUM_34, GPIO_NUM_35, GPIO_NUM_36, GPIO_NUM_37, GPIO_NUM_38, GPIO_NUM_39,
    GPIO_NUM_40, GPIO_NUM_41, GPIO_NUM_42, GPIO_NUM_43, GPIO_NUM_44, GPIO_NUM_45,
    GPIO_NUM_46, GPIO_NUM_47, GPIO_NUM_48, GPIO_NUM_MAX,
} gpio_num_t;
typedef enum { GPIO_MODE_DISABLE = 0, GPIO_MODE_INPUT = 1, GPIO_MODE_OUTPUT = 2,
               GPIO_MODE_OUTPUT_OD = 6, GPIO_MODE_INPUT_OUTPUT_OD = 7,
               GPIO_MODE_INPUT_OUTPUT = 3 } gpio_mode_t;
typedef enum { GPIO_PULLUP_DISABLE = 0, GPIO_PULLUP_ENABLE = 1 } gpio_pullup_t;
typedef enum { GPIO_PULLDOWN_DISABLE = 0, GPIO_PULLDOWN_ENABLE = 1 } gpio_pulldown_t;
typedef enum { GPIO_INTR_DISABLE = 0, GPIO_INTR_POSEDGE, GPIO_INTR_NEGEDGE, GPIO_INTR_ANYEDGE,
               GPIO_INTR_LOW_LEVEL, GPIO_INTR_HIGH_LEVEL, GPIO_INTR_MAX } gpio_int_type_t;
typedef enum { GPIO_PULLUP_ONLY, GPIO_PULLDOWN_ONLY, GPIO_PULLUP_PULLDOWN, GPIO_FLOATING } gpio_pull_mode_t;
typedef struct {
    uint64_t pin_bit_mask;
    gpio_mode_t mode;
    gpio_pullup_t pull_up_en;
    gpio_pulldown_t pull_down_en;
    gpio_int_type_t intr_type;
} gpio_config_t;
esp_err_t gpio_config(const gpio_config_t *cfg);
esp_err_t gpio_reset_pin(gpio_num_t pin);
int gpio_get_level(gpio_num_t pin);
esp_err_t gpio_set_level(gpio_num_t pin, uint32_t level);
esp_err_t gpio_set_direction(gpio_num_t pin, gpio_mode_t mode);
esp_err_t gpio_pullup_en(gpio_num_t pin);
esp_err_t gpio_pullup_dis(gpio_num_t pin);
esp_err_t gpio_pulldown_en(gpio_num_t pin);
esp_err_t gpio_pulldown_dis(gpio_num_t pin);
esp_err_t gpio_set_pull_mode(gpio_num_t pin, gpio_pull_mode_t pull);

/* ---- driver/gptimer.h */
typedef struct gptimer_t *gptimer_handle_t;
typedef enum { GPTIMER_CLK_SRC_DEFAULT = 0, GPTIMER_CLK_SRC_APB, GPTIMER_CLK_SRC_XTAL } gptimer_clock_source_t;
typedef enum { GPTIMER_COUNT_DOWN = 0, GPTIMER_COUNT_UP } gptimer_count_direction_t;
typedef struct {
    gptimer_clock_source_t clk_src;
    gptimer_count_direction_t direction;
    uint32_t resolution_hz;
    int intr_priority;
    struct { uint32_t intr_shared : 1; uint32_t allow_pd : 1; uint32_t backup_before_sleep : 1; } flags;
} gptimer_config_t;
typedef struct {
    uint64_t count_value;
    uint64_t alarm_value;
} gptimer_alarm_event_data_t;
typedef bool (*gptimer_alarm_cb_t)(gptimer_handle_t timer, const gptimer_alarm_event_data_t *edata,
                                   void *user_ctx);
typedef struct { gptimer_alarm_cb_t on_alarm; } gptimer_event_callbacks_t;
typedef struct {
    uint64_t alarm_count;
    uint64_t reload_count;
    struct { uint32_t auto_reload_on_alarm : 1; } flags;
} gptimer_alarm_config_t;
esp_err_t gptimer_new_timer(const gptimer_config_t *cfg, gptimer_handle_t *out);
esp_err_t gptimer_del_timer(gptimer_handle_t t);
esp_err_t gptimer_register_event_callbacks(gptimer_handle_t t, const gptimer_event_callbacks_t *cbs,
                                           void *user);
esp_err_t gptimer_enable(gptimer_handle_t t);
esp_err_t gptimer_disable(gptimer_handle_t t);
esp_err_t gptimer_start(gptimer_handle_t t);
esp_err_t gptimer_stop(gptimer_handle_t t);
esp_err_t gptimer_get_raw_count(gptimer_handle_t t, uint64_t *value);
esp_err_t gptimer_set_raw_count(gptimer_handle_t t, uint64_t value);
esp_err_t gptimer_set_alarm_action(gptimer_handle_t t, const gptimer_alarm_config_t *cfg);

/* ---- driver/i2c_master.h */
typedef int i2c_port_num_t;
typedef enum { I2C_ADDR_BIT_LEN_7 = 0, I2C_ADDR_BIT_LEN_10 = 1 } i2c_addr_bit_len_t;
typedef enum { I2C_CLK_SRC_DEFAULT = 0, I2C_CLK_SRC_APB, I2C_CLK_SRC_XTAL } i2c_clock_source_t;
typedef struct i2c_master_bus_t *i2c_master_bus_handle_t;
typedef struct i2c_master_dev_t *i2c_master_dev_handle_t;
typedef struct {
    i2c_port_num_t i2c_port;
    gpio_num_t sda_io_num;
    gpio_num_t scl_io_num;
    union { i2c_clock_source_t clk_source; };
    uint8_t glitch_ignore_cnt;
    int intr_priority;
    size_t trans_queue_depth;
    struct { uint32_t enable_internal_pullup : 1; uint32_t allow_pd : 1; } flags;
} i2c_master_bus_config_t;
typedef struct {
    i2c_addr_bit_len_t dev_addr_length;
    uint16_t device_address;
    uint32_t scl_speed_hz;
    uint32_t scl_wait_us;
    struct { uint32_t disable_ack_check : 1; } flags;
} i2c_device_config_t;
esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *cfg, i2c_master_bus_handle_t *out);
esp_err_t i2c_del_master_bus(i2c_master_bus_handle_t bus);
esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus, const i2c_device_config_t *cfg,
                                    i2c_master_dev_handle_t *out);
esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t dev);
esp_err_t i2c_master_probe(i2c_master_bus_handle_t bus, uint16_t addr, int timeout_ms);
esp_err_t i2c_master_transmit(i2c_master_dev_handle_t dev, const uint8_t *w, size_t wn, int timeout_ms);
esp_err_t i2c_master_receive(i2c_master_dev_handle_t dev, uint8_t *r, size_t rn, int timeout_ms);
esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t dev, const uint8_t *w, size_t wn,
                                      uint8_t *r, size_t rn, int timeout_ms);

/* ---- qmi8658.h (waveshare/qmi8658's API) */
#define QMI8658_ADDRESS_LOW 0x6A
#define QMI8658_ADDRESS_HIGH 0x6B
#define QMI8658_ENABLE_ACCEL 0x01
#define QMI8658_ENABLE_GYRO 0x02
#define QMI8658_ENABLE_MAG 0x04
#define QMI8658_ENABLE_AE 0x08
typedef struct {
    float accelX, accelY, accelZ;
    float gyroX, gyroY, gyroZ;
    float temperature;
    uint32_t timestamp;
} qmi8658_data_t;
typedef struct {
    i2c_master_bus_handle_t bus_handle;
    i2c_master_dev_handle_t dev_handle;
    float accel_lsb_div;
    float gyro_lsb_div;
    bool accel_unit_mps2;
    bool gyro_unit_rads;
    uint8_t enabled;
} qmi8658_dev_t;
esp_err_t qmi8658_init(qmi8658_dev_t *dev, i2c_master_bus_handle_t bus, uint8_t addr);
esp_err_t qmi8658_set_accel_unit_mps2(qmi8658_dev_t *dev, bool on);
esp_err_t qmi8658_set_gyro_unit_rads(qmi8658_dev_t *dev, bool on);
esp_err_t qmi8658_enable_sensors(qmi8658_dev_t *dev, uint8_t flags);
esp_err_t qmi8658_read_sensor_data(qmi8658_dev_t *dev, qmi8658_data_t *out);

/* ---- shtc3.h (pedrominatel/shtc3's API) */
#define SHTC3_I2C_ADDR ((uint8_t)0x70)
typedef enum {
    SHTC3_REG_T_CSE_NM = 0x7CA2, SHTC3_REG_RH_CSE_NM = 0x5C24, SHTC3_REG_T_CSE_LM = 0x6458,
    SHTC3_REG_RH_CSE_LM = 0x44DE, SHTC3_REG_T_CSD_NM = 0x7866, SHTC3_REG_RH_CSD_NM = 0x58E0,
    SHTC3_REG_T_CSD_LM = 0x609C, SHTC3_REG_RH_CSD_LM = 0x401A
} shtc3_register_rw_t;
esp_err_t shtc3_get_th(i2c_master_dev_handle_t dev, shtc3_register_rw_t reg, float *d1, float *d2);
esp_err_t shtc3_get_id(i2c_master_dev_handle_t dev, uint8_t *id);

/* ---- pcf85063a.h (waveshare/pcf85063a's API) */
#define PCF85063A_ADDRESS 0x51
typedef struct {
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t dotw;
    uint8_t hour;
    uint8_t min;
    uint8_t sec;
} pcf85063a_datetime_t;
typedef struct {
    i2c_master_bus_handle_t bus_handle;
    i2c_master_dev_handle_t dev_handle;
} pcf85063a_dev_t;
esp_err_t pcf85063a_init(pcf85063a_dev_t *dev, i2c_master_bus_handle_t bus, uint8_t addr);
esp_err_t pcf85063a_set_time_date(pcf85063a_dev_t *dev, pcf85063a_datetime_t t);
esp_err_t pcf85063a_get_time_date(pcf85063a_dev_t *dev, pcf85063a_datetime_t *t);

/* ---- driver/i2s_std.h */
typedef enum { I2S_NUM_0 = 0, I2S_NUM_1 = 1, I2S_NUM_AUTO } i2s_port_t;
typedef enum { I2S_ROLE_MASTER, I2S_ROLE_SLAVE } i2s_role_t;
typedef enum { I2S_DATA_BIT_WIDTH_8BIT = 8, I2S_DATA_BIT_WIDTH_16BIT = 16,
               I2S_DATA_BIT_WIDTH_24BIT = 24, I2S_DATA_BIT_WIDTH_32BIT = 32 } i2s_data_bit_width_t;
typedef enum { I2S_SLOT_MODE_MONO = 1, I2S_SLOT_MODE_STEREO = 2 } i2s_slot_mode_t;
typedef enum { I2S_MCLK_MULTIPLE_128 = 128, I2S_MCLK_MULTIPLE_256 = 256,
               I2S_MCLK_MULTIPLE_384 = 384, I2S_MCLK_MULTIPLE_512 = 512 } i2s_mclk_multiple_t;
typedef struct i2s_channel_obj_t *i2s_chan_handle_t;
typedef struct {
    i2s_port_t id;
    i2s_role_t role;
    uint32_t dma_desc_num;
    uint32_t dma_frame_num;
    union { bool auto_clear; bool auto_clear_after_cb; };
    bool auto_clear_before_cb;
    bool allow_pd;
    int intr_priority;
} i2s_chan_config_t;
#define I2S_CHANNEL_DEFAULT_CONFIG(i2s_num, i2s_role) { \
        .id = (i2s_num), .role = (i2s_role), .dma_desc_num = 6, .dma_frame_num = 240, \
        .auto_clear = false, .auto_clear_before_cb = false, .allow_pd = false, .intr_priority = 0 }
typedef struct {
    uint32_t sample_rate_hz;
    int clk_src;
    uint32_t ext_clk_freq_hz;
    i2s_mclk_multiple_t mclk_multiple;
} i2s_std_clk_config_t;
#define I2S_STD_CLK_DEFAULT_CONFIG(rate) { .sample_rate_hz = (rate), .clk_src = 0, \
                                           .ext_clk_freq_hz = 0, .mclk_multiple = I2S_MCLK_MULTIPLE_256 }
typedef struct {
    i2s_data_bit_width_t data_bit_width;
    int slot_bit_width;
    i2s_slot_mode_t slot_mode;
    int slot_mask;
    uint32_t ws_width;
    bool ws_pol;
    bool bit_shift;
    bool left_align;
    bool big_endian;
    bool bit_order_lsb;
} i2s_std_slot_config_t;
#define I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(bits_per_sample, mono_or_stereo) { \
        .data_bit_width = (bits_per_sample), .slot_bit_width = 0, .slot_mode = (mono_or_stereo), \
        .slot_mask = 3, .ws_width = (bits_per_sample), .ws_pol = false, .bit_shift = true, \
        .left_align = true, .big_endian = false, .bit_order_lsb = false }
typedef struct {
    gpio_num_t mclk, bclk, ws, dout, din;
    struct { uint32_t mclk_inv : 1; uint32_t bclk_inv : 1; uint32_t ws_inv : 1; } invert_flags;
} i2s_std_gpio_config_t;
typedef struct {
    i2s_std_clk_config_t clk_cfg;
    i2s_std_slot_config_t slot_cfg;
    i2s_std_gpio_config_t gpio_cfg;
} i2s_std_config_t;
esp_err_t i2s_new_channel(const i2s_chan_config_t *cfg, i2s_chan_handle_t *tx, i2s_chan_handle_t *rx);
esp_err_t i2s_del_channel(i2s_chan_handle_t h);
esp_err_t i2s_channel_init_std_mode(i2s_chan_handle_t h, const i2s_std_config_t *cfg);
esp_err_t i2s_channel_reconfig_std_clock(i2s_chan_handle_t h, const i2s_std_clk_config_t *cfg);
esp_err_t i2s_channel_reconfig_std_slot(i2s_chan_handle_t h, const i2s_std_slot_config_t *cfg);
esp_err_t i2s_channel_enable(i2s_chan_handle_t h);
esp_err_t i2s_channel_disable(i2s_chan_handle_t h);
esp_err_t i2s_channel_write(i2s_chan_handle_t h, const void *src, size_t n, size_t *done, uint32_t ms);
esp_err_t i2s_channel_read(i2s_chan_handle_t h, void *dst, size_t n, size_t *done, uint32_t ms);
/* (0.76.0-rc6) the channel's interrupt callbacks (audio_test.c counts the
   DMA's ends of descriptors with them). The virtual speaker has no DMA ring
   and no interrupt: they are kept and never called - so MODE L, with no end
   ever counted, measures there as rc5 did (its fallback, on waking: exact
   on this speaker, whose write returns on the ring's line) */
typedef struct { void *data; void *dma_buf; size_t size; } i2s_event_data_t;
typedef bool (*i2s_isr_callback_t)(i2s_chan_handle_t handle, i2s_event_data_t *event, void *user_ctx);
typedef struct {
    i2s_isr_callback_t on_recv, on_recv_q_ovf, on_sent, on_send_q_ovf;
} i2s_event_callbacks_t;
esp_err_t i2s_channel_register_event_callback(i2s_chan_handle_t h, const i2s_event_callbacks_t *cbs,
                                              void *user);

/* ---- esp_codec_dev.h / esp_codec_dev_defaults.h (espressif/esp_codec_dev's API) */
#define ESP_CODEC_DEV_OK 0
#define ESP_CODEC_DEV_DRV_ERR (-1)
#define ESP_CODEC_DEV_INVALID_ARG (-2)
#define ESP_CODEC_DEV_NOT_SUPPORT (-3)
#define ESP_CODEC_DEV_NOT_FOUND (-4)
#define ESP_CODEC_DEV_WRONG_STATE (-5)
#define ESP_CODEC_DEV_WRITE_FAIL (-6)
#define ESP_CODEC_DEV_READ_FAIL (-7)
#define ESP_CODEC_DEV_NO_MEM (-8)
#define ESP_CODEC_DEV_NOT_OPENED (-9)
#define ES8311_CODEC_DEFAULT_ADDR (0x30)
#define ES7210_CODEC_DEFAULT_ADDR (0x80)
typedef enum { ESP_CODEC_DEV_TYPE_NONE, ESP_CODEC_DEV_TYPE_IN = (1 << 0),
               ESP_CODEC_DEV_TYPE_OUT = (1 << 1),
               ESP_CODEC_DEV_TYPE_IN_OUT = (ESP_CODEC_DEV_TYPE_IN | ESP_CODEC_DEV_TYPE_OUT) } esp_codec_dev_type_t;
typedef enum { ESP_CODEC_DEV_WORK_MODE_NONE, ESP_CODEC_DEV_WORK_MODE_ADC = (1 << 0),
               ESP_CODEC_DEV_WORK_MODE_DAC = (1 << 1),
               ESP_CODEC_DEV_WORK_MODE_BOTH = (ESP_CODEC_DEV_WORK_MODE_ADC | ESP_CODEC_DEV_WORK_MODE_DAC),
               ESP_CODEC_DEV_WORK_MODE_LINE = (1 << 2) } esp_codec_dec_work_mode_t;
typedef struct vf_codec_if audio_codec_if_t;
typedef struct vf_codec_data_if audio_codec_data_if_t;
typedef struct vf_codec_ctrl_if audio_codec_ctrl_if_t;
typedef struct vf_codec_gpio_if audio_codec_gpio_if_t;
typedef struct vf_codec_dev *esp_codec_dev_handle_t;
typedef struct {
    uint8_t port;
    void *rx_handle;
    void *tx_handle;
} audio_codec_i2s_cfg_t;
typedef struct {
    uint8_t port;
    uint8_t addr;
    void *bus_handle;
} audio_codec_i2c_cfg_t;
typedef struct { float pa_voltage; float codec_dac_voltage; float pa_gain; } esp_codec_dev_hw_gain_t;
typedef struct {
    const audio_codec_ctrl_if_t *ctrl_if;
    const audio_codec_gpio_if_t *gpio_if;
    esp_codec_dec_work_mode_t codec_mode;
    int16_t pa_pin;
    bool pa_reverted;
    bool master_mode;
    bool use_mclk;
    bool digital_mic;
    bool invert_mclk;
    bool invert_sclk;
    esp_codec_dev_hw_gain_t hw_gain;
    bool no_dac_ref;
    uint16_t mclk_div;
} es8311_codec_cfg_t;
typedef struct {
    const audio_codec_ctrl_if_t *ctrl_if;
    bool master_mode;
    uint8_t mic_selected;
    int16_t mclk_src;
    uint16_t mclk_div;
} es7210_codec_cfg_t;
typedef struct {
    esp_codec_dev_type_t dev_type;
    const audio_codec_if_t *codec_if;
    const audio_codec_data_if_t *data_if;
} esp_codec_dev_cfg_t;
typedef struct {
    uint8_t bits_per_sample;
    uint8_t channel;
    uint16_t channel_mask;
    uint32_t sample_rate;
    int mclk_multiple;
} esp_codec_dev_sample_info_t;
const audio_codec_data_if_t *audio_codec_new_i2s_data(audio_codec_i2s_cfg_t *cfg);
const audio_codec_gpio_if_t *audio_codec_new_gpio(void);
const audio_codec_ctrl_if_t *audio_codec_new_i2c_ctrl(audio_codec_i2c_cfg_t *cfg);
const audio_codec_if_t *es8311_codec_new(es8311_codec_cfg_t *cfg);
const audio_codec_if_t *es7210_codec_new(es7210_codec_cfg_t *cfg);
esp_codec_dev_handle_t esp_codec_dev_new(esp_codec_dev_cfg_t *cfg);
int esp_codec_dev_open(esp_codec_dev_handle_t h, esp_codec_dev_sample_info_t *fs);
int esp_codec_dev_close(esp_codec_dev_handle_t h);
int esp_codec_dev_write(esp_codec_dev_handle_t h, void *data, int len);
int esp_codec_dev_read(esp_codec_dev_handle_t h, void *data, int len);
int esp_codec_dev_set_out_vol(esp_codec_dev_handle_t h, int volume);
int esp_codec_dev_set_out_mute(esp_codec_dev_handle_t h, bool mute);
int esp_codec_dev_set_in_gain(esp_codec_dev_handle_t h, float db);
void esp_codec_dev_delete(esp_codec_dev_handle_t h);

/* ---- driver/sdmmc_host.h, sdmmc_cmd.h, esp_vfs_fat.h */
#define SDMMC_HOST_SLOT_0 0
#define SDMMC_HOST_SLOT_1 1
#define SDMMC_FREQ_DEFAULT 20000
#define SDMMC_FREQ_HIGHSPEED 40000
#define SDMMC_FREQ_PROBING 400
#define SDMMC_SLOT_NO_CD GPIO_NUM_NC
#define SDMMC_SLOT_NO_WP GPIO_NUM_NC
#define SDMMC_SLOT_FLAG_INTERNAL_PULLUP (1 << 0)
typedef struct {
    uint32_t flags;
    int slot;
    int max_freq_khz;
    float io_voltage;
    int command_timeout_ms;
} sdmmc_host_t;
#define SDMMC_HOST_DEFAULT() { .flags = 0, .slot = SDMMC_HOST_SLOT_1, \
                               .max_freq_khz = SDMMC_FREQ_DEFAULT, .io_voltage = 3.3f, \
                               .command_timeout_ms = 0 }
typedef struct {
    gpio_num_t clk, cmd, d0, d1, d2, d3, d4, d5, d6, d7;
    gpio_num_t cd, wp;
    uint8_t width;
    uint32_t flags;
} sdmmc_slot_config_t;
#define SDMMC_SLOT_CONFIG_DEFAULT() { .clk = GPIO_NUM_14, .cmd = GPIO_NUM_15, .d0 = GPIO_NUM_2, \
        .d1 = GPIO_NUM_4, .d2 = GPIO_NUM_12, .d3 = GPIO_NUM_13, .d4 = GPIO_NUM_NC, \
        .d5 = GPIO_NUM_NC, .d6 = GPIO_NUM_NC, .d7 = GPIO_NUM_NC, .cd = SDMMC_SLOT_NO_CD, \
        .wp = SDMMC_SLOT_NO_WP, .width = 0, .flags = 0 }
#define SDMMC_SLOT_WIDTH_DEFAULT 0
typedef struct {
    int mfg_id;
    int oem_id;
    char name[8];
    int revision;
    int serial;
    int date;
} sdmmc_cid_t;
typedef struct {
    int csd_ver;
    int mmc_ver;
    int capacity;
    int sector_size;
    int read_block_len;
    int card_command_class;
    int tr_speed;
} sdmmc_csd_t;
typedef struct {
    sdmmc_host_t host;
    uint32_t ocr;
    sdmmc_cid_t cid;
    sdmmc_csd_t csd;
    uint32_t max_freq_khz;
    int real_freq_khz;
    uint32_t is_mem : 1, is_sdio : 1, is_mmc : 1, num_io : 3, log_bus_width : 2, is_ddr : 1,
             reserved : 23;
} sdmmc_card_t;
typedef struct {
    bool format_if_mount_failed;
    int max_files;
    size_t allocation_unit_size;
    bool disk_status_check_enable;
    bool use_one_fat;
} esp_vfs_fat_mount_config_t;
typedef esp_vfs_fat_mount_config_t esp_vfs_fat_sdmmc_mount_config_t;
esp_err_t esp_vfs_fat_sdmmc_mount(const char *base, const sdmmc_host_t *host, const void *slot,
                                  const esp_vfs_fat_mount_config_t *cfg, sdmmc_card_t **out);
esp_err_t esp_vfs_fat_sdcard_unmount(const char *base, sdmmc_card_t *card);
esp_err_t esp_vfs_fat_sdcard_format(const char *base, sdmmc_card_t *card);
esp_err_t esp_vfs_fat_info(const char *base, uint64_t *total, uint64_t *free_bytes);
void sdmmc_card_print_info(FILE *stream, const sdmmc_card_t *card);
esp_err_t sdmmc_get_status(sdmmc_card_t *card);

/* ---- driver/usb_serial_jtag.h, driver/usb_serial_jtag_vfs.h: the
   console's line endings live in the fleet runner's relay (rx CR->LF, tx
   LF->CRLF), where the USB device's are */
typedef enum { ESP_LINE_ENDINGS_CRLF, ESP_LINE_ENDINGS_CR, ESP_LINE_ENDINGS_LF } esp_line_endings_t;
typedef struct { uint32_t tx_buffer_size; uint32_t rx_buffer_size; } usb_serial_jtag_driver_config_t;
esp_err_t usb_serial_jtag_driver_install(usb_serial_jtag_driver_config_t *cfg);
esp_err_t usb_serial_jtag_driver_uninstall(void);
bool usb_serial_jtag_is_connected(void);
void usb_serial_jtag_vfs_use_driver(void);
void usb_serial_jtag_vfs_use_nonblocking(void);
esp_err_t usb_serial_jtag_vfs_set_rx_line_endings(esp_line_endings_t mode);
esp_err_t usb_serial_jtag_vfs_set_tx_line_endings(esp_line_endings_t mode);

/* ---- esp32s3/rom/tjpgd.h (the ROM's TJpgDec) */
typedef unsigned int UINT;
typedef unsigned char BYTE;
typedef uint16_t WORD;
typedef uint32_t DWORD;
typedef enum {
    JDR_OK = 0, JDR_INTR, JDR_INP, JDR_MEM1, JDR_MEM2, JDR_PAR, JDR_FMT1, JDR_FMT2, JDR_FMT3
} JRESULT;
typedef struct { WORD left, right, top, bottom; } JRECT;
typedef struct { BYTE *dc; UINT dctr; } JHUFF;
typedef struct JDEC JDEC;
struct JDEC {
    UINT dctr;
    BYTE *dptr;
    BYTE *inbuf;
    BYTE dmsk;
    BYTE scale;
    BYTE msx, msy;
    BYTE qtid[3];
    int16_t dcv[3];
    WORD nrst;
    UINT width, height;
    BYTE *huffbits[2][2];
    WORD *huffcode[2][2];
    BYTE *huffdata[2][2];
    int32_t *qttbl[4];
    void *workbuf;
    BYTE *mcubuf;
    void *pool;
    UINT sz_pool;
    UINT (*infunc)(JDEC *, BYTE *, UINT);
    void *device;
};
JRESULT jd_prepare(JDEC *jd, UINT (*infunc)(JDEC *, BYTE *, UINT), void *pool, UINT sz_pool,
                   void *dev);
JRESULT jd_decomp(JDEC *jd, UINT (*outfunc)(JDEC *, void *, JRECT *), BYTE scale);

#ifdef __cplusplus
}
#endif
