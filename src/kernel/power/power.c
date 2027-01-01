
#include "moduos/kernel/security/cap.h"
#include "moduos/kernel/power/power.h"
#include "moduos/fs/devfs.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/errno.h"
#include "moduos/drivers/power/ACPI.h"
#include "moduos/kernel/process/process.h"

#define MAX_SHUTDOWN_HOOKS 8

static void (*g_shutdown_hooks[MAX_SHUTDOWN_HOOKS])(void);
static int g_shutdown_hook_count;

int power_register_shutdown_hook(void (*fn)(void)) {
    if (!fn || g_shutdown_hook_count >= MAX_SHUTDOWN_HOOKS)
        return -1;
    g_shutdown_hooks[g_shutdown_hook_count++] = fn;
    return 0;
}

static void run_shutdown_hooks(void) {
    for (int i = 0; i < g_shutdown_hook_count; i++)
        g_shutdown_hooks[i]();
}

static ssize_t power_invoke( void *ctx, const void *in_buf, size_t in_size, void *out_buf, size_t out_size) {
    (void)ctx;
    (void)out_buf;
    (void)out_size;

    process_t *caller = process_get_current();

    if (!caller || !capable(CAP_POWER))
        return -EPERM;

    if (!in_buf || in_size != sizeof(int))
        return -EINVAL;

    int action;
    memcpy(&action, in_buf, sizeof(action));

    switch (action) {
        case POWER_SHUTDOWN:
            run_shutdown_hooks();
            acpi_shutdown();
            return 0;

        case POWER_REBOOT:
            run_shutdown_hooks();
            acpi_reboot();
            return 0;

        default:
            return -EINVAL;
    }
}

static devfs_device_ops_t power_ops = {
    .name = "power",
    .invoke = power_invoke,
};

void power_devfs_init(void) {
    devfs_owner_t owner = {
        .kind = DEVFS_OWNER_KERNEL,
        .id = "kernel"
    };

    devfs_register_path("power", &power_ops, NULL, owner);
}
