// mdinit.c - Kernel/Hardware/Module Initialisation.

#include "moduos/kernel/mdinit.h"
#include "moduos/kernel/smp.h"
#include "moduos/arch/AMD64/gdt.h"

#include "moduos/kernel/kernel.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/debug.h"
#include "moduos/kernel/memory/memory.h"

#include "moduos/kernel/memory/paging.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/multiboot2.h"
#include "moduos/kernel/bootscreen.h"
#include "moduos/kernel/sqrm.h"
#include "moduos/kernel/blockdev.h"
#include "moduos/kernel/macros.h"
#include "moduos/kernel/panic.h"
#include "moduos/kernel/interrupts/fault.h"

#include "moduos/arch/AMD64/interrupts/idt.h"
#include "moduos/arch/AMD64/interrupts/irq.h"
#include "moduos/arch/AMD64/interrupts/pic.h"
#include "moduos/arch/AMD64/interrupts/timer.h"
#include "moduos/arch/AMD64/apic/apic.h"

#include "moduos/drivers/input/input.h"
#include "moduos/drivers/input/ps2/ps2.h"
#include "moduos/drivers/PCI/pci.h"
#include "moduos/drivers/Drive/vDrive.h"
#include "moduos/drivers/power/ACPI.h"
#include "moduos/drivers/graphics/VGA.h"
#include "moduos/drivers/graphics/fb_console.h"

#include "moduos/fs/fs.h"
#include "moduos/fs/fd.h"
#include "moduos/kernel/ipc/shm.h"
#include "moduos/fs/devfs.h"

#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/syscall/syscall.h"

#include "moduos/arch/AMD64/cpu_features.h"

// ------------------ DEVICE INIT (split) ------------------

// Storage stack needed for boot drive detection
static void storage_early_init(void);
// Late devices that are not required for boot drive detection
static void devices_late_init(void);

// Boot drive detection
static int detect_boot_drive(void);

// Provided by kernel.c (global)
extern int boot_drive_slot;

// From kernel.c (kept local to init)
static void com_print_hex64(uint64_t v) {
    const char hex[] = "0123456789abcdef";
    char buf[19];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; ++i) {
        buf[2 + i] = hex[(v >> ((15 - i) * 4)) & 0xF];
    }
    buf[18] = 0;
    com_write_string(COM1_PORT, buf);
}

static void com_print_dec64(uint64_t v) {
    char tmp[32];
    int pos = 0;
    if (v == 0) {
        com_write_string(COM1_PORT, "0");
        return;
    }
    while (v > 0 && pos < 31) {
        tmp[pos++] = '0' + (v % 10);
        v /= 10;
    }
    for (int i = pos - 1; i >= 0; i--) {
        char c[2] = { tmp[i], 0 };
        com_write_string(COM1_PORT, c);
    }
}

static inline void fpu_init(void) {
    __asm__ volatile (
        "fninit\n"
        "mov %%cr0, %%rax\n"
        "and $~0x4, %%rax\n"
        "mov %%rax, %%cr0\n"
        "mov %%cr4, %%rax\n"
        "or $0x600, %%rax\n"
        "mov %%rax, %%cr4\n"
        :
        :
        : "rax", "memory"
    );
}

static void Interrupts_Init(void) {
    COM_LOG_INFO(COM1_PORT, "Remapping PIC");
    pic_remap(0x20, 0x28);
    COM_LOG_OK(COM1_PORT, "PIC Remapped");

    COM_LOG_INFO(COM1_PORT, "Initializing CPU exception handlers");
    fault_init();
    COM_LOG_OK(COM1_PORT, "CPU exception handlers initialized");

    COM_LOG_INFO(COM1_PORT, "Initializing IRQs");
    irq_init();
    COM_LOG_OK(COM1_PORT, "Initialized IRQs");

    COM_LOG_INFO(COM1_PORT, "Initializing PIT");
    com_printf(COM1_PORT, "[INFO] Selected PIT Hz: %d\n", pit_hz);
    pit_init(pit_hz);
    COM_LOG_OK(COM1_PORT, "PIT initialized");

    COM_LOG_INFO(COM1_PORT, "Loading IDT");
    idt_load();
    COM_LOG_OK(COM1_PORT, "Loaded IDT");

    /* Interrupts are enabled after memory_system_init() so that any interrupt
     * handler (including fault paths) can safely call kmalloc. */
    COM_LOG_INFO(COM1_PORT, "IDT loaded, interrupts will be enabled after heap init");
}

