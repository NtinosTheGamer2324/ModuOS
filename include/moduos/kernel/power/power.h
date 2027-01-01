#pragma once

#define POWER_SHUTDOWN 0
#define POWER_REBOOT 1

void power_devfs_init();
int power_register_shutdown_hook(void (*fn)(void));

