// SPDX-License-Identifier: GPL-2.0-only
//
// ModuOS Kernel (GPLv2)
// fork_impl.c - Linux-like fork() for ModuOS (full address-space copy)
// Included by syscall.c

#include "moduos/kernel/errno.h"
#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/spinlock.h"
#include "moduos/kernel/memory/memory.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/kernel/memory/phys.h"
#include "moduos/kernel/COM/com.h"

extern uint64_t syscall_get_entry_rbp(void);
extern void syscall_entry_return(void);

#ifndef KERNEL_STACK_SIZE
#define KERNEL_STACK_SIZE 16384
#endif

static char **dup_strv(char **src, int n) {
    if (n <= 0 || !src) return NULL;
    char **dst = (char**)kmalloc((n + 1) * sizeof(char*));
    if (!dst) return NULL;
    memset(dst, 0, (n + 1) * sizeof(char*));
    for (int i = 0; i < n; i++) {
        const char *s = src[i] ? src[i] : "";
        size_t len = strlen(s) + 1;
        dst[i] = (char*)kmalloc(len);
        if (!dst[i]) {
            for (int j = 0; j < i; j++) if (dst[j]) kfree(dst[j]);
            kfree(dst);
            return NULL;
        }
        memcpy(dst[i], s, len);
    }
    dst[n] = NULL;
    return dst;
}

static void fork_free_strv(char **v, int n) {
    if (!v) return;
    for (int i = 0; i < n; i++) if (v[i]) kfree(v[i]);
    kfree(v);
}

extern uint64_t phys_alloc_frame(void);
extern void     phys_free_frame(uint64_t phys);

/*
 * clone_user_address_space
 *
 * Copies each mapped user page from the parent into a fresh physical frame for
 * the child.  We use phys_to_virt_kernel() for both src and dst rather than a
 * scratch mapping: phys_offset == 0 in this kernel (identity mapping), so the
 * physical address is directly accessible as a virtual address.  This avoids
 * the entire class of cross-CR3 PML4 slot synchronization bugs that the old
 * scratch-VA approach suffered from.
 */
