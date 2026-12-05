#include "libc/libc.h"
#include "lib_cfg.h"

#define AUTOSTART "/ModuOS/shared/config/.autoshell.cfg"
#define MAX_APPS 16

#define ANSI_RED     "\033[31m"
#define ANSI_PURPLE  "\033[35m"
#define ANSI_GREEN   "\033[32m"
#define ANSI_CYAN    "\033[36m"
#define ANSI_ORANGE  "\033[38;5;214m"
#undef ANSI_RESET
#define ANSI_RESET   "\033[0m"

typedef struct {
    char path[128];
    char args[128];
    int pid;
} managed_app_t;

int spawn_app(managed_app_t *app) {
    int fdex = open(app->path, O_RDONLY, 0);
    if (fdex < 0) {
        printf("ERR: App does not exist. (%s)\n", app->path);
        return -1;
    }
    close(fdex);
    printf("\n");

    int pid = fork();
    if (pid < 0) {
        printf("%sError: fork failed%s\n", ANSI_RED, ANSI_RESET);
        return -1;
    } else if (pid == 0) {
        char *argv_exec[16];
        int argc_exec = 0;
        argv_exec[argc_exec++] = (char *)app->path;
        
        char args_copy[256];
        strncpy(args_copy, app->args, sizeof(args_copy) - 1);
        args_copy[sizeof(args_copy) - 1] = 0;
        
        char *tok = strtok(args_copy, " \t");
        while (tok && argc_exec < 15) {
            argv_exec[argc_exec++] = tok;
            tok = strtok(NULL, " \t");
        }
        argv_exec[argc_exec] = NULL;
        
        char *envp[] = { NULL };
        execve(app->path, argv_exec, envp);
        printf("%sFailed to execute %s%s\n", ANSI_RED, app->path, ANSI_RESET);
        _exit(127);
    } else {
        app->pid = pid;
        printf("Executing -> Path: [%s], Args: [%s] (PID: %d)\n", app->path, app->args, pid);
        return pid;
    }
}

int md_main(long argc, char **argv) {
    (void)argc;
    (void)argv;

    config_file_t cfg;
    if (OpenFile(AUTOSTART, &cfg) != 0) {
        printf("ERR: Could not open config file (%s)\n", AUTOSTART);
        return -1;
    }

    managed_app_t apps[MAX_APPS];
    int app_count = 0;

    for (int i = 1; i <= MAX_APPS; i++) {
        char section[32];
        snprintf(section, sizeof(section), "App%d", i);

        char path[128];
        if (GetStringValue(section, "path", &cfg, path, sizeof(path)) != 0) {
            break;
        }

        char args[128] = "";
        GetStringValue(section, "args", &cfg, args, sizeof(args));

        strncpy(apps[app_count].path, path, sizeof(apps[app_count].path) - 1);
        strncpy(apps[app_count].args, args, sizeof(apps[app_count].args) - 1);
        apps[app_count].pid = -1;
        app_count++;
    }

    CloseFile(&cfg);

    if (app_count == 0) {
        printf("No applications found in config.\n");
        return 0;
    }

    for (int i = 0; i < app_count; i++) {
        spawn_app(&apps[i]);
    }

    while (app_count > 0) {
        int status = 0;
        int dead_pid = wait(&status);
        if (dead_pid > 0) {
            printf("%sProcess (PID %d) terminated. Respawning...%s\n", ANSI_ORANGE, dead_pid, ANSI_RESET);
            sleep(1);
            
            for (int i = 0; i < app_count; i++) {
                if (apps[i].pid == dead_pid) {
                    spawn_app(&apps[i]);
                    break;
                }
            }
        } else {
            break;
        }
    }

    return 0;
}