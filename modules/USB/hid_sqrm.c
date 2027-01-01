#include "moduos/kernel/sqrm.h"
#include "moduos/kernel/events/events.h"
#include "usbmaster/usbmaster_api.h"
#include "usbmaster/usb_ep_lifecycle.h"

/*
 * Boot-protocol HID driver.
 *
 * Handled: boot keyboards and boot mice, keypad keys with Num Lock,
 * the wheel byte of mice that append one, stuck-input release when an endpoint is terminated, and reaping of dead interfaces
 * through the optional "usbmaster_ep" stop service.
 *
 * Not handled (needs HID report-descriptor parsing and Event fields this
 * driver does not have): arbitrary report formats and report IDs, horizontal
 * scroll and extra buttons beyond the 5 boot bits, alternative keyboard
 * layouts (US only), AltGr and LED output reports.
 *
 * Key repeat is not done here; the kernel input core repeats injected keys.
 */

static const char *hid_deps[] = { "usbmaster" };

SQRM_DEFINE_MODULE_V2(SQRM_TYPE_HID, "hid", 0, 0, 1, hid_deps);

#define HID_MAX_INTERFACES INPUT_SOURCE_HID_COUNT
#define USB_HID_SET_IDLE 0x0A
#define USB_HID_SET_PROTOCOL 0x0B

typedef struct {
    uint8_t address;
    uint8_t interface_number;
    uint8_t protocol;
    uint8_t endpoint;
    uint8_t max_packet;
    uint8_t interval;
    uint32_t transfer_handle;
    uint8_t previous_modifiers;
    uint8_t previous_keys[6];
    uint8_t previous_buttons;
    uint8_t source_id;
    uint8_t in_use;   /* slot is claimed */
    uint8_t started;  /* interrupt endpoint is running */
    volatile uint8_t dead; /* endpoint terminated; input already released */
} hid_interface_t;

static const sqrm_kernel_api_t *g_api;
static const usbmaster_api_t *g_usbmaster;
static const usbmaster_endpoint_api_t *g_usbmaster_ep; /* optional */
static hid_interface_t g_interfaces[HID_MAX_INTERFACES];
static int g_keyboard_report_logged;
static int g_keyboard_key_report_logged;
static int g_keyboard_event_logged;
static int g_mouse_report_logged;
static int g_mouse_motion_logged;

static void hid_push_event(hid_interface_t *interface, const Event *event) {
    g_api->input_push_event(event, interface->source_id);
}

static void hid_log(const char *message) {
    if (g_api->com_write_string) {
        g_api->com_write_string(0x3F8, message);
    }
}

static int hid_set_interface_protocol(uint8_t address, uint8_t interface,
                                      uint8_t request, uint16_t value) {
    usb_setup_packet_t setup = {
        .RequestType = 0x21,
        .Request = request,
        .Value = value,
        .Index = interface,
        .Length = 0
    };
    return g_usbmaster->control_transfer(address, setup, NULL, 0);
}

static int hid_is_boot_interrupt_in(const usbmaster_endpoint_info_t *endpoint) {
    return endpoint && endpoint->interface_class == 3 &&
           endpoint->interface_subclass == 1 &&
           (endpoint->interface_protocol == 1 ||
            endpoint->interface_protocol == 2) &&
           (endpoint->endpoint_address & 0x80) &&
           (endpoint->attributes & 0x03) == 3;
}

/*
 * Claims a slot for a boot keyboard/mouse endpoint.
 * Returns esuccess when claimed, 1 if this interface is already claimed,
 * and a negative value (after logging why) when it cannot be used.
 */
