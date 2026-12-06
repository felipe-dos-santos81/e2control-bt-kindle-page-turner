/* Kindle Click compatible page turner: keys, BLE events, advertising, power. The report path is
 * app_kindle_send.c; the SDK-free units are kc_proto / kc_keys / kc_link.
 * Started from apps/hid/examples/keypage/app_keypage.c (power, auto power-off, BT start-up),
 * BLE only. The HOGP profile, advertising data and security settings live in
 * apps/hid/modules/bt/ble_hogp.c, changed by fw/patches/0003-kindle-click-app.patch.
 *
 * Every function here runs in the app task: key events, BLE events (posted by ble_hogp.c
 * with sys_event_notify) and sys_timer/sys_timeout callbacks (run in the task that added them). */
#include "system/app_core.h"
#include "system/includes.h"
#include "app_config.h"
#include "app_action.h"
#include "btstack/btstack_task.h"
#include "btstack/avctp_user.h"
#include "bt_common.h"
#include "le_common.h"
#include "app_charge.h"
#include "app_power_manage.h"
#include "app_comm_bt.h"
#include "gatt_common/le_gatt_common.h"
#include "kc_proto.h"
#include "kc_keys.h"
#include "app_kindle_send.h"
#include "e2_update.h"
#include "e2_power.h"
#include "asm/pwm_led.h"

#if CONFIG_APP_KINDLE_CLICK

#define LOG_TAG_CONST       KEYPAGE     /* reuses the keypage switches in log_config.c */
#define LOG_TAG             "[KC]"
#define LOG_ERROR_ENABLE
#define LOG_INFO_ENABLE
#include "debug.h"

/* kc_keys.h repeats the SDK key event values (it has no SDK includes): keep them equal. */
_Static_assert(KC_EV_CLICK == KEY_EVENT_CLICK, "KC_EV_CLICK");
_Static_assert(KC_EV_LONG == KEY_EVENT_LONG, "KC_EV_LONG");
_Static_assert(KC_EV_HOLD == KEY_EVENT_HOLD, "KC_EV_HOLD");
_Static_assert(KC_EV_UP == KEY_EVENT_UP, "KC_EV_UP");
_Static_assert(KC_EV_DOUBLE_CLICK == KEY_EVENT_DOUBLE_CLICK, "KC_EV_DOUBLE_CLICK");
_Static_assert(KC_EV_TRIPLE_CLICK == KEY_EVENT_TRIPLE_CLICK, "KC_EV_TRIPLE_CLICK");
_Static_assert(KC_EV_FOURTH_CLICK == KEY_EVENT_FOURTH_CLICK, "KC_EV_FOURTH_CLICK");
_Static_assert(KC_EV_FIFTH_CLICK == KEY_EVENT_FIRTH_CLICK, "KC_EV_FIFTH_CLICK");   /* sic: the SDK spells it FIRTH */

extern void ble_module_enable(u8 en);
extern void le_hogp_set_PNP_info(const u8 *info);
extern void le_hogp_set_pair_allow(void);
extern int  ble_hid_is_connected(void);
extern void bt_pll_para(u32 osc, u32 sys, u8 low_power, u8 xosc);

static kc_keys_t   keys;                /* hold count and mode, see kc_keys.h */
static volatile u8 is_active;       /* 1: keep the system out of low power (soft power-off running) */

/* report_map_size is filled in at start: kc_report_map_len is not a constant expression. */
static ble_init_cfg_t kc_ble_config = {
    .same_address = 0,
    .appearance   = BLE_APPEARANCE_HID_KEYBOARD,
    .report_map   = kc_report_map,
};

/*------------------------------------------------------------------ bond */
static void clear_bond(void)
{
    log_info("clear bond");
    ble_module_enable(0);           /* stop advertising, drop the link */
    le_hogp_set_pair_allow();       /* forget the peer: hogp pair info and the stack's bond list in VM */
    kc_send_reset();
    ble_module_enable(1);           /* advertise again, at once or when the disconnect completes */
}

