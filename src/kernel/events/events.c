#include "moduos/kernel/events/events.h"
#include <stddef.h>
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/interrupts/irq_lock.h"
#include "moduos/kernel/interrupts/hlt_wait.h"
#include "moduos/kernel/spinlock.h"
#include "moduos/arch/AMD64/interrupts/timer.h"
#include "moduos/fs/devfs.h"

// Global event queue
EventQueue g_event_queue;
static spinlock_t g_event_queue_lock = {
    .v = 0,
#ifdef SPINLOCK_DEBUG
    .owner_cpu = (uint64_t)-1,
#endif
};
static uint8_t g_modifier_state = MOD_NONE;
static uint64_t g_keys_down[INPUT_SOURCE_COUNT];
static KeyCode g_module_keycodes[INPUT_SOURCE_COUNT][256];
static uint8_t g_module_keys_valid[INPUT_SOURCE_COUNT][256];
static uint8_t g_pointer_buttons[INPUT_SOURCE_COUNT];
static int32_t g_pointer_x;
static int32_t g_pointer_y;

// Current modifier state
static volatile uint8_t current_modifiers = MOD_NONE;

#define INPUT_REPEAT_DELAY_MS 500
#define INPUT_REPEAT_PERIOD_MS 30

static spinlock_t g_repeat_lock = {
    .v = 0,
#ifdef SPINLOCK_DEBUG
    .owner_cpu = (uint64_t)-1,
#endif
};
static Event g_repeat_event;   /* press being repeated */
static int g_repeat_armed;
static uint64_t g_repeat_due_ms;
static uint8_t g_repeat_source_id;

static spinlock_t g_input_state_lock = {
    .v = 0,
#ifdef SPINLOCK_DEBUG
    .owner_cpu = (uint64_t)-1,
#endif
};

static int input_key_is_down(KeyCode key) {
    uint64_t mask = 1ull << key;
    for (size_t source = 0; source < INPUT_SOURCE_COUNT; source++) {
        if (g_keys_down[source] & mask) return 1;
    }
    return 0;
}

static void input_update_key_state(Event *event, uint8_t source_id) {
    KeyCode key = event->data.keyboard.keycode;
    if (key <= KEY_UNKNOWN || key >= 64) {
        event->data.keyboard.modifiers = g_modifier_state;
        return;
    }

    uint64_t mask = 1ull << key;
    int pressed = event->type == EVENT_KEY_PRESSED;
    int was_down = input_key_is_down(key);
    if (pressed) g_keys_down[source_id] |= mask;
    else g_keys_down[source_id] &= ~mask;

    if ((key == KEY_CAPS_LOCK || key == KEY_NUM_LOCK ||
         key == KEY_SCROLL_LOCK) && pressed && !was_down) {
        if (key == KEY_CAPS_LOCK) g_modifier_state ^= MOD_CAPS;
        if (key == KEY_NUM_LOCK) g_modifier_state ^= MOD_NUM;
    }

    uint8_t modifiers = g_modifier_state & (MOD_CAPS | MOD_NUM);
    if (input_key_is_down(KEY_LEFT_SHIFT) ||
        input_key_is_down(KEY_RIGHT_SHIFT)) modifiers |= MOD_SHIFT;
    if (input_key_is_down(KEY_LEFT_CTRL) ||
        input_key_is_down(KEY_RIGHT_CTRL)) modifiers |= MOD_CTRL;
    if (input_key_is_down(KEY_LEFT_ALT) ||
        input_key_is_down(KEY_RIGHT_ALT)) modifiers |= MOD_ALT;
    if (input_key_is_down(KEY_LEFT_SUPER) ||
        input_key_is_down(KEY_RIGHT_SUPER)) modifiers |= MOD_SUPER;
    g_modifier_state = modifiers;
    event->data.keyboard.modifiers = g_modifier_state;
}

static void input_repeat_track_source(const Event *event,
                                      uint8_t source_id);

