// login.c - text-mode login for ModuOS
//
// Runs on a console (via getty) or the kernel console, authenticates against
// userctl and runs the user's shell in a forked child, then comes back to the
// prompt after logout.
//
//  - password is read with echo OFF (termios on the controlling tty; on the
//    raw kbd0 fallback nothing is echoed either)
//  - own line reader into stack buffers that are scrubbed afterwards, instead
//    of input()'s static buffer which kept the last password around
//  - banner shows OS version and hostname from the registry
//  - blank username just re-prompts; failed logins get a generic message and a
//    delay that grows with consecutive failures
//  - "authentication service unavailable" is told apart from "Login incorrect"
//  - session env: USER, LOGNAME, SHELL, HOSTNAME
//  - clean colour handling: every colour is reset before input and at exit
#include "libc/libc.h"
#include "libc/string.h"
#include "libc/tty.h"
#include "userctl_ipc.h"
#include "reg.h"

#define STD_LOGIN_SHELL  "/Apps/zenith5.1.sqr"

#define C_RESET  "\033[0m"
#define C_DIM    "\033[90m"
#define C_PROMPT "\033[33m"
#define C_BAD    "\033[31m"
#define C_OK     "\033[32m"

static char g_shell[128]    = STD_LOGIN_SHELL;
static char g_hostname[64]  = "moduos";
static char g_osver[32]     = "";

/* ---- registry ----------------------------------------------------------- */

static void load_config(void) {
    config_file_t cfg;
    if (reg_open(&cfg) != 0) return;

    char tmp[128];
    if (GetStringValue(REG_KEY_ENVIRONMENT, "shell", &cfg, tmp, sizeof(tmp)) == 0 && tmp[0])
        strlcpy(g_shell, tmp, sizeof(g_shell));
    if (GetStringValue(REG_KEY_NETWORK, "hostname", &cfg, tmp, sizeof(tmp)) == 0 && tmp[0])
        strlcpy(g_hostname, tmp, sizeof(g_hostname));
    if (GetStringValue(REG_KEY_VERSION, "OSVersion", &cfg, tmp, sizeof(tmp)) == 0 && tmp[0])
        strlcpy(g_osver, tmp, sizeof(g_osver));
    CloseFile(&cfg);
}

/* ---- line input ---------------------------------------------------------- */

/* Reads one line into buf (NUL-terminated, no newline). If hide != 0 the
 * characters are not echoed. Returns the length, or -1 on error/EOF with
 * nothing read. */
static int read_line(char *buf, size_t max, int hide) {
    buf[0] = 0;
    if (max < 2) return -1;

    int ctty = open("$/dev/tty", O_RDWR, 0);
    if (ctty >= 0) {
        /* Controlling tty: the kernel line discipline does the editing. */
        close(ctty);

        termios_t saved, quiet;
        int changed = 0;
        if (hide && tty_getattr(STDIN_FILENO, &saved) == 0) {
            quiet = saved;
            quiet.c_lflag &= ~(uint32_t)TTY_ECHO;
            if (tty_setattr(STDIN_FILENO, &quiet, 0) == 0) changed = 1;
        }

        size_t n = 0;
        int got_eof = 0;
        for (;;) {
            char c;
            ssize_t r = read(STDIN_FILENO, &c, 1);
            if (r == 0) { got_eof = 1; break; }
            if (r < 0)  { got_eof = 1; break; }
            if (c == '\n') break;
            if (n + 1 < max) buf[n++] = c;
        }
        buf[n] = 0;

        if (changed) tty_setattr(STDIN_FILENO, &saved, 0);
        if (got_eof && n == 0) return -1;
        return (int)n;
    }

    /* No tty layer (early boot): read raw keys from kbd0. */
    int fd = open("$/dev/input/kbd0", O_RDONLY, 0);
    if (fd < 0) return -1;

    size_t n = 0;
    for (;;) {
        char c;
        if (read(fd, &c, 1) != 1) { yield(); continue; }
        if (c == '\r') continue;
        if (c == '\n') break;
        if ((c == '\b' || c == 127) && n > 0) {
            n--;
            if (!hide) puts_raw("\b \b");
            continue;
        }
        if (n + 1 < max && c >= 32 && c < 127) {
            buf[n++] = c;
            if (!hide) { char t[2] = { c, 0 }; puts_raw(t); }
        }
    }
    buf[n] = 0;
    close(fd);
    input_flush_events();
    return (int)n;
}

/* ---- session ------------------------------------------------------------- */

/*
 * The session runs in a forked child so this process keeps euid 0 and can
 * authenticate the next user after logout. userctl only reports the ids;
 * the child applies them itself, gid first because setgid needs the
 * privilege that setuid gives up.
 */
