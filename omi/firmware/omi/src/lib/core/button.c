#include "button.h"

#include <string.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/services/bas.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/poweroff.h>

#include "haptic.h"
#include "imu.h"
#include "led.h"
#include "mic.h"
#include "speaker.h"
#include "transport.h"
#include "wdog_facade.h"
#ifdef CONFIG_OMI_ENABLE_OFFLINE_STORAGE
#include "sd_card.h"
#endif

LOG_MODULE_REGISTER(button, CONFIG_LOG_DEFAULT_LEVEL);

extern bool is_off;
#include "settings.h"
void mode_led_feedback(void);
void set_led_state(void); // main.c

static void button_ccc_config_changed_handler(const struct bt_gatt_attr *attr, uint16_t value);
static ssize_t button_data_read_characteristic(struct bt_conn *conn,
                                               const struct bt_gatt_attr *attr,
                                               void *buf,
                                               uint16_t len,
                                               uint16_t offset);

static struct bt_uuid_128 button_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x23BA7924, 0x0000, 0x1000, 0x7450, 0x346EAC492E92));
static struct bt_uuid_128 button_characteristic_data_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x23BA7925, 0x0000, 0x1000, 0x7450, 0x346EAC492E92));

#define PENDING_MODE_TAPS 64
static struct {
    int64_t at;
    bool listening;
} mode_taps[PENDING_MODE_TAPS];
static uint8_t mode_tap_count;

static void flush_mode_taps(void);

static struct bt_uuid_128 mode_uuid =
    BT_UUID_INIT_128(BT_UUID_128_ENCODE(0x23BA7926, 0x0000, 0x1000, 0x7450, 0x346EAC492E92));