/*
 * ACPI and the APIC come up before any driver so every handler registered
 * afterwards is routed straight to its final interrupt controller. Handlers
 * installed earlier (the PIT tick) are moved over by the backend switch.
 */
static void Interrupts_Apic_Init(void) {
    COM_LOG_INFO(COM1_PORT, "Initializing ACPI");
    if (acpi_init() == 0) {
        acpi_initialized = 1;
        COM_LOG_OK(COM1_PORT, "ACPI initialized");
    } else {
        COM_LOG_WARN(COM1_PORT, "ACPI initialization failed");
    }

    if (irq_enable_apic_backend() != 0) {
        COM_LOG_WARN(COM1_PORT, "APIC unavailable; staying on PIC/PIT");
        return;
    }
    COM_LOG_OK(COM1_PORT, "IRQ delivery switched to APIC");

    if (timer_apic_init() == 0) {
        COM_LOG_OK(COM1_PORT, "LAPIC timer active at %d Hz", (int)pit_hz);
    } else {
        COM_LOG_WARN(COM1_PORT, "LAPIC timer unavailable; PIT remains the system tick");
    }
}

// Boot screen (text-mode)
static void loading(void);

// Full init sequence
static uint64_t g_mdinit_mb2_ptr = 0;
uint64_t mdinit_get_mb2_ptr(void) { return g_mdinit_mb2_ptr; }

static void init(uint64_t mb2_ptr_init);

// ------------------ DEVICE INIT (split) ------------------

static void storage_early_init(void) {
    // PCI Initialization
    COM_LOG_INFO(COM1_PORT, "Initializing PCI subsystem");
    pci_init();
    COM_LOG_OK(COM1_PORT, "PCI subsystem initialized");

    // SQRM DRIVE modules attach discovered block devices to vDrive.
    COM_LOG_INFO(COM1_PORT, "Initializing vDrive unified drive interface");
    int vdrive_status = vdrive_init();

    if (vdrive_status == VDRIVE_SUCCESS || vdrive_status == VDRIVE_ERR_NO_DRIVES) {
        COM_LOG_OK(COM1_PORT, "vDrive subsystem initialized");
        vdrive_print_table();

        if (vdrive_get_count() == 0) {
            COM_LOG_INFO(COM1_PORT, "Storage drives will attach as SQRM modules load");
        }
    } else {
        COM_LOG_ERROR(COM1_PORT, "vDrive initialization failed");
    }
}

static void devices_late_init(void) {
    // DEVFS / $/dev devices
    //  - input:    $/dev/input/kbd0, $/dev/input/event0
    //  - serial:   $/dev/serial/com1 .. com4
    //  - power:    $/dev/power
    //  - graphics: $/dev/mvc3/mvi0 - Not initialsed here, MVC3 is a seperate Kernel Module.
    COM_LOG_INFO(COM1_PORT, "Initializing Userland Power Device");
    power_devfs_init();

    COM_LOG_INFO(COM1_PORT, "Initializing Userland COM Device");
    com_devfs_init();     // $/dev/serial/com1..com4

    COM_LOG_INFO(COM1_PORT, "Initializing legacy DevFS GUI thing");
    devfs_gui_init(); // DEPRECATED BUT KEPT FOR BACKWARDS COMPATIBILITY -- USE USERFS

    COM_LOG_INFO(COM1_PORT, "Initializing input subsystem");
    input_init();
}