static void run_session(const char *username, int uid, int gid, uint64_t caps) {
    int pid = fork();
    if (pid < 0) {
        printf("login: fork failed\n");
        return;
    }
    if (pid == 0) {
        if (setcred(uid, gid, caps) != 0) {
            printf("login: cannot drop privileges\n");
            _exit(126);
        }

        char env_user[64], env_logname[68], env_shell[160], env_host[80];
        safe_strcpy(env_user, sizeof(env_user), "USER=");
        safe_strcat(env_user, sizeof(env_user), username);
        safe_strcpy(env_logname, sizeof(env_logname), "LOGNAME=");
        safe_strcat(env_logname, sizeof(env_logname), username);
        safe_strcpy(env_shell, sizeof(env_shell), "SHELL=");
        safe_strcat(env_shell, sizeof(env_shell), g_shell);
        safe_strcpy(env_host, sizeof(env_host), "HOSTNAME=");
        safe_strcat(env_host, sizeof(env_host), g_hostname);

        char *shell_argv[] = { g_shell, NULL };
        char *envp[] = { env_user, env_logname, env_shell, env_host, NULL };
        execve(g_shell, shell_argv, envp);
        printf("login: cannot execute %s\n", g_shell);
        _exit(127);
    }

    int status = 0;
    waitpid(pid, &status, 0);
}

/* ---- screen -------------------------------------------------------------- */

static const char *const g_logo[] = {
    "$$\\                          $$\\",
    "$$ |                         \\__|",
    "$$ |      $$$$$$\\   $$$$$$\\  $$\\ $$$$$$$\\",
    "$$ |     $$  __$$\\ $$  __$$\\ $$ |$$  __$$\\",
    "$$ |     $$ /  $$ |$$ /  $$ |$$ |$$ |  $$ |",
    "$$ |     $$ |  $$ |$$ |  $$ |$$ |$$ |  $$ |",
    "$$$$$$$$\\\\$$$$$$  |\\$$$$$$$ |$$ |$$ |  $$ |",
    "\\________|\\______/  \\____$$ |\\__|\\__|  \\__|",
    "                   $$\\   $$ |",
    "                   \\$$$$$$  |",
    "                    \\______/",
};

static void show_banner(void) {
    printf("\033[2J\033[H" C_RESET);
    for (size_t i = 0; i < sizeof(g_logo) / sizeof(g_logo[0]); i++)
        printf("\033[35m%s" C_RESET "\n", g_logo[i]);
    if (g_osver[0]) printf("\nModuOS %s\n", g_osver);
    else            printf("\nModuOS\n");
    printf(C_DIM "THIS SOFTWARE IS PROVIDED AS-IS WITHOUT ANY WARRANTIES. "
           "USE AT YOUR OWN RISK." C_RESET "\n\n");
}

/* ---- main ---------------------------------------------------------------- */

int md_main(long argc, char **argv) {
    (void)argc; (void)argv;

    load_config();

    uctl_shm_t *shm = NULL;          /* each attach uses a segment handle: map once */
    int failures = 0;
    int need_banner = 1;

    for (;;) {
        char user[UCTL_NAME_MAX];
        char pass[UCTL_PASS_MAX];

        if (need_banner) { show_banner(); need_banner = 0; }
        input_flush();

        /* username */
        printf(C_PROMPT "%s login: " C_RESET, g_hostname);
        int ul = read_line(user, sizeof(user), 0);
        if (ul < 0) { sleep(1); continue; }          /* no input device yet */
        if (ul == 0) continue;                       /* blank: ask again */

        /* password (not echoed) */
        printf(C_PROMPT "Password: " C_RESET);
        int pl = read_line(pass, sizeof(pass), 1);
        printf("\n");
        if (pl < 0) {
            uctl_scrub(pass, sizeof(pass));
            continue;
        }

        if (!shm) shm = uctl_attach();
        if (!shm) {
            uctl_scrub(pass, sizeof(pass));
            printf(C_BAD "Authentication service unavailable." C_RESET "\n");
            sleep(2);
            continue;
        }

        uctl_request_t req;
        uctl_response_t resp;
        memset(&req, 0, sizeof(req));
        memset(&resp, 0, sizeof(resp));
        req.cmd = UCTL_CMD_LOGIN;
        strlcpy(req.arg_user, user, sizeof(req.arg_user));
        strlcpy(req.arg_pass, pass, sizeof(req.arg_pass));
        uctl_scrub(pass, sizeof(pass));              /* done with the plain text */

        int rc = uctl_call(shm, &req, &resp);
        uctl_scrub(&req, sizeof(req));

        if (rc == 0) {
            failures = 0;
            printf(C_OK "Welcome, %s." C_RESET "\n", user);
            run_session(user, (int)resp.uid, (int)resp.gid, resp.caps);
            printf("\n" C_DIM "logout" C_RESET "\n");
            sleep(1);
            need_banner = 1;
            continue;
        }

        if (rc == -1) {
            /* mailbox busy / userctl not answering: not the user's fault */
            printf(C_BAD "Authentication service not responding, try again." C_RESET "\n");
            sleep(1);
            continue;
        }

        /* Same message for unknown user and wrong password. */
        failures++;
        printf(C_BAD "Login incorrect" C_RESET "\n");
        unsigned delay = (unsigned)(failures < 5 ? failures : 5);   /* 1..5 s */
        sleep(delay);
        printf("\n");
    }
    return 0;
}