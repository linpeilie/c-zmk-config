/* SPDX-License-Identifier: MIT */
// USB is only a transport. The keyboard owns both the live and durable profiles.
#define DT_DRV_COMPAT zmk_behavior_futaba_preset

#include <zephyr/drivers/uart.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/sys/printk.h>
#include <drivers/behavior.h>
#include <zmk/battery.h>
#include <zmk/behavior.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>

#include "iqs5xx.h"
#include "futaba_console.h"

static struct ft_state profiles;
static struct ft_profile factory;
static struct k_spinlock lock;
static atomic_t counts[FT_KEYS];
static K_SEM_DEFINE(loaded, 0, 1);

// Only the Settings loader and, once it has finished, the control thread
// access this buffer. Keeping it off the main thread's small startup stack
// also lets the input queue keep running throughout a flash write.
static struct {
    struct ft_bank bank;
    uint32_t crc;
} record;

BUILD_ASSERT(sizeof(record) == 276);
BUILD_ASSERT(ZMK_BLE_PROFILE_COUNT == 5);

void futaba_defaults(const struct iqs5xx_config *c) {
    factory = (struct ft_profile){
        .value = {c->motion.gain_min, c->motion.gain_max, c->motion.speed_min,
                  c->motion.speed_max, c->motion.curve_strength, c->drag_motion.gain_max,
                  c->tap_drag_timeout_ms, c->tap_drag_release_ms, c->scroll_divisor,
                  c->one_finger_tap, c->two_finger_tap ? 2 : 0, c->tap_drag, c->scroll,
                  c->natural_scroll_x, c->natural_scroll_y},
        .name = "Futaba",
    };
    for (int i = 0; i < FT_SLOTS; i++) {
        record.bank.slot[i] = factory;
        snprintk(record.bank.slot[i].name, FT_NAME_BYTES, "Futaba %d", i + 1);
    }
    ft_load(&profiles, &record.bank);
}

static int load_bank(const char *name, size_t len, settings_read_cb read_cb, void *arg) {
    if (strcmp(name, "v1")) {
        return -ENOENT;
    }
    if (len != sizeof(record) || read_cb(arg, &record, len) != len ||
        record.crc != crc32_ieee((const uint8_t *)&record.bank, sizeof(record.bank)) ||
        record.bank.boot >= FT_SLOTS) {
        return -EINVAL;
    }
    for (int i = 0; i < FT_SLOTS; i++) {
        if (!ft_valid(&record.bank.slot[i])) {
            return -EINVAL;
        }
    }
    k_spinlock_key_t key = k_spin_lock(&lock);
    ft_load(&profiles, &record.bank);
    k_spin_unlock(&lock, key);
    return 0;
}