static char input_hid_ascii(uint8_t usage, uint8_t modifiers) {
    int shift = (modifiers & MOD_SHIFT) != 0;
    int caps = (modifiers & MOD_CAPS) != 0;
    if (usage >= 0x59 && usage <= 0x63 &&
        !(modifiers & MOD_NUM)) {
        return 0;
    }
    if (usage >= 0x04 && usage <= 0x1D) {
        char value = (char)('a' + usage - 0x04);
        return (shift != caps) ? (char)(value - 'a' + 'A') : value;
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

static KeyCode input_hid_keycode(uint8_t usage, uint8_t modifiers,
                                 KeyCode fallback) {
    if ((modifiers & MOD_NUM) || usage < 0x59 || usage > 0x63) {
        return fallback;
    }
    switch (usage) {
        case 0x59: return KEY_END;
        case 0x5A: return KEY_ARROW_DOWN;
        case 0x5B: return KEY_PAGE_DOWN;
        case 0x5C: return KEY_ARROW_LEFT;
        case 0x5D: return KEY_UNKNOWN;
        case 0x5E: return KEY_ARROW_RIGHT;
        case 0x5F: return KEY_HOME;
        case 0x60: return KEY_ARROW_UP;
        case 0x61: return KEY_PAGE_UP;
        case 0x62: return KEY_INSERT;
        case 0x63: return KEY_DELETE;
        default: return fallback;
    }
}

static void input_submit_event_internal(const Event *source,
                                        uint8_t source_id,
                                        bool module_source,
                                        bool track_repeat) {
    if (!source) return;
    if (source_id >= INPUT_SOURCE_COUNT) {
        source_id = INPUT_SOURCE_MODULE_DEFAULT;
    }
    Event event = *source;
    uint64_t flags;
    spinlock_lock_irqsave(&g_input_state_lock, &flags);
    if (event.type == EVENT_KEY_PRESSED ||
        event.type == EVENT_KEY_RELEASED) {
        uint8_t usage = event.data.keyboard.scancode;
        if (module_source && event.type == EVENT_KEY_RELEASED &&
            g_module_keys_valid[source_id][usage]) {
            event.data.keyboard.keycode =
                g_module_keycodes[source_id][usage];
        }
        input_update_key_state(&event, source_id);
        current_modifiers = g_modifier_state;
        if (module_source && event.type == EVENT_KEY_PRESSED) {
            event.data.keyboard.keycode = input_hid_keycode(
                usage, g_modifier_state, event.data.keyboard.keycode);
            g_module_keycodes[source_id][usage] =
                event.data.keyboard.keycode;
            g_module_keys_valid[source_id][usage] = 1;
            event.data.keyboard.ascii = input_hid_ascii(
                usage, g_modifier_state);
        } else if (module_source) {
            g_module_keys_valid[source_id][usage] = 0;
            event.data.keyboard.ascii = 0;
        }
    } else if (event.type == EVENT_MOUSE_MOVE ||
               event.type == EVENT_MOUSE_BUTTON ||
               event.type == EVENT_MOUSE_WHEEL) {
        g_pointer_buttons[source_id] = event.data.mouse.buttons;
        if (event.type == EVENT_MOUSE_MOVE) {
            g_pointer_x += event.data.mouse.delta_x;
            g_pointer_y += event.data.mouse.delta_y;
            if (g_pointer_x > INT16_MAX) g_pointer_x = INT16_MAX;
            if (g_pointer_x < INT16_MIN) g_pointer_x = INT16_MIN;
            if (g_pointer_y > INT16_MAX) g_pointer_y = INT16_MAX;
            if (g_pointer_y < INT16_MIN) g_pointer_y = INT16_MIN;
        }
        event.data.mouse.x = (int16_t)g_pointer_x;
        event.data.mouse.y = (int16_t)g_pointer_y;
        uint8_t buttons = 0;
        for (size_t index = 0; index < INPUT_SOURCE_COUNT; index++) {
            buttons |= g_pointer_buttons[index];
        }
        event.data.mouse.buttons = buttons;
    }
    spinlock_unlock_irqrestore(&g_input_state_lock, flags);

    event.timestamp = event.timestamp ? event.timestamp : get_system_ticks();
    (void)event_push(&event);
    devfs_input_push_event(&event);
    if (track_repeat) input_repeat_track_source(&event, source_id);
}

void input_submit_event(const Event *event) {
    input_submit_event_internal(event, 0, false, false);
}

void input_submit_event_from(const Event *event, uint8_t source_id) {
    input_submit_event_internal(event, source_id, true, true);
}

int32_t input_pointer_get_x(void) {
    uint64_t flags;
    spinlock_lock_irqsave(&g_input_state_lock, &flags);
    int32_t x = g_pointer_x;
    spinlock_unlock_irqrestore(&g_input_state_lock, flags);
    return x;
}

int32_t input_pointer_get_y(void) {
    uint64_t flags;
    spinlock_lock_irqsave(&g_input_state_lock, &flags);
    int32_t y = g_pointer_y;
    spinlock_unlock_irqrestore(&g_input_state_lock, flags);
    return y;
}

uint8_t input_pointer_get_buttons(void) {
    uint8_t buttons = 0;
    uint64_t flags;
    spinlock_lock_irqsave(&g_input_state_lock, &flags);
    for (size_t source = 0; source < INPUT_SOURCE_COUNT; source++) {
        buttons |= g_pointer_buttons[source];
    }
    spinlock_unlock_irqrestore(&g_input_state_lock, flags);
    return buttons;
}

static void input_repeat_track_source(const Event *e, uint8_t source_id) {
    if (!e || (e->type != EVENT_KEY_PRESSED && e->type != EVENT_KEY_RELEASED)) {
        return;
    }
    KeyCode key = e->data.keyboard.keycode;
    int pressed = e->type == EVENT_KEY_PRESSED;
    int modifier = (key >= KEY_LEFT_SHIFT && key <= KEY_RIGHT_ALT) ||
                   key == KEY_LEFT_SUPER || key == KEY_RIGHT_SUPER;
    int lock_key = key == KEY_CAPS_LOCK || key == KEY_NUM_LOCK ||
                   key == KEY_SCROLL_LOCK;

    uint64_t f;
    spinlock_lock_irqsave(&g_repeat_lock, &f);
    if (modifier) {
        g_repeat_event.data.keyboard.modifiers = e->data.keyboard.modifiers;
    } else if (lock_key) {
        /* Num Lock can change a held keypad key's scancode, so its release
         * would no longer match; drop the repeat instead. */
        if (pressed) g_repeat_armed = 0;
    } else if (pressed) {
        g_repeat_event = *e;
        g_repeat_source_id = source_id;
        g_repeat_armed = 1;
        g_repeat_due_ms = ticks_to_ms(get_system_ticks()) +
                          INPUT_REPEAT_DELAY_MS;
    } else if (source_id == g_repeat_source_id &&
               e->data.keyboard.scancode ==
                   g_repeat_event.data.keyboard.scancode &&
               e->data.keyboard.is_extended ==
                   g_repeat_event.data.keyboard.is_extended) {
        g_repeat_armed = 0;
    }
    spinlock_unlock_irqrestore(&g_repeat_lock, f);
}

void input_repeat_track(const Event *event) {
    input_repeat_track_source(event, 0);
}

void input_repeat_tick(void) {
    Event repeat;
    int due = 0;
    uint8_t source_id = 0;
    uint64_t f;

    spinlock_lock_irqsave(&g_repeat_lock, &f);
    if (g_repeat_armed) {
        uint64_t ticks = get_system_ticks();
        uint64_t now = ticks_to_ms(ticks);
        if (now >= g_repeat_due_ms) {
            g_repeat_due_ms = now + INPUT_REPEAT_PERIOD_MS;
            repeat = g_repeat_event;
            repeat.timestamp = ticks;
            source_id = g_repeat_source_id;
            due = 1;
        }
    }
    spinlock_unlock_irqrestore(&g_repeat_lock, f);

    /* Delivered unlocked: the TTY layer takes its own locks. */
    if (due) {
        input_submit_event_internal(&repeat, source_id, false, false);
    }
}

void event_init(void) {
    memset(&g_event_queue, 0, sizeof(EventQueue));
    g_event_queue.read_index = 0;
    g_event_queue.write_index = 0;
    g_event_queue.count = 0;
    current_modifiers = MOD_NONE;
    g_modifier_state = MOD_NONE;
    memset(g_keys_down, 0, sizeof(g_keys_down));
    memset(g_module_keycodes, 0, sizeof(g_module_keycodes));
    memset(g_module_keys_valid, 0, sizeof(g_module_keys_valid));
    memset(g_pointer_buttons, 0, sizeof(g_pointer_buttons));
    g_pointer_x = 0;
    g_pointer_y = 0;
}

bool event_push(Event *event) {
    if (!event) return false;

    uint64_t flags;
    spinlock_lock_irqsave(&g_event_queue_lock, &flags);

    // Check if queue is full
    if (g_event_queue.count >= EVENT_QUEUE_SIZE) {
        spinlock_unlock_irqrestore(&g_event_queue_lock, flags);
        return false; // Queue full, drop event
    }

    // Add event to queue
    g_event_queue.events[g_event_queue.write_index] = *event;
    g_event_queue.write_index = (g_event_queue.write_index + 1) % EVENT_QUEUE_SIZE;
    g_event_queue.count++;

    spinlock_unlock_irqrestore(&g_event_queue_lock, flags);
    return true;
}

bool event_poll(Event *out_event) {
    if (!out_event) return false;

    uint64_t flags;
    spinlock_lock_irqsave(&g_event_queue_lock, &flags);

    // Check if queue is empty
    if (g_event_queue.count == 0) {
        spinlock_unlock_irqrestore(&g_event_queue_lock, flags);
        return false;
    }

    // Get event from queue
    *out_event = g_event_queue.events[g_event_queue.read_index];
    g_event_queue.read_index = (g_event_queue.read_index + 1) % EVENT_QUEUE_SIZE;
    g_event_queue.count--;

    spinlock_unlock_irqrestore(&g_event_queue_lock, flags);
    return true;
}

Event event_wait(void) {
    Event event;
    
    // Wait until an event is available.
    // Syscalls enter with IF=0 (interrupt gate), so a bare HLT would deadlock.
    while (!event_poll(&event)) {
        hlt_wait_preserve_if();
    }
    
    return event;
}

bool event_pending(void) {
    uint64_t flags;
    spinlock_lock_irqsave(&g_event_queue_lock, &flags);
    bool pending = (g_event_queue.count > 0);
    spinlock_unlock_irqrestore(&g_event_queue_lock, flags);
    return pending;
}

void event_clear(void) {
    uint64_t flags;
    spinlock_lock_irqsave(&g_event_queue_lock, &flags);
    g_event_queue.read_index = 0;
    g_event_queue.write_index = 0;
    g_event_queue.count = 0;
    spinlock_unlock_irqrestore(&g_event_queue_lock, flags);
}

Event event_create_key_pressed(KeyCode keycode, uint8_t scancode, char ascii, uint8_t modifiers, bool extended) {
    Event event;
    event.type = EVENT_KEY_PRESSED;
    event.timestamp = 0; // TODO: Add system tick counter
    event.data.keyboard.keycode = keycode;
    event.data.keyboard.scancode = scancode;
    event.data.keyboard.ascii = ascii;
    event.data.keyboard.modifiers = modifiers;
    event.data.keyboard.is_extended = extended;
    return event;
}

Event event_create_key_released(KeyCode keycode, uint8_t scancode, uint8_t modifiers, bool extended) {
    Event event;
    event.type = EVENT_KEY_RELEASED;
    event.timestamp = 0; // TODO: Add system tick counter
    event.data.keyboard.keycode = keycode;
    event.data.keyboard.scancode = scancode;
    event.data.keyboard.ascii = 0;
    event.data.keyboard.modifiers = modifiers;
    event.data.keyboard.is_extended = extended;
    return event;
}

Event event_create_char_input(char c) {
    Event event;
    event.type = EVENT_CHAR_INPUT;
    event.timestamp = 0;
    event.data.keyboard.keycode = KEY_UNKNOWN;
    event.data.keyboard.scancode = 0;
    event.data.keyboard.ascii = c;
    event.data.keyboard.modifiers = current_modifiers;
    event.data.keyboard.is_extended = false;
    return event;
}

void event_update_modifiers(KeyCode keycode, bool pressed) {
    Event event = {0};
    event.type = pressed ? EVENT_KEY_PRESSED : EVENT_KEY_RELEASED;
    event.data.keyboard.keycode = keycode;
    uint64_t flags;
    spinlock_lock_irqsave(&g_input_state_lock, &flags);
    input_update_key_state(&event, 0);
    current_modifiers = g_modifier_state;
    spinlock_unlock_irqrestore(&g_input_state_lock, flags);
}

uint8_t event_get_modifiers(void) {
    uint64_t flags;
    spinlock_lock_irqsave(&g_input_state_lock, &flags);
    uint8_t modifiers = g_modifier_state;
    spinlock_unlock_irqrestore(&g_input_state_lock, flags);
    return modifiers;
}

KeyCode scancode_to_keycode(uint8_t scancode, bool extended) {
    if (extended) {
        // Extended scancodes (0xE0 prefix)
        switch (scancode) {
            case 0x75: return KEY_ARROW_UP;
            case 0x72: return KEY_ARROW_DOWN;
            case 0x6B: return KEY_ARROW_LEFT;
            case 0x74: return KEY_ARROW_RIGHT;
            case 0x7D: return KEY_PAGE_UP;
            case 0x7A: return KEY_PAGE_DOWN;
            case 0x6C: return KEY_HOME;
            case 0x69: return KEY_END;
            case 0x70: return KEY_INSERT;
            case 0x71: return KEY_DELETE;
            case 0x14: return KEY_RIGHT_CTRL;
            case 0x11: return KEY_RIGHT_ALT;
            case 0x1F: return KEY_LEFT_SUPER;   /* E0 1F  left GUI  */
            case 0x27: return KEY_RIGHT_SUPER;  /* E0 27  right GUI */
            default: return KEY_UNKNOWN;
        }
    } else {
        // Standard scancodes (PS/2 Set 2)
        switch (scancode) {
            case 0x76: return KEY_ESCAPE;
            case 0x05: return KEY_F1;
            case 0x06: return KEY_F2;
            case 0x04: return KEY_F3;
            case 0x0C: return KEY_F4;
            case 0x03: return KEY_F5;
            case 0x0B: return KEY_F6;
            case 0x83: return KEY_F7;
            case 0x0A: return KEY_F8;
            case 0x01: return KEY_F9;
            case 0x09: return KEY_F10;
            case 0x78: return KEY_F11;
            case 0x07: return KEY_F12;
            case 0x66: return KEY_BACKSPACE;
            case 0x0D: return KEY_TAB;
            case 0x5A: return KEY_ENTER;
            case 0x12: return KEY_LEFT_SHIFT;
            case 0x59: return KEY_RIGHT_SHIFT;
            case 0x14: return KEY_LEFT_CTRL;
            case 0x11: return KEY_LEFT_ALT;
            case 0x58: return KEY_CAPS_LOCK;
            case 0x77: return KEY_NUM_LOCK;
            case 0x7E: return KEY_SCROLL_LOCK;
            case 0x29: return KEY_SPACE;
            default: return KEY_UNKNOWN;
        }
    }
}