static ssize_t
mode_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf, uint16_t len, uint16_t offset)
{
    flush_mode_taps();
    /* The phone waits for the pending event count to reach zero before audio setup. */
    uint8_t mode[2] = {app_settings_get_listening(), mode_tap_count};
    return bt_gatt_attr_read(conn, attr, buf, len, offset, mode, sizeof(mode));
}
static ssize_t mode_write(struct bt_conn *conn,
                          const struct bt_gatt_attr *attr,
                          const void *buf,
                          uint16_t len,
                          uint16_t offset,
                          uint8_t flags)
{
    if (offset || len != 1 || *(const uint8_t *) buf > 1) {
        return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
    }
    if (app_settings_save_listening(*(const uint8_t *) buf)) {
        return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
    }
    mode_led_feedback();
    return len;
}
static struct bt_gatt_attr button_service_attr[] = {
    BT_GATT_PRIMARY_SERVICE(&button_uuid),
    BT_GATT_CHARACTERISTIC(&button_characteristic_data_uuid.uuid,
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ,
                           button_data_read_characteristic,
                           NULL,
                           NULL),
    BT_GATT_CCC(button_ccc_config_changed_handler, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
    BT_GATT_CHARACTERISTIC(&mode_uuid.uuid,
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
                           BT_GATT_PERM_READ | BT_GATT_PERM_WRITE,
                           mode_read,
                           mode_write,
                           NULL),
};

static struct bt_gatt_service button_service = BT_GATT_SERVICE(button_service_attr);

static void button_ccc_config_changed_handler(const struct bt_gatt_attr *attr, uint16_t value)
{
    if (value == BT_GATT_CCC_NOTIFY) {
        LOG_INF("Client subscribed for notifications");
    } else if (value == 0) {
        LOG_INF("Client unsubscribed from notifications");
    } else {
        LOG_ERR("Invalid CCC value: %u", value);
    }
}
static const struct device *const buttons = DEVICE_DT_GET(DT_ALIAS(buttons));
static const struct gpio_dt_spec usr_btn = GPIO_DT_SPEC_GET_OR(DT_NODELABEL(usr_btn), gpios, {0});

static bool was_pressed = false;

// Using GPIO callback due to the lower priority of the input subsystem vs. storage.c's thread that prevents the
// callback from working properly.
#define BUTTON_CHECK_INTERVAL 40 // 0.04 seconds, 25 Hz

void check_button_level(struct k_work *work_item);

K_WORK_DELAYABLE_DEFINE(button_work, check_button_level);

#define DEFAULT_STATE 0
#define SINGLE_TAP 1
#define DOUBLE_TAP 2
#define LONG_TAP 3
#define BUTTON_PRESS 4
#define BUTTON_RELEASE 5

// 4 is button down, 5 is button up
static FSM_STATE_T current_button_state = IDLE;
static uint32_t inc_count_1 = 0;
static uint32_t inc_count_0 = 0;

static int final_button_state[2] = {0, 0};
const static int threshold = 10;

static void reset_count()
{
    inc_count_0 = 0;
    inc_count_1 = 0;
}
static inline void notify_press()
{
    final_button_state[0] = BUTTON_PRESS;
    LOG_INF("Button pressed");
    struct bt_conn *conn = get_current_connection();
    if (conn != NULL) {
        bt_gatt_notify(conn, &button_service.attrs[1], &final_button_state, sizeof(final_button_state));
    }
}

static inline void notify_unpress()
{
    final_button_state[0] = BUTTON_RELEASE;
    LOG_INF("Button released");
    struct bt_conn *conn = get_current_connection();
    if (conn != NULL) {
        bt_gatt_notify(conn, &button_service.attrs[1], &final_button_state, sizeof(final_button_state));
    }
}

static void flush_mode_taps(void)
{
    struct bt_conn *conn = get_current_connection();
    if (!conn || !bt_gatt_is_subscribed(conn, &button_service.attrs[1], BT_GATT_CCC_NOTIFY)) {
        return;
    }
    while (mode_tap_count) {
        uint32_t age = MIN(k_uptime_get() - mode_taps[0].at, INT32_MAX / 2);
        int32_t payload[2] = {SINGLE_TAP, (age << 1) | mode_taps[0].listening};
        if (bt_gatt_notify(conn, &button_service.attrs[1], payload, sizeof(payload))) {
            return;
        }
        memmove(mode_taps, mode_taps + 1, sizeof(mode_taps[0]) * (--mode_tap_count));
    }
}
static void notify_tap(uint32_t age_ms)
{
    if (mode_tap_count == PENDING_MODE_TAPS) {
        memmove(mode_taps, mode_taps + 1, sizeof(mode_taps[0]) * (--mode_tap_count));
    }
    mode_taps[mode_tap_count].at = k_uptime_get() - age_ms;
    mode_taps[mode_tap_count++].listening = app_settings_get_listening();
    flush_mode_taps();
}

/* A double tap the phone didn't get (out of range, not yet subscribed) is kept and
 * sent once it is listening, with its age, so End Conversation still lands at the
 * press (2026-10-08: a double tap during a dropout was simply lost). Only double taps
 * queue: single tap = mute acts on the pendant itself. Uptime of each first press. */
#define PENDING_DOUBLE_TAPS 4
#define PENDING_DOUBLE_TAP_MAX_AGE_MS (30 * 60 * 1000)
static int64_t pending_double_taps[PENDING_DOUBLE_TAPS];
static uint8_t pending_double_tap_count;

static bool send_double_tap(uint32_t age_ms)
{
    struct bt_conn *conn = get_current_connection();
    if (conn == NULL || !bt_gatt_is_subscribed(conn, &button_service.attrs[1], BT_GATT_CCC_NOTIFY)) {
        return false;
    }
    final_button_state[0] = DOUBLE_TAP;
    final_button_state[1] = (int) age_ms;
    int err = bt_gatt_notify(conn, &button_service.attrs[1], &final_button_state, sizeof(final_button_state));
    final_button_state[1] = 0;
    return err == 0;
}

/* The second int carries how long ago the double tap began (its first press), in ms,
 * so the app can time End Conversation at the press rather than at this notify. */
static inline void notify_double_tap(uint32_t age_ms)
{
    LOG_INF("Button double tap");
    if (pending_double_tap_count == 0 && send_double_tap(age_ms)) {
        return;
    }
    if (pending_double_tap_count == PENDING_DOUBLE_TAPS) {
        // Keep the newest: shift the oldest out.
        memmove(&pending_double_taps[0],
                &pending_double_taps[1],
                sizeof(pending_double_taps[0]) * (PENDING_DOUBLE_TAPS - 1));
        pending_double_tap_count--;
    }
    pending_double_taps[pending_double_tap_count++] = k_uptime_get() - (int64_t) age_ms;
    LOG_INF("Double tap queued until the phone listens (%u pending)", pending_double_tap_count);
}

/* Called every button tick: deliver queued double taps, oldest first, in order. */
static void flush_pending_double_taps(void)
{
    while (pending_double_tap_count > 0) {
        int64_t age = k_uptime_get() - pending_double_taps[0];
        if (age <= PENDING_DOUBLE_TAP_MAX_AGE_MS) {
            if (!send_double_tap((uint32_t) age)) {
                return; // not listening yet; try next tick
            }
            LOG_INF("Queued double tap delivered (%lld ms late)", age);
        }
        memmove(&pending_double_taps[0],
                &pending_double_taps[1],
                sizeof(pending_double_taps[0]) * (PENDING_DOUBLE_TAPS - 1));
        pending_double_tap_count--;
    }
}

static inline void notify_long_tap()
{
    final_button_state[0] = LONG_TAP; // button press
    LOG_INF("Button long tap");
    struct bt_conn *conn = get_current_connection();
    if (conn != NULL) {
        bt_gatt_notify(conn, &button_service.attrs[1], &final_button_state, sizeof(final_button_state));
    }
}

#define BUTTON_PRESSED 1
#define BUTTON_RELEASED 0

#define TAP_THRESHOLD 300    // a press shorter than this is a tap
#define DOUBLE_TAP_GAP 400   // a second press within this long after a tap's release makes a double tap
#define LONG_PRESS_TIME 3000 // 3000 ms for long press (power off)

typedef enum {
    BUTTON_EVENT_NONE,
    BUTTON_EVENT_SINGLE_TAP,
    BUTTON_EVENT_DOUBLE_TAP,
    BUTTON_EVENT_LONG_PRESS,
    BUTTON_EVENT_RELEASE
} ButtonEvent;

static uint32_t current_time = 0;
static uint32_t btn_press_start_time;
static uint32_t btn_release_time;
static uint32_t btn_last_tap_time;
static uint32_t btn_pending_tap_press_time; // press start of the tap btn_last_tap_time ended
static bool btn_is_pressed;

static u_int8_t btn_last_event = BUTTON_EVENT_NONE;

void check_button_level(struct k_work *work_item)
{
    current_time = current_time + 1;
    flush_mode_taps();
    flush_pending_double_taps();

    u_int8_t btn_state = was_pressed ? BUTTON_PRESSED : BUTTON_RELEASED;

    ButtonEvent event = BUTTON_EVENT_NONE;

    // Debouncing pressed state
    if (btn_state == BUTTON_PRESSED && !btn_is_pressed) {
        btn_is_pressed = true;
        btn_press_start_time = current_time;
    } else if (btn_state == BUTTON_RELEASED && btn_is_pressed) {
        btn_is_pressed = false;
        btn_release_time = current_time;

        // A tap while an earlier tap is still pending is a double tap. btn_last_tap_time is
        // the pending tap's release; it is only still set if this press began within
        // DOUBLE_TAP_GAP of it (otherwise the single tap below already fired).
        uint32_t press_duration = (btn_release_time - btn_press_start_time) * BUTTON_CHECK_INTERVAL;
        if (press_duration < TAP_THRESHOLD) {
            if (btn_last_tap_time > 0) {
                event = BUTTON_EVENT_DOUBLE_TAP;
                btn_last_tap_time = 0;
            } else {
                btn_last_tap_time = current_time;
                btn_pending_tap_press_time = btn_press_start_time;
            }
        } else {
            btn_last_tap_time = 0; // a hold is not a tap and cancels a pending one
        }
    }

    // Single tap: a tap with no second press within DOUBLE_TAP_GAP of its release. Upstream
    // timed this from the first press's start (300 ms), so a double tap needed its second
    // press within ~300 ms of the first; a normal-speed double tap came out as two single
    // taps, i.e. mute on + mute off and no End Conversation.
    if (btn_state == BUTTON_RELEASED && !btn_is_pressed && event == BUTTON_EVENT_NONE) {
        if (btn_last_tap_time > 0) {
            if ((current_time - btn_last_tap_time) * BUTTON_CHECK_INTERVAL > DOUBLE_TAP_GAP) {
                event = BUTTON_EVENT_SINGLE_TAP;
                btn_last_tap_time = 0;
            }
        } else if ((current_time - btn_press_start_time) * BUTTON_CHECK_INTERVAL > TAP_THRESHOLD) {
            event = BUTTON_EVENT_RELEASE;
        }
    }

    // Check for long press
    if (btn_is_pressed && (current_time - btn_press_start_time) * BUTTON_CHECK_INTERVAL >= LONG_PRESS_TIME) {
        event = BUTTON_EVENT_LONG_PRESS;
    }

    // Single tap
    if (event == BUTTON_EVENT_SINGLE_TAP) {
        LOG_INF("single tap detected\n");
        btn_last_event = event;

        if (!app_settings_save_listening(!app_settings_get_listening())) {
            mode_led_feedback();
            notify_tap((current_time - btn_pending_tap_press_time) * BUTTON_CHECK_INTERVAL);
        }
    }

    // Double tap
    if (event == BUTTON_EVENT_DOUBLE_TAP) {
        LOG_INF("double tap detected\n");
        btn_last_event = event;
        notify_double_tap((current_time - btn_pending_tap_press_time) * BUTTON_CHECK_INTERVAL);
    }

    // Long press, one time event
    if (event == BUTTON_EVENT_LONG_PRESS && btn_last_event != BUTTON_EVENT_LONG_PRESS) {
        LOG_INF("long press detected\n");
        btn_last_event = event;
        turnoff_all();
    }

    // Releases, one time event
    if (event == BUTTON_EVENT_RELEASE && btn_last_event != BUTTON_EVENT_RELEASE) {
        LOG_PRINTK("release detected\n");
        btn_last_event = event;
        notify_unpress();

        // Reset
        current_time = 0;
        btn_press_start_time = 0;
        btn_release_time = 0;
        btn_last_tap_time = 0;
    }
    if (event == BUTTON_EVENT_RELEASE) {
        current_button_state = GRACE;
    }

    k_work_reschedule(&button_work, K_MSEC(BUTTON_CHECK_INTERVAL));
    return 0;
}

static ssize_t button_data_read_characteristic(struct bt_conn *conn,
                                               const struct bt_gatt_attr *attr,
                                               void *buf,
                                               uint16_t len,
                                               uint16_t offset)
{
    LOG_INF("button_data_read_characteristic");
    LOG_PRINTK("was_pressed: %d\n", final_button_state[0]);
    return bt_gatt_attr_read(conn, attr, buf, len, offset, &final_button_state, sizeof(final_button_state));
}

static struct gpio_callback button_cb_data;

static void button_gpio_callback(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
    was_pressed = (gpio_pin_get_dt(&usr_btn) == 1);
    LOG_INF("Button %s (GPIO callback)", was_pressed ? "pressed" : "released");
}

int button_regist_callback()
{
    int ret;

    // Configure GPIO as input with pull-up
    ret = gpio_pin_configure_dt(&usr_btn, GPIO_INPUT);
    if (ret < 0) {
        LOG_ERR("Failed to configure button GPIO (%d)", ret);
        return ret;
    }

    // Setup interrupt on both edges
    ret = gpio_pin_interrupt_configure_dt(&usr_btn, GPIO_INT_EDGE_BOTH);
    if (ret < 0) {
        LOG_ERR("Failed to configure button interrupt (%d)", ret);
        return ret;
    }

    // Register callback
    gpio_init_callback(&button_cb_data, button_gpio_callback, BIT(usr_btn.pin));
    gpio_add_callback(usr_btn.port, &button_cb_data);

    LOG_INF("Button initialized with GPIO interrupt");

    return 0;
}

int button_init()
{
    int ret;

    // Initialize the buttons device from evt
    if (!device_is_ready(buttons)) {
        LOG_ERR("Buttons device not ready");
        return -ENODEV;
    }

    // Enable runtime power management for the buttons device
    ret = pm_device_runtime_get(buttons);
    if (ret < 0) {
        LOG_ERR("Failed to enable buttons device (%d)", ret);
        return ret;
    }

    // Regist callback
    ret = button_regist_callback();
    if (ret < 0) {
        LOG_ERR("Failed to register buttons callback (%d)", ret);
        return ret;
    }

    return 0;
}

void activate_button_work()
{
    k_work_schedule(&button_work, K_MSEC(BUTTON_CHECK_INTERVAL));
}

void register_button_service()
{
    bt_gatt_service_register(&button_service);
}

FSM_STATE_T get_current_button_state()
{
    return current_button_state;
}

void turnoff_all()
{
    int rc;

    // Immediate feedback: LED off and haptic
    led_off();
    // Set is_off immediately so set_led_state() keeps LEDs off
    is_off = true;

#ifdef CONFIG_OMI_ENABLE_HAPTIC
    play_haptic_milli(100);
    k_msleep(300);
    haptic_off();
#endif

    // Delays for stability
    k_msleep(1000);

    // // Enter the low power mode
    transport_off();
    k_msleep(300);

    // Always turn off microphone
    mic_off();
    k_msleep(100);

    // Turn off speaker if enabled
#ifdef CONFIG_OMI_ENABLE_SPEAKER
    speaker_off();
    k_msleep(100);
#endif

    // Turn off accelerometer if enabled
#ifdef CONFIG_OMI_ENABLE_ACCELEROMETER
    accel_off();
    k_msleep(100);
#endif

    if (is_sd_on()) {
        app_sd_off();
    }
    k_msleep(300);

    // Put the buttons device to sleep if button is enabled
#ifdef CONFIG_OMI_ENABLE_BUTTON
    pm_device_runtime_put(buttons);
    k_msleep(100);
#endif

    // Disable USB if enabled
#ifdef CONFIG_OMI_ENABLE_USB
    NRF_USBD->INTENCLR = 0xFFFFFFFF;
#endif

    // Log system power off
    LOG_INF("System powering off");

    // Configure usr_btn as input with interrupt to allow wake-up
    rc = gpio_pin_configure_dt(&usr_btn, GPIO_INPUT);
    if (rc < 0) {
        LOG_ERR("Could not configure usr_btn GPIO (%d)", rc);
        return;
    }

    rc = gpio_pin_interrupt_configure_dt(&usr_btn, GPIO_INT_LEVEL_LOW);
    if (rc < 0) {
        LOG_ERR("Could not configure usr_btn GPIO interrupt (%d)", rc);
        return;
    }
    rc = watchdog_deinit();
    if (rc < 0) {
        LOG_ERR("Failed to deinitialize watchdog (%d)", rc);
        return;
    }

    /* Persist an IMU timestamp base so we can estimate time across system_off. */
    lsm6dsl_time_prepare_for_system_off();
    k_msleep(1000);
    LOG_INF("Entering system off; press usr_btn to restart");

    // Power off the system using sys_poweroff
    sys_poweroff();
}

void force_button_state(FSM_STATE_T state)
{
    current_button_state = state;
}