static int hid_claim_endpoint(const usbmaster_endpoint_info_t *endpoint) {
    if (!hid_is_boot_interrupt_in(endpoint)) {
        return -1;
    }
    for (size_t i = 0; i < (size_t)HID_MAX_INTERFACES; i++) {
        const hid_interface_t *known = &g_interfaces[i];
        if (known->in_use && !known->dead &&
            known->address == endpoint->device_address &&
            known->interface_number == endpoint->interface_number) {
            return 1;
        }
    }
    /* Reports are copied into fixed 64-byte queue entries, and the boot
     * formats need at least 8 (keyboard) / 3 (mouse) bytes. */
    uint16_t minimum = endpoint->interface_protocol == 1 ? 8 : 3;
    if (!endpoint->max_packet || endpoint->max_packet > USB_RQ_REPORT_MAX ||
        endpoint->max_packet < minimum) {
        hid_log("[HID] Interface ignored: endpoint packet size unsupported.\n");
        return -1;
    }
    if (!endpoint->interval) {
        hid_log("[HID] Interface ignored: endpoint has no polling interval.\n");
        return -1;
    }

    hid_interface_t *interface = NULL;
    for (size_t i = 0; i < (size_t)HID_MAX_INTERFACES; i++) {
        if (!g_interfaces[i].in_use) {
            interface = &g_interfaces[i];
            break;
        }
    }
    if (!interface) {
        hid_log("[HID] Interface ignored: HID interface table is full.\n");
        return -1;
    }

    *interface = (hid_interface_t){0};
    interface->source_id = (uint8_t)(interface - g_interfaces + 1);
    interface->address = endpoint->device_address;
    interface->interface_number = endpoint->interface_number;
    interface->protocol = endpoint->interface_protocol;
    interface->endpoint = endpoint->endpoint_address & 0x0F;
    interface->max_packet = (uint8_t)endpoint->max_packet;
    interface->interval = endpoint->interval;

    if (hid_set_interface_protocol(
            interface->address, interface->interface_number,
            USB_HID_SET_PROTOCOL, 0) != esuccess) {
        *interface = (hid_interface_t){0};
        hid_log("[HID] SET_PROTOCOL(boot) failed; interface ignored.\n");
        return -1;
    }
    (void)hid_set_interface_protocol(interface->address,
                                     interface->interface_number,
                                     USB_HID_SET_IDLE, 0);
    interface->in_use = 1;
    return esuccess;
}

static KeyCode hid_usage_keycode(uint8_t usage) {
    if (usage >= 0x3A && usage <= 0x45) {
        return (KeyCode)(KEY_F1 + usage - 0x3A);
    }

    switch (usage) {
        case 0x28: return KEY_ENTER;
        case 0x58: return KEY_ENTER; /* keypad enter */
        case 0x29: return KEY_ESCAPE;
        case 0x2A: return KEY_BACKSPACE;
        case 0x2B: return KEY_TAB;
        case 0x2C: return KEY_SPACE;
        case 0x39: return KEY_CAPS_LOCK;
        case 0x47: return KEY_SCROLL_LOCK;
        case 0x53: return KEY_NUM_LOCK;
        case 0x49: return KEY_INSERT;
        case 0x4A: return KEY_HOME;
        case 0x4B: return KEY_PAGE_UP;
        case 0x4C: return KEY_DELETE;
        case 0x4D: return KEY_END;
        case 0x4E: return KEY_PAGE_DOWN;
        case 0x4F: return KEY_ARROW_RIGHT;
        case 0x50: return KEY_ARROW_LEFT;
        case 0x51: return KEY_ARROW_DOWN;
        case 0x52: return KEY_ARROW_UP;
        case 0xE0: return KEY_LEFT_CTRL;
        case 0xE1: return KEY_LEFT_SHIFT;
        case 0xE2: return KEY_LEFT_ALT;
        case 0xE3: return KEY_LEFT_SUPER;
        case 0xE4: return KEY_RIGHT_CTRL;
        case 0xE5: return KEY_RIGHT_SHIFT;
        case 0xE6: return KEY_RIGHT_ALT;
        case 0xE7: return KEY_RIGHT_SUPER;
        default: return KEY_UNKNOWN;
    }
}

static char hid_usage_ascii(uint8_t usage, uint8_t modifiers) {
    int shift = (modifiers & 0x22) != 0;
    if (usage >= 0x04 && usage <= 0x1D) {
        char value = (char)('a' + usage - 0x04);
        return shift ? (char)(value - 'a' + 'A') : value;
    }
    if (usage >= 0x1E && usage <= 0x27) {
        static const char plain[] = "1234567890";
        static const char shifted[] = "!@#$%^&*()";
        size_t index = usage <= 0x26 ? usage - 0x1E : 9;
        return shift ? shifted[index] : plain[index];
    }

    switch (usage) {
        case 0x28: return '\n';
        case 0x29: return 0x1B;
        case 0x2A: return '\b';
        case 0x2B: return '\t';
        case 0x2C: return ' ';
        case 0x2D: return shift ? '_' : '-';
        case 0x2E: return shift ? '+' : '=';
        case 0x2F: return shift ? '{' : '[';
        case 0x30: return shift ? '}' : ']';
        case 0x31: return shift ? '|' : '\\';
        case 0x33: return shift ? ':' : ';';
        case 0x34: return shift ? '"' : '\'';
        case 0x35: return shift ? '~' : '`';
        case 0x36: return shift ? '<' : ',';
        case 0x37: return shift ? '>' : '.';
        case 0x38: return shift ? '?' : '/';
        /* Keypad, Num Lock on. With Num Lock off the caller substitutes
         * the navigation usage, which has no ASCII. */
        case 0x54: return '/';
        case 0x55: return '*';
        case 0x56: return '-';
        case 0x57: return '+';
        case 0x58: return '\n';
        case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D:
        case 0x5E: case 0x5F: case 0x60: case 0x61:
            return (char)('1' + (usage - 0x59));
        case 0x62: return '0';
        case 0x63: return '.';
        default: return 0;
    }
}

