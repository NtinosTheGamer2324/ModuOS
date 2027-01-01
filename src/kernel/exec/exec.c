//exec.c
#include "moduos/kernel/exec.h"
/* Kernel shell removed - exec spawns userland processes */
#include "moduos/fs/fs.h"
#include "moduos/fs/hvfs.h"
#include "moduos/fs/path.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/memory/memory.h"
#include "moduos/kernel/loader/elf.h"
// #include "moduos/kernel/process/process.h"  // OLD
#include "moduos/kernel/process/process.h"
#include "moduos/drivers/graphics/VGA.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/memory/usercopy.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/kernel/process/process_new.h"

#define MAX_ARGS 32

/* Linux-like limit for argv+envp bytes */
#define ARG_MAX (128 * 1024)

#include "moduos/kernel/errno.h"

/* Parse command line into dynamically allocated argv array */
static int parse_args_dynamic(const char *cmdline, char ***out_argv, int max_args) {
    int argc = 0;
    const char *p = cmdline;
    
    // Allocate argv array (array of pointers)
    char **argv = (char **)kmalloc(max_args * sizeof(char *));
    if (!argv) {
        com_write_string(COM1_PORT, "[EXEC] Failed to allocate argv array\n");
        return -1;
    }
    
    while (*p && argc < max_args - 1) {
        // Skip leading spaces
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        
        // Count argument length
        const char *arg_start = p;
        size_t arg_len = 0;
        
        if (*p == '"') {
            p++; // Skip opening quote
            arg_start = p;
            while (*p && *p != '"') {
                arg_len++;
                p++;
            }
            if (*p == '"') p++; // Skip closing quote
        } else {
            while (*p && *p != ' ' && *p != '\t') {
                arg_len++;
                p++;
            }
        }
        
        // Allocate memory for this argument string
        argv[argc] = (char *)kmalloc(arg_len + 1);
        if (!argv[argc]) {
            com_write_string(COM1_PORT, "[EXEC] Failed to allocate argument string\n");
            // Free previously allocated strings
            for (int i = 0; i < argc; i++) {
                kfree(argv[i]);
            }
            kfree(argv);
            return -1;
        }
        
        // Copy the argument
        memcpy(argv[argc], arg_start, arg_len);
        argv[argc][arg_len] = '\0';
        argc++;
    }
    
    argv[argc] = NULL; // Null-terminate argv array
    *out_argv = argv;
    return argc;
}

/* Free dynamically allocated argv */
static void free_argv(char **argv, int argc) {
    if (!argv) return;
    
    for (int i = 0; i < argc; i++) {
        if (argv[i]) {
            kfree(argv[i]);
        }
    }
    kfree(argv);
}