static int clone_user_address_space(process_t *parent, process_t *child) {
    if (!parent || !child) return -EINVAL;

    uint64_t child_cr3 = paging_create_process_pml4();
    if (!child_cr3) return -ENOMEM;

    com_write_string(COM1_PORT, "[FORK] Created new PML4 for child: CR3=0x");
    com_write_hex64(COM1_PORT, child_cr3);
    com_write_string(COM1_PORT, "\n");

    uint64_t *child_pml4 = (uint64_t *)phys_to_virt_kernel(child_cr3 & ~0xFFFULL);
    if (!child_pml4) return -ENOMEM;

    struct range { uint64_t a, b; } ranges[5];
    int rn = 0;

    if (parent->user_image_base && parent->user_image_end > parent->user_image_base)
        ranges[rn++] = (struct range){ parent->user_image_base, parent->user_image_end };
    if (parent->dl_info.version == DLINFO_VERSION &&
        parent->dl_info.interp_base &&
        parent->user_interp_end > parent->dl_info.interp_base)
        ranges[rn++] = (struct range){ parent->dl_info.interp_base,
                                       parent->user_interp_end };
    if (parent->user_heap_base && parent->user_heap_end > parent->user_heap_base)
        ranges[rn++] = (struct range){ parent->user_heap_base, parent->user_heap_end };
    if (parent->user_mmap_base && parent->user_mmap_end > parent->user_mmap_base)
        ranges[rn++] = (struct range){ parent->user_mmap_base, parent->user_mmap_end };
    if (parent->user_stack_low && parent->user_stack_top > parent->user_stack_low) {
        ranges[rn++] = (struct range){ parent->user_stack_low, parent->user_stack_top };
        com_write_string(COM1_PORT, "[FORK] Copying stack range 0x");
        com_write_hex64(COM1_PORT, parent->user_stack_low);
        com_write_string(COM1_PORT, " - 0x");
        com_write_hex64(COM1_PORT, parent->user_stack_top);
        com_write_string(COM1_PORT, "\n");
    }

    for (int i = 0; i < rn; i++) {
        uint64_t start = ranges[i].a & ~0xFFFULL;
        uint64_t end   = (ranges[i].b + 0xFFFULL) & ~0xFFFULL;
        for (uint64_t v = start; v < end; v += 0x1000ULL) {
            uint64_t parent_phys = paging_virt_to_phys(v);
            if (!parent_phys) continue;
            uint64_t pte = paging_get_pte(v);
            if (!(pte & PFLAG_USER)) continue;
            /* Authenticated SHM is tied to the process that connected. */
            if (pte & PFLAG_NOINHERIT) continue;

            uint64_t child_phys;

            if (pte & PFLAG_SHARED) {
                /* Shared mapping (shm_open()+mmap(MAP_SHARED)): don't copy —
                 * point the child at the same physical frame and bump its
                 * refcount. phys_free_frame() (called by munmap/process exit)
                 * already only actually frees a frame once its refcount hits
                 * zero, so this composes with existing cleanup unmodified. */
                child_phys = parent_phys & ~0xFFFULL;
                phys_ref_inc(child_phys);
            } else {
                /* Allocate a fresh physical page for the child. */
                child_phys = phys_alloc_frame();
                if (!child_phys) return -ENOMEM;

                /*
                 * Copy the parent page directly via identity mapping.
                 * phys_to_virt_kernel(phys) == (void*)phys when phys_offset == 0,
                 * so no scratch VA or TLB shenanigans are needed.
                 */
                void *src = phys_to_virt_kernel(parent_phys & ~0xFFFULL);
                void *dst = phys_to_virt_kernel(child_phys);
                if (!src || !dst) {
                    phys_free_frame(child_phys);
                    return -ENOMEM;
                }
                memcpy(dst, src, 4096);
            }

            /* Map child_phys into the child's address space with the same
             * flags (this preserves PFLAG_SHARED on shared pages too, so a
             * grandchild fork()ing from this child shares correctly as well). */
            /* Private copies are writable; shared pages keep the parent's
             * protection, or a read-only mapping would become writable. */
            uint64_t flags = (pte & 0xFFFULL) | PFLAG_PRESENT | PFLAG_USER;
            if (!(pte & PFLAG_SHARED)) flags |= PFLAG_WRITABLE;
            if (paging_map_range_to_pml4(child_pml4, v, child_phys, 4096, flags) != 0) {
                phys_free_frame(child_phys);
                return -ENOMEM;
            }
        }
    }

    com_write_string(COM1_PORT, "[FORK] Setting child CR3=0x");
    com_write_hex64(COM1_PORT, child_cr3);
    com_write_string(COM1_PORT, "\n");

    paging_sync_kernel_mappings(child_pml4);

    child->cr3        = child_cr3;
    child->page_table = child_cr3;

    child->user_image_base  = parent->user_image_base;
    child->user_image_end   = parent->user_image_end;
    child->user_interp_end  = parent->user_interp_end;
    child->user_heap_base   = parent->user_heap_base;
    child->user_heap_end    = parent->user_heap_end;
    child->user_heap_limit  = parent->user_heap_limit;
    child->user_mmap_base   = parent->user_mmap_base;
    child->user_mmap_end    = parent->user_mmap_end;
    child->user_mmap_limit  = parent->user_mmap_limit;
    child->dl_info          = parent->dl_info;
    child->user_stack       = parent->user_stack;
    child->user_stack_top   = parent->user_stack_top;
    child->user_stack_low   = parent->user_stack_low;
    child->user_stack_limit = parent->user_stack_limit;
    child->user_rip         = parent->user_rip;
    child->user_rsp         = parent->user_rsp;

    return 0;
}

extern void scheduler_add_process(process_t *p);