/*------------------------------------------------------------------ LED and mode */
static u8  link_led = PWM_LED0_SLOW_FLASH;  /* the link's pattern, shown in page mode */
static u16 mode_timer;                      /* pending one-shot for the end of brightness mode; 0: none */

/* Stock drives the LED pin (PB5) with the SDK's pwm_led in one-IO mode; so do we, when the board config has it.
 * Only a change reaches the driver, so a repeated call does not restart a flash pattern. */
static void led(u8 pattern)
{
#if TCFG_PWMLED_ENABLE
    if (pwm_led_display_mode_get() != pattern) {
        pwm_led_mode_set(pattern);
    }
#else
    (void)pattern;
#endif
}

static void mode_timeout(void *priv);

/* The LED follows the mode: steady on in brightness mode, the link's pattern in page mode. Brightness mode also
 * ends by itself (kc_keys.h, KC_BRIGHTNESS_IDLE_MS), with no key event: a one-shot is set for that moment, so the
 * LED goes off when the mode does. A third-button press made while the LED is on must leave the mode, not enter it
 * (kc_keys.h, KC_KEY_LAG_MS, covers a press whose event arrives just after the LED went off). */
static void show_mode(void)
{
    u32 left = kc_keys_brightness_ms_left(&keys, sys_timer_get_ms());

    if (mode_timer) {
        sys_timeout_del(mode_timer);
        mode_timer = 0;
    }
    if (left) {
        mode_timer = sys_timeout_add(NULL, mode_timeout, left);
        if (!mode_timer) {
            kc_keys_page_mode(&keys);   /* no timer: the LED could not show the mode's end, so no mode */
            left = 0;
        }
    }
    led(left ? PWM_LED0_ON : link_led);
}

static void mode_timeout(void *priv)
{
    mode_timer = 0;
    show_mode();
}

/*------------------------------------------------------------------ keys */
static void key_event(u8 key, u8 event)
{
    u8 times;
    kc_action_t a = kc_key_event(&keys, key, event, sys_timer_get_ms(), &times);

    if (!ble_hid_is_connected()) {
        kc_keys_page_mode(&keys);   /* no Kindle to dim: brightness presses must not queue up for the next link */
    }
    show_mode();                    /* a click on the third button changed the mode, or a long press ended it */

    e2_power_on_key();              /* any key event re-arms the 30 min idle power-off */

    if (a == KC_CLEAR_BOND) {
        clear_bond();
    } else if (a != KC_NONE) {
        kc_send_press(a, times);
    }
}

/*------------------------------------------------------------------ BLE events */
static void ble_status_event(u8 status)
{
    switch (status) {
    case BLE_ST_ADV:
        e2_power_on_adv_start();    /* 180 s without a connection: power off (e2_power.c) */
        link_led = PWM_LED0_SLOW_FLASH;     /* waiting for the Kindle */
        show_mode();
        break;
    case BLE_ST_CONNECT:
        e2_power_on_connected();
        link_led = PWM_LED0_ONE_FLASH_5S;
        kc_keys_page_mode(&keys);   /* a new link starts in page mode */
        show_mode();
        kc_send_link_down();        /* new link: not ready until encrypted */
        break;
    case BLE_ST_DISCONN:
        e2_power_on_disconnected();
        kc_keys_page_mode(&keys);
        show_mode();
        kc_send_link_down();
        break;
    case BLE_PRIV_PAIR_ENCRYPTION_CHANGE:
        kc_send_encrypted();
        break;
    default:
        break;
    }
}

/*------------------------------------------------------------------ power */
/* The delayed half of the power-off, WAIT_DISCONN_TIME_MS after the request. USB power may have been plugged in since
 * the decision; that gives no wake-up edge once the unit is off, so it would stay off with the cable in. Restart
 * instead, so it boots with USB and BLE running again. */
