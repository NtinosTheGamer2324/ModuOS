#include "libc/libc.h"

static int parse_snap_index(const char *name) {
    const char *prefix = "serial1_snap";
    const char *suffix = ".log";
    size_t prefix_len = 12;
    size_t suffix_len = 4;

    if (!name) return -1;

    size_t len = 0;
    while (name[len] != '\0') len++;
    if (len <= prefix_len + suffix_len) return -1;

    for (size_t i = 0; i < prefix_len; i++) {
        if (name[i] != prefix[i]) return -1;
    }

    const char *tail = name + (len - suffix_len);
    for (size_t i = 0; i < suffix_len; i++) {
        if (tail[i] != suffix[i]) return -1;
    }

    size_t num_len = len - prefix_len - suffix_len;
    char num_buf[16];
    if (num_len == 0 || num_len >= sizeof(num_buf)) return -1;

    for (size_t i = 0; i < num_len; i++) {
        char c = name[prefix_len + i];
        if (c < '0' || c > '9') return -1;
        num_buf[i] = c;
    }
    num_buf[num_len] = '\0';

    return atoi(num_buf);
}

int get_next_int(const char *path) {
    const char *dir_path = (path && path[0] != '\0')
        ? path
        : "$/mnt/vDrive2-P1/ModuOSHWLog/";

    int fd = opendir(dir_path);
    if (fd < 0) {
        return 0;
    }

    char name[256];
    int is_dir = 0;
    uint32_t size = 0;
    int max_num = -1;

    while (1) {
        int rc = readdir(fd, name, sizeof(name), &is_dir, &size);
        if (rc <= 0) break;
        if (is_dir) continue;

        int num = parse_snap_index(name);
        if (num > max_num) {
            max_num = num;
        }
    }

    closedir(fd);
    return (max_num < 0) ? 0 : (max_num + 1);
}

static void build_snap_path(char *out, size_t out_size, const char *dir, int idx) {
    const char *base = (dir && dir[0] != '\0')
        ? dir
        : "$/mnt/vDrive2-P1/ModuOSHWLog/";

    size_t base_len = 0;
    while (base[base_len] != '\0') base_len++;

    if (base_len > 0 && base[base_len - 1] != '/') {
        snprintf(out, out_size, "%s/serial1_snap%d.log", base, idx);
    } else {
        snprintf(out, out_size, "%sserial1_snap%d.log", base, idx);
    }
}

static int write_all(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

int dump_serial1_snapshot(const char *out_dir) {
    const char *dir_path = (out_dir && out_dir[0] != '\0')
        ? out_dir
        : "$/mnt/vDrive2-P1/ModuOSHWLog/";

    (void)mkdir(dir_path);

    const char *src_path = "$/dev/serial1";
    int src_fd = open(src_path, O_RDONLY);
    if (src_fd < 0) {
        printf("serial1 dump failed: cannot open %s\n", src_path);
        return -1;
    }

    int next_idx = get_next_int(dir_path);
    char dst_path[512];
    build_snap_path(dst_path, sizeof(dst_path), dir_path, next_idx);

    int dst_fd = open(dst_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (dst_fd < 0) {
        printf("serial1 dump failed: cannot open %s\n", dst_path);
        close(src_fd);
        return -2;
    }

    uint8_t buf[4096];
    uint64_t total_bytes = 0;
    int status = 0;

    while (1) {
        ssize_t r = read(src_fd, buf, sizeof(buf));
        if (r == 0) break;
        if (r < 0) {
            printf("serial1 dump failed: read error on %s\n", src_path);
            status = -3;
            break;
        }
        if (write_all(dst_fd, buf, (size_t)r) < 0) {
            printf("serial1 dump failed: write error on %s\n", dst_path);
            status = -4;
            break;
        }
        total_bytes += (uint64_t)r;
    }

    close(dst_fd);
    close(src_fd);

    if (status == 0) {
        printf("Dumped $/dev/serial1 -> %s (%llu bytes)\n",
               dst_path, (unsigned long long)total_bytes);
    }

    return status;
}

int md_main(long argc, char **argv) {
    const char *out_dir = (argc > 1) ? argv[1] : NULL;
    int rc = dump_serial1_snapshot(out_dir);
    return (rc == 0) ? 0 : 1;
}