// Old VGA Text mode Boot screen splash
static void loading(void) {
    VGA_Write("\n");
    VGA_Write("\n");
    VGA_Write("\\cp      $$\\      $$\\                 $$\\            $$$$$$\\   $$$$$$\\  \\rr\n");
    VGA_Write("\\cp      $$$\\    $$$ |                $$ |          $$  __$$\\ $$  __$$\\ \\rr\n");
    VGA_Write("\\cp      $$$$\\  $$$$ | $$$$$$\\   $$$$$$$ |$$\\   $$\\ $$ /  $$ |$$ /  \\__|\\rr\n");
    VGA_Write("\\cp      $$\\$$\\$$ $$ |$$  __$$\\ $$  __$$ |$$ |  $$ |$$ |  $$ |\\$$$$$$\\  \\rr\n");
    VGA_Write("\\cp      $$ \\$$$  $$ |$$ /  $$ |$$ /  $$ |$$ |  $$ |$$ |  $$ | \\____$$\\ \\rr\n");
    VGA_Write("\\cp      $$ |\\$  /$$ |$$ |  $$ |$$ |  $$ |$$ |  $$ |$$ |  $$ |$$\\   $$ |\\rr\n");
    VGA_Write("\\cp      $$ | \\_/ $$ |\\$$$$$$  |\\$$$$$$$ |\\$$$$$$  | $$$$$$  |\\$$$$$$  |\\rr\n");
    VGA_Write("\\cp      \\__|     \\__| \\______/  \\_______| \\______/  \\______/  \\______/ \\rr");
    VGA_Write("\\ccv0.7.0\\rr\n");
    VGA_Write("\\cp                                                                          \\rr\n");
    VGA_Write("\\cc                                   Booting...                         \\rr\n\n");
    VGA_Write("\n");
    VGA_Write("\n");
    VGA_Write("\n");
    VGA_Write("\n");
    VGA_Write("\n");
    VGA_Write("\n");
    VGA_Write("\n");
    VGA_Write("\n");
    VGA_Write("\n");
    VGA_Write("\n");
    VGA_Write("\n\\cw\\bb                      New Technologies Software 2027                            \\rr");
}

