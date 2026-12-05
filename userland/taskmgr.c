#include "libc/libc.h"
#include "libc/string.h"
#include "lib_guitk.h"
#include "../include/moduos/kernel/events/events.h"

typedef struct {
    tk_ui_t *ui;
    tk_widget_t *list_widget;
    tk_widget_t *ram_label;
    tk_widget_t *uptime_label;
    tk_widget_t *cpu_progress;
    tk_widget_t *ram_progress;
    int sysinfo_fd;
    
    uint32_t listed_pids[128];
    int process_count;
} taskmgr_state_t;

// Local uitoa helper to avoid external libc dependency issues
static void taskmgr_uitoa(unsigned long v, char *out) {
    char tmp[32];
    int n = 0;
    if (v == 0) { out[0] = '0'; out[1] = 0; return; }
    while (v && n < 31) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    for (int i = 0; i < n; i++) out[i] = tmp[n-1-i];
    out[n] = 0;
}

// Format uptime string
static void fmt_uptime(char out[32], uint64_t ms) {
    uint64_t s = ms / 1000u;
    uint64_t m = s / 60u;
    uint64_t h = m / 60u;
    s %= 60u; m %= 60u;

    char hb[16], mb[16], sb[16];
    taskmgr_uitoa((unsigned long)h, hb);
    taskmgr_uitoa((unsigned long)m, mb);
    taskmgr_uitoa((unsigned long)s, sb);

    strcpy(out, "Uptime: ");
    strcat(out, hb);
    strcat(out, ":");
    if (m < 10) strcat(out, "0");
    strcat(out, mb);
    strcat(out, ":");
    if (s < 10) strcat(out, "0");
    strcat(out, sb);
}

// Button handler to terminate / kill the selected process
static void on_kill_clicked(tk_widget_t *w, void *user) {
    taskmgr_state_t *st = (taskmgr_state_t *)user;
    int selected_idx = tk_list_selected(st->list_widget);
    
    if (selected_idx < 0 || selected_idx >= st->process_count) {
        tk_msgbox(st->ui, "Task Manager", "Please select a process to terminate.", TK_MB_OK);
        return;
    }

    uint32_t target_pid = st->listed_pids[selected_idx];
    if (target_pid == 0) {
        tk_msgbox(st->ui, "Access Denied", "Cannot terminate system core process (PID 0).", TK_MB_OK);
        return;
    }

    char confirm_msg[64];
    strcpy(confirm_msg, "Are you sure you want to kill PID ");
    char pid_str[16];
    taskmgr_uitoa((unsigned long)target_pid, pid_str);
    strcat(confirm_msg, pid_str);
    strcat(confirm_msg, "?");

    if (tk_confirm(st->ui, "Confirm Termination", confirm_msg)) {
        // TODO: Call your kernel kill syscall here, e.g., md64api_kill(target_pid);
    }
}

// Periodic background updater ~every frame
static void taskmgr_idle(tk_ui_t *ui, void *user) {
    taskmgr_state_t *st = (taskmgr_state_t *)user;
    uint64_t ms = time_ms();

    // Fetch system info
    md64api_sysinfo_data_u si;
    memset(&si, 0, sizeof(si));
    if (st->sysinfo_fd >= 0) {
        lseek(st->sysinfo_fd, 0, 0);
        read(st->sysinfo_fd, &si, sizeof(si));
    }

    // Update RAM metrics & progress bar
    uint64_t total = si.sys_total_ram;
    uint64_t avail = si.sys_available_ram;
    uint64_t used = (total > avail) ? (total - avail) : 0;
    
    int ram_pct = (total > 0) ? (int)((used * 100) / total) : 0;
    tk_set_value(st->ram_progress, ram_pct);

    char ram_buf[64], ub[16], tb[16];
    taskmgr_uitoa((unsigned long)(used / (1024 * 1024)), ub);
    taskmgr_uitoa((unsigned long)(total / (1024 * 1024)), tb);
    strcpy(ram_buf, "Memory Used: ");
    strcat(ram_buf, ub);
    strcat(ram_buf, " MB / ");
    strcat(ram_buf, tb);
    strcat(ram_buf, " MB");
    tk_set_text(st->ram_label, ram_buf);

    // Update Uptime
    char up_buf[32];
    fmt_uptime(up_buf, ms);
    tk_set_text(st->uptime_label, up_buf);

    // Refresh Process List
    tk_list_clear(st->list_widget);
    md64api_pid_info_u pi;
    st->process_count = 0;

    for (uint32_t pid = 0; pid < MD64API_MAX_PROCESSES && st->process_count < 128; pid++) {
        if (md64api_get_pid_info(pid, &pi) == 0) {
            st->listed_pids[st->process_count] = pid;
            st->process_count++;

            char row[128], pstr[16];
            taskmgr_uitoa((unsigned long)pid, pstr);
            strcpy(row, "PID: ");
            strcat(row, pstr);
            strcat(row, "   [");
            
            switch (pi.state) {
                case 0: strcat(row, "READY"); break;
                case 1: strcat(row, "RUNNING"); break;
                case 2: strcat(row, "BLOCKED"); break;
                case 3: strcat(row, "SLEEPING"); break;
                case 4: strcat(row, "ZOMBIE"); break;
                default: strcat(row, "UNKNOWN"); break;
            }
            strcat(row, "]");

            tk_list_add(st->list_widget, row);
        }
    }

    // Mock CPU load based on process count for the progress bar
    int cpu_load = st->process_count * 3;
    if (cpu_load > 100) cpu_load = 100;
    tk_set_value(st->cpu_progress, cpu_load);
}

int md_main(long argc, char **argv) {
    (void)argc; (void)argv;

    tk_ui_t *ui = tk_ui_create_window("HobbyOS Task Manager", 450, 420);
    if (!ui) return 1;

    taskmgr_state_t st;
    memset(&st, 0, sizeof(st));
    st.ui = ui;
    st.sysinfo_fd = open("$/dev/md64api/sysinfo", 0, 0);

    // Main layout container (VBOX)
    tk_widget_t *root = tk_ui_root(ui);
    tk_set_layout(root, TK_LAYOUT_VBOX, 10, 8);

    // System Status Group Box / Panel
    tk_widget_t *stats_panel = tk_panel(root, TK_LAYOUT_VBOX);
    tk_panel_set_border(stats_panel, 1);
    tk_set_text(stats_panel, "System Performance");

    st.ram_label = tk_label(stats_panel, "Memory Used: ...");
    st.ram_progress = tk_progress(stats_panel, 0, 100, 0);

    tk_label(stats_panel, "CPU Load Estimate:");
    st.cpu_progress = tk_progress(stats_panel, 0, 100, 0);

    st.uptime_label = tk_label(stats_panel, "Uptime: ...");

    // Process List View (Expands to fill available vertical space via weight)
    st.list_widget = tk_list(root, NULL, NULL);
    tk_set_weight(st.list_widget, 1);

    // Bottom action bar (HBOX for buttons)
    tk_widget_t *btn_panel = tk_panel(root, TK_LAYOUT_HBOX);
    tk_button(btn_panel, "End Task / Kill", on_kill_clicked, &st);

    // Register idle loop callback
    tk_ui_set_idle(ui, taskmgr_idle, &st);

    // Run window loop
    tk_ui_run(ui);

    if (st.sysinfo_fd >= 0) close(st.sysinfo_fd);
    tk_ui_destroy(ui);
    return 0;
}