static void hid_emit_key(hid_interface_t *interface, uint8_t usage,
                         uint8_t modifiers, int pressed) {
    (void)modifiers;
    KeyCode keycode = hid_usage_keycode(usage);
    /* Decide whether the usage is a key we know from its ASCII, which exists
     * for presses AND releases. The event's own ascii stays 0 on a release.
     * (Testing the event's ascii here used to drop every release of a
     * character key, as letters have no KeyCode: clients saw WASD go down
     * and never come up.) */
    char known_ascii = hid_usage_ascii(usage, modifiers);
    if ((keycode == KEY_UNKNOWN && !known_ascii) || !g_api->input_push_event) {
        return;
    }

    Event event = {0};
    event.type = pressed ? EVENT_KEY_PRESSED : EVENT_KEY_RELEASED;
    event.timestamp = g_api->get_system_ticks ? g_api->get_system_ticks() : 0;
    event.data.keyboard.keycode = keycode;
    event.data.keyboard.scancode = usage;
    event.data.keyboard.ascii = 0;
    event.data.keyboard.modifiers = MOD_NONE;
    event.data.keyboard.is_extended = usage >= 0x4F;
    if (pressed && !g_keyboard_event_logged) {
        g_keyboard_event_logged = 1;
        // hid_log("[HID] Injecting keyboard key event.\n");
    }
    hid_push_event(interface, &event);
}

static int hid_report_contains(const uint8_t *report, uint8_t usage) {
    for (size_t index = 2; index < 8; index++) {
        if (report[index] == usage) {
            return 1;
        }
    }
    return 0;
}

static int hid_previous_key_contains(const uint8_t *keys, uint8_t usage) {
    for (size_t index = 0; index < 6; index++) {
        if (keys[index] == usage) {
            return 1;
        }
    }
    return 0;
}

static void hid_keyboard_report(hid_interface_t *interface,
                                const uint8_t *report, size_t length) {
    if (length < 8 ||
        (report[2] >= 1 && report[2] <= 3) ||
        (report[3] >= 1 && report[3] <= 3) ||
        (report[4] >= 1 && report[4] <= 3) ||
        (report[5] >= 1 && report[5] <= 3) ||
        (report[6] >= 1 && report[6] <= 3) ||
        (report[7] >= 1 && report[7] <= 3)) {
        return;
    }
    if (!g_keyboard_report_logged) {
        g_keyboard_report_logged = 1;
        hid_log("[HID] Keyboard report received.\n");
    }
    if (!g_keyboard_key_report_logged && report[0]) {
        g_keyboard_key_report_logged = 1;
        hid_log("[HID] Key press report received.\n");
    }
    for (size_t index = 2; index < 8; index++) {
        if (!g_keyboard_key_report_logged && report[index]) {
            g_keyboard_key_report_logged = 1;
            hid_log("[HID] Key press report received.\n");
            break;
        }
    }

    for (uint8_t bit = 0; bit < 8; bit++) {
        uint8_t mask = (uint8_t)(1u << bit);
        if ((interface->previous_modifiers & mask) !=
            (report[0] & mask)) {
            hid_emit_key(interface, (uint8_t)(0xE0 + bit), report[0],
                         (report[0] & mask) != 0);
        }
    }

    for (size_t index = 0; index < 6; index++) {
        uint8_t old_usage = interface->previous_keys[index];
        if (old_usage && !hid_report_contains(report, old_usage)) {
            hid_emit_key(interface, old_usage, report[0], 0);
        }
    }
    for (size_t index = 2; index < 8; index++) {
        uint8_t usage = report[index];
        if (usage &&
            !hid_previous_key_contains(interface->previous_keys, usage)) {
            hid_emit_key(interface, usage, report[0], 1);
        }
    }

    interface->previous_modifiers = report[0];
    for (size_t index = 0; index < 6; index++) {
        interface->previous_keys[index] = report[index + 2];
    }
}