// ------------------ BOOT DRIVE DETECTION ------------------
static int detect_boot_drive(void) {
    com_write_string(COM1_PORT, "[INFO] Scanning drives for boot marker: /ModuOS/System64/mdsys.sqr\n");
    
    int drive_count = vdrive_get_count();

    if (drive_count == 0) {
        COM_LOG_WARN(COM1_PORT, "No drives available for boot detection!");
        return -1;
    }

    com_write_string(COM1_PORT, "[INFO] Scanning ");
    char count_str[4];
    count_str[0] = '0' + drive_count;
    count_str[1] = ' ';
    count_str[2] = '\0';
    com_write_string(COM1_PORT, count_str);
    com_write_string(COM1_PORT, "vDrives...\n");

    for (int vdrive_id = 0; vdrive_id < VDRIVE_MAX_DRIVES; vdrive_id++) {
        vdrive_t *drive = vdrive_get(vdrive_id);

        if (!drive || !vdrive_is_ready(vdrive_id)) {
            continue;
        }

        com_write_string(COM1_PORT, "[INFO] Checking vDrive ");
        char id_str[4];
        id_str[0] = '0' + vdrive_id;
        id_str[1] = ' ';
        id_str[2] = '(';
        id_str[3] = '\0';
        com_write_string(COM1_PORT, id_str);
        com_write_string(COM1_PORT, vdrive_get_backend_string(drive->backend));
        com_write_string(COM1_PORT, " - ");
        com_write_string(COM1_PORT, drive->model);
        com_write_string(COM1_PORT, ")...\n");

        int slot = -1;

        /* Optical drives are handled as whole-disk ISO9660 (no partition scan). */
        if (drive->type == VDRIVE_TYPE_SATA_OPTICAL) {
            com_write_string(COM1_PORT, "[INFO] Optical drive detected, trying ISO9660...\n");
            slot = fs_mount_drive(vdrive_id, 0, FS_TYPE_ISO9660);

            if (slot < 0) {
                com_write_string(COM1_PORT, "[INFO] ISO9660 mount failed (slot=");
                char tmp[16];
                itoa(slot, tmp, 10);
                com_write_string(COM1_PORT, tmp);
                com_write_string(COM1_PORT, ")\n");
                continue;
            }
            com_write_string(COM1_PORT, "[INFO] ISO9660 mounted successfully\n");
        } else {
            /* Hard drives: scan MBR partitions first, then fall back to whole disk.
             * This avoids the "only checks partition 1" issue.
             */
            com_write_string(COM1_PORT, "[INFO] Hard drive detected, scanning partitions for boot marker...\n");

            int found = 0;
            for (int part_no = 1; part_no <= 4; part_no++) {
                uint32_t start_lba = 0, sectors = 0;
                uint8_t ptype = 0;
                if (fs_mbr_get_partition(vdrive_id, part_no, &start_lba, &sectors, &ptype) != 0) {
                    continue;
                }
                if (start_lba == 0 || sectors == 0 || ptype == 0x00) continue;

                com_write_string(COM1_PORT, "[INFO] Trying vDrive ");
                id_str[0] = '0' + vdrive_id;
                id_str[1] = '\0';
                com_write_string(COM1_PORT, id_str);
                com_write_string(COM1_PORT, " partition P");
                char pbuf[4]; itoa(part_no, pbuf, 10);
                com_write_string(COM1_PORT, pbuf);
                com_write_string(COM1_PORT, " (LBA=");
                char lb[16]; itoa((int)start_lba, lb, 10);
                com_write_string(COM1_PORT, lb);
                com_write_string(COM1_PORT, ")...\n");

                slot = fs_mount_drive(vdrive_id, start_lba, FS_TYPE_UNKNOWN);
                if (slot < 0) continue;

                fs_mount_t* m = fs_get_mount(slot);
                if (m && m->valid && fs_file_exists(m, "/ModuOS/System64/mdsys.sqr")) {
                    found = 1;
                    break;
                }

                fs_unmount_slot(slot);
                slot = -1;
            }

            if (!found) {
                com_write_string(COM1_PORT, "[INFO] No boot marker in MBR partitions, trying whole disk...\n");
                slot = fs_mount_drive(vdrive_id, 0, FS_TYPE_UNKNOWN);

                if (slot < 0) {
                    com_write_string(COM1_PORT, "[INFO] vDrive ");
                    id_str[0] = '0' + vdrive_id;
                    id_str[1] = '\0';
                    com_write_string(COM1_PORT, id_str);
                    com_write_string(COM1_PORT, " mount failed (slot=");
                    char tmp[16];
                    itoa(slot, tmp, 10);
                    com_write_string(COM1_PORT, tmp);
                    com_write_string(COM1_PORT, ")\n");
                    continue;
                }
            } else {
                com_write_string(COM1_PORT, "[OK] Boot marker found on a partition\n");
            }
        }

        if (slot < 0) {
            com_write_string(COM1_PORT, "[INFO] vDrive ");
            id_str[0] = '0' + vdrive_id;
            id_str[1] = '\0';
            com_write_string(COM1_PORT, id_str);
            com_write_string(COM1_PORT, " No valid filesystem\n");
            continue;
        }

        fs_mount_t* mount = fs_get_mount(slot);
        if (!mount || !mount->valid) {
            com_write_string(COM1_PORT, "[INFO] vDrive ");
            id_str[0] = '0' + vdrive_id;
            id_str[1] = '\0';
            com_write_string(COM1_PORT, id_str);
            com_write_string(COM1_PORT, " Mount invalid\n");
            fs_unmount_slot(slot);
            continue;
        }

        const char* fs_name = fs_type_name(mount->type);
        com_write_string(COM1_PORT, "[INFO] vDrive ");
        id_str[0] = '0' + vdrive_id;
        id_str[1] = '\0';
        com_write_string(COM1_PORT, id_str);
        com_write_string(COM1_PORT, " Found ");
        com_write_string(COM1_PORT, fs_name);
        com_write_string(COM1_PORT, " filesystem\n");

        com_write_string(COM1_PORT, "[INFO] Checking for boot marker...\n");
        if (fs_file_exists(mount, "/ModuOS/System64/mdsys.sqr")) {
            com_write_string(COM1_PORT, "[OK] Boot drive found on vDrive ");
            id_str[0] = '0' + vdrive_id;
            id_str[1] = '\0';
            com_write_string(COM1_PORT, id_str);
            com_write_string(COM1_PORT, "\n");

            com_write_string(COM1_PORT, "     Model: ");
            com_write_string(COM1_PORT, drive->model);
            com_write_string(COM1_PORT, "\n");

            com_write_string(COM1_PORT, "     Type:  ");
            com_write_string(COM1_PORT, vdrive_get_type_string(drive->type));
            com_write_string(COM1_PORT, "\n");

            com_write_string(COM1_PORT, "     FS:    ");
            com_write_string(COM1_PORT, fs_name);
            com_write_string(COM1_PORT, "\n");

            com_write_string(COM1_PORT, "     Slot:  ");
            id_str[0] = '0' + slot;
            id_str[1] = '\0';
            com_write_string(COM1_PORT, id_str);
            com_write_string(COM1_PORT, "\n");

            boot_drive_slot = slot;
            return vdrive_id;
        }

        com_write_string(COM1_PORT, "[INFO] vDrive ");
        id_str[0] = '0' + vdrive_id;
        id_str[1] = '\0';
        com_write_string(COM1_PORT, id_str);
        com_write_string(COM1_PORT, " Boot marker not found\n");

        com_write_string(COM1_PORT, "[INFO] Unmounting non-boot drive\n");
        fs_unmount_slot(slot);
    }

    // No boot drive found
    // that's an issue.
    COM_LOG_CRIT(COM1_PORT, "No boot drive detected!!!");

    panic(
        "BOOT DISK NOT PRESENT",
        "The boot disk or drive was not detected during boot.",
        "Is the correct driver installed?\n"
        "Does initmod.tpk include the disk driver?",
        "DISK",
        "BOOT_DISK_NOT_PRESENT",
        6
    );

    return -1;
}