static void power_off_or_restart(void *priv)
{
    if (e2_power_usb_present()) {
        log_info("USB power appeared, restart instead of power off");
        cpu_reset();                /* the SDK's system reset: p33_soft_reset, as app_comm_ble.c, uart_update.c, ... */
        return;
    }
    power_set_soft_poweroff();
}

/* The only way into a power-off, idempotent: the first request wins, the 1 s power poll is stopped whichever
 * path asked. Caller: e2_power.c's poll (reads the USB sense pin first; not started while TCFG_E2_SELF_POWER_OFF is 0). */
static void set_soft_poweroff(void)
{
    if (is_active) {
        return;
    }
    log_info("soft poweroff");
    is_active = 1;
    e2_power_stop();
    btstack_ble_exit(0);
    sys_timeout_add(NULL, power_off_or_restart, WAIT_DISCONN_TIME_MS);   /* let the link close first */
}

static void app_start(void)
{
    log_info("kindle click, BLE only");
    clk_set("sys", BT_NORMAL_HZ);
    bt_pll_para(TCFG_CLOCK_OSC_HZ, clk_get("sys"), 0, 0);
    e2_update_usb_start();          /* USB CDC for the update command, right after the clock setup: a hang in what
                                     * follows must not lock the unit out (stock starts USB after btstack_init) */
    e2_update_boot_keys();          /* keys 1 + 2 held at power-on: update mode, before BLE starts */

    kc_send_reset();
    kc_ble_config.report_map_size = kc_report_map_len;
    btstack_ble_start_before_init(&kc_ble_config, 0);
    le_hogp_set_PNP_info(kc_pnp_id);
    btstack_init();

    sys_key_event_enable();
    e2_power_init(set_soft_poweroff);
}

static int state_machine(struct application *app, enum app_state state, struct intent *it)
{
    if (state == APP_STA_START && it && it->action == ACTION_KINDLE_CLICK) {
        app_start();
    }
    return 0;
}

static int event_handler(struct application *app, struct sys_event *event)
{
    switch (event->type) {
    case SYS_KEY_EVENT:
        if (event->arg == (void *)DEVICE_EVENT_FROM_KEY) {
            key_event(event->u.key.value, event->u.key.event);
        }
        return 0;

    case SYS_BT_EVENT:
        if ((u32)event->arg == SYS_BT_EVENT_TYPE_CON_STATUS) {
            if (event->u.bt.event == BT_STATUS_INIT_OK) {
                btstack_ble_start_after_init(0);
            }
        } else if ((u32)event->arg == SYS_BT_EVENT_TYPE_HCI_STATUS) {
            bt_comm_ble_hci_event_handler(&event->u.bt);
        } else if ((u32)event->arg == SYS_BT_EVENT_BLE_STATUS) {
            ble_status_event(event->u.bt.event);
        } else if ((u32)event->arg == SYS_BT_EVENT_FORM_COMMON && event->u.bt.event == COMMON_EVENT_BLE_CCCD_WRITE) {
            kc_send_cccd_written();     /* the other common event, REMOTE_TYPE, needs nothing: one report map for every host */
        }
        return 0;

    case SYS_DEVICE_EVENT:      /* no power events: the SDK's battery detect is off on this board (TCFG_SYS_LVD_EN 0) */
#if TCFG_CHARGE_ENABLE
        if ((u32)event->arg == DEVICE_EVENT_FROM_CHARGE) {
            app_charge_event_handler(&event->u.dev);
        }
#endif
        return 0;

    default:
        return 0;
    }
}

static u8 idle_query(void)
{
    return !is_active;
}

REGISTER_LP_TARGET(app_kindle_click_lp_target) = {
    .name = "app_kindle_click",
    .is_idle = idle_query,
};

static const struct application_operation app_kindle_click_ops = {
    .state_machine = state_machine,
    .event_handler = event_handler,
};

REGISTER_APPLICATION(app_kindle_click) = {
    .name   = "kindle_click",
    .action = ACTION_KINDLE_CLICK,
    .ops    = &app_kindle_click_ops,
    .state  = APP_STA_DESTROY,
};

#endif