static void hid_mouse_report(hid_interface_t *interface,
                             const uint8_t *report, size_t length) {
    if (length < 3) {
        return;
    }
    if (!g_mouse_report_logged) {
        g_mouse_report_logged = 1;
        // hid_log("[HID] Mouse report received.\n");
    }

    uint8_t buttons = report[0] & 0x1F;
    int8_t delta_x = (int8_t)report[1];
    int8_t delta_y = (int8_t)report[2];

    if (delta_x || delta_y) {
        Event event = {0};
        event.type = EVENT_MOUSE_MOVE;
        event.timestamp = g_api->get_system_ticks ?
                          g_api->get_system_ticks() : 0;
        event.data.mouse.delta_x = delta_x;
        event.data.mouse.delta_y = delta_y;
        event.data.mouse.buttons = buttons;
        if (!g_mouse_motion_logged) {
            g_mouse_motion_logged = 1;
            // hid_log("[HID] Injecting mouse movement event.\n");
        }
        hid_push_event(interface, &event);
    }
    if (buttons != interface->previous_buttons) {
        Event event = {0};
        event.type = EVENT_MOUSE_BUTTON;
        event.timestamp = g_api->get_system_ticks ?
                          g_api->get_system_ticks() : 0;
        event.data.mouse.buttons = buttons;
        hid_push_event(interface, &event);
        interface->previous_buttons = buttons;
    }
    /* Byte 3 is outside the 3-byte boot format; wheel mice commonly send it. */
    if (length >= 4 && report[3]) {
        Event event = {0};
        event.type = EVENT_MOUSE_WHEEL;
        event.timestamp = g_api->get_system_ticks ?
                          g_api->get_system_ticks() : 0;
        event.data.mouse.buttons = buttons;
        event.data.mouse.wheel = (int8_t)report[3];
        hid_push_event(interface, &event);
    }
}

/*
 * Releases everything an interface still holds down so a removed device
 * cannot leave a key or button stuck.
 */
static void hid_release_input(hid_interface_t *interface) {
    if (interface->protocol == 1) {
        for (uint8_t bit = 0; bit < 8; bit++) {
            if (interface->previous_modifiers & (1u << bit)) {
                hid_emit_key(interface, (uint8_t)(0xE0 + bit), 0, 0);
            }
        }
        for (size_t index = 0; index < 6; index++) {
            if (interface->previous_keys[index]) {
                hid_emit_key(interface, interface->previous_keys[index], 0, 0);
            }
        }
        interface->previous_modifiers = 0;
        for (size_t index = 0; index < 6; index++) {
            interface->previous_keys[index] = 0;
        }
    } else if (interface->protocol == 2 && interface->previous_buttons &&
               g_api->input_push_event) {
        Event event = {0};
        event.type = EVENT_MOUSE_BUTTON;
        event.timestamp = g_api->get_system_ticks ?
                          g_api->get_system_ticks() : 0;
        event.data.mouse.buttons = 0;
        hid_push_event(interface, &event);
        interface->previous_buttons = 0;
    }
}

static void hid_interrupt_report(void *context, const uint8_t *report,
                                 size_t length) {
    hid_interface_t *interface = (hid_interface_t *)context;
    if (!report && length == 0) {
        /* The controller gave up on the endpoint (device removed). This
         * runs in the controller's callback context, so it only releases
         * input; the endpoint is stopped later by hid_reap_dead(). */
        if (!interface->dead) {
            interface->dead = 1;
            hid_release_input(interface);
            hid_log("[HID] Device endpoint terminated; input released.\n");
        }
        return;
    }
    if (!report || interface->dead || length > interface->max_packet) {
        return;
    }
    if (interface->protocol == 1) {
        hid_keyboard_report(interface, report, length);
    } else if (interface->protocol == 2) {
        hid_mouse_report(interface, report, length);
    }
}

/*
 * Stops and frees interfaces whose endpoint was terminated. Must run in a
 * normal (non-callback) context because stopping waits for the controller.
 * An interface whose stop fails keeps its slot so nothing is reused while
 * the controller may still reference it.
 */
