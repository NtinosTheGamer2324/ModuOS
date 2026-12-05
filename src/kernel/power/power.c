
#include "moduos/kernel/power/power.h"
#include "moduos/fs/devfs.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/errno.h"
#include "moduos/drivers/power/ACPI.h"
#include "moduos/kernel/process/process.h"

static ssize_t power_invoke( void *ctx, const void *in_buf, size_t in_size, void *out_buf, size_t out_size) {
    (void)ctx;
    (void)out_buf;
    (void)out_size;

    process_t *caller = process_get_current();

    if (!caller || caller->uid != 0 || caller->euid != 0)
        return -EPERM;

    if (!in_buf || in_size != sizeof(int))
        return -EINVAL;

    int action;
    memcpy(&action, in_buf, sizeof(action));

    switch (action) {
        case POWER_SHUTDOWN:
            acpi_shutdown();
            return 0;

        case POWER_REBOOT:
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