int exec_run(const char *args, int wait_for_exit) {

    com_write_string(COM1_PORT, "\n[EXEC] ===== START EXEC COMMAND =====\n");
    
    // Skip leading spaces
    while (*args == ' ') args++;

    if (*args == '\0') {
        return -1;
    }

    extern int boot_drive_slot;
    int slot = boot_drive_slot;

    if (slot < 0) {
        return -1;
    }

    // Get mount from kernel mount table
    fs_mount_t* mount = fs_get_mount(slot);
    if (!mount || !mount->valid) {
        return -1;
    }

    // Parse arguments dynamically
    char **argv = NULL;
    int argc = parse_args_dynamic(args, &argv, MAX_ARGS);
    
    if (argc < 0) {
        return -1;
    }
    
    if (argc == 0) {
         // No command provided
        free_argv(argv, argc);
        return -1;
    }
    
    com_write_string(COM1_PORT, "[EXEC] Parsed ");
    char num_buf[12];
    itoa(argc, num_buf, 10);
    com_write_string(COM1_PORT, num_buf);
    com_write_string(COM1_PORT, " arguments:\n");
    for (int i = 0; i < argc; i++) {
        com_write_string(COM1_PORT, "[EXEC]   argv[");
        itoa(i, num_buf, 10);
        com_write_string(COM1_PORT, num_buf);
        com_write_string(COM1_PORT, "] = \"");
        com_write_string(COM1_PORT, argv[i]);
        com_write_string(COM1_PORT, "\"\n");
    }

    // Build normalized absolute path for the executable
    char exec_path[256];
    // Get current working directory from this CPU's current process
    process_t *cur = process_get_current();
    const char *cwd = cur ? cur->cwd : "/";
    join_path(cwd, argv[0], exec_path);

    com_write_string(COM1_PORT, "[EXEC] Path: ");
    com_write_string(COM1_PORT, exec_path);
    com_write_string(COM1_PORT, "\n");

    // Check existence
    com_write_string(COM1_PORT, "[EXEC] Checking if file exists...\n");
    if (!fs_file_exists(mount, exec_path)) {
        com_write_string(COM1_PORT, "[EXEC] File not found\n");
        free_argv(argv, argc);
        return -1;
    }
    com_write_string(COM1_PORT, "[EXEC] File exists\n");

    // Stat the file
    com_write_string(COM1_PORT, "[EXEC] Getting file info...\n");
    fs_file_info_t info;
    if (fs_stat(mount, exec_path, &info) != 0) {
        com_write_string(COM1_PORT, "[EXEC] fs_stat failed\n");
        free_argv(argv, argc);
        return -1;
    }
    com_write_string(COM1_PORT, "[EXEC] Got file info\n");

    if (info.is_directory) {
        com_write_string(COM1_PORT, "[EXEC] Error: Cannot exec a directory\n");
        free_argv(argv, argc);
        return -1;
    }

    char size_str[16];
    itoa(info.size, size_str, 10);
    com_write_string(COM1_PORT, "[EXEC] File size: ");
    com_write_string(COM1_PORT, size_str);
    com_write_string(COM1_PORT, " bytes\n");

    // Read file (HVFS cached)
    com_write_string(COM1_PORT, "[EXEC] Calling hvfs_read...\n");
    void *buffer = NULL;
    size_t bytes_read = 0;
    if (fs_perm_check(fs_get_mount(boot_drive_slot), exec_path, 1) != 0) {
        com_write_string(COM1_PORT, "[EXEC] permission denied\n");
        free_argv(argv, argc);
        return -1;
    }
    int hvrc = hvfs_read(boot_drive_slot, exec_path, &buffer, &bytes_read);
    if (hvrc != 0 || !buffer) {
        com_write_string(COM1_PORT, "[EXEC] hvfs_read FAILED\n");
        free_argv(argv, argc);
        return -1;
    }

    com_write_string(COM1_PORT, "[EXEC] hvfs_read succeeded, read ");
    itoa(bytes_read, size_str, 10);
    com_write_string(COM1_PORT, size_str);
    com_write_string(COM1_PORT, " bytes\n");

    /* PT_INTERP: the kernel maps the executable and ld-moduos together and
     * enters the interpreter; argv stays exactly what the caller passed. */
    char interp_path[256];
    void *ibuf = NULL;
    size_t ibread = 0;
    int has_interp = elf_get_interp_path(buffer, bytes_read, interp_path, sizeof(interp_path));
    if (has_interp < 0) {
        com_write_string(COM1_PORT, "[EXEC] Failed to parse ELF interpreter\n");
        hvfs_free(boot_drive_slot, exec_path, buffer);
        free_argv(argv, argc);
        return -1;
    }

    if (has_interp == 1) {
        com_write_string(COM1_PORT, "[EXEC] PT_INTERP: ");
        com_write_string(COM1_PORT, interp_path);
        com_write_string(COM1_PORT, "\n");

        fs_file_info_t iinfo;
        if (!fs_file_exists(mount, interp_path) ||
            fs_stat(mount, interp_path, &iinfo) != 0 || iinfo.is_directory ||
            hvfs_read(boot_drive_slot, interp_path, &ibuf, &ibread) != 0 ||
            !ibuf || ibread < (size_t)iinfo.size) {
            com_write_string(COM1_PORT, "[EXEC] Interpreter unavailable\n");
            if (ibuf) hvfs_free(boot_drive_slot, interp_path, ibuf);
            hvfs_free(boot_drive_slot, exec_path, buffer);
            free_argv(argv, argc);
            return -1;
        }
    }

    com_write_string(COM1_PORT, "[EXEC] About to call elf_load_with_args...\n");

    /* Per-process address spaces:
     * Create a fresh PML4 for this user process, switch CR3 temporarily so that
     * ELF segment mappings + user stack mappings land in that address space.
     */
    uint64_t kernel_cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(kernel_cr3));

    /* Switching CR3 while interrupts are enabled is dangerous: any IRQ/#PF handler
     * expects the kernel IDT/stack/global mappings to be valid in the active CR3.
     * If an interrupt fires while we're in a partially-initialized process address space,
     * we can cascade into a double/triple fault.
     *
     * So we disable interrupts for the brief window where we build the process mappings.
     */
    uint64_t saved_rflags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(saved_rflags) :: "memory");

    uint64_t proc_cr3 = paging_create_process_pml4();
    if (!proc_cr3) {
        /* restore IF */
        if (saved_rflags & 0x200ULL) __asm__ volatile("sti" ::: "memory");
        com_write_string(COM1_PORT, "[EXEC] Failed to create process address space\n");
        hvfs_free(boot_drive_slot, exec_path, buffer);
        if (ibuf) hvfs_free(boot_drive_slot, interp_path, ibuf);
        free_argv(argv, argc);
        return -1;
    }
    paging_switch_cr3(proc_cr3);

    // Load ELF with arguments (maps into current CR3)
    uint64_t entry_point;
    uint64_t img_base = 0, img_end = 0;
    uint64_t interp_end = 0;
    dlinfo_t dl_info;
    memset(&dl_info, 0, sizeof(dl_info));
    int elf_result;
    if (ibuf) {
        elf_result = elf_load_dynamic(buffer, bytes_read, ibuf, ibread, &entry_point,
                                      &img_base, &img_end, &interp_end, &dl_info);
    } else {
        elf_result = elf_load_with_args(buffer, bytes_read, &entry_point, argc, argv, &img_base, &img_end);
    }

    /* Restore kernel CR3 before we continue running kernel code that may rely on
     * existing kernel mappings/state.
     */
    paging_switch_cr3(kernel_cr3);

    /* Restore interrupt flag after we've returned to the known-good kernel address space. */
    if (saved_rflags & 0x200ULL) __asm__ volatile("sti" ::: "memory");
    
    com_write_string(COM1_PORT, "[EXEC] elf_load_with_args returned: ");
    itoa(elf_result, size_str, 10);
    com_write_string(COM1_PORT, size_str);
    com_write_string(COM1_PORT, "\n");
    
    if (ibuf) hvfs_free(boot_drive_slot, interp_path, ibuf);

    if (elf_result != 0) {
        com_write_string(COM1_PORT, "[EXEC] ELF load failed!\n");
        hvfs_free(boot_drive_slot, exec_path, buffer);
        free_argv(argv, argc);
        return -1;
    }
    
    // The ELF loader has already copied the data to new physical pages
    com_write_string(COM1_PORT, "[EXEC] Releasing temporary buffer\n");
    hvfs_free(boot_drive_slot, exec_path, buffer);

    com_write_string(COM1_PORT, "[EXEC] Entry point: 0x");
    for (int j = 15; j >= 0; j--) {
        uint8_t nibble = (entry_point >> (j * 4)) & 0xF;
        char hex = nibble < 10 ? '0' + nibble : 'a' + (nibble - 10);
        com_write_byte(COM1_PORT, hex);
    }
    com_write_string(COM1_PORT, "\n");

    // Extract filename
    const char *filename = exec_path;
    for (const char *p = exec_path; *p; p++) {
        if (*p == '/') filename = p + 1;
    }

    com_write_string(COM1_PORT, "[EXEC] Creating process...\n");
    
    /* Create process with arguments.
     * IMPORTANT: create user stack mappings inside the process address space.
     */
    process_t *proc = NULL;
    paging_switch_cr3(proc_cr3);
    process_set_build_pml4((uint64_t*)phys_to_virt_kernel(proc_cr3), proc_cr3);

    if (argc > 0) {
        proc = process_create_with_args(filename, (void(*)(void))entry_point, 1, argc, argv);
    } else {
        proc = process_create(filename, (void(*)(void))entry_point, 1);
        free_argv(argv, argc);
    }
    if (proc) {
        proc->user_image_base = img_base;
        proc->user_image_end = img_end;
        proc->user_interp_end = interp_end;
        proc->dl_info = dl_info;
    }

    process_set_build_pml4(NULL, 0);

    /* Ensure the process uses the new address space. */
    if (proc) { proc->page_table = proc_cr3; proc->cr3 = proc_cr3; }

    /* Back to kernel address space. */
    paging_switch_cr3(kernel_cr3);

    if (!proc) {
        com_write_string(COM1_PORT, "[EXEC] Process creation FAILED\n");
        free_argv(argv, argc); // Free on error
        com_write_string(COM1_PORT, "[EXEC] ===== END EXEC COMMAND =====\n\n");
        return -1;
    }
    
    // Save PID before yielding (proc may be freed after yield)
    int pid = proc->pid;
    
    com_write_string(COM1_PORT, "[EXEC] Process created successfully with PID ");
    itoa(pid, size_str, 10);
    com_write_string(COM1_PORT, size_str);
    com_write_string(COM1_PORT, "\n");

    // Show diagnostic info to COM only
    com_write_string(COM1_PORT, "[EXEC] RIP: 0x");
    for (int i = 15; i >= 0; i--) {
        uint8_t nibble = (proc->context.rip >> (i * 4)) & 0xF;
        char hex = nibble < 10 ? '0' + nibble : 'a' + (nibble - 10);
        com_write_byte(COM1_PORT, hex);
    }
    com_write_string(COM1_PORT, "\n");
    
    com_write_string(COM1_PORT, "[EXEC] RSP: 0x");
    for (int i = 15; i >= 0; i--) {
        uint8_t nibble = (proc->context.rsp >> (i * 4)) & 0xF;
        char hex = nibble < 10 ? '0' + nibble : 'a' + (nibble - 10);
        com_write_byte(COM1_PORT, hex);
    }
    com_write_string(COM1_PORT, "\n");
    
    // Log to serial
    com_write_string(COM1_PORT, "[EXEC] Executing process ");
    itoa(pid, size_str, 10);
    com_write_string(COM1_PORT, size_str);
    com_write_string(COM1_PORT, "\n");
    
    com_write_string(COM1_PORT, "[EXEC] Shell yielding to scheduler...\n");

    if (wait_for_exit) {
        /* Foreground exec: wait until the process exits. */
        while (1) {
            process_yield();

            proc = process_get_by_pid(pid);
            if (!proc) {
                /* Reaped */
                break;
            }
            if (proc->state == PROCESS_STATE_ZOMBIE || proc->state == PROCESS_STATE_TERMINATED) {
                break;
            }
        }
    }
    /* Background exec: do NOT yield here. The caller's scheduler loop (kernel_main
     * idle or shell) will call schedule() at its own safe point, switching to the
     * newly enqueued process without stranding the caller in an unreturn-able yield. */

    if (wait_for_exit) {
        // When we return here, the process has finished (or is a zombie)
        com_write_string(COM1_PORT, "[EXEC] Returned from yield - checking process status...\n");

        // Check if process still exists (use saved PID, not proc pointer!)
        proc = process_get_by_pid(pid);
        if (!proc) {
            com_write_string(COM1_PORT, "[EXEC] Process was reaped\n");
        } else {
            com_write_string(COM1_PORT, "[EXEC] Process state: ");
            itoa(proc->state, size_str, 10);
            com_write_string(COM1_PORT, size_str);
            if (proc->state == PROCESS_STATE_ZOMBIE) {
                com_write_string(COM1_PORT, " (exit code: ");
                itoa(proc->exit_code, size_str, 10);
                com_write_string(COM1_PORT, size_str);
                com_write_string(COM1_PORT, ")");

                // Reap the zombie now that the parent has waited
                process_destroy(proc);
                com_write_string(COM1_PORT, " [EXEC] Reaped\n");
                proc = NULL;
            }
            com_write_string(COM1_PORT, "\n");
        }
    }

    /* Ensure interrupts are enabled before returning to shell input */
    __asm__ volatile("sti" ::: "memory");

    com_write_string(COM1_PORT, "[EXEC] ===== END EXEC COMMAND =====\n\n");
    return pid;
}