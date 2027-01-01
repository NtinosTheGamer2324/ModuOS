#include "../libc/libc.h"
#include "../libc/string.h"

/* "x" (run / open folder) stays on wherever reading is, so programs keep working. */
static const struct { const char *word; uint32_t mode; const char *what; } k[] = {
    {"readonly",  0555,  "nobody can change it (admin still can)"},
    {"readwrite", 0755,  "you can change it, others can only look"},
    {"private",   0700,  "only you can see or change it"},
    {"everyone",  0777,  "anyone can change it"},
    {"shared",    01777, "for folders: anyone can add, only delete their own"},
};
#define N (sizeof(k) / sizeof(k[0]))

static int help(void) {
    puts("chmod <file>          show who can use it");
    puts("chmod <file> <word>   change it. Words:");
    for (size_t i = 0; i < N; i++) printf("  %s - %s\n", k[i].word, k[i].what);
    return 1;
}

int md_main(long argc, char **argv) {
    if (argc == 2) {
        uint32_t p[3];
        if (getperm(argv[1], p) != 0) { printf("chmod: cannot read %s\n", argv[1]); return 1; }
        for (size_t i = 0; i < N; i++)
            if (k[i].mode == p[0]) { printf("%s: %s - %s\n", argv[1], k[i].word, k[i].what); return 0; }
        printf("%s: custom setting\n", argv[1]);
        return 0;
    }
    if (argc != 3) return help();
    for (size_t i = 0; i < N; i++) {
        if (strcmp(argv[2], k[i].word) != 0) continue;
        if (chmod(argv[1], k[i].mode) != 0) { printf("chmod: cannot change %s\n", argv[1]); return 1; }
        printf("%s is now %s\n", argv[1], k[i].word);
        return 0;
    }
    return help();
}