// Memory smoke test helper
void memory_smoke_test(void) {
    COM_LOG_INFO(COM1_PORT, "Running memory smoke tests...");
    
    // Test 1: Simple allocation
    com_write_string(COM1_PORT, "[TEST] Allocating 8 KiB...\n");
    void *p1 = kmalloc(8192);
    if (p1) {
        COM_LOG_OK(COM1_PORT, "8 KiB allocation successful");
        
        // Write to memory to verify it's usable
        char *test = (char *)p1;
        for (int i = 0; i < 8192; i++) {
            test[i] = (char)(i & 0xFF);
        }
        
        // Verify writes
        int verify_ok = 1;
        for (int i = 0; i < 8192; i++) {
            if (test[i] != (char)(i & 0xFF)) {
                verify_ok = 0;
                break;
            }
        }
        
        if (verify_ok) {
            COM_LOG_OK(COM1_PORT, "Memory write/read test passed");
        } else {
            COM_LOG_ERROR(COM1_PORT, "Memory write/read test FAILED");
        }
        
        com_write_string(COM1_PORT, "[TEST] Freeing memory...\n");
        kfree(p1);
        COM_LOG_OK(COM1_PORT, "Memory freed");
    } else {
        COM_LOG_ERROR(COM1_PORT, "kmalloc failed!");
        return;
    }
    
    // Test 2: Multiple allocations
    com_write_string(COM1_PORT, "[TEST] Multiple allocations...\n");
    void *ptrs[5];
    int alloc_ok = 1;
    
    for (int i = 0; i < 5; i++) {
        ptrs[i] = kmalloc(1024);
        if (!ptrs[i]) {
            alloc_ok = 0;
            break;
        }
    }
    
    if (alloc_ok) {
        COM_LOG_OK(COM1_PORT, "Multiple allocations successful");
        for (int i = 0; i < 5; i++) {
            kfree(ptrs[i]);
        }
    } else {
        COM_LOG_ERROR(COM1_PORT, "Multiple allocations FAILED");
    }
    
    // Test 3: kzalloc (zeroed allocation)
    com_write_string(COM1_PORT, "[TEST] Testing kzalloc...\n");
    void *zero_mem = kzalloc(2048);
    if (zero_mem) {
        uint8_t *bytes = (uint8_t *)zero_mem;
        int all_zero = 1;
        for (int i = 0; i < 2048; i++) {
            if (bytes[i] != 0) {
                all_zero = 0;
                break;
            }
        }
        
        if (all_zero) {
            COM_LOG_OK(COM1_PORT, "kzalloc zeroes memory correctly");
        } else {
            COM_LOG_ERROR(COM1_PORT, "kzalloc FAILED to zero memory");
        }
        kfree(zero_mem);
    } else {
        COM_LOG_ERROR(COM1_PORT, "kzalloc allocation failed");
    }
    
    // Print memory statistics
    com_write_string(COM1_PORT, "[INFO] Total physical frames: ");
    com_print_dec64(phys_total_frames());
    com_write_string(COM1_PORT, "\n");
    
    COM_LOG_OK(COM1_PORT, "Memory smoke tests complete!");
    com_write_string(COM1_PORT, "[INFO] Note: kfree() tests skipped (will be tested later)\n");
}