static void hid_reap_dead(void) {
    for (size_t i = 0; i < (size_t)HID_MAX_INTERFACES; i++) {
        hid_interface_t *interface = &g_interfaces[i];
        if (!interface->in_use || !interface->dead) {
            continue;
        }
        if (interface->started && interface->transfer_handle) {
            if (!g_usbmaster_ep) {
                continue;
            }
            /* -enotfound: USBMaster already stopped it when the device
             * was removed, which is the outcome we want. */
            int rc = g_usbmaster_ep->interrupt_in_stop(
                interface->transfer_handle);
            if (rc != esuccess && rc != -enotfound) {
                continue;
            }
        }
        *interface = (hid_interface_t){0};
    }
}

/*
 * Claims and starts every boot keyboard/mouse endpoint USBMaster lists
 * that is not already served. Safe to call again: claimed interfaces are
 * skipped and dead ones are reaped first.
 */
static void hid_scan_endpoints(void) {
    hid_reap_dead();

    size_t endpoint_count = g_usbmaster->endpoint_count();
    for (size_t index = 0; index < endpoint_count; index++) {
        const usbmaster_endpoint_info_t *endpoint =
            g_usbmaster->endpoint_get(index);
        if (!hid_is_boot_interrupt_in(endpoint)) {
            continue;
        }
        if (hid_claim_endpoint(endpoint) < 0) {
            continue;
        }
    }

    for (size_t index = 0; index < (size_t)HID_MAX_INTERFACES; index++) {
        hid_interface_t *interface = &g_interfaces[index];
        if (!interface->in_use || interface->started || interface->dead) {
            continue;
        }
        int rc = g_usbmaster->interrupt_in_start(
            interface->address, interface->endpoint, interface->max_packet,
            interface->interval, hid_interrupt_report, interface,
            &interface->transfer_handle);
        if (rc != esuccess) {
            hid_log("[HID] Could not start interrupt-IN endpoint.\n");
            *interface = (hid_interface_t){0};
        } else {
            interface->started = 1;
            hid_log(interface->protocol == 1 ?
                    "[HID] Boot keyboard active.\n" :
                    "[HID] Boot mouse active.\n");
        }
    }
}

static void hid_attached(uint8_t address) {
    (void)address;
    hid_scan_endpoints();
}

static void hid_detached(uint8_t address) {
    for (size_t i = 0; i < (size_t)HID_MAX_INTERFACES; i++) {
        hid_interface_t *interface = &g_interfaces[i];
        if (interface->in_use && !interface->dead &&
            interface->address == address) {
            interface->dead = 1;
            hid_release_input(interface); /* no stuck keys */
        }
    }
    hid_reap_dead();
}

static const usbmaster_listener_t g_hid_listener = {
    .attached = hid_attached,
    .detached = hid_detached
};

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || api->sdk_version < SQRM_SDK_VERSION_MAKE(2, 0) ||
        !api->sqrm_service_get || !api->input_push_event) {
        return -1;
    }
    g_api = api;

    size_t usb_api_size = 0;
    g_usbmaster = (const usbmaster_api_t *)api->sqrm_service_get(
        "usbmaster", &usb_api_size);
    if (!g_usbmaster || usb_api_size != sizeof(*g_usbmaster) ||
        !g_usbmaster->control_transfer || !g_usbmaster->endpoint_count ||
        !g_usbmaster->endpoint_get ||
        !g_usbmaster->interrupt_in_start) {
        hid_log("[HID] USBMaster service unavailable or incompatible.\n");
        return -1;
    }

    /* Optional: lets dead interfaces be stopped and their slots reused. */
    size_t ep_size = 0;
    const usbmaster_endpoint_api_t *ep_api =
        (const usbmaster_endpoint_api_t *)api->sqrm_service_get(
            "usbmaster_ep", &ep_size);
    if (ep_api && ep_size == sizeof(*ep_api) && ep_api->interrupt_in_stop) {
        g_usbmaster_ep = ep_api;
    } else {
        hid_log("[HID] No endpoint-stop service; dead interfaces cannot be reaped.\n");
    }

    hid_scan_endpoints();

    size_t hotplug_size = 0;
    const usbmaster_hotplug_api_t *hotplug =
        (const usbmaster_hotplug_api_t *)api->sqrm_service_get(
            "usbmaster_hotplug", &hotplug_size);
    if (hotplug && hotplug_size == sizeof(*hotplug)) {
        (void)hotplug->add_listener(&g_hid_listener);
    }
    return esuccess;
}