static int settings_ready(void) {
    k_sem_give(&loaded);
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(futaba, "futaba", NULL, load_bank, settings_ready, NULL);

void futaba_read_profile(struct ft_profile *p) {
    k_spinlock_key_t key = k_spin_lock(&lock);
    *p = profiles.draft[profiles.active];
    k_spin_unlock(&lock, key);
}

static int preset_pressed(struct zmk_behavior_binding *binding,
                          struct zmk_behavior_binding_event event) {
    k_spinlock_key_t key = k_spin_lock(&lock);
    ft_select(&profiles, binding->param1 - 1);
    k_spin_unlock(&lock, key);
    return ZMK_BEHAVIOR_OPAQUE;
}

static int preset_released(struct zmk_behavior_binding *binding,
                           struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api preset_api = {
    .binding_pressed = preset_pressed,
    .binding_released = preset_released,
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
                        &preset_api);

static int count_press(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    if (ev && ev->state && ev->position < FT_KEYS) {
        atomic_inc(&counts[ev->position]);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(futaba_heat, count_press);
ZMK_SUBSCRIPTION(futaba_heat, zmk_position_state_changed);

// A short renewable lease bounds the extra I2C traffic after a browser crash.
// The input path never waits for USB or formats a message.
#define FT_BATCH 12
K_MSGQ_DEFINE(samples, sizeof(struct ft_sample), FT_BATCH, 4);
static atomic_t mode, deadline, dropped;
static atomic_t resolution;

void futaba_resolution(uint16_t x, uint16_t y) {
    atomic_set(&resolution, ((uint32_t)x << 16) | y);
}

int futaba_trace_mode(void) {
    int current = atomic_get(&mode);
    if (current && (int32_t)(k_uptime_get_32() - (uint32_t)atomic_get(&deadline)) >= 0) {
        atomic_cas(&mode, current, 0);
        return 0;
    }
    return current;
}

void futaba_sample(int requested, const struct ft_sample *sample) {
    if (requested == atomic_get(&mode) && k_msgq_put(&samples, sample, K_NO_WAIT)) {
        atomic_inc(&dropped);
    }
}

#define FT_LINE 160
#define FT_RESPONSE 1536
static char reply[FT_RESPONSE];
static size_t used;

static void append(const char *fmt, ...) {
    if (used >= sizeof(reply)) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    int n = vsnprintk(reply + used, sizeof(reply) - used, fmt, args);
    va_end(args);
    used = n < 0 ? sizeof(reply) : used + n;
}

static void trace_read(int requested) {
    if (requested != futaba_trace_mode() || !requested) {
        atomic_set(&mode, 0);
        k_msgq_purge(&samples);
        atomic_set(&dropped, 0);
    }
    atomic_set(&deadline, k_uptime_get_32() + 800);
    atomic_set(&mode, requested);
    uint32_t size = atomic_get(&resolution);
    append(" %u %u %u", (uint32_t)atomic_get(&dropped), size >> 16, size & 0xffff);
    struct ft_sample p;
    for (int i = 0; requested && i < FT_BATCH && !k_msgq_get(&samples, &p, K_NO_WAIT); i++) {
        append(" %u %d %d %d %d %d %u %u %u %u %d %d %d %d",
               p.ms, p.dx, p.dy, p.out_x, p.out_y, p.speed, p.dt, p.cycle, p.fingers,
               p.flags, p.x[0], p.y[0], p.x[1], p.y[1]);
    }
}

static void status_read(void) {
    static uint64_t prev_busy, prev_ticks;
    k_thread_runtime_stats_t stats;
    int busy = -1;
    if (!k_thread_runtime_stats_all_get(&stats)) {
        uint64_t ticks = stats.execution_cycles - prev_ticks;
        if (prev_ticks && ticks) {
            busy = MIN(1000U, (stats.total_cycles - prev_busy) * 1000 / ticks);
        }
        prev_busy = stats.total_cycles;
        prev_ticks = stats.execution_cycles;
    }
    append(" %u %d %d %d %d %d", k_uptime_get_32(), busy, futaba_stack_remaining(),
           zmk_battery_state_of_charge(), zmk_endpoints_selected().transport == ZMK_TRANSPORT_USB,
           zmk_ble_active_profile_index());
    for (int i = 0; i < ZMK_BLE_PROFILE_COUNT; i++) {
        append(" %d", zmk_ble_profile_is_connected(i) ? 2 : zmk_ble_profile_is_open(i) ? 0 : 1);
    }
}

static void write_profile(const struct ft_profile *p) {
    char hex[FT_NAME_BYTES * 2 + 1];
    size_t len = 0;
    while (len < FT_NAME_BYTES && p->name[len]) {
        len++;
    }
    bin2hex((const uint8_t *)p->name, len, hex, sizeof(hex));
    append(" %s", hex);
    for (int i = 0; i < FT_FIELDS; i++) {
        append(" %u", p->value[i]);
    }
}

static bool parse_profile(char **args, struct ft_profile *p) {
    size_t n = strlen(args[0]);
    if (n % 2 || n > 2 * FT_NAME_BYTES ||
        hex2bin(args[0], n, (uint8_t *)p->name, FT_NAME_BYTES) != n / 2 ||
        memchr(p->name, 0, n / 2)) {
        return false;
    }
    for (int i = 0; i < FT_FIELDS; i++) {
        uint32_t v;
        if (!ft_number(args[i + 1], &v) || v > UINT16_MAX) {
            return false;
        }
        p->value[i] = v;
    }
    return ft_valid(p);
}

// The worker serializes all host commands. A physical shortcut can still
// change the active slot while a save is pending. Never undo that change.
static const char *modify(const char *op, int argc, char **args) {
    uint32_t slot, rev, target = 0;
    struct ft_profile candidate = {0};
    bool change = !strcmp(op, "SET");
    bool select = !strcmp(op, "USE");
    if (argc < 2 || !ft_number(args[0], &slot) || !ft_number(args[1], &rev)) {
        return "ARGS";
    }
    if (change) {
        if (argc != 3 + FT_FIELDS || !parse_profile(args + 2, &candidate)) {
            return "RANGE";
        }
    } else if (select) {
        if (argc != 3 || !ft_number(args[2], &target) || target >= FT_SLOTS) {
            return "RANGE";
        }
    } else if (argc != 2 || strcmp(op, "SAVE")) {
        return "COMMAND";
    }

    k_spinlock_key_t key = k_spin_lock(&lock);
    if (!ft_matches(&profiles, slot, rev)) {
        k_spin_unlock(&lock, key);
        return "STALE";
    }
    if (change) {
        profiles.draft[slot] = candidate;
        profiles.revision++;
    } else if (select) {
        ft_select(&profiles, target);
    } else {
        ft_prepare_save(&profiles, &record.bank);
        k_spin_unlock(&lock, key);
        record.crc = crc32_ieee((const uint8_t *)&record.bank, sizeof(record.bank));
        if (settings_save_one("futaba/v1", &record, sizeof(record))) {
            return "FLASH";
        }
        key = k_spin_lock(&lock);
        profiles.saved = record.bank;
        profiles.revision++;
    }
    k_spin_unlock(&lock, key);
    return NULL;
}

// FT1 id verb ...\n  ->  FT1 id OK active revision ...\n | FT1 id ERR reason\n
// All indexes on the wire are zero based. Reject extra tokens before writing.
static void dispatch(char *line) {
    char *words[3 + 3 + FT_FIELDS];
    int n = 0;
    uint32_t id, request = 0;
    used = 0;
    for (char *s = line; s && *s;) {
        if (n >= ARRAY_SIZE(words) || *s == ' ') {
            return;
        }
        words[n++] = s;
        s = strchr(s, ' ');
        if (s) {
            *s++ = 0;
        }
    }
    if (n < 3 || strcmp(words[0], "FT1") || !ft_number(words[1], &id)) {
        return;
    }
    const char *op = words[2];
    bool get = !strcmp(op, "GET");
    bool info = !strcmp(op, "INFO");
    bool pad = !strcmp(op, "PAD");
    bool heat = !strcmp(op, "HEAT");
    bool trace = !strcmp(op, "TRACE");
    const char *error = NULL;
    if (get || info || heat || pad) {
        if (n != 3) {
            error = "ARGS";
        }
    } else if (trace) {
        if (n != 4 || !ft_number(words[3], &request) || request > 2) {
            error = "ARGS";
        }
    } else {
        error = modify(op, n - 3, words + 3);
    }
    if (error) {
        append("FT1 %u ERR %s\n", id, error);
        return;
    }
    k_spinlock_key_t key = k_spin_lock(&lock);
    unsigned slot = profiles.active;
    uint32_t revision = profiles.revision;
    k_spin_unlock(&lock, key);
    append("FT1 %u OK %u %u", id, slot, revision);
    if (get) {
        // After boot only this worker can change the bank and drafts.
        append(" futabadev %u %u %u %u", profiles.saved.boot, FT_SLOTS, FT_KEYS, FT_FIELDS);
        for (int i = 0; i < FT_FIELDS; i++) {
            append(" %u %u %u", ft_ranges[i].min, ft_ranges[i].max, ft_ranges[i].step);
        }
        write_profile(&factory);
        for (int i = 0; i < FT_SLOTS; i++) {
            write_profile(&profiles.draft[i]);
            write_profile(&profiles.saved.slot[i]);
        }
    } else if (info) {
        status_read();
    } else if (pad) {
        int status[4];
        futaba_pad_status(status);
        append(" %d %d %d %d", status[0], status[1], status[2], status[3]);
    } else if (trace) {
        trace_read(request);
    } else if (heat) {
        for (int i = 0; i < FT_KEYS; i++) {
            append(" %u", (uint32_t)atomic_get(&counts[i]));
        }
    }
    append("\n");
    if (used >= sizeof(reply)) {
        used = 0;
        append("FT1 %u ERR SIZE\n", id);
    }
}

// Bounded CDC transport. Only complete printable ASCII lines enter the worker.
// One request at a time. A host flooding the port may lose whole frames.
K_MSGQ_DEFINE(requests, FT_LINE, 3, 4);
RING_BUF_DECLARE(tx, 2048);

static void receive_byte(uint8_t byte) {
    static char line[FT_LINE];
    static size_t len;
    if (byte == '\n') {
        if (len && len < sizeof(line)) {
            line[len] = 0;
            k_msgq_put(&requests, line, K_NO_WAIT);
        }
        len = 0;
    } else if (byte < 32 || byte > 126 || len >= sizeof(line) - 1) {
        len = sizeof(line);
    } else {
        line[len++] = byte;
    }
}

static void cdc_irq(const struct device *uart, void *user_data) {
    while (uart_irq_update(uart) && uart_irq_is_pending(uart)) {
        if (uart_irq_rx_ready(uart)) {
            uint8_t buf[64];
            int size = uart_fifo_read(uart, buf, sizeof(buf));
            for (int i = 0; i < size; i++) {
                receive_byte(buf[i]);
            }
        }
        if (uart_irq_tx_ready(uart)) {
            uint8_t *ptr;
            unsigned n = ring_buf_get_claim(&tx, &ptr, FT_RESPONSE);
            if (n) {
                int done = uart_fifo_fill(uart, ptr, n);
                ring_buf_get_finish(&tx, MAX(done, 0));
                if (done <= 0) {
                    break;
                }
            } else {
                uart_irq_tx_disable(uart);
            }
        }
    }
}

static void console_thread(void *a, void *b, void *c) {
    const struct device *uart = DEVICE_DT_GET(DT_NODELABEL(futaba_uart));
    char line[FT_LINE];
    k_sem_take(&loaded, K_FOREVER);
    if (!device_is_ready(uart) || uart_irq_callback_user_data_set(uart, cdc_irq, NULL)) {
        return;
    }
    uart_irq_rx_enable(uart);
    while (true) {
        k_msgq_get(&requests, line, K_FOREVER);
        dispatch(line);
        if (used && ring_buf_space_get(&tx) >= used) {
            ring_buf_put(&tx, (uint8_t *)reply, used);
            uart_irq_tx_enable(uart);
        }
    }
}

K_THREAD_DEFINE(futaba_control, 3072, console_thread, NULL, NULL, NULL, 8, 0, 0);