// Init
static void init(uint64_t mb2_ptr_init) {
    g_mdinit_mb2_ptr = mb2_ptr_init;
    // Initialize COM ports FIRST for early debug output
    com_early_init(COM1_PORT);
    com_early_init(COM2_PORT);

    COM_LOG_INFO(COM1_PORT, "COM1 and COM2 early initialized");

    VGA_Clear();
    loading();

    // Full initialization with testing (loopback test)
    COM_LOG_INFO(COM1_PORT, "Running COM1 loopback test...");
    if (com_init(COM1_PORT) == 0) {
        COM_LOG_OK(COM1_PORT, "COM1 loopback test PASSED");
    } else {
        COM_LOG_WARN(COM1_PORT, "COM1 loopback test FAILED (VirtualBox/some hardware doesn't support loopback, but port works fine for output)");
    }

    COM_LOG_INFO(COM2_PORT, "Running COM2 loopback test...");
    if (com_init(COM2_PORT) == 0) {
        COM_LOG_OK(COM2_PORT, "COM2 loopback test PASSED");
    } else {
        COM_LOG_WARN(COM2_PORT, "COM2 loopback test FAILED (VirtualBox/some hardware doesn't support loopback, but port works fine for output)");
    }

    // Initialize interrupt system
    Interrupts_Init();

    COM_LOG(COM1_PORT, "Initializing FPU");
    fpu_init();
    COM_LOG_OK(COM1_PORT, "Successfully Initialized FPU");

    
    COM_LOG(COM1_PORT, "Enabling CPU features");

    cpu_features_t cpu_features;
    cpu_detect_features(&cpu_features);

    int cfrc = cpu_enable_features(&cpu_features);

    switch (cfrc) {
    case CPU_ENABLE_OK:
        COM_LOG_OK(COM1_PORT, "CPU Features Successfully enabled!");
        break;
    case CPU_ENABLE_ERR_CR4_FXSR:
        COM_LOG_ERROR(COM1_PORT, "CPU Features ERROR: CR4 FXSR");
        break;
    case CPU_ENABLE_ERR_CR4_XSAVE:
        COM_LOG_ERROR(COM1_PORT, "CPU Features ERROR: CR4 XSAVE");
        break;
    case CPU_ENABLE_ERR_XCR0:
        COM_LOG_ERROR(COM1_PORT, "CPU Features ERROR: XCR0");
        break;
    default:
        COM_LOG_ERROR(COM1_PORT, "CPU Features UNKNOWN ERROR");
        break;
    }


    // Debug: show multiboot pointer
    com_write_string(COM1_PORT, "\n=== MEMORY INITIALIZATION ===\n");
    com_write_string(COM1_PORT, "[MEM] Multiboot2 pointer: ");
    com_print_hex64(mb2_ptr_init);
    com_write_string(COM1_PORT, "\n");

    // Initialize memory system (phys allocator + paging + heap)
    memory_system_init((void*)(uintptr_t)mb2_ptr_init);

    /* Now that the heap is ready, it is safe to enable hardware interrupts. */
    COM_LOG_INFO(COM1_PORT, "Enabling CPU interrupts");
    __asm__ volatile("sti");
    COM_LOG_OK(COM1_PORT, "CPU interrupts enabled!");

    /* Initialize SMBIOS table pointers from Multiboot2, so bootscreen can pick correct branding. */
    md64api_init_smbios_from_mb2((void*)(uintptr_t)mb2_ptr_init);

    // If framebuffer is available already, show a splash immediately (no FS required).
    if (VGA_GetFrameBufferMode() == FB_MODE_GRAPHICS) {
        bootscreen_show_early();
        VGA_SetSplashLock(true);
    }
    bootscreen_progress_update(8, "Checking memory");

    com_write_string(COM1_PORT, "[KERNEL] memory_system_init() returned!\n");
    com_write_string(COM1_PORT, "[KERNEL] Starting memory smoke tests...\n");

    // Run memory smoke tests
    // Memory smoke tests (declared in memory.c)
    memory_smoke_test();
    com_write_string(COM1_PORT, "=== MEMORY INITIALIZATION COMPLETE ===\n\n");
    bootscreen_progress_update(20, "Starting interrupt controller");

    Interrupts_Apic_Init();

    // Temporarily lift the splash lock so storage discovery diagnostics are
    // visible on the physical screen (VGA_Write*), not just on COM1. This
    // matters on real hardware where a serial cable/adapter often isn't
    // available - the screen becomes the only debug output.
    bool storage_splash_was_locked = (VGA_GetFrameBufferMode() == FB_MODE_GRAPHICS);
    if (storage_splash_was_locked) {
        VGA_SetSplashLock(false);
        VGA_Writef("\n[BOOT] Preparing storage for SQRM modules...\n");
    }
    bootscreen_progress_update(28, "Probing storage devices");

    storage_early_init();

    // Register vDrives as block devices (first-party)
    blockdev_register_vdrives();

    // Initialize filesystem layer (VFS)
    bootscreen_progress_update(42, "Starting filesystem");
    COM_LOG_INFO(COM1_PORT, "Initializing filesystem layer");
    fs_init();
    fd_init();
    shm_init();
    COM_LOG_OK(COM1_PORT, "Filesystem layer initialized");

    /* Publish the event queues before enabling the keyboard IRQ. */
    devfs_input_init();

    /* Panic input and early module diagnostics must work before bootstrap
     * modules are loaded. The regular input pass below reuses this keyboard. */
    input_keyboard_init();

    // Bootstrap SQRM modules bundled in the multiboot2 initmod.tpk. FS modules
    // there must register before boot-drive detection, which has no on-disk
    // module directory to scan yet. sqrm_load_early_drivers() below skips
    // this pass once it has run.
    bootscreen_progress_update(54, "Loading core modules");
    sqrm_load_initmod();

    // Detect boot drive as soon as VFS and bootstrap modules are ready.
    // Built-in filesystems are tried first; bootstrap FS modules act as the
    // fallback when the in-kernel drivers are not compiled in.
    bootscreen_progress_update(64, "Detecting boot drive");
    com_write_string(COM1_PORT, "\n=== BOOT DRIVE DETECTION ===\n");
    boot_drive_index = detect_boot_drive();

    if (boot_drive_index >= 0) {
        com_write_string(COM1_PORT, "\n[OK] Boot drive: vDrive ");
        char id[4];
        id[0] = '0' + boot_drive_index;
        id[1] = '\0';
        com_write_string(COM1_PORT, id);
        com_write_string(COM1_PORT, "\n");
    } else {
        COM_LOG_ERROR(COM1_PORT, "Failed to detect boot drive!");
    }

    com_write_string(COM1_PORT, "=== BOOT DRIVE DETECTION COMPLETE ===\n\n");

    // Redraw splash now that the boot ISO is mounted (vendor/CPU-specific BMP).
    if (VGA_GetFrameBufferMode() == FB_MODE_GRAPHICS) {
        bootscreen_progress_update(72, "Loading boot artwork");
        /* Allow bootscreen_show() to draw over the early burn-in splash. */
        VGA_SetSplashLock(false);

        if (bootscreen_show((void*)(uintptr_t)mb2_ptr_init) == 0) {
            /* After the BMP is drawn, keep the logo via overlay instead of freezing the framebuffer. */
            /* Disabled: overlay redraw has caused intermittent early-boot faults */
            bootscreen_overlay_set_enabled(0);
        }

        /* Do NOT re-enable splash lock here; let normal console output work. */
    }

    // Load SQRM early drivers: Graphics, then DRIVE (storage controllers),
    // then FS drivers, scanned from the now-mounted boot filesystem.
    bootscreen_progress_update(80, "Loading graphics and storage drivers");
    sqrm_load_early_drivers();

    // External filesystem/drive drivers may have registered during SQRM
    // early loading. Rescan so additional drives/partitions (e.g., ext2 HDD,
    // or a drive brought up by a third-party DRIVE .sqrm module) become
    // available automatically.
    bootscreen_progress_update(88, "Scanning devices");
    fs_rescan_all();

    // Load the rest of SQRM modules (USB/NET/AUDIO/etc).
    bootscreen_progress_update(92, "Loading USB and network drivers");
    sqrm_load_late_drivers();

    // Late device init (PS/2/input/etc.)
    bootscreen_progress_update(95, "Starting input devices");
    devices_late_init();

    // Initialize process management system
    bootscreen_progress_update(97, "Starting processes");
    COM_LOG_INFO(COM1_PORT, "Initializing process management");

    /* GDT must be loaded first: writing a segment register in long mode zeros
     * the hidden base, which would clobber any MSR write done beforehand.
     * smp_init_bsp_early() sets GS_BASE after the GDT is stable. */
    amd64_gdt_init();

    /* Set up per-CPU GS base for BSP after the GDT is in place. */
    smp_init_bsp_early();

    // Use new POSIX-compliant process system
    process_management_init();
    syscall_init();

    /* Bring APs online only after the BSP's GDT/TSS, vector table, paging,
     * per-CPU state and APIC are fully initialized. APs idle until process
     * scheduling is moved off the BSP. */
    smp_init_aps();

    COM_LOG_OK(COM1_PORT, "Process management initialized");
    bootscreen_progress_update(100, "Ready");

}

void mdinit_run(uint64_t mb2_ptr) {
    init(mb2_ptr);
}