int sys_fork_impl(void) {
    process_t *parent = process_get_current();
    if (!parent) return -ESRCH;
    if (!parent->is_user) return -EACCES;

    process_t *child = process_alloc();
    if (!child) return -ENOMEM;

    child->parent_pid = parent->pid;
    child->ppid       = parent->pid;
    child->pgid       = parent->pgid;
    child->sid        = parent->sid;
    child->controlling_tty = parent->controlling_tty;   /* inherit ctty */
    child->uid        = parent->uid;
    child->gid        = parent->gid;
    child->euid       = parent->euid;
    child->egid       = parent->egid;
    child->suid       = parent->suid;
    child->sgid       = parent->sgid;
    child->caps       = parent->caps;
    child->is_user    = 1;
    memcpy(child->signal_actions, parent->signal_actions,
           sizeof(child->signal_actions));
    child->signal_in_handler = parent->signal_in_handler;
    child->signal_fault_active = parent->signal_fault_active;
    child->signal_fault_reject_repeat = parent->signal_fault_reject_repeat;
    child->signal_fault_vector = parent->signal_fault_vector;
    child->signal_fault_address = parent->signal_fault_address;
    child->signal_fault_error = parent->signal_fault_error;
    child->signal_fault_context = parent->signal_fault_context;
    child->priority   = parent->priority;
    child->nice       = parent->nice;
    child->weight     = parent->weight;
    strncpy(child->name, parent->name, PROCESS_NAME_MAX - 1);

    child->current_slot = parent->current_slot;
    strncpy(child->cwd, parent->cwd, sizeof(child->cwd) - 1);

    child->envc = parent->envc;
    child->envp = dup_strv(parent->envp, parent->envc);
    if (parent->envc && !child->envp) { process_free(child); return -ENOMEM; }

    if (parent->fpu_state && child->fpu_state)
        memcpy(child->fpu_state, parent->fpu_state, 512);

    child->kernel_stack = kmalloc(KERNEL_STACK_SIZE);
    if (!child->kernel_stack) { process_free(child); return -ENOMEM; }
    memcpy(child->kernel_stack, parent->kernel_stack, KERNEL_STACK_SIZE);

    uint64_t parent_stack_base = (uint64_t)(uintptr_t)parent->kernel_stack;
    uint64_t child_stack_base  = (uint64_t)(uintptr_t)child->kernel_stack;

    uint64_t parent_rbp = syscall_get_entry_rbp();
    if (!parent_rbp ||
        parent_rbp < parent_stack_base ||
        parent_rbp >= parent_stack_base + KERNEL_STACK_SIZE) {
        kfree(child->kernel_stack);
        child->kernel_stack = NULL;
        process_free(child);
        return -EFAULT;
    }

    uint64_t rbp_off   = parent_rbp - parent_stack_base;
    uint64_t child_rbp = child_stack_base + rbp_off;

    *(uint64_t *)(uintptr_t)child_rbp = 0;

    memset(&child->context, 0, sizeof(child->context));
    child->context.rip    = (uint64_t)(uintptr_t)syscall_entry_return;
    child->context.rsp    = child_rbp;
    child->context.rbp    = child_rbp;
    child->context.rflags = 0x202;

    com_write_string(COM1_PORT, "[FORK] Child context: RIP=0x");
    com_write_hex64(COM1_PORT, child->context.rip);
    com_write_string(COM1_PORT, " RSP=0x");
    com_write_hex64(COM1_PORT, child->context.rsp);
    com_write_string(COM1_PORT, " current=0x");
    com_write_hex64(COM1_PORT, (uint64_t)(uintptr_t)process_get_current());
    com_write_string(COM1_PORT, "\n");

    extern uint64_t scheduler_get_min_vruntime(void);
    child->vruntime = scheduler_get_min_vruntime();

    /* Inherit FDs before creating PML4 — fd_clone_for_fork may kmalloc. */
    extern void fd_clone_for_fork(int parent_pid, int child_pid);
    fd_clone_for_fork((int)parent->pid, (int)child->pid);

    /* ALL kmallocs are done above. Create the child PML4 now so it captures
     * the fully up-to-date kernel_master_cr3 high-half entries. */
    /* In a threaded process the mm bookkeeping (image/heap/mmap ranges) lives
     * in the group leader; only the calling thread is duplicated. */
    child->fs_base = parent->fs_base;
    int rc = clone_user_address_space(process_group_leader(parent), child);
    if (rc != 0) {
        extern void fd_close_all(int pid);
        fd_close_all((int)child->pid);   /* drop refs taken by fd_clone_for_fork */
        kfree(child->kernel_stack);
        child->kernel_stack = NULL;
        process_free(child);
        return rc;
    }

    extern spinlock_t children_lock;
    spinlock_lock(&children_lock);
    child->parent       = parent;
    child->sibling_next = parent->children;
    child->sibling_prev = NULL;
    if (parent->children)
        parent->children->sibling_prev = child;
    parent->children = child;
    spinlock_unlock(&children_lock);

    child->state = PROCESS_STATE_RUNNABLE;
    scheduler_add_process(child);

    com_write_string(COM1_PORT, "[FORK] Forked PID ");
    char buf[16];
    itoa((int)child->pid, buf, 10);
    com_write_string(COM1_PORT, buf);
    com_write_string(COM1_PORT, " from PID ");
    itoa((int)parent->pid, buf, 10);
    com_write_string(COM1_PORT, buf);
    com_write_string(COM1_PORT, " - Parent CR3=0x");
    com_write_hex64(COM1_PORT, parent->page_table ? parent->page_table : parent->cr3);
    com_write_string(COM1_PORT, " Child CR3=0x");
    com_write_hex64(COM1_PORT, child->cr3);
    com_write_string(COM1_PORT, "\n");

    return (int)child->pid;
}