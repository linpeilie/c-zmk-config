/*
 * Copyright (c) 2025 Mariano Uvalle
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT azoteq_iqs5xx

#include <stdlib.h>
#include <string.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/input/input.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/hid.h>

#include "iqs5xx.h"
#include "iqs5xx_gr_trackpad65_fw.h"
#ifdef CONFIG_FUTABA_CONSOLE
#include "futaba_console.h"
#endif

LOG_MODULE_REGISTER(iqs5xx, CONFIG_INPUT_LOG_LEVEL);

#define IQS5XX_TAP_DRAG_SUPPRESS_MS 100
#define IQS5XX_I2C_ATTEMPTS 3
#define IQS5XX_I2C_RETRY_DELAY_US 300
#define IQS5XX_I2C_RETRY_WINDOW_MS 10
#define IQS5XX_RECONFIGURE_RETRY_MS 250
#define IQS5XX_WORKQUEUE_STACK_SIZE (IS_ENABLED(CONFIG_FUTABA_CONSOLE) ? 2048 : 1536)
#define IQS5XX_WORKQUEUE_PRIORITY 5

// The IQS5xx can stretch the I2C clock until its next report, so polling must not run on the system
// workqueue, which also scans the key matrix.
K_THREAD_STACK_DEFINE(iqs5xx_workqueue_stack, IQS5XX_WORKQUEUE_STACK_SIZE);
static struct k_work_q iqs5xx_workqueue;

#ifdef CONFIG_FUTABA_CONSOLE
// Keep the original probe/configuration failure visible after automatic recovery.
static atomic_t startup_probe_error, startup_config_error, recovery_attempts, recovery_error;

void futaba_pad_status(int status[4]) {
    status[0] = atomic_get(&startup_probe_error);
    status[1] = atomic_get(&startup_config_error);
    status[2] = atomic_get(&recovery_attempts);
    status[3] = atomic_get(&recovery_error);
}

int futaba_stack_remaining(void) {
    size_t bytes;
    return k_thread_stack_space_get(k_work_queue_thread_get(&iqs5xx_workqueue), &bytes)
               ? -1 : (int)bytes;
}
#endif

static uint16_t iqs5xx_tap_button(const struct iqs5xx_data *data, bool two) {
#ifdef CONFIG_FUTABA_CONSOLE
    return two ? data->two_tap_button : data->tap_button;
#else
    return two ? RIGHT_BUTTON_CODE : LEFT_BUTTON_CODE;
#endif
}

static int iqs5xx_workqueue_init(void) {
    static const struct k_work_queue_config queue_config = {.name = "IQS5xx"};

    k_work_queue_start(&iqs5xx_workqueue, iqs5xx_workqueue_stack,
                       K_THREAD_STACK_SIZEOF(iqs5xx_workqueue_stack),
                       K_PRIO_PREEMPT(IQS5XX_WORKQUEUE_PRIORITY), &queue_config);
    return 0;
}

SYS_INIT(iqs5xx_workqueue_init, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

static void iqs5xx_release_buttons(struct iqs5xx_data *data);

static struct iqs5xx_data *iqs5xx_polling_data;

static int iqs5xx_write_reg16(const struct device *dev, uint16_t reg, uint16_t val) {
    const struct iqs5xx_config *config = dev->config;
    uint8_t buf[4] = {reg >> 8, reg & 0xFF, val >> 8, val & 0xFF};

    return i2c_write_dt(&config->i2c, buf, sizeof(buf));
}

static int iqs5xx_read_block(const struct device *dev, uint16_t reg, uint8_t *data, size_t len) {
    const struct iqs5xx_config *config = dev->config;
    uint8_t reg_buf[2] = {reg >> 8, reg & 0xFF};

    return i2c_write_read_dt(&config->i2c, reg_buf, sizeof(reg_buf), data, len);
}

static int iqs5xx_write_reg8(const struct device *dev, uint16_t reg, uint8_t val) {
    const struct iqs5xx_config *config = dev->config;
    uint8_t buf[3] = {reg >> 8, reg & 0xFF, val};

    return i2c_write_dt(&config->i2c, buf, sizeof(buf));
}

static int iqs5xx_end_comm_window(const struct device *dev) {
    const struct iqs5xx_config *config = dev->config;
    uint8_t buf[3] = {IQS5XX_END_COMM_WINDOW >> 8, IQS5XX_END_COMM_WINDOW & 0xFF, 0x00};

    return i2c_write_dt(&config->i2c, buf, sizeof(buf));
}

// In low-power states the IQS5xx NACKs the first access and is ready 150 us later. Slow failures are
// bus timeouts, which retrying would only prolong.
static int iqs5xx_read_touch_data(const struct device *dev, uint8_t *data, size_t len) {
    const uint32_t start = k_uptime_get_32();
    int ret = iqs5xx_read_block(dev, IQS5XX_TOUCH_DATA_START, data, len);

    for (int attempt = 1; ret < 0 && attempt < IQS5XX_I2C_ATTEMPTS &&
                          k_uptime_get_32() - start < IQS5XX_I2C_RETRY_WINDOW_MS;
         attempt++) {
        k_usleep(IQS5XX_I2C_RETRY_DELAY_US);
        ret = iqs5xx_read_block(dev, IQS5XX_TOUCH_DATA_START, data, len);
    }

    return ret;
}

static int iqs5xx_i2c_write16_addr(const struct iqs5xx_config *config, uint16_t addr,
                                   uint16_t reg, const uint8_t *data, size_t len) {
    uint8_t buf[2 + IQS5XX_BL_PROGRAM_BLOCK_SIZE];

    if (len > IQS5XX_BL_PROGRAM_BLOCK_SIZE) {
        return -EINVAL;
    }

    buf[0] = reg >> 8;
    buf[1] = reg & 0xFF;
    memcpy(&buf[2], data, len);

    return i2c_write(config->i2c.bus, buf, len + 2, addr);
}

static int iqs5xx_bl_read_cmd(const struct iqs5xx_config *config, uint16_t addr, uint8_t cmd,
                              uint8_t *data, size_t len) {
    return i2c_write_read(config->i2c.bus, addr, &cmd, 1, data, len);
}

static int iqs5xx_bl_write_cmd(const struct iqs5xx_config *config, uint16_t addr, uint8_t cmd,
                               uint8_t data) {
    uint8_t buf[2] = {cmd, data};

    return i2c_write(config->i2c.bus, buf, sizeof(buf), addr);
}

static int iqs5xx_bl_read_block(const struct iqs5xx_config *config, uint16_t addr, uint16_t reg,
                                uint8_t *data, size_t len) {
    uint8_t cmd[3] = {IQS5XX_BL_CMD_READ, reg >> 8, reg & 0xFF};

    return i2c_write_read(config->i2c.bus, addr, cmd, sizeof(cmd), data, len);
}

static int iqs5xx_wait_for_bootloader(const struct device *dev, uint8_t *version, uint16_t timeout_ms) {
    const struct iqs5xx_config *config = dev->config;
    uint16_t bl_addr = config->i2c.addr ^ IQS5XX_BL_ADDR_XOR;
    int ret = -ETIMEDOUT;
    uint16_t interval_ms = config->bootloader_poll_interval_ms;

    if (interval_ms == 0) {
        interval_ms = 100;
    }

    for (uint16_t elapsed = 0; elapsed < timeout_ms; elapsed += interval_ms) {
        ret = iqs5xx_bl_read_cmd(config, bl_addr, IQS5XX_BL_CMD_VERSION, version, 2);
        if (ret == 0) {
            return 0;
        }

        if (elapsed == 0 || (elapsed % 1000) == 0) {
            LOG_WRN("IQS5xx bootloader poll failed at 0x%02x: %d", bl_addr, ret);
        }

        k_msleep(interval_ms);
    }

    return ret < 0 ? ret : -ETIMEDOUT;
}

static int iqs5xx_enter_bootloader(const struct device *dev, uint8_t *version) {
    const struct iqs5xx_config *config = dev->config;
    int ret;

    if (config->reset_gpio.port) {
        gpio_pin_set_dt(&config->reset_gpio, 1);
        k_msleep(1);
        gpio_pin_set_dt(&config->reset_gpio, 0);
        ret = iqs5xx_wait_for_bootloader(dev, version, 1000);
        if (ret == 0) {
            return 0;
        }
    } else {
        LOG_INF("No IQS5xx reset GPIO; polling bootloader for %u ms",
                config->bootloader_poll_timeout_ms);
        ret = iqs5xx_wait_for_bootloader(dev, version, config->bootloader_poll_timeout_ms);
        if (ret == 0) {
            return 0;
        }

        LOG_INF("Bootloader not seen; trying IQS5xx software reset through app address 0x%02x",
                config->i2c.addr);
        ret = iqs5xx_write_reg8(dev, IQS5XX_SYSTEM_CONTROL_1, IQS5XX_RESET);
        if (ret == 0) {
            (void)iqs5xx_end_comm_window(dev);
        } else {
            LOG_WRN("IQS5xx software reset command failed: %d", ret);
        }

        ret = iqs5xx_wait_for_bootloader(dev, version, config->bootloader_poll_timeout_ms);
        if (ret == 0) {
            return 0;
        }
    }

    return ret;
}

static int iqs5xx_gr_trackpad65_nv_matches(const struct iqs5xx_config *config, uint16_t bl_addr) {
    uint8_t buf[IQS5XX_BL_PROGRAM_BLOCK_SIZE];

    for (uint16_t offset = 0; offset < IQS5XX_GR_TRACKPAD65_NV_SIZE;
         offset += IQS5XX_BL_PROGRAM_BLOCK_SIZE) {
        int ret = iqs5xx_bl_read_block(config, bl_addr, IQS5XX_GR_TRACKPAD65_NV_START + offset, buf,
                                       sizeof(buf));
        if (ret < 0) {
            return ret;
        }

        if (memcmp(buf, &iqs5xx_gr_trackpad65_fw[IQS5XX_GR_TRACKPAD65_NV_START -
                                                IQS5XX_GR_TRACKPAD65_FW_START + offset],
                   sizeof(buf)) != 0) {
            return 0;
        }
    }

    return 1;
}

static int iqs5xx_program_gr_trackpad65_firmware(const struct device *dev) {
    const struct iqs5xx_config *config = dev->config;
    uint16_t bl_addr = config->i2c.addr ^ IQS5XX_BL_ADDR_XOR;
    uint8_t version[2];
    uint8_t status;
    int ret;

    LOG_INF("Entering IQS5xx bootloader for GR-Trackpad65 firmware programming");

    ret = iqs5xx_enter_bootloader(dev, version);
    if (ret < 0) {
        LOG_ERR("Failed to enter IQS5xx bootloader: %d", ret);
        return ret;
    }

    if (version[0] != IQS5XX_BL_VERSION_MAJOR || version[1] != IQS5XX_BL_VERSION_MINOR) {
        LOG_ERR("Unsupported IQS5xx bootloader version %u.%u", version[0], version[1]);
        return -ENOTSUP;
    }

    if (!config->force_firmware_update) {
        ret = iqs5xx_gr_trackpad65_nv_matches(config, bl_addr);
        if (ret < 0) {
            LOG_WRN("Could not verify existing GR-Trackpad65 NV config: %d", ret);
        } else if (ret == 1) {
            LOG_INF("GR-Trackpad65 non-volatile config already matches bundled image");
            (void)iqs5xx_bl_write_cmd(config, bl_addr, IQS5XX_BL_CMD_EXIT, 0);
            k_msleep(100);
            return 0;
        }
    }

    LOG_INF("Programming GR-Trackpad65 IQS550 image (%u bytes)",
            (unsigned int)IQS5XX_GR_TRACKPAD65_FW_SIZE);

    for (uint16_t offset = 0; offset < IQS5XX_GR_TRACKPAD65_FW_SIZE;
         offset += IQS5XX_BL_PROGRAM_BLOCK_SIZE) {
        ret = iqs5xx_i2c_write16_addr(config, bl_addr, IQS5XX_GR_TRACKPAD65_FW_START + offset,
                                      &iqs5xx_gr_trackpad65_fw[offset],
                                      IQS5XX_BL_PROGRAM_BLOCK_SIZE);
        if (ret < 0) {
            LOG_ERR("Failed to write IQS5xx firmware block 0x%04x: %d",
                    (unsigned int)(IQS5XX_GR_TRACKPAD65_FW_START + offset), ret);
            return ret;
        }

        k_msleep(7);
    }

    ret = iqs5xx_i2c_write16_addr(config, bl_addr, IQS5XX_GR_TRACKPAD65_CRC_ADDR,
                                  iqs5xx_gr_trackpad65_crc,
                                  IQS5XX_GR_TRACKPAD65_CRC_SIZE);
    if (ret < 0) {
        LOG_ERR("Failed to write IQS5xx CRC descriptor: %d", ret);
        return ret;
    }
    k_msleep(7);

    ret = iqs5xx_bl_read_cmd(config, bl_addr, IQS5XX_BL_CMD_CRC_CHECK, &status, 1);
    if (ret < 0) {
        LOG_ERR("Failed to run IQS5xx CRC check: %d", ret);
        return ret;
    }
    if (status != 0) {
        LOG_ERR("IQS5xx CRC check failed with status 0x%02x", status);
        return -EIO;
    }

    ret = iqs5xx_gr_trackpad65_nv_matches(config, bl_addr);
    if (ret != 1) {
        LOG_ERR("IQS5xx non-volatile readback verification failed: %d", ret);
        return ret < 0 ? ret : -EIO;
    }

    LOG_INF("GR-Trackpad65 IQS550 firmware programmed successfully");

    ret = iqs5xx_bl_write_cmd(config, bl_addr, IQS5XX_BL_CMD_EXIT, 0);
    if (ret < 0) {
        LOG_ERR("Failed to exit IQS5xx bootloader: %d", ret);
        return ret;
    }

    k_msleep(100);
    return 0;
}

static void iqs5xx_firmware_program_work_handler(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct iqs5xx_data *data = CONTAINER_OF(dwork, struct iqs5xx_data, firmware_program_work);
    int ret;

    LOG_INF("Starting delayed GR-Trackpad65 IQS550 firmware writer");

    ret = iqs5xx_program_gr_trackpad65_firmware(data->dev);
    if (ret < 0) {
        LOG_ERR("GR-Trackpad65 IQS550 firmware writer failed: %d", ret);
        LOG_ERR("Check FFC orientation, VCC/GND, SDA/SCL continuity, and IQS550 NRST/RDY access");
        return;
    }

    LOG_INF("GR-Trackpad65 IQS550 firmware writer finished; flash normal futaba firmware now");
}

static void iqs5xx_button_release_work_handler(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct iqs5xx_data *data = CONTAINER_OF(dwork, struct iqs5xx_data, button_release_work);

    iqs5xx_release_buttons(data);
}

static void iqs5xx_release_buttons(struct iqs5xx_data *data) {
    for (int i = 0; i < 3; i++) {
        if (data->buttons_pressed & BIT(i)) {
            input_report_key(data->dev, INPUT_BTN_0 + i, 0, true, K_FOREVER);
            data->buttons_pressed &= ~BIT(i);
        }
    }
}

static int16_t iqs5xx_be16s(const uint8_t *data) {
    return (int16_t)(((uint16_t)data[0] << 8) | data[1]);
}

static void iqs5xx_report_click(struct iqs5xx_data *data, uint16_t button_code) {
    k_work_cancel_delayable(&data->button_release_work);

    input_report_key(data->dev, button_code, 1, true, K_FOREVER);
    data->buttons_pressed |= BIT(button_code - INPUT_BTN_0);

    k_work_schedule_for_queue(&iqs5xx_workqueue, &data->button_release_work, K_MSEC(100));
}

static void iqs5xx_report_instant_click(struct iqs5xx_data *data, uint16_t button_code) {
    input_report_key(data->dev, button_code, 1, true, K_FOREVER);
    input_report_key(data->dev, button_code, 0, true, K_FOREVER);
}

static void iqs5xx_report_double_click(struct iqs5xx_data *data, uint16_t button_code) {
    k_work_cancel_delayable(&data->button_release_work);
    iqs5xx_release_buttons(data);
    iqs5xx_report_instant_click(data, button_code);
    iqs5xx_report_click(data, button_code);
}

static void iqs5xx_clear_pending_tap(struct iqs5xx_data *data) {
    k_work_cancel_delayable(&data->tap_click_work);
    data->pending_tap = false;
    data->tap_drag_candidate = false;
    data->last_tap_ms = 0;
    data->tap_drag_x_acc = 0;
    data->tap_drag_y_acc = 0;
}

static void iqs5xx_tap_click_work_handler(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct iqs5xx_data *data = CONTAINER_OF(dwork, struct iqs5xx_data, tap_click_work);

    data->pending_tap = false;
    data->tap_drag_candidate = false;
    data->last_tap_ms = 0;
    iqs5xx_report_click(data, iqs5xx_tap_button(data, false));
}

static void iqs5xx_end_tap_drag(struct iqs5xx_data *data) {
    if (!data->tap_drag_active) {
        return;
    }

    LOG_DBG("IQS5xx tap drag ended");
    input_report_key(data->dev, LEFT_BUTTON_CODE, 0, true, K_FOREVER);
    data->tap_drag_active = false;
    data->suppress_next_single_tap = true;
    data->suppress_single_tap_ms = k_uptime_get_32();
}

static void iqs5xx_drag_release_work_handler(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);

    iqs5xx_end_tap_drag(CONTAINER_OF(dwork, struct iqs5xx_data, drag_release_work));
}

// Scheduling is a no-op while a release is pending, so the delay counts from the first lost frame.
static void iqs5xx_schedule_drag_release(struct iqs5xx_data *data) {
#ifdef CONFIG_FUTABA_CONSOLE
    const struct iqs5xx_config *config = &data->live;
#else
    const struct iqs5xx_config *config = data->dev->config;
#endif

    if (data->tap_drag_active) {
        k_work_schedule_for_queue(&iqs5xx_workqueue, &data->drag_release_work,
                                  K_MSEC(config->tap_drag_release_ms));
    }
}

static void iqs5xx_read_fingers(const uint8_t *data, struct iqs5xx_finger *fingers) {
    for (int i = 0; i < IQS5XX_DRAG_FINGERS; i++, data += IQS5XX_FINGER_DATA_SIZE) {
        fingers[i] = (struct iqs5xx_finger){
            .valid = iqs5xx_be16s(&data[4]) != 0,
            .x = iqs5xx_be16s(&data[0]),
            .y = iqs5xx_be16s(&data[2]),
        };
    }
}

static bool iqs5xx_tap_drag_timeout_active(const struct iqs5xx_config *config,
                                           const struct iqs5xx_data *data, uint32_t now) {
    return config->tap_drag && data->pending_tap && data->last_tap_ms != 0 &&
           now - data->last_tap_ms <= config->tap_drag_timeout_ms;
}

static bool iqs5xx_report_scroll(const struct iqs5xx_config *config, struct iqs5xx_data *data,
                                 int16_t rel_x, int16_t rel_y) {
    const uint16_t scroll_div = config->scroll_divisor == 0 ? 24 : config->scroll_divisor;

    if (rel_x != 0) {
        if (!config->natural_scroll_x) {
            rel_x *= -1;
        }

        data->scroll_x_acc += rel_x;
        if (abs(data->scroll_x_acc) >= scroll_div) {
            input_report_rel(data->dev, INPUT_REL_HWHEEL, data->scroll_x_acc / scroll_div, true,
                             K_FOREVER);
            data->scroll_x_acc %= scroll_div;
            return true;
        }
    }

    if (rel_y != 0) {
        if (config->natural_scroll_y) {
            rel_y *= -1;
        }

        data->scroll_y_acc += rel_y;
        if (abs(data->scroll_y_acc) >= scroll_div) {
            input_report_rel(data->dev, INPUT_REL_WHEEL, data->scroll_y_acc / scroll_div, true,
                             K_FOREVER);
            data->scroll_y_acc %= scroll_div;
            return true;
        }
    }

    return false;
}

static bool iqs5xx_uses_polling(const struct iqs5xx_config *config) {
    return !config->rdy_gpio.port && config->poll_interval_ms != 0 && !config->program_firmware;
}

static bool iqs5xx_has_active_state(const struct iqs5xx_data *data) {
    return data->touch_active || data->pending_tap || data->tap_drag_candidate ||
           data->tap_drag_active || data->active_hold || data->buttons_pressed != 0;
}

static void iqs5xx_mark_activity(struct iqs5xx_data *data, uint32_t now) {
    const struct iqs5xx_config *config = data->dev->config;

    data->last_activity_ms = now;

    if (!data->initialized || !iqs5xx_uses_polling(config) || !data->poll_paused) {
        return;
    }

    data->poll_paused = false;
    LOG_INF("IQS5xx polling resumed");
    k_work_reschedule_for_queue(&iqs5xx_workqueue, &data->frame_work, K_NO_WAIT);
}

static bool iqs5xx_should_pause_polling(struct iqs5xx_data *data, uint32_t now) {
    const struct iqs5xx_config *config = data->dev->config;

    if (config->idle_suspend_timeout_ms == 0 || iqs5xx_has_active_state(data)) {
        return false;
    }

    return now - data->last_activity_ms >= config->idle_suspend_timeout_ms;
}

static int iqs5xx_write_config(const struct device *dev) {
    const struct iqs5xx_config *config = dev->config;
    int ret;

    uint8_t event_config = 0;
    if (config->rdy_gpio.port) {
        event_config = IQS5XX_EVENT_MODE | IQS5XX_TP_EVENT | IQS5XX_GESTURE_EVENT;
    } else {
        LOG_INF("RDY GPIO not present; disabling IQS5xx event mode for polling");
    }

    ret = iqs5xx_write_reg8(dev, IQS5XX_SYSTEM_CONFIG_1, event_config);
    if (ret < 0) {
        LOG_ERR("Failed to configure event mode register: %d", ret);
        return ret;
    }

    ret = iqs5xx_write_reg8(dev, IQS5XX_BOTTOM_BETA, config->bottom_beta);
    if (ret < 0) {
        LOG_ERR("Failed to set bottom beta: %d", ret);
        return ret;
    }

    ret = iqs5xx_write_reg8(dev, IQS5XX_STATIONARY_THRESH, config->stationary_threshold);
    if (ret < 0) {
        LOG_ERR("Failed to set bottom stationary threshold: %d", ret);
        return ret;
    }

    // TODO: Expose these through dts bindings.
    // Set filter settings with:
    // - IIR filter enabled
    // - MAV filter enabled
    // - IIR select disabled (dynamic IIR)
    // - ALP count filter enabled
    ret = iqs5xx_write_reg8(dev, IQS5XX_FILTER_SETTINGS,
                            IQS5XX_IIR_FILTER | IQS5XX_MAV_FILTER | IQS5XX_ALP_COUNT_FILTER);
    if (ret < 0) {
        LOG_ERR("Failed to configure filter settings: %d", ret);
        return ret;
    }

    uint8_t single_finger_gestures = 0;
    single_finger_gestures |= config->one_finger_tap ? IQS5XX_SINGLE_TAP : 0;
    single_finger_gestures |= config->press_and_hold ? IQS5XX_PRESS_AND_HOLD : 0;
    // Configure single finger gestures.
    ret = iqs5xx_write_reg8(dev, IQS5XX_SINGLE_FINGER_GESTURES_CONF, single_finger_gestures);
    if (ret < 0) {
        LOG_ERR("Failed to configure single finger gestures: %d", ret);
        return ret;
    }

    // Configure the hold time for the press and hold gesture.
    ret = iqs5xx_write_reg16(dev, IQS5XX_HOLD_TIME, config->press_and_hold_time);
    if (ret < 0) {
        LOG_ERR("Failed to configure the hold time: %d", ret);
        return ret;
    }

    uint8_t two_finger_gestures = 0;
    two_finger_gestures |= config->two_finger_tap ? IQS5XX_TWO_FINGER_TAP : 0;
    two_finger_gestures |= config->scroll ? IQS5XX_SCROLL : 0;
    // Configure multi finger gestures.
    ret = iqs5xx_write_reg8(dev, IQS5XX_MULTI_FINGER_GESTURES_CONF, two_finger_gestures);
    if (ret < 0) {
        LOG_ERR("Failed to configure multi finger gestures: %d", ret);
        return ret;
    }

    // Configure axes.
    uint8_t xy_config = 0;
    xy_config |= config->flip_x ? IQS5XX_FLIP_X : 0;
    xy_config |= config->flip_y ? IQS5XX_FLIP_Y : 0;
    xy_config |= config->switch_xy ? IQS5XX_SWITCH_XY_AXIS : 0;
    ret = iqs5xx_write_reg8(dev, IQS5XX_XY_CONFIG_0, xy_config);
    if (ret < 0) {
        LOG_ERR("Failed to configure axes: %d", ret);
        return ret;
    }

    // Configure system settings.
    ret = iqs5xx_write_reg8(dev, IQS5XX_SYSTEM_CONFIG_0, IQS5XX_SETUP_COMPLETE | IQS5XX_WDT);
    if (ret < 0) {
        LOG_ERR("Failed to configure system: %d", ret);
        return ret;
    }

    return 0;
}

static int iqs5xx_configure(const struct device *dev, bool ack_reset) {
    int ret = 0;

    if (ack_reset) {
        ret = iqs5xx_write_reg8(dev, IQS5XX_SYSTEM_CONTROL_0, IQS5XX_ACK_RESET);
        if (ret < 0) {
            LOG_ERR("Failed to acknowledge IQS5xx reset: %d", ret);
        }
    }
    if (ret == 0) {
        ret = iqs5xx_write_config(dev);
    }

    // Close the window even if a write failed so the next attempt gets a fresh status.
    int end_ret = iqs5xx_end_comm_window(dev);
    if (end_ret < 0) {
        LOG_ERR("Failed to end IQS5xx configuration window: %d", end_ret);
    }
    return ret < 0 ? ret : end_ret;
}

static void iqs5xx_reset_input_state(struct iqs5xx_data *data) {
    iqs5xx_clear_pending_tap(data);
    k_work_cancel_delayable(&data->button_release_work);
    k_work_cancel_delayable(&data->drag_release_work);
    if (data->tap_drag_active || data->active_hold) {
        data->buttons_pressed |= LEFT_BUTTON_BIT;
    }
    iqs5xx_release_buttons(data);
    data->tap_drag_active = false;
    data->active_hold = false;
    data->suppress_next_single_tap = false;
    data->suppress_single_tap_ms = 0;
    data->touch_active = false;
    data->num_fingers = 0;
    memset(data->fingers, 0, sizeof(data->fingers));
    data->scroll_x_acc = 0;
    data->scroll_y_acc = 0;
    iqs5xx_motion_reset(&data->motion);
}

#ifdef CONFIG_FUTABA_CONSOLE
// This queue owns live and all delayed clicks. Keep their binding and release
// timing stable until the previous gesture (including any pending tap) finishes.
static void iqs5xx_refresh_profile(struct iqs5xx_data *data) {
    struct ft_profile p;
    futaba_read_profile(&p);
    struct iqs5xx_config *c = &data->live;
    const uint16_t *v = p.value;
    c->motion.gain_min = c->drag_motion.gain_min = v[FT_LO];
    c->motion.speed_min = c->drag_motion.speed_min = v[FT_KNEE];
    c->motion.speed_max = c->drag_motion.speed_max = v[FT_TOP];
    c->motion.gain_max = v[FT_HI];
    c->motion.curve_strength = v[FT_MIX];
    c->drag_motion.gain_max = v[FT_DRAG];
    if (iqs5xx_has_active_state(data)) {
        return;
    }
    c->tap_drag_timeout_ms = v[FT_TIME];
    c->tap_drag_release_ms = v[FT_RELEASE];
    c->scroll_divisor = v[FT_DIV];
    c->one_finger_tap = v[FT_ONE] != 0;
    c->two_finger_tap = v[FT_TWO] != 0;
    data->tap_button = INPUT_BTN_0 + MAX(1, v[FT_ONE]) - 1;
    data->two_tap_button = INPUT_BTN_0 + MAX(1, v[FT_TWO]) - 1;
    c->tap_drag = v[FT_HOLD] && c->one_finger_tap;
    c->scroll = v[FT_SCROLL];
    c->natural_scroll_x = v[FT_X];
    c->natural_scroll_y = v[FT_Y];
}
#endif

static void iqs5xx_process_frame(struct iqs5xx_data *data) {
    const struct device *dev = data->dev;
    uint8_t touch_data[IQS5XX_DRAG_DATA_SIZE];
    const bool was_dragging = data->tap_drag_active;
    bool read_positions = was_dragging;
#ifdef CONFIG_FUTABA_CONSOLE
    iqs5xx_refresh_profile(data);
    const struct iqs5xx_config *config = &data->live;
    int trace = futaba_trace_mode();
    read_positions |= trace == 2;
    struct ft_sample sample = {0};
#else
    const struct iqs5xx_config *config = dev->config;
#endif
    int ret;

    ret = iqs5xx_read_touch_data(dev, touch_data,
                                 read_positions ? IQS5XX_DRAG_DATA_SIZE : IQS5XX_TOUCH_DATA_SIZE);
#ifdef CONFIG_FUTABA_CONSOLE
    if (data->needs_reconfigure) {
        atomic_inc(&recovery_attempts);
        if (ret < 0) {
            atomic_set(&recovery_error, ret);
        }
    }
#endif
    if (ret < 0) {
        uint32_t now = k_uptime_get_32();
        if (ret != data->last_touch_read_error ||
            now - data->last_touch_read_error_ms >= 1000) {
            LOG_ERR("Failed to read IQS5xx touch data: %d", ret);
            data->last_touch_read_error = ret;
            data->last_touch_read_error_ms = now;
        }
        iqs5xx_schedule_drag_release(data);
        // Closing the window here would discard a frame that was never read.
        return;
    }

    data->last_touch_read_error = 0;

    const uint8_t cycle_ms = touch_data[IQS5XX_FRAME_OFFSET(IQS5XX_PREVIOUS_CYCLE_TIME)];
    const uint8_t gesture_events_0 = touch_data[IQS5XX_FRAME_OFFSET(IQS5XX_GESTURE_EVENTS_0)];
    const uint8_t gesture_events_1 = touch_data[IQS5XX_FRAME_OFFSET(IQS5XX_GESTURE_EVENTS_1)];
    const uint8_t sys_info_0 = touch_data[IQS5XX_FRAME_OFFSET(IQS5XX_SYSTEM_INFO_0)];
    const uint8_t sys_info_1 = touch_data[IQS5XX_FRAME_OFFSET(IQS5XX_SYSTEM_INFO_1)];
    const uint8_t num_fingers = touch_data[IQS5XX_FRAME_OFFSET(IQS5XX_NUM_FINGERS)];
    int16_t rel_x = iqs5xx_be16s(&touch_data[IQS5XX_FRAME_OFFSET(IQS5XX_REL_X)]);
    int16_t rel_y = iqs5xx_be16s(&touch_data[IQS5XX_FRAME_OFFSET(IQS5XX_REL_Y)]);

    // ACK_RESET clears SHOW_RESET even if a later configuration write fails.
    bool reset = (sys_info_0 & IQS5XX_SHOW_RESET) != 0;
    if (reset || data->needs_reconfigure) {
#ifdef CONFIG_FUTABA_CONSOLE
        data->resolution_checked = false;
        futaba_resolution(0, 0);
#endif
        if (!data->needs_reconfigure) {
            LOG_INF("Device reset detected");
            iqs5xx_reset_input_state(data);
            // Allow a full idle interval for recovery. Retries alone must not keep polling awake.
            iqs5xx_mark_activity(data, k_uptime_get_32());
        }
        ret = iqs5xx_configure(dev, reset);
        data->needs_reconfigure = ret < 0;
#ifdef CONFIG_FUTABA_CONSOLE
        atomic_set(&recovery_error, ret);
#endif
        return;
    }

    uint32_t now = k_uptime_get_32();
    bool touch_active = num_fingers > 0;
    bool touch_started = touch_active && !data->touch_active;
    bool touch_ended = !touch_active && data->touch_active;
    // Stationary frames must decay the estimated speed even when TP_MOVEMENT is clear.
    bool pointer_frame = num_fingers == 1;
    if (num_fingers != 1 && !was_dragging) {
        iqs5xx_motion_reset(&data->motion);
    }

    if (was_dragging) {
        struct iqs5xx_finger fingers[IQS5XX_DRAG_FINGERS] = {0};

        if (num_fingers > 1) {
            iqs5xx_read_fingers(&touch_data[IQS5XX_TOUCH_DATA_SIZE], fingers);
            iqs5xx_motion_track_fingers(data->fingers, fingers, &rel_x, &rel_y);
        } else {
            memcpy(data->fingers, fingers, sizeof(fingers));
        }

        // Positions jump while the controller splits or merges touches.
        pointer_frame = touch_active && num_fingers == data->num_fingers;
    }

    bool scroll = config->scroll && !data->tap_drag_active && !data->tap_drag_candidate &&
                  (gesture_events_1 & IQS5XX_SCROLL) != 0;
    if (!scroll) {
        data->scroll_x_acc = 0;
        data->scroll_y_acc = 0;
    }

    bool hold_became_active = (gesture_events_0 & IQS5XX_PRESS_AND_HOLD) && !data->active_hold;
    bool hold_released = !(gesture_events_0 & IQS5XX_PRESS_AND_HOLD) && data->active_hold;
    bool trackpad_activity = touch_active || touch_ended || scroll ||
                             gesture_events_0 != 0 || gesture_events_1 != 0 ||
                             hold_became_active || hold_released;

    if (trackpad_activity) {
        iqs5xx_mark_activity(data, now);
    }

    if (touch_started && num_fingers == 1 && iqs5xx_tap_drag_timeout_active(config, data, now)) {
        LOG_DBG("IQS5xx tap drag candidate");
        k_work_cancel_delayable(&data->tap_click_work);
        data->tap_drag_candidate = true;
        data->tap_drag_x_acc = 0;
        data->tap_drag_y_acc = 0;
    }

    if (data->tap_drag_candidate && pointer_frame) {
        data->tap_drag_x_acc += rel_x;
        data->tap_drag_y_acc += rel_y;
    }

    if (data->tap_drag_candidate &&
        abs(data->tap_drag_x_acc) + abs(data->tap_drag_y_acc) >= config->stationary_threshold) {
        LOG_DBG("IQS5xx tap drag started");
        // Press before replaying the held-back motion so the drag starts where the finger landed.
        rel_x = data->tap_drag_x_acc;
        rel_y = data->tap_drag_y_acc;
        iqs5xx_clear_pending_tap(data);
        k_work_cancel_delayable(&data->button_release_work);
        iqs5xx_release_buttons(data);
        input_report_key(dev, LEFT_BUTTON_CODE, 1, true, K_FOREVER);
        data->tap_drag_active = true;
        memset(data->fingers, 0, sizeof(data->fingers));
    } else if (data->tap_drag_candidate) {
        pointer_frame = false;
    }

    if (touch_active) {
        k_work_cancel_delayable(&data->drag_release_work);
    } else {
        iqs5xx_schedule_drag_release(data);
    }

    if (data->suppress_next_single_tap &&
        now - data->suppress_single_tap_ms > IQS5XX_TAP_DRAG_SUPPRESS_MS) {
        data->suppress_next_single_tap = false;
    }

    if (data->suppress_next_single_tap && (gesture_events_0 & IQS5XX_SINGLE_TAP)) {
        LOG_DBG("IQS5xx suppressed tap after drag");
        data->suppress_next_single_tap = false;
    } else if (touch_ended && data->tap_drag_candidate &&
               !(gesture_events_0 & IQS5XX_SINGLE_TAP)) {
        data->tap_drag_candidate = false;
        k_work_schedule_for_queue(&iqs5xx_workqueue, &data->tap_click_work,
                                  K_MSEC(IQS5XX_TAP_DRAG_SUPPRESS_MS));
    } else if (!data->tap_drag_active && hold_became_active) {
        LOG_INF("Hold became active");
        input_report_key(dev, LEFT_BUTTON_CODE, 1, true, K_FOREVER);
        data->active_hold = true;
    } else if (!data->tap_drag_active && hold_released) {
        LOG_INF("Hold became inactive");
        input_report_key(dev, LEFT_BUTTON_CODE, 0, true, K_FOREVER);
        data->active_hold = false;
    } else if (!data->tap_drag_active && config->one_finger_tap &&
               (gesture_events_0 & IQS5XX_SINGLE_TAP)) {
        LOG_DBG("IQS5xx one-finger tap");
        if (config->tap_drag) {
            if (data->pending_tap) {
                iqs5xx_clear_pending_tap(data);
                iqs5xx_report_double_click(data, iqs5xx_tap_button(data, false));
            } else {
                data->pending_tap = true;
                data->tap_drag_candidate = false;
                data->last_tap_ms = now;
                k_work_schedule_for_queue(&iqs5xx_workqueue, &data->tap_click_work,
                                          K_MSEC(config->tap_drag_timeout_ms));
            }
        } else {
            iqs5xx_report_click(data, iqs5xx_tap_button(data, false));
        }
    } else if (!data->tap_drag_active && config->two_finger_tap &&
               (gesture_events_1 & IQS5XX_TWO_FINGER_TAP)) {
        LOG_DBG("IQS5xx two-finger tap");
        iqs5xx_clear_pending_tap(data);
        iqs5xx_report_click(data, iqs5xx_tap_button(data, true));
    }

    if (scroll) {
        LOG_DBG("IQS5xx scroll fingers=%u rel=(%d,%d)", num_fingers, rel_x, rel_y);
        (void)iqs5xx_report_scroll(config, data, rel_x, rel_y);
    } else if (pointer_frame) {
        const bool dragging = data->tap_drag_active ||
                              (zmk_hid_get_mouse_report()->body.buttons & LEFT_BUTTON_BIT) != 0;

        // The device reports the previous cycle, which can still reflect idle mode at touch-down.
        // Use it only to seed timing. Subsequent samples use elapsed host time, including stalls.
        const bool rr_missed = (sys_info_1 & IQS5XX_RR_MISSED) != 0;
        const bool valid_cycle = !rr_missed && cycle_ms >= IQS5XX_MOTION_MIN_DT_MS &&
                                 cycle_ms < IQS5XX_MOTION_MAX_DT_MS;
        const uint16_t first_dt_ms = valid_cycle ? cycle_ms : config->touch_poll_interval_ms;
        const uint32_t host_ms = data->motion.active ? now - data->motion.last_ms : 0;
        const int16_t raw_x = rel_x, raw_y = rel_y;
        const uint32_t dt_ms = iqs5xx_motion_apply(dragging ? &config->drag_motion : &config->motion,
                                                   &data->motion, now, first_dt_ms, &rel_x, &rel_y);
#ifdef CONFIG_FUTABA_CONSOLE
        sample.dx = raw_x;
        sample.dy = raw_y;
        sample.out_x = rel_x;
        sample.out_y = rel_y;
        sample.dt = dt_ms;
        sample.speed = data->motion.speed;
#endif
        if (raw_x != 0 || raw_y != 0 || touch_started || rr_missed) {
            LOG_DBG("IQS5xx move rel=(%d,%d) raw=(%d,%d) host_ms=%u cycle_ms=%u "
                    "rr_missed=%u dt_ms=%u speed=%d",
                    rel_x, rel_y, raw_x, raw_y, host_ms, cycle_ms, rr_missed, dt_ms, data->motion.speed);
        }
        if (rel_x != 0 || rel_y != 0) {
            input_report_rel(dev, INPUT_REL_X, rel_x, false, K_FOREVER);
            input_report_rel(dev, INPUT_REL_Y, rel_y, true, K_FOREVER);
        }
    }

    data->touch_active = touch_active;
    data->num_fingers = num_fingers;

#ifdef CONFIG_FUTABA_CONSOLE
    // IQS5xx X_RES and Y_RES are adjacent big-endian words. Probe only on
    // entering absolute monitoring. A failed probe must not slow every frame.
    if (trace != 2) {
        data->resolution_checked = false;
    } else if (!data->resolution_checked) {
        uint8_t size[4];
        data->resolution_checked = true;
        if (!iqs5xx_read_block(dev, 0x066E, size, sizeof(size))) {
            futaba_resolution(iqs5xx_be16s(size), iqs5xx_be16s(size + 2));
        }
    }
#endif

    // End communication window. An open window would return the same frame again, so retry once.
    if (iqs5xx_end_comm_window(dev) < 0) {
        k_usleep(IQS5XX_I2C_RETRY_DELAY_US);
        (void)iqs5xx_end_comm_window(dev);
    }
#ifdef CONFIG_FUTABA_CONSOLE
    if (trace) {
        sample.ms = now;
        sample.cycle = cycle_ms;
        sample.fingers = num_fingers;
        sample.flags = (sys_info_1 & IQS5XX_RR_MISSED) != 0;
        if (trace == 2 && num_fingers) {
            struct iqs5xx_finger fingers[2];
            iqs5xx_read_fingers(&touch_data[IQS5XX_TOUCH_DATA_SIZE], fingers);
            for (int i = 0; i < 2; i++) {
                if (fingers[i].valid) {
                    sample.flags |= BIT(i + 1);
                    sample.x[i] = fingers[i].x;
                    sample.y[i] = fingers[i].y;
                }
            }
        }
        futaba_sample(trace, &sample);
    }
#endif
}

static void iqs5xx_activity_work_handler(struct k_work *work) {
    iqs5xx_mark_activity(CONTAINER_OF(work, struct iqs5xx_data, activity_work), k_uptime_get_32());
}

static void iqs5xx_frame_work_handler(struct k_work *work) {
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct iqs5xx_data *data = CONTAINER_OF(dwork, struct iqs5xx_data, frame_work);
    const struct iqs5xx_config *config = data->dev->config;
    bool polling = iqs5xx_uses_polling(config);

    if (polling && iqs5xx_should_pause_polling(data, k_uptime_get_32())) {
        data->poll_paused = true;
        LOG_INF("IQS5xx polling paused after %u ms idle", config->idle_suspend_timeout_ms);
        return;
    }

    iqs5xx_process_frame(data);
    if (data->needs_reconfigure) {
        // Retry even in interrupt mode, where another RDY edge is not guaranteed.
        k_work_schedule_for_queue(&iqs5xx_workqueue, dwork, K_MSEC(IQS5XX_RECONFIGURE_RETRY_MS));
    } else if (polling) {
        k_work_schedule_for_queue(&iqs5xx_workqueue, dwork,
                                  K_MSEC(data->touch_active ? config->touch_poll_interval_ms
                                                            : config->poll_interval_ms));
    }
}

static void iqs5xx_rdy_handler(const struct device *port, struct gpio_callback *cb,
                               gpio_port_pins_t pins) {
    ARG_UNUSED(port);
    ARG_UNUSED(pins);

    struct iqs5xx_data *data = CONTAINER_OF(cb, struct iqs5xx_data, rdy_cb);

    k_work_schedule_for_queue(&iqs5xx_workqueue, &data->frame_work, K_NO_WAIT);
}

static int iqs5xx_activity_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    const struct zmk_activity_state_changed *activity_ev = as_zmk_activity_state_changed(eh);
    struct iqs5xx_data *data = iqs5xx_polling_data;

    if (data == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (activity_ev != NULL) {
        if (activity_ev->state == ZMK_ACTIVITY_ACTIVE) {
            k_work_submit_to_queue(&iqs5xx_workqueue, &data->activity_work);
        }
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    k_work_submit_to_queue(&iqs5xx_workqueue, &data->activity_work);

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(iqs5xx_activity, iqs5xx_activity_listener);
ZMK_SUBSCRIPTION(iqs5xx_activity, zmk_activity_state_changed);
ZMK_SUBSCRIPTION(iqs5xx_activity, zmk_position_state_changed);

static int iqs5xx_wait_for_app_address(const struct device *dev, uint8_t *version, size_t len) {
    const struct iqs5xx_config *config = dev->config;
    uint16_t interval_ms = config->startup_probe_interval_ms;
    uint16_t timeout_ms = config->startup_probe_timeout_ms;
    int ret = -ETIMEDOUT;

    if (interval_ms == 0) {
        interval_ms = 250;
    }

    for (uint16_t elapsed = 0; elapsed <= timeout_ms; elapsed += interval_ms) {
        ret = iqs5xx_read_block(dev, IQS5XX_PRODUCT_NUMBER, version, len);
        if (ret == 0) {
            return 0;
        }

        if (elapsed == 0 || ((elapsed % 1000) == 0)) {
            LOG_WRN("IQS5xx app address 0x%02x probe failed at %u ms: %d", config->i2c.addr,
                    elapsed, ret);
        }

        k_msleep(interval_ms);
    }

    return ret < 0 ? ret : -ETIMEDOUT;
}

static int iqs5xx_exit_bootloader_if_present(const struct device *dev) {
    const struct iqs5xx_config *config = dev->config;
    uint16_t bl_addr = config->i2c.addr ^ IQS5XX_BL_ADDR_XOR;
    uint8_t bl_version[2];
    int ret;

    ret = iqs5xx_bl_read_cmd(config, bl_addr, IQS5XX_BL_CMD_VERSION, bl_version, sizeof(bl_version));
    if (ret < 0) {
        return ret;
    }

    LOG_WRN("IQS5xx responded at bootloader address 0x%02x version %u.%u; exiting bootloader",
            bl_addr, bl_version[0], bl_version[1]);

    ret = iqs5xx_bl_write_cmd(config, bl_addr, IQS5XX_BL_CMD_EXIT, 0);
    if (ret < 0) {
        LOG_ERR("Failed to exit IQS5xx bootloader at 0x%02x: %d", bl_addr, ret);
        return ret;
    }

    k_msleep(250);
    return 0;
}

static int iqs5xx_setup_device(const struct device *dev) {
    const struct iqs5xx_config *config = dev->config;
    uint8_t version[6];
    int ret;

    ret = iqs5xx_wait_for_app_address(dev, version, sizeof(version));
    if (ret < 0) {
        if (iqs5xx_exit_bootloader_if_present(dev) == 0) {
            ret = iqs5xx_wait_for_app_address(dev, version, sizeof(version));
            if (ret == 0) {
                goto app_ready;
            }
        }

        LOG_ERR("IQS5xx app address 0x%02x did not respond within %u ms: %d", config->i2c.addr,
                config->startup_probe_timeout_ms, ret);
#ifdef CONFIG_FUTABA_CONSOLE
        atomic_set(&startup_probe_error, ret);
#endif
        return ret;
    }

app_ready:
    LOG_INF("IQS5xx product %u project %u version %u.%u",
            (uint16_t)((version[0] << 8) | version[1]),
            (uint16_t)((version[2] << 8) | version[3]), version[4], version[5]);

    ret = iqs5xx_configure(dev, false);
#ifdef CONFIG_FUTABA_CONSOLE
    atomic_set(&startup_config_error, ret);
#endif
    return ret;
}

static int iqs5xx_init(const struct device *dev) {
    const struct iqs5xx_config *config = dev->config;
    struct iqs5xx_data *data = dev->data;
    int ret;

#ifdef CONFIG_FUTABA_CONSOLE
    data->live = *config;
    futaba_defaults(config);
#endif

    if (!i2c_is_ready_dt(&config->i2c)) {
        LOG_ERR("I2C device not ready");
        return -ENODEV;
    }

    data->dev = dev;
    data->last_activity_ms = k_uptime_get_32();
    data->poll_paused = false;
    k_work_init(&data->activity_work, iqs5xx_activity_work_handler);
    k_work_init_delayable(&data->frame_work, iqs5xx_frame_work_handler);
    k_work_init_delayable(&data->button_release_work, iqs5xx_button_release_work_handler);
    k_work_init_delayable(&data->tap_click_work, iqs5xx_tap_click_work_handler);
    k_work_init_delayable(&data->drag_release_work, iqs5xx_drag_release_work_handler);
    k_work_init_delayable(&data->firmware_program_work, iqs5xx_firmware_program_work_handler);

    // Configure reset GPIO if available.
    if (config->reset_gpio.port) {
        if (!gpio_is_ready_dt(&config->reset_gpio)) {
            LOG_ERR("Reset GPIO not ready");
            return -ENODEV;
        }

        ret = gpio_pin_configure_dt(&config->reset_gpio, GPIO_OUTPUT_ACTIVE);
        if (ret < 0) {
            LOG_ERR("Failed to configure reset GPIO: %d", ret);
            return ret;
        }

        // Reset the device.
        gpio_pin_set_dt(&config->reset_gpio, 1);
        k_msleep(1);
        gpio_pin_set_dt(&config->reset_gpio, 0);
        k_msleep(10);
    }

    if (config->program_firmware) {
        LOG_INF("GR-Trackpad65 writer enabled; programming starts in %u ms",
                config->firmware_program_delay_ms);
        k_work_schedule(&data->firmware_program_work, K_MSEC(config->firmware_program_delay_ms));
        return 0;
    }

    if (config->rdy_gpio.port) {
        if (!gpio_is_ready_dt(&config->rdy_gpio)) {
            LOG_ERR("RDY GPIO not ready");
            return -ENODEV;
        }

        ret = gpio_pin_configure_dt(&config->rdy_gpio, GPIO_INPUT);
        if (ret < 0) {
            LOG_ERR("Failed to configure RDY GPIO: %d", ret);
            return ret;
        }

        gpio_init_callback(&data->rdy_cb, iqs5xx_rdy_handler, BIT(config->rdy_gpio.pin));
        ret = gpio_add_callback(config->rdy_gpio.port, &data->rdy_cb);
        if (ret < 0) {
            LOG_ERR("Failed to add RDY callback: %d", ret);
            return ret;
        }

        ret = gpio_pin_interrupt_configure_dt(&config->rdy_gpio, GPIO_INT_EDGE_RISING);
        if (ret < 0) {
            LOG_ERR("Failed to configure RDY interrupt: %d", ret);
            return ret;
        }
    } else {
        if (config->poll_interval_ms == 0) {
            LOG_ERR("Polling mode requires a non-zero poll interval");
            return -EINVAL;
        }

        LOG_INF("RDY GPIO not present, using polling mode (%u ms)", config->poll_interval_ms);
    }

    // Wait for the IQS5xx to leave reset/internal startup before probing app address.
    k_msleep(config->startup_delay_ms);

    // Setup device configuration.
    ret = iqs5xx_setup_device(dev);
    if (ret < 0) {
        if (!IS_ENABLED(CONFIG_FUTABA_CONSOLE) || !iqs5xx_uses_polling(config)) {
            LOG_ERR("Failed to setup device: %d", ret);
            return ret;
        }

        // A warm MCU reboot need not reset the separately powered IQS550.
        // Keep the polling worker alive. Its normal reset path waits for a
        // valid I2C read, acknowledges SHOW_RESET if set, and retries the
        // full configuration before allowing any input through.
        data->needs_reconfigure = true;
        LOG_WRN("IQS5xx setup deferred to polling worker: %d", ret);
    }

    data->initialized = true;

    if (!config->rdy_gpio.port) {
        iqs5xx_polling_data = data;
        k_work_schedule_for_queue(&iqs5xx_workqueue, &data->frame_work,
                                  K_MSEC(config->poll_interval_ms));
    }

    if (!data->needs_reconfigure) {
        LOG_INF("IQS5xx trackpad initialized");
    }

    return 0;
}

#define IQS5XX_INIT(n)                                                                                \
    BUILD_ASSERT((uint32_t)DT_INST_PROP(n, pointer_curve_strength) <= 100U,                            \
                 "pointer-curve-strength must be in [0, 100]");                                       \
    static struct iqs5xx_data iqs5xx_data_##n;                                                        \
    static const struct iqs5xx_config iqs5xx_config_##n = {                                           \
        .i2c = I2C_DT_SPEC_INST_GET(n),                                                               \
        .rdy_gpio = GPIO_DT_SPEC_INST_GET_OR(n, rdy_gpios, {0}),                                     \
        .reset_gpio = GPIO_DT_SPEC_INST_GET_OR(n, reset_gpios, {0}),                                 \
        .one_finger_tap = DT_INST_PROP(n, one_finger_tap),                                            \
        .press_and_hold = DT_INST_PROP(n, press_and_hold),                                            \
        .two_finger_tap = DT_INST_PROP(n, two_finger_tap),                                            \
        .tap_drag = DT_INST_PROP(n, tap_drag),                                                        \
        .scroll = DT_INST_PROP(n, scroll),                                                            \
        .natural_scroll_x = DT_INST_PROP(n, natural_scroll_x),                                        \
        .natural_scroll_y = DT_INST_PROP(n, natural_scroll_y),                                        \
        .press_and_hold_time = DT_INST_PROP_OR(n, press_and_hold_time, 250),                         \
        .tap_drag_timeout_ms = DT_INST_PROP_OR(n, tap_drag_timeout_ms, 300),                         \
        .tap_drag_release_ms = DT_INST_PROP(n, tap_drag_release_ms),                                  \
        .switch_xy = DT_INST_PROP(n, switch_xy),                                                      \
        .flip_x = DT_INST_PROP(n, flip_x),                                                            \
        .flip_y = DT_INST_PROP(n, flip_y),                                                            \
        .bottom_beta = DT_INST_PROP_OR(n, bottom_beta, 5),                                            \
        .stationary_threshold = DT_INST_PROP_OR(n, stationary_threshold, 5),                         \
        .startup_delay_ms = DT_INST_PROP_OR(n, startup_delay_ms, 500),                               \
        .startup_probe_timeout_ms = DT_INST_PROP_OR(n, startup_probe_timeout_ms, 2000),              \
        .startup_probe_interval_ms = DT_INST_PROP_OR(n, startup_probe_interval_ms, 250),             \
        .poll_interval_ms = DT_INST_PROP_OR(n, poll_interval_ms, 12),                                \
        .touch_poll_interval_ms = DT_INST_PROP_OR(n, touch_poll_interval_ms,                          \
                                                  DT_INST_PROP(n, poll_interval_ms)),                 \
        .idle_suspend_timeout_ms = DT_INST_PROP_OR(n, idle_suspend_timeout_ms, 300000),              \
        .scroll_divisor = DT_INST_PROP_OR(n, scroll_divisor, 24),                                    \
        .motion = {                                                                                   \
            .gain_min = DT_INST_PROP(n, pointer_gain_min),                                            \
            .gain_max = DT_INST_PROP(n, pointer_gain_max),                                            \
            .curve_strength = DT_INST_PROP(n, pointer_curve_strength),                                \
            .speed_min = DT_INST_PROP(n, pointer_speed_min),                                          \
            .speed_max = DT_INST_PROP(n, pointer_speed_max),                                          \
            .divisor = DT_INST_PROP_OR(n, movement_divisor, 1),                                       \
        },                                                                                            \
        .drag_motion = {                                                                              \
            .gain_min = DT_INST_PROP(n, pointer_gain_min),                                            \
            .gain_max = DT_INST_PROP_OR(n, pointer_drag_gain_max,                                     \
                                        DT_INST_PROP(n, pointer_gain_max)),                           \
            .curve_strength = 0,                                                                      \
            .speed_min = DT_INST_PROP(n, pointer_speed_min),                                          \
            .speed_max = DT_INST_PROP(n, pointer_speed_max),                                          \
            .divisor = DT_INST_PROP_OR(n, movement_divisor, 1),                                       \
        },                                                                                            \
        .program_firmware = DT_INST_PROP(n, program_firmware),                                       \
        .force_firmware_update = DT_INST_PROP(n, force_firmware_update),                             \
        .firmware_program_delay_ms = DT_INST_PROP_OR(n, firmware_program_delay_ms, 5000),             \
        .bootloader_poll_timeout_ms = DT_INST_PROP_OR(n, bootloader_poll_timeout_ms, 1000),           \
        .bootloader_poll_interval_ms = DT_INST_PROP_OR(n, bootloader_poll_interval_ms, 100),          \
    };                                                                                                \
    DEVICE_DT_INST_DEFINE(n, iqs5xx_init, NULL, &iqs5xx_data_##n, &iqs5xx_config_##n, POST_KERNEL,  \
                          CONFIG_INPUT_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(IQS5XX_INIT)
