/*
 * mtrtool unit tests (self-contained, no external framework).
 * Run with: make test  (linked with ASan/UBSan when available)
 */

#include <locale.h>
#include <math.h>
#include <dirent.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <poll.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <wchar.h>

#include "alerts.h"
#include "charts.h"
#include "collectors.h"
#include "common.h"
#include "config.h"
#include "daemon.h"
#include "feishu.h"
#include "history.h"
#include "i18n.h"
#include "logo.h"
#include "metrics.h"
#include "report.h"
#include "storage.h"
#include "ui.h"
#include "ui_data.h"
#include "ui_model.h"
#include "util.h"

#ifndef MTRTOOL_TEST_BIN
#define MTRTOOL_TEST_BIN "./build/mtrtool_test"
#endif

static int g_tests = 0;
static int g_checks = 0;
static int g_failures = 0;
static const char *g_test_only = NULL;

static volatile sig_atomic_t g_test_alarm = 0;

static void test_alarm_handler(int sig) {
    (void)sig;
    g_test_alarm = 1;
}

#define CHECK(cond)                                                           \
    do {                                                                      \
        g_checks++;                                                           \
        if (!(cond)) {                                                        \
            g_failures++;                                                     \
            fprintf(stderr, "    FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                     \
    } while (0)

static void run_test(const char *name, void (*fn)(void)) {
    if (g_test_only && strstr(name, g_test_only) == NULL) return;
    int failures_before = g_failures;
    int checks_before = g_checks;
    fn();
    g_tests++;
    if (g_failures == failures_before) {
        printf("[ PASS ] %s (%d checks)\n", name, g_checks - checks_before);
    } else {
        printf("[ FAIL ] %s (%d new failures)\n", name,
               g_failures - failures_before);
    }
    fflush(stdout);
}

static const char *fixture_path(const char *name) {
    static char buf[1024];
    const char *prefix = "tests/fixtures/";
    size_t plen = strlen(prefix);
    size_t nlen = strlen(name);
    if (plen + nlen >= sizeof(buf)) return "";
    memcpy(buf, prefix, plen);
    memcpy(buf + plen, name, nlen + 1);
    return buf;
}

static void fixture_path_into(const char *name, char *out, size_t outsz) {
    if (!out || outsz == 0) return;
    snprintf(out, outsz, "tests/fixtures/%s", name);
}

static int write_text_file(const char *path, const char *content) {
    FILE *fp = fopen(path, "w");
    if (!fp) return -1;
    (void)fchmod(fileno(fp), 0600);
    fputs(content, fp);
    fclose(fp);
    return 0;
}

static int write_bytes_file(const char *path, const char *buf, size_t len) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    (void)fchmod(fileno(fp), 0600);
    size_t wrote = fwrite(buf, 1, len, fp);
    fclose(fp);
    return wrote == len ? 0 : -1;
}

static void escape_mount_token(const char *src, char *dst, size_t dstsz) {
    if (!dst || dstsz == 0) return;
    size_t o = 0;
    for (const char *p = src; *p && o + 1 < dstsz; p++) {
        if (*p == ' ') {
            if (o + 4 >= dstsz) break;
            memcpy(dst + o, "\\040", 4);
            o += 4;
        } else {
            dst[o++] = *p;
        }
    }
    dst[o] = '\0';
}

static char *make_test_temp_dir(char *buf, size_t bufsz) {
    if (mkdir("build", 0755) != 0 && errno != EEXIST) return NULL;
    if (mkdir("build/test_tmp", 0755) != 0 && errno != EEXIST) return NULL;
    int n = snprintf(buf, bufsz, "build/test_tmp/mtrtool_XXXXXX");
    if (n <= 0 || (size_t)n >= bufsz) return NULL;
    return mkdtemp(buf);
}

static int mkdir_path_parts(char *buf) {
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(buf, 0755) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    if (buf[0] != '\0' && mkdir(buf, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int write_nested_file(const char *path, const char *content) {
    char tmp[4096];
    snprintf(tmp, sizeof(tmp), "%.4080s", path);
    char *slash = strrchr(tmp, '/');
    if (slash) {
        *slash = '\0';
        if (mkdir_path_parts(tmp) != 0) return -1;
    }
    return write_text_file(path, content);
}

static void remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *dir = opendir(path);
        if (dir) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (strcmp(ent->d_name, ".") == 0 ||
                    strcmp(ent->d_name, "..") == 0) {
                    continue;
                }
                char child[4096];
                snprintf(child, sizeof(child), "%.3800s/%.250s", path,
                         ent->d_name);
                remove_tree(child);
            }
            closedir(dir);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void set_missing_paths(collectors_paths_t *paths) {
    collectors_paths_default(paths);
    snprintf(paths->proc_stat, sizeof(paths->proc_stat),
             "tests/fixtures/no_such_stat.txt");
    snprintf(paths->proc_meminfo, sizeof(paths->proc_meminfo),
             "tests/fixtures/no_such_meminfo.txt");
    snprintf(paths->proc_net_dev, sizeof(paths->proc_net_dev),
             "tests/fixtures/no_such_netdev.txt");
    snprintf(paths->proc_diskstats, sizeof(paths->proc_diskstats),
             "tests/fixtures/no_such_diskstats.txt");
    snprintf(paths->proc_loadavg, sizeof(paths->proc_loadavg),
             "tests/fixtures/no_such_loadavg.txt");
    snprintf(paths->proc_mounts, sizeof(paths->proc_mounts),
             "tests/fixtures/no_such_mounts.txt");
    snprintf(paths->sys_block_root, sizeof(paths->sys_block_root),
             "tests/fixtures/no_such_sysblock");
    snprintf(paths->cgroup_root, sizeof(paths->cgroup_root),
             "tests/fixtures/no_such_cgroup");
    snprintf(paths->dev_root, sizeof(paths->dev_root),
             "tests/fixtures/no_such_dev");
    snprintf(paths->sys_drm_root, sizeof(paths->sys_drm_root),
             "tests/fixtures/no_such_drm");
    paths->nvidia_smi_path[0] = '\0';
}

static void set_ok_probe_helper(collectors_paths_t *paths) {
    snprintf(paths->mount_probe_helper, sizeof(paths->mount_probe_helper),
             "tests/fixtures/mount_probe_ok.sh");
}

static double g_test_clock_value = 0.0;

static double test_clock_fn(void *userdata) {
    (void)userdata;
    return g_test_clock_value;
}

static collectors_ctx_t *test_ctx_create(const config_t *cfg) {
    collectors_ctx_t *ctx = collectors_ctx_create(cfg);
    if (ctx) collectors_ctx_set_clock(ctx, test_clock_fn, NULL);
    return ctx;
}

static int test_collect_at(collectors_ctx_t *ctx, double now,
                           metrics_snapshot_t *snap, char *err, size_t errsz) {
    g_test_clock_value = now;
    return collectors_ctx_collect_at(ctx, now, snap, err, errsz);
}

static int wait_disk_usage_update(collectors_ctx_t *ctx, double now,
                                  metrics_snapshot_t *snap, char *err,
                                  size_t errsz) {
    for (int i = 0; i < 800; i++) {
        if (snap->updated & METRICS_UPDATE_DISK_USAGE) return 1;
        usleep(5000);
        if (test_collect_at(ctx, now, snap, err, errsz) != 0) return -1;
    }
    return (snap->updated & METRICS_UPDATE_DISK_USAGE) ? 1 : 0;
}

static void write_exec_script(const char *path, const char *content) {
    CHECK(write_text_file(path, content) == 0);
    CHECK(chmod(path, 0755) == 0);
}

static int count_file_lines(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    int lines = 0;
    char buf[1024];
    while (fgets(buf, sizeof(buf), fp)) lines++;
    fclose(fp);
    return lines;
}

static long current_rss_kb(void) {
    FILE *fp = fopen("/proc/self/status", "r");
    if (!fp) return -1;
    char line[256];
    long kb = -1;
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            kb = strtol(line + 6, NULL, 10);
            break;
        }
    }
    fclose(fp);
    return kb;
}

static int read_text_file_test(const char *path, char *buf, size_t bufsz) {
    if (!buf || bufsz == 0) return -1;
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    size_t n = fread(buf, 1, bufsz - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    return (int)n;
}

static double test_mono_s(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int pump_gpu_until_update(collectors_ctx_t *ctx, double start,
                                 metrics_snapshot_t *snap, char *err,
                                 size_t errsz, double max_wait_s,
                                 double *max_call_s) {
    double t0 = test_mono_s();
    double max_call = 0.0;
    for (int i = 0; i < 400; i++) {
        double synth = start + (double)i * 0.001;
        double a = test_mono_s();
        int rc = test_collect_at(ctx, synth, snap, err, errsz);
        double d = test_mono_s() - a;
        if (d > max_call) max_call = d;
        if (max_call_s) *max_call_s = max_call;
        if (rc != 0) return -1;
        if (snap->updated & METRICS_UPDATE_GPU) return 1;
        if (test_mono_s() - t0 >= max_wait_s) break;
        usleep(5000);
    }
    return 0;
}

static int error_has_line(const char *err, int line) {
    char needle[32];
    int n = snprintf(needle, sizeof(needle), ":%d:", line);
    if (n <= 0 || (size_t)n >= sizeof(needle)) return 0;
    return strstr(err, needle) != NULL;
}

static int near(double a, double b) {
    return fabs(a - b) < 1e-9;
}

static const metrics_disk_io_t *find_disk_io(const metrics_snapshot_t *snap,
                                             const char *name) {
    for (size_t i = 0; i < snap->disk_io_count; i++) {
        if (strcmp(snap->disks[i].name, name) == 0) return &snap->disks[i];
    }
    return NULL;
}

/* ---------------- v0.3 test helpers ---------------- */

static config_rule_t make_rule(int enabled, double warn, double crit,
                               int for_seconds, int cooldown_seconds) {
    config_rule_t r;
    r.enabled = enabled;
    r.warn = warn;
    r.crit = crit;
    r.for_seconds = for_seconds;
    r.cooldown_seconds = cooldown_seconds;
    return r;
}

static const char *json_skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

static const char *json_parse_string(const char *p) {
    if (!p || *p != '"') return NULL;
    p++;
    while (*p) {
        unsigned char c = (unsigned char)*p;
        if (c == '"') return p + 1;
        if (c < 0x20) return NULL;
        if (c == '\\') {
            p++;
            if (*p == '\0') return NULL;
            char e = *p;
            if (e == '"' || e == '\\' || e == '/' || e == 'b' || e == 'f' ||
                e == 'n' || e == 'r' || e == 't') {
                p++;
                continue;
            }
            if (e == 'u') {
                p++;
                for (int i = 0; i < 4; i++) {
                    if (!isxdigit((unsigned char)p[i])) return NULL;
                }
                p += 4;
                continue;
            }
            return NULL;
        }
        p++;
    }
    return NULL;
}

static const char *json_parse_number(const char *p) {
    if (*p == '-') p++;
    if (*p == '0') {
        p++;
    } else if (*p >= '1' && *p <= '9') {
        while (*p >= '0' && *p <= '9') p++;
    } else {
        return NULL;
    }
    if (*p == '.') {
        p++;
        if (!(*p >= '0' && *p <= '9')) return NULL;
        while (*p >= '0' && *p <= '9') p++;
    }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') p++;
        if (!(*p >= '0' && *p <= '9')) return NULL;
        while (*p >= '0' && *p <= '9') p++;
    }
    return p;
}

static const char *json_parse_value(const char *p, int depth) {
    if (depth > 64) return NULL;
    p = json_skip_ws(p);
    if (*p == '"') return json_parse_string(p);
    if (*p == '{') {
        p = json_skip_ws(p + 1);
        if (*p == '}') return p + 1;
        for (;;) {
            p = json_parse_string(p);
            if (!p) return NULL;
            p = json_skip_ws(p);
            if (*p != ':') return NULL;
            p = json_parse_value(p + 1, depth + 1);
            if (!p) return NULL;
            p = json_skip_ws(p);
            if (*p == ',') {
                p++;
                continue;
            }
            if (*p == '}') return p + 1;
            return NULL;
        }
    }
    if (*p == '[') {
        p = json_skip_ws(p + 1);
        if (*p == ']') return p + 1;
        for (;;) {
            p = json_parse_value(p, depth + 1);
            if (!p) return NULL;
            p = json_skip_ws(p);
            if (*p == ',') {
                p++;
                continue;
            }
            if (*p == ']') return p + 1;
            return NULL;
        }
    }
    if (strncmp(p, "true", 4) == 0) return p + 4;
    if (strncmp(p, "false", 5) == 0) return p + 5;
    if (strncmp(p, "null", 4) == 0) return p + 4;
    return json_parse_number(p);
}

static int json_is_valid(const char *s) {
    if (!s) return 0;
    const char *e = json_parse_value(s, 0);
    if (!e) return 0;
    e = json_skip_ws(e);
    return *e == '\0';
}

static int json_extract_string_field(const char *json, const char *field,
                                     char *out, size_t outsz) {
    if (!out || outsz == 0) return 0;
    out[0] = '\0';
    if (!json || !field) return 0;
    char pat[128];
    int n = snprintf(pat, sizeof(pat), "\"%s\":\"", field);
    if (n <= 0 || (size_t)n >= sizeof(pat)) return 0;
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += n;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < outsz) {
        if (*p == '\\' && p[1] != '\0') {
            if (o + 2 >= outsz) break;
            out[o++] = *p++;
            out[o++] = *p++;
        } else {
            out[o++] = *p++;
        }
    }
    if (*p != '"') {
        out[0] = '\0';
        return 0;
    }
    out[o] = '\0';
    return 1;
}

typedef struct {
    char *value;
    int had;
} saved_env_t;

static saved_env_t save_env_var(const char *name) {
    saved_env_t s;
    s.had = 0;
    s.value = NULL;
    const char *v = getenv(name);
    if (v) {
        s.had = 1;
        s.value = strdup(v);
    }
    return s;
}

static void restore_env_var(const char *name, saved_env_t *s) {
    if (s->had && s->value) {
        setenv(name, s->value, 1);
    } else {
        unsetenv(name);
    }
    free(s->value);
    s->value = NULL;
    s->had = 0;
}

static int capture_stdout_begin(const char *path, int *saved_fd) {
    if (fflush(stdout) != 0) return -1;
    int saved = dup(STDOUT_FILENO);
    if (saved < 0) return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        close(saved);
        return -1;
    }
    if (dup2(fd, STDOUT_FILENO) < 0) {
        close(fd);
        close(saved);
        return -1;
    }
    close(fd);
    *saved_fd = saved;
    return 0;
}

static void capture_stdout_end(int saved_fd) {
    fflush(stdout);
    if (saved_fd >= 0) {
        dup2(saved_fd, STDOUT_FILENO);
        close(saved_fd);
    }
}

static int capture_stderr_begin(const char *path, int *saved_fd) {
    fflush(stderr);
    int saved = dup(STDERR_FILENO);
    if (saved < 0) return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        close(saved);
        return -1;
    }
    if (dup2(fd, STDERR_FILENO) < 0) {
        close(fd);
        close(saved);
        return -1;
    }
    close(fd);
    *saved_fd = saved;
    return 0;
}

static void capture_stderr_end(int saved_fd) {
    fflush(stderr);
    if (saved_fd >= 0) {
        dup2(saved_fd, STDERR_FILENO);
        close(saved_fd);
    }
}

static pid_t spawn_capture_argv_mode(const char *const argv[],
                                     const char *out_path,
                                     const char *err_path, int new_pgroup) {
    /* Truncate capture files before fork so a parent polling them cannot
     * observe output from a previous child. */
    if (out_path && out_path[0] != '\0') {
        int tfd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (tfd >= 0) close(tfd);
    }
    if (err_path && err_path[0] != '\0') {
        int tfd = open(err_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (tfd >= 0) close(tfd);
    }
    pid_t pid = fork();
    if (pid != 0) {
        if (pid > 0 && new_pgroup) (void)setpgid(pid, pid);
        return pid;
    }
    if (new_pgroup) (void)setpgid(0, 0);
    int in_fd = open("/dev/null", O_RDONLY);
    if (in_fd >= 0) {
        dup2(in_fd, STDIN_FILENO);
        close(in_fd);
    }
    int ofd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (ofd >= 0) {
        dup2(ofd, STDOUT_FILENO);
        close(ofd);
    }
    int efd = open(err_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (efd >= 0) {
        dup2(efd, STDERR_FILENO);
        close(efd);
    }
    execv(argv[0], (char *const *)argv);
    _exit(127);
}

static pid_t spawn_capture_argv(const char *const argv[], const char *out_path,
                                const char *err_path) {
    return spawn_capture_argv_mode(argv, out_path, err_path, 0);
}

static pid_t spawn_capture_argv_pgroup(const char *const argv[],
                                       const char *out_path,
                                       const char *err_path) {
    return spawn_capture_argv_mode(argv, out_path, err_path, 1);
}

static int wait_child_exit(pid_t pid, int timeout_ms, int *exit_code,
                           int *term_sig) {
    if (exit_code) *exit_code = -1;
    if (term_sig) *term_sig = 0;
    double start = test_mono_s();
    for (;;) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            if (exit_code) *exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
            if (term_sig) *term_sig = WIFSIGNALED(st) ? WTERMSIG(st) : 0;
            return 1;
        }
        if (r < 0 && errno != EINTR) return 0;
        if ((test_mono_s() - start) * 1000.0 >= (double)timeout_ms) {
            kill(pid, SIGKILL);
            for (int i = 0; i < 100; i++) {
                int st2 = 0;
                pid_t r2 = waitpid(pid, &st2, WNOHANG);
                if (r2 == pid || (r2 < 0 && errno == ECHILD)) break;
                usleep(5000);
            }
            return 0;
        }
        usleep(5000);
    }
}

static int wait_file_contains(const char *path, const char *needle,
                              int timeout_ms) {
    char buf[65536];
    double start = test_mono_s();
    for (;;) {
        if (read_text_file_test(path, buf, sizeof(buf)) > 0 &&
            strstr(buf, needle) != NULL) {
            return 1;
        }
        if ((test_mono_s() - start) * 1000.0 >= (double)timeout_ms) return 0;
        usleep(20000);
    }
}

static int pid_is_alive(pid_t pid) {
    if (pid <= 0) return 0;
    if (kill(pid, 0) == 0) return 1;
    return errno == EPERM;
}

static int extract_body_from_log(const char *log, char *out, size_t outsz) {
    if (!out || outsz == 0) return 0;
    out[0] = '\0';
    const char *p = strstr(log, "BODY:");
    if (!p) return 0;
    p += 5;
    size_t o = 0;
    while (*p && *p != '\n' && o + 1 < outsz) out[o++] = *p++;
    out[o] = '\0';
    return 1;
}

static int write_binary_file(const char *path, const void *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    (void)fchmod(fileno(fp), 0600);
    size_t w = fwrite(data, 1, len, fp);
    int close_rc = fclose(fp);
    return (w == len && close_rc == 0) ? 0 : -1;
}

static void write_fake_curl_script(const char *path) {
    write_exec_script(path,
        "#!/bin/sh\n"
        "log=\"${FAKE_CURL_LOG:-}\"\n"
        "if [ -n \"$log\" ]; then\n"
        "  {\n"
        "    printf 'ARGS:'\n"
        "    for a in \"$@\"; do printf ' [%s]' \"$a\"; done\n"
        "    printf '\\nCFG:'\n"
        "    cat\n"
        "    printf '\\nBODY:'\n"
        "    if [ -r /dev/fd/3 ]; then cat /dev/fd/3; fi\n"
        "    printf '\\nEND\\n'\n"
        "  } >> \"$log\"\n"
        "else\n"
        "  cat >/dev/null\n"
        "  if [ -r /dev/fd/3 ]; then cat /dev/fd/3 >/dev/null; fi\n"
        "fi\n"
        "if [ -n \"${FAKE_CURL_ENVLOG:-}\" ]; then env > \"$FAKE_CURL_ENVLOG\"; fi\n"
        "if [ -n \"${FAKE_CURL_PIDLOG:-}\" ]; then printf '%s\\n' \"$$\" >> \"$FAKE_CURL_PIDLOG\"; fi\n"
        "if [ -n \"${FAKE_CURL_SLEEP:-}\" ]; then exec sleep \"$FAKE_CURL_SLEEP\"; fi\n"
        "if [ -n \"${FAKE_CURL_BODY:-}\" ]; then printf '%s' \"$FAKE_CURL_BODY\"; fi\n"
        "printf '\\n%s' \"${FAKE_CURL_STATUS:-200}\"\n"
        "exit \"${FAKE_CURL_EXIT:-0}\"\n");
}

static void configure_fake_curl_env(const char *script, const char *log) {
    setenv("MTRTOOL_CURL_PATH", script, 1);
    if (log) {
        setenv("FAKE_CURL_LOG", log, 1);
    } else {
        unsetenv("FAKE_CURL_LOG");
    }
    unsetenv("FAKE_CURL_BODY");
    unsetenv("FAKE_CURL_EXIT");
    unsetenv("FAKE_CURL_SLEEP");
    unsetenv("FAKE_CURL_PIDLOG");
    unsetenv("FAKE_CURL_STATUS");
    unsetenv("FAKE_CURL_ENVLOG");
}

#define FAKE_ENV_COUNT 24
static const char *const k_fake_env_names[FAKE_ENV_COUNT] = {
    "MTRTOOL_CURL_PATH", "FAKE_CURL_LOG", "FAKE_CURL_BODY",
    "FAKE_CURL_EXIT", "FAKE_CURL_SLEEP", "FAKE_CURL_PIDLOG",
    "FAKE_CURL_STATUS", "FAKE_CURL_ENVLOG", "FAKE_CURL_BIN_FILE",
    "FAKE_OUT_FILE", "FAKE_ERR_FILE",
    "MTRTOOL_FEISHU_WEBHOOK", "MTRTOOL_FEISHU_SECRET",
    "MTRTOOL_STORAGE_DIR", "MTRTOOL_TEST_NOW_EPOCH",
    "MTRTOOL_PROC_MOUNTS", "MTRTOOL_MOUNT_PROBE_HELPER",
    "MTRTOOL_CGROUP_ROOT", "MTRTOOL_DEV_ROOT",
    "MTRTOOL_SYS_DRM_ROOT", "MTRTOOL_NVIDIA_SMI_PATH",
    "MTRTOOL_PROC_DISKSTATS", "MTRTOOL_SYS_BLOCK_ROOT",
    "MTRTOOL_PROC_LOADAVG"
};

static void write_fake_env_restore_all(saved_env_t saved[FAKE_ENV_COUNT]) {
    for (int i = 0; i < FAKE_ENV_COUNT; i++) {
        restore_env_var(k_fake_env_names[i], &saved[i]);
    }
}

static void save_fake_env_all(saved_env_t saved[FAKE_ENV_COUNT]) {
    for (int i = 0; i < FAKE_ENV_COUNT; i++) {
        saved[i] = save_env_var(k_fake_env_names[i]);
    }
}

static int write_watch_config_file(const char *path, const char *lang,
                                   int alerts_enabled, const char *webhook,
                                   const char *secret, int memory_enabled,
                                   double warn, double crit, int for_seconds,
                                   int cooldown_seconds) {
    char buf[4096];
    int n = snprintf(buf, sizeof(buf),
        "[general]\nlanguage = %s\n\n"
        "[sampling]\ninterval_seconds = 1\nhistory_seconds = 60\n"
        "disk_usage_seconds = 5\nservices_seconds = 2\n\n"
        "[network]\npublic_interfaces = eth0\ninternal_interfaces = tailscale0\n\n"
        "[storage]\nenabled = false\n\n"
        "[report]\nenabled = false\n\n"
        "[alerts]\nenabled = %s\n\n"
        "[alerts.feishu]\nwebhook = %s\nsecret = %s\ntimeout_seconds = 2\n\n"
        "[rules.cpu]\nenabled = false\n\n"
        "[rules.memory]\nenabled = %s\nwarn = %.2f\ncrit = %.2f\n"
        "for_seconds = %d\ncooldown_seconds = %d\n\n"
        "[rules.swap]\nenabled = false\n\n"
        "[rules.disk]\nenabled = false\n\n"
        "[rules.io_busy]\nenabled = false\n\n"
        "[rules.await]\nenabled = false\n",
        lang, alerts_enabled ? "true" : "false", webhook, secret,
        memory_enabled ? "true" : "false", warn, crit, for_seconds,
        cooldown_seconds);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return -1;
    if (write_text_file(path, buf) != 0) return -1;
    chmod(path, 0600);
    return 0;
}

/* ---------------- i18n ---------------- */

static void test_i18n(void) {
    /* Default language must be zh when the process starts. */
    CHECK(i18n_get_lang() == I18N_LANG_ZH);
    CHECK(strcmp(i18n_get("label.cpu"), "CPU \xE5\x88\xA9\xE7\x94\xA8\xE7\x8E\x87") == 0);
    const char *zh_usage = i18n_get("help.usage");
    CHECK(strstr(zh_usage, "mtrtool") != NULL);

    i18n_set_lang(I18N_LANG_EN);
    CHECK(i18n_get_lang() == I18N_LANG_EN);
    CHECK(strcmp(i18n_get("label.cpu"), "CPU Usage") == 0);
    CHECK(strcmp(i18n_get("help.usage"), zh_usage) != 0);
    CHECK(strstr(i18n_get("help.cmd.watch"), "v0.3") == NULL);
    CHECK(strstr(i18n_get("help.cmd.test_feishu"), "v0.3") == NULL);

    /* Unknown key returns the key itself. */
    CHECK(strcmp(i18n_get("no.such.key"), "no.such.key") == 0);
    CHECK(strcmp(i18n_get(NULL), "") == 0);

    i18n_lang_t lang = I18N_LANG_EN;
    CHECK(i18n_lang_from_string("zh", &lang) == 0 && lang == I18N_LANG_ZH);
    CHECK(i18n_lang_from_string("en", &lang) == 0 && lang == I18N_LANG_EN);
    CHECK(i18n_lang_from_string("fr", &lang) == -1);
    CHECK(i18n_lang_from_string(NULL, &lang) == -1);
    CHECK(strcmp(i18n_lang_code(I18N_LANG_ZH), "zh") == 0);
    CHECK(strcmp(i18n_lang_code(I18N_LANG_EN), "en") == 0);

    i18n_set_lang(I18N_LANG_ZH);
    CHECK(strcmp(i18n_get("label.swap"), "Swap") == 0);
}

/* ---------------- config ---------------- */

static void test_config_defaults(void) {
    config_t cfg;
    config_set_defaults(&cfg);

    CHECK(strcmp(cfg.language, "zh") == 0);
    CHECK(cfg.interval_seconds == 1);
    CHECK(cfg.history_seconds == 900);
    CHECK(cfg.disk_usage_seconds == 5);
    CHECK(cfg.services_seconds == 2);
    CHECK(strcmp(cfg.public_interfaces, "eth0") == 0);
    CHECK(strcmp(cfg.internal_interfaces, "tailscale0") == 0);
    CHECK(cfg.alerts_enabled == 0);
    CHECK(cfg.feishu_webhook[0] == '\0');
    CHECK(cfg.feishu_secret[0] == '\0');
    CHECK(cfg.feishu_timeout_seconds == 5);
    CHECK(cfg.storage_enabled == 1);
    CHECK(strcmp(cfg.storage_dir, "/var/lib/mtrtool") == 0);
    CHECK(cfg.raw_interval_seconds == 5);
    CHECK(cfg.raw_retention_days == 7);
    CHECK(cfg.event_retention_days == 30);
    CHECK(cfg.report_retention_days == 30);
    CHECK(cfg.report_enabled == 1);
    CHECK(strcmp(cfg.report_daily_time, "10:00") == 0);
    CHECK(cfg.ui_default_range == CONFIG_RANGE_1H);

    static const config_rule_t expected[CONFIG_RULE_COUNT] = {
        {1, 85.0, 95.0, 60, 900},
        {1, 85.0, 92.0, 30, 900},
        {1, 80.0, 90.0, 60, 900},
        {1, 85.0, 90.0, 60, 900},
        {1, 85.0, 95.0, 60, 900},
        {1, 100.0, 500.0, 60, 900}
    };
    for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
        CHECK(cfg.rules[i].enabled == expected[i].enabled);
        CHECK(near(cfg.rules[i].warn, expected[i].warn));
        CHECK(near(cfg.rules[i].crit, expected[i].crit));
        CHECK(cfg.rules[i].for_seconds == expected[i].for_seconds);
        CHECK(cfg.rules[i].cooldown_seconds == expected[i].cooldown_seconds);
    }
    CHECK(strcmp(config_rule_name(CONFIG_RULE_CPU), "cpu") == 0);
    CHECK(strcmp(config_rule_name(CONFIG_RULE_IO_BUSY), "io_busy") == 0);
    CHECK(strcmp(config_rule_name(CONFIG_RULE_AWAIT), "await") == 0);
    CHECK(config_rule_name(-1) == NULL);
    CHECK(config_rule_name(CONFIG_RULE_COUNT) == NULL);

    config_free(&cfg);
    CHECK(cfg.language[0] == '\0');
    config_free(NULL);
}

static void test_config_load_full(void) {
    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    config_set_warnings_enabled(0);

    config_t cfg;
    char err[512];
    int rc = config_load(fixture_path("full.ini"), &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.language, "en") == 0);
        CHECK(cfg.interval_seconds == 2);
        CHECK(cfg.history_seconds == 600);
        CHECK(cfg.disk_usage_seconds == 10);
        CHECK(cfg.services_seconds == 4);
        CHECK(strcmp(cfg.public_interfaces, "eth0,eth1") == 0);
        CHECK(strcmp(cfg.internal_interfaces, "tailscale0,wg0") == 0);
        CHECK(cfg.alerts_enabled == 1);
        CHECK(strcmp(cfg.feishu_webhook,
                     "https://example.invalid/open-apis/bot/v2/hook/test-only") == 0);
        CHECK(strcmp(cfg.feishu_secret, "not-a-real-secret") == 0);
        CHECK(cfg.feishu_timeout_seconds == 3);

        static const config_rule_t expected[CONFIG_RULE_COUNT] = {
            {0, 70.0, 90.0, 10, 300},
            {1, 75.0, 93.0, 15, 600},
            {1, 70.0, 89.0, 45, 700},
            {1, 80.0, 91.0, 30, 800},
            {1, 80.0, 96.0, 20, 400},
            {1, 50.0, 250.0, 5, 100}
        };
        for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
            CHECK(cfg.rules[i].enabled == expected[i].enabled);
            CHECK(near(cfg.rules[i].warn, expected[i].warn));
            CHECK(near(cfg.rules[i].crit, expected[i].crit));
            CHECK(cfg.rules[i].for_seconds == expected[i].for_seconds);
            CHECK(cfg.rules[i].cooldown_seconds == expected[i].cooldown_seconds);
        }

        char tokens[CONFIG_MAX_INTERFACES][CONFIG_INTERFACE_NAME_MAX];
        size_t count = 0;
        CHECK(config_split_interfaces(cfg.public_interfaces, tokens,
                                      CONFIG_MAX_INTERFACES, &count) == 0);
        CHECK(count == 2);
        CHECK(count == 2 && strcmp(tokens[0], "eth0") == 0 &&
              strcmp(tokens[1], "eth1") == 0);
        CHECK(config_split_interfaces(cfg.internal_interfaces, tokens,
                                      CONFIG_MAX_INTERFACES, &count) == 0);
        CHECK(count == 2);
        CHECK(count == 2 && strcmp(tokens[0], "tailscale0") == 0 &&
              strcmp(tokens[1], "wg0") == 0);
    }
    config_free(&cfg);
}

static void test_config_comments_quotes(void) {
    config_set_warnings_enabled(0);
    config_t cfg;
    char err[512];
    int rc = config_load(fixture_path("comments_quotes.ini"), &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.language, "zh") == 0);
        CHECK(cfg.interval_seconds == 1);
        CHECK(cfg.history_seconds == 900);
        CHECK(strcmp(cfg.public_interfaces, "eth0, eth1") == 0);
        CHECK(strcmp(cfg.internal_interfaces, "tailscale0") == 0);
        CHECK(cfg.alerts_enabled == 0);
        CHECK(strcmp(cfg.feishu_webhook,
                     "https://example.invalid/hook#frag") == 0);
        CHECK(strcmp(cfg.feishu_secret, "not-a-real-secret") == 0);
        CHECK(near(cfg.rules[CONFIG_RULE_CPU].warn, 85.0));
        CHECK(cfg.rules[CONFIG_RULE_CPU].for_seconds == 60);

        char tokens[CONFIG_MAX_INTERFACES][CONFIG_INTERFACE_NAME_MAX];
        size_t count = 0;
        CHECK(config_split_interfaces(cfg.public_interfaces, tokens,
                                      CONFIG_MAX_INTERFACES, &count) == 0);
        CHECK(count == 2);
        CHECK(count == 2 && strcmp(tokens[0], "eth0") == 0 &&
              strcmp(tokens[1], "eth1") == 0);
    }
    config_free(&cfg);
}

static void test_config_errors(void) {
    config_set_warnings_enabled(0);
    char err[512];
    config_t cfg;

    err[0] = '\0';
    CHECK(config_load(fixture_path("invalid_syntax.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(error_has_line(err, 4));

    err[0] = '\0';
    CHECK(config_load(fixture_path("invalid_language.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));
    CHECK(strstr(err, "language") != NULL);

    err[0] = '\0';
    CHECK(config_load(fixture_path("invalid_interval.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));

    err[0] = '\0';
    CHECK(config_load(fixture_path("invalid_bool.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));

    err[0] = '\0';
    CHECK(config_load(fixture_path("invalid_interfaces.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));

    err[0] = '\0';
    CHECK(config_load(fixture_path("key_outside_section.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(error_has_line(err, 1));

    err[0] = '\0';
    CHECK(config_load(fixture_path("invalid_rule_order.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(strstr(err, "rules.cpu") != NULL);
    CHECK(strstr(err, "warn") != NULL);

    err[0] = '\0';
    CHECK(config_load(fixture_path("no_such_fixture.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(strstr(err, "cannot open") != NULL);

    err[0] = '\0';
    CHECK(config_load(NULL, &cfg, err, sizeof(err)) == -1);
    CHECK(strstr(err, "invalid argument") != NULL);

    config_free(&cfg);
}

static void test_config_unknown_keys(void) {
    config_set_warnings_enabled(0);
    config_t cfg;
    char err[512];
    int rc = config_load(fixture_path("unknown_key.ini"), &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.language, "zh") == 0);
        CHECK(cfg.interval_seconds == 1);
    }
    config_free(&cfg);

    err[0] = '\0';
    rc = config_load(fixture_path("unknown_section.ini"), &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.language, "en") == 0);
    }
    config_free(&cfg);
}

static void test_example_config_matches_defaults(void) {
    config_set_warnings_enabled(0);
    config_t cfg;
    config_t def;
    char err[512];
    config_set_defaults(&def);
    int rc = config_load("config.example.ini", &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.language, def.language) == 0);
        CHECK(cfg.interval_seconds == def.interval_seconds);
        CHECK(cfg.history_seconds == def.history_seconds);
        CHECK(cfg.disk_usage_seconds == def.disk_usage_seconds);
        CHECK(cfg.services_seconds == def.services_seconds);
        CHECK(strcmp(cfg.public_interfaces, def.public_interfaces) == 0);
        CHECK(strcmp(cfg.internal_interfaces, def.internal_interfaces) == 0);
        CHECK(cfg.alerts_enabled == def.alerts_enabled);
        CHECK(strcmp(cfg.feishu_webhook, def.feishu_webhook) == 0);
        CHECK(strcmp(cfg.feishu_secret, def.feishu_secret) == 0);
        CHECK(cfg.feishu_timeout_seconds == def.feishu_timeout_seconds);
        CHECK(cfg.storage_enabled == def.storage_enabled);
        CHECK(strcmp(cfg.storage_dir, def.storage_dir) == 0);
        CHECK(cfg.raw_interval_seconds == def.raw_interval_seconds);
        CHECK(cfg.raw_retention_days == def.raw_retention_days);
        CHECK(cfg.event_retention_days == def.event_retention_days);
        CHECK(cfg.report_retention_days == def.report_retention_days);
        CHECK(cfg.report_enabled == def.report_enabled);
        CHECK(strcmp(cfg.report_daily_time, def.report_daily_time) == 0);
        CHECK(cfg.ui_default_range == def.ui_default_range);
        for (int i = 0; i < CONFIG_RULE_COUNT; i++) {
            CHECK(cfg.rules[i].enabled == def.rules[i].enabled);
            CHECK(near(cfg.rules[i].warn, def.rules[i].warn));
            CHECK(near(cfg.rules[i].crit, def.rules[i].crit));
            CHECK(cfg.rules[i].for_seconds == def.rules[i].for_seconds);
            CHECK(cfg.rules[i].cooldown_seconds == def.rules[i].cooldown_seconds);
        }
    }
    config_free(&cfg);
    config_free(&def);
}

static void test_config_env_override(void) {
    config_set_warnings_enabled(0);
    config_t cfg;
    char err[512];

    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    int rc = config_load(fixture_path("full.ini"), &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.feishu_webhook,
                     "https://example.invalid/open-apis/bot/v2/hook/test-only") == 0);
        CHECK(strcmp(cfg.feishu_secret, "not-a-real-secret") == 0);
    }
    config_free(&cfg);

    setenv("MTRTOOL_FEISHU_WEBHOOK", "https://env.invalid/hook", 1);
    setenv("MTRTOOL_FEISHU_SECRET", "env-only-secret", 1);
    rc = config_load(fixture_path("full.ini"), &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.feishu_webhook, "https://env.invalid/hook") == 0);
        CHECK(strcmp(cfg.feishu_secret, "env-only-secret") == 0);
    }
    config_free(&cfg);

    /* Empty environment values do not override file values. */
    setenv("MTRTOOL_FEISHU_WEBHOOK", "", 1);
    setenv("MTRTOOL_FEISHU_SECRET", "", 1);
    rc = config_load(fixture_path("full.ini"), &cfg, err, sizeof(err));
    CHECK(rc == 0);
    if (rc == 0) {
        CHECK(strcmp(cfg.feishu_webhook,
                     "https://example.invalid/open-apis/bot/v2/hook/test-only") == 0);
        CHECK(strcmp(cfg.feishu_secret, "not-a-real-secret") == 0);
    }
    config_free(&cfg);

    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");

    /* Interface list validation helper edge cases. */
    char tokens[CONFIG_MAX_INTERFACES][CONFIG_INTERFACE_NAME_MAX];
    size_t count = 0;
    CHECK(config_split_interfaces("", tokens, CONFIG_MAX_INTERFACES, &count) == -1);
    CHECK(config_split_interfaces("eth0,", tokens, CONFIG_MAX_INTERFACES, &count) == -1);
    CHECK(config_split_interfaces(",eth0", tokens, CONFIG_MAX_INTERFACES, &count) == -1);
    CHECK(config_split_interfaces("eth0,,eth1", tokens, CONFIG_MAX_INTERFACES, &count) == -1);
    CHECK(config_split_interfaces("eth 0", tokens, CONFIG_MAX_INTERFACES, &count) == -1);
    CHECK(config_split_interfaces("eth0, eth1 ,wg0", tokens,
                                  CONFIG_MAX_INTERFACES, &count) == 0);
    CHECK(count == 3);
    CHECK(count == 3 && strcmp(tokens[0], "eth0") == 0 &&
          strcmp(tokens[1], "eth1") == 0 && strcmp(tokens[2], "wg0") == 0);
    CHECK(config_split_interfaces(NULL, tokens, CONFIG_MAX_INTERFACES, &count) == -1);
}

static void test_config_permission_warnings(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char path[1024], errpath[1024], text[2048], warnbuf[4096], err[512];
    snprintf(path, sizeof(path), "%.900s/perm.ini", root);
    snprintf(errpath, sizeof(errpath), "%.900s/stderr.txt", root);
    saved_env_t sv_webhook = save_env_var("MTRTOOL_FEISHU_WEBHOOK");
    saved_env_t sv_secret = save_env_var("MTRTOOL_FEISHU_SECRET");
    config_set_warnings_enabled(1);
    config_t cfg;

    /* Env-only credentials + ordinary-permission no-credential config file:
       the file itself has no credentials, so it must not be blamed. */
    snprintf(text, sizeof(text),
             "[alerts]\nenabled = false\n[alerts.feishu]\n"
             "webhook =\nsecret =\ntimeout_seconds = 2\n");
    CHECK(write_text_file(path, text) == 0);
    CHECK(chmod(path, 0644) == 0);
    setenv("MTRTOOL_FEISHU_WEBHOOK", "https://env.invalid/hook", 1);
    setenv("MTRTOOL_FEISHU_SECRET", "env-only-secret", 1);
    int sfd = -1;
    CHECK(capture_stderr_begin(errpath, &sfd) == 0);
    int rc = config_load(path, &cfg, err, sizeof(err));
    capture_stderr_end(sfd);
    CHECK(rc == 0);
    CHECK(strcmp(cfg.feishu_webhook, "https://env.invalid/hook") == 0);
    CHECK(strcmp(cfg.feishu_secret, "env-only-secret") == 0);
    config_free(&cfg);
    CHECK(read_text_file_test(errpath, warnbuf, sizeof(warnbuf)) >= 0);
    CHECK(strstr(warnbuf, "contains a Feishu webhook/secret") == NULL);
    /* Same for a root:ubuntu-style 0640 config with env-only credentials. */
    CHECK(chmod(path, 0640) == 0);
    CHECK(capture_stderr_begin(errpath, &sfd) == 0);
    rc = config_load(path, &cfg, err, sizeof(err));
    capture_stderr_end(sfd);
    CHECK(rc == 0);
    config_free(&cfg);
    CHECK(read_text_file_test(errpath, warnbuf, sizeof(warnbuf)) >= 0);
    CHECK(strstr(warnbuf, "contains a Feishu webhook/secret") == NULL);

    /* File credentials with group-readable mode: warning is preserved and
       names the file. 0600 stays quiet. */
    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    snprintf(text, sizeof(text),
             "[alerts]\nenabled = false\n[alerts.feishu]\n"
             "webhook = https://file.invalid/hook\nsecret = file-secret\n"
             "timeout_seconds = 2\n");
    CHECK(write_text_file(path, text) == 0);
    CHECK(chmod(path, 0640) == 0);
    CHECK(capture_stderr_begin(errpath, &sfd) == 0);
    rc = config_load(path, &cfg, err, sizeof(err));
    capture_stderr_end(sfd);
    CHECK(rc == 0);
    CHECK(strcmp(cfg.feishu_webhook, "https://file.invalid/hook") == 0);
    config_free(&cfg);
    CHECK(read_text_file_test(errpath, warnbuf, sizeof(warnbuf)) > 0);
    CHECK(strstr(warnbuf, "contains a Feishu webhook/secret") != NULL);
    CHECK(strstr(warnbuf, path) != NULL);
    CHECK(chmod(path, 0600) == 0);
    CHECK(capture_stderr_begin(errpath, &sfd) == 0);
    rc = config_load(path, &cfg, err, sizeof(err));
    capture_stderr_end(sfd);
    CHECK(rc == 0);
    config_free(&cfg);
    CHECK(read_text_file_test(errpath, warnbuf, sizeof(warnbuf)) >= 0);
    CHECK(strstr(warnbuf, "contains a Feishu webhook/secret") == NULL);

    restore_env_var("MTRTOOL_FEISHU_WEBHOOK", &sv_webhook);
    restore_env_var("MTRTOOL_FEISHU_SECRET", &sv_secret);
    config_set_warnings_enabled(0);
    remove_tree(root);
}

/* ---------------- util ---------------- */

static void test_utf8_width(void) {
    CHECK(utf8_display_width(NULL) == 0);
    CHECK(utf8_display_width("") == 0);
    CHECK(utf8_display_width("abc") == 3);
    CHECK(utf8_display_width("\xE4\xB8\xAD\xE6\x96\x87") == 4); /* 中文 */
    CHECK(utf8_display_width("a\xE4\xB8\xAD" "b") == 4);
    CHECK(utf8_display_width("\xE2\xA0\x80") == 1); /* U+2800 braille blank */

    const char invalid[] = {'a', (char)0xFF, 'b', '\0'};
    CHECK(utf8_display_width(invalid) == 3);
    const char partial[] = {(char)0xE4, (char)0xB8, '\0'};
    CHECK(utf8_display_width(partial) == 2);
    const char surrogate[] = {(char)0xED, (char)0xA0, (char)0x80, '\0'};
    CHECK(utf8_display_width(surrogate) == 3);
    const char overlong[] = {(char)0xC0, (char)0xAF, '\0'};
    CHECK(utf8_display_width(overlong) == 2);

    /* 中文abc: 3 bytes each for CJK; width of first 3 bytes is 2. */
    const char *mixed = "\xE4\xB8\xAD\xE6\x96\x87" "abc";
    CHECK(utf8_display_width_n(mixed, 3) == 2);
    CHECK(utf8_display_width_n(mixed, 4) == 3); /* 中 + partial 文 byte */
    CHECK(utf8_display_width_n(mixed, 0) == 0);
    CHECK(utf8_display_width_n(mixed, 9) == 7);

    /* Combining acute accent has zero width in a UTF-8 locale. */
    CHECK(utf8_display_width("e\xCC\x81") == 1);
}

static void test_format_helpers(void) {
    char buf[64];

    format_bytes(0.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "0 B") == 0);
    format_bytes(512.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "512 B") == 0);
    format_bytes(1024.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "1.0 KB") == 0);
    format_bytes(1536.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "1.5 KB") == 0);
    format_bytes(1048576.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "1.0 MB") == 0);
    format_bytes(1073741824.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "1.0 GB") == 0);
    format_bytes(1099511627776.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "1.0 TB") == 0);
    format_bytes(-2048.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "-2.0 KB") == 0);
    format_bytes(NAN, buf, sizeof(buf));
    CHECK(strcmp(buf, "--") == 0);

    format_rate(512.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "512 B/s") == 0);
    format_rate(2048.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "2.0 KB/s") == 0);
    format_rate(1048576.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "1.0 MB/s") == 0);
    format_rate(INFINITY, buf, sizeof(buf));
    CHECK(strcmp(buf, "--") == 0);

    format_ms(12.5, buf, sizeof(buf));
    CHECK(strcmp(buf, "12.50 ms") == 0);
    format_ms(0.0, buf, sizeof(buf));
    CHECK(strcmp(buf, "0.00 ms") == 0);
    format_ms(NAN, buf, sizeof(buf));
    CHECK(strcmp(buf, "--") == 0);
}

/* ---------------- metrics ---------------- */

static void test_metrics_snapshot(void) {
    metrics_snapshot_t snap;
    memset(&snap, 0xAA, sizeof(snap));
    metrics_snapshot_init(&snap);
    CHECK(snap.timestamp == 0.0);
    CHECK(isnan(snap.cpu_util_pct));
    CHECK(isnan(snap.mem_used_mb));
    CHECK(isnan(snap.swap_util_pct));
    CHECK(snap.gpu_present == 0);
    CHECK(isnan(snap.net_public_tx_mbps));
    CHECK(isnan(snap.io_busy_pct));
    CHECK(snap.disk_usage_count == 0);
    CHECK(snap.service_count == 0);
    metrics_snapshot_init(NULL);
}

static void test_ring_buffer(void) {
    metric_ring_t ring;
    CHECK(metric_ring_init(&ring, 3) == 0);
    CHECK(metric_ring_count(&ring) == 0);

    CHECK(metric_ring_push(&ring, 1.0, 10.0) == 0);
    CHECK(metric_ring_push(&ring, 2.0, 11.0) == 0);
    CHECK(metric_ring_push(&ring, 3.0, 12.0) == 0);
    CHECK(metric_ring_count(&ring) == 3);
    CHECK(metric_ring_push(&ring, 4.0, 13.0) == 0);
    CHECK(metric_ring_count(&ring) == 3);

    double value = 0.0;
    double ts = 0.0;
    CHECK(metric_ring_get(&ring, 0, &value, &ts) == 0);
    CHECK(value == 2.0 && ts == 11.0);
    CHECK(metric_ring_get(&ring, 1, &value, &ts) == 0);
    CHECK(value == 3.0 && ts == 12.0);
    CHECK(metric_ring_get(&ring, 2, &value, &ts) == 0);
    CHECK(value == 4.0 && ts == 13.0);
    CHECK(metric_ring_get(&ring, 3, &value, &ts) == -1);

    double arr[5] = {0.0};
    size_t n = metric_ring_to_array(&ring, arr, 5);
    CHECK(n == 3);
    CHECK(arr[0] == 2.0 && arr[1] == 3.0 && arr[2] == 4.0);
    n = metric_ring_to_array(&ring, arr, 2);
    CHECK(n == 2 && arr[0] == 2.0 && arr[1] == 3.0);

    metric_ring_clear(&ring);
    CHECK(metric_ring_count(&ring) == 0);
    CHECK(metric_ring_get(&ring, 0, &value, &ts) == -1);
    CHECK(metric_ring_push(&ring, 9.0, 20.0) == 0);
    CHECK(metric_ring_count(&ring) == 1);
    CHECK(metric_ring_get(&ring, 0, &value, &ts) == 0 && value == 9.0);

    metric_ring_free(&ring);
    CHECK(metric_ring_count(&ring) == 0);
    CHECK(metric_ring_push(&ring, 1.0, 1.0) == -1);
    metric_ring_free(NULL);

    CHECK(metric_ring_init(NULL, 3) == -1);
    CHECK(metric_ring_init(&ring, 0) == -1);
}

static void test_counter_delta(void) {
    counter_baseline_t base;
    memset(&base, 0, sizeof(base));
    double delta = 0.0;
    double dt = 0.0;

    CHECK(counter_delta(&base, 100.0, 1.0, &delta, &dt) == 0);
    CHECK(counter_delta(&base, 160.0, 2.0, &delta, &dt) == 1);
    CHECK(near(delta, 60.0));
    CHECK(near(dt, 1.0));

    /* Counter rollback: discard sample and rebuild baseline. */
    CHECK(counter_delta(&base, 10.0, 3.0, &delta, &dt) == 0);
    CHECK(counter_delta(&base, 30.0, 4.0, &delta, &dt) == 1);
    CHECK(near(delta, 20.0));
    CHECK(near(dt, 1.0));

    /* Non-positive delta t: discard and rebuild baseline. */
    CHECK(counter_delta(&base, 40.0, 4.0, &delta, &dt) == 0);
    CHECK(counter_delta(&base, 45.0, 5.0, &delta, &dt) == 1);
    CHECK(near(delta, 5.0));

    /* Non-finite sample resets the baseline. */
    CHECK(counter_delta(&base, NAN, 6.0, &delta, &dt) == 0);
    CHECK(counter_delta(&base, 50.0, 7.0, &delta, &dt) == 0);
    CHECK(counter_delta(&base, 60.0, 8.0, &delta, &dt) == 1);
    CHECK(near(delta, 10.0));

    double rate = 0.0;
    CHECK(counter_rate(&base, 80.0, 9.0, &rate) == 1);
    CHECK(near(rate, 20.0));
    CHECK(counter_delta(NULL, 1.0, 1.0, &delta, &dt) == 0);
    CHECK(counter_rate(NULL, 1.0, 1.0, &rate) == 0);
}

/* ---------------- charts ---------------- */

static int decode_braille_at(const unsigned char *p, unsigned int *mask) {
    if (p[0] != 0xE2u) return 0;
    if (p[1] < 0xA0u || p[1] > 0xA3u) return 0;
    if ((p[2] & 0xC0u) != 0x80u) return 0;
    unsigned int cp = ((unsigned int)(p[0] & 0x0Fu) << 12) |
                      ((unsigned int)(p[1] & 0x3Fu) << 6) |
                      (unsigned int)(p[2] & 0x3Fu);
    if (cp < 0x2800u || cp > 0x28FFu) return 0;
    *mask = cp - 0x2800u;
    return 1;
}

/*
 * Validate chart output: height rows of width Braille characters separated by
 * '\n' (no trailing newline). Sets *has_dots when any cell has a raised dot.
 */
static int validate_chart(const char *out, int width, int height, int *has_dots) {
    if (!out || width < 1 || height < 1) return 0;
    const char *p = out;
    int dots = 0;
    for (int row = 0; row < height; row++) {
        const char *row_start = p;
        const char *row_end;
        if (row + 1 < height) {
            row_end = strchr(row_start, '\n');
            if (!row_end) return 0;
        } else {
            if (strchr(row_start, '\n') != NULL) return 0;
            row_end = row_start + strlen(row_start);
        }
        size_t row_len = (size_t)(row_end - row_start);
        if (row_len != (size_t)width * 3u) return 0;
        if (row_len >= 1024u) return 0;
        char rowbuf[1024];
        memcpy(rowbuf, row_start, row_len);
        rowbuf[row_len] = '\0';
        if (utf8_display_width(rowbuf) != (size_t)width) return 0;
        for (int col = 0; col < width; col++) {
            unsigned int mask = 0;
            if (!decode_braille_at((const unsigned char *)(row_start + (size_t)col * 3u),
                                   &mask)) {
                return 0;
            }
            if (mask != 0) dots = 1;
        }
        p = (row + 1 < height) ? row_end + 1 : row_end;
    }
    if (*p != '\0') return 0;
    if (has_dots) *has_dots = dots;
    return 1;
}

static void test_braille_canvas(void) {
    braille_canvas_t canvas;
    CHECK(braille_canvas_init(&canvas, 2, 1) == 0);
    CHECK(canvas.pixel_width == 4);
    CHECK(canvas.pixel_height == 4);

    braille_canvas_set(&canvas, 0, 0, 1); /* cell 0 left col, row 0 -> bit 0x01 */
    braille_canvas_set(&canvas, 3, 0, 1); /* cell 1 right col, row 0 -> bit 0x08 */
    braille_canvas_set(&canvas, 0, 3, 1); /* cell 0 left col, row 3 -> bit 0x40 */
    braille_canvas_set(&canvas, 99, 99, 1); /* out of bounds: ignored */

    char out[64];
    CHECK(braille_canvas_render(&canvas, out, sizeof(out)) == 0);
    /* Cell 0: bits 0x01|0x40 = 0x41 -> U+2841; cell 1: bit 0x08 -> U+2808. */
    const unsigned char expected0[3] = {0xE2, 0xA1, 0x81};
    const unsigned char expected1[3] = {0xE2, 0xA0, 0x88};
    CHECK(memcmp(out, expected0, 3) == 0);
    CHECK(memcmp(out + 3, expected1, 3) == 0);
    CHECK(out[6] == '\0');

    braille_canvas_set(&canvas, 0, 0, 0);
    CHECK(braille_canvas_render(&canvas, out, sizeof(out)) == 0);
    unsigned int mask = 0;
    CHECK(decode_braille_at((const unsigned char *)out, &mask) == 1);
    CHECK(mask == 0x40u);

    braille_canvas_clear(&canvas);
    CHECK(braille_canvas_render(&canvas, out, sizeof(out)) == 0);
    CHECK(decode_braille_at((const unsigned char *)out, &mask) == 1);
    CHECK(mask == 0u);

    /* Line drawing marks endpoints. */
    braille_canvas_line(&canvas, 0, 0, 3, 3);
    CHECK(braille_canvas_render(&canvas, out, sizeof(out)) == 0);
    CHECK(decode_braille_at((const unsigned char *)out, &mask) == 1 && mask != 0u);
    CHECK(decode_braille_at((const unsigned char *)(out + 3), &mask) == 1 && mask != 0u);

    braille_canvas_free(&canvas);
    braille_canvas_free(NULL);
    CHECK(braille_canvas_init(&canvas, 0, 2) == -1);
    CHECK(braille_canvas_init(&canvas, 2, 0) == -1);
    CHECK(braille_canvas_init(NULL, 2, 2) == -1);
}

static void test_braille_chart(void) {
    char out[4096];
    int dots = 0;

    /* Empty series: blank grid with exact dimensions. */
    CHECK(braille_chart_render(NULL, 0, 10, 3, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 10, 3, &dots) == 1);
    CHECK(dots == 0);
    CHECK(strlen(out) == 3u * 10u * 3u + 2u);

    /* Flat series: centered horizontal line with dots. */
    const double flat[4] = {5.0, 5.0, 5.0, 5.0};
    CHECK(braille_chart_render(flat, 4, 20, 5, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 20, 5, &dots) == 1);
    CHECK(dots == 1);

    /* Single point. */
    const double single[1] = {42.0};
    CHECK(braille_chart_render(single, 1, 8, 3, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 8, 3, &dots) == 1);
    CHECK(dots == 1);

    /* Auto-scaled ramp across the full height. */
    double ramp[50];
    for (int i = 0; i < 50; i++) ramp[i] = (double)i;
    CHECK(braille_chart_render(ramp, 50, 16, 5, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 16, 5, &dots) == 1);
    CHECK(dots == 1);

    /* Non-finite values create gaps; all-NaN renders blank. */
    double gaps[4] = {1.0, NAN, 2.0, 3.0};
    CHECK(braille_chart_render(gaps, 4, 12, 4, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 12, 4, &dots) == 1);
    CHECK(dots == 1);

    double all_nan[2] = {NAN, NAN};
    CHECK(braille_chart_render(all_nan, 2, 12, 4, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 12, 4, &dots) == 1);
    CHECK(dots == 0);

    /* Buffer size and argument validation. */
    size_t required = braille_chart_render_size(10, 3);
    CHECK(required == 3u * 10u * 3u + 3u);
    CHECK(braille_chart_render(flat, 4, 10, 3, out, required - 1) == -1);
    CHECK(braille_chart_render(flat, 4, 10, 3, out, required) == 0);
    CHECK(braille_chart_render(flat, 4, 0, 3, out, sizeof(out)) == -1);
    CHECK(braille_chart_render(flat, 4, 10, 0, out, sizeof(out)) == -1);
    CHECK(braille_chart_render(flat, 4, 10, 3, NULL, sizeof(out)) == -1);
    CHECK(braille_chart_render(NULL, 3, 10, 3, out, sizeof(out)) == -1);
    CHECK(braille_chart_render_size(0, 3) == 0);
}

/* ---------------- collectors ---------------- */

static void test_collectors_cpu(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    fixture_path_into("proc_stat_a.txt", paths.proc_stat, sizeof(paths.proc_stat));

    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];

    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == MTRTOOL_OK);
    CHECK(isnan(snap.cpu_util_pct));

    fixture_path_into("proc_stat_b.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
    CHECK(isfinite(snap.cpu_util_pct));
    CHECK(fabs(snap.cpu_util_pct - 100.0 * 150.0 / 450.0) < 1e-6);

    /* Zero total delta: unavailable rather than divide by zero. */
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));

    /* Counter rollback discards the sample and rebuilds the baseline. */
    fixture_path_into("proc_stat_rollback.txt", paths.proc_stat,
                      sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 103.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));

    fixture_path_into("proc_stat_b.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    double expected = 100.0 * (1650.0 - 750.0) / (10450.0 - 5000.0);
    CHECK(isfinite(snap.cpu_util_pct));
    CHECK(fabs(snap.cpu_util_pct - expected) < 1e-6);

    /* Missing file degrades to unavailable and clears the baseline. */
    snprintf(paths.proc_stat, sizeof(paths.proc_stat),
             "tests/fixtures/no_such_stat.txt");
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));

    fixture_path_into("proc_stat_a.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 106.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));

    fixture_path_into("proc_stat_b.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 107.0, &snap, err, sizeof(err)) == 0);
    CHECK(fabs(snap.cpu_util_pct - 100.0 * 150.0 / 450.0) < 1e-6);

    CHECK(test_collect_at(NULL, 107.0, &snap, err, sizeof(err)) ==
          MTRTOOL_ERR_INVALID_ARG);
    CHECK(test_collect_at(ctx, NAN, &snap, err, sizeof(err)) ==
          MTRTOOL_ERR_INVALID_ARG);
    CHECK(test_collect_at(ctx, 108.0, NULL, err, sizeof(err)) ==
          MTRTOOL_ERR_INVALID_ARG);
    collectors_ctx_destroy(ctx);
    CHECK(test_ctx_create(NULL) == NULL);
    collectors_ctx_destroy(NULL);
}

static void test_collectors_memory(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    fixture_path_into("meminfo.txt", paths.proc_meminfo, sizeof(paths.proc_meminfo));

    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(snap.mem_total_mb, 4000000.0 / 1024.0));
    CHECK(near(snap.mem_used_mb, (4000000.0 - 1500000.0) / 1024.0));
    CHECK(near(snap.mem_util_pct, 62.5));
    CHECK(near(snap.swap_total_mb, 2000000.0 / 1024.0));
    CHECK(near(snap.swap_used_mb, 1500000.0 / 1024.0));
    CHECK(near(snap.swap_util_pct, 75.0));

    snprintf(paths.proc_meminfo, sizeof(paths.proc_meminfo),
             "tests/fixtures/no_such_meminfo.txt");
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.mem_used_mb));
    CHECK(isnan(snap.mem_util_pct));
    CHECK(isnan(snap.swap_used_mb));
    CHECK(isnan(snap.swap_util_pct));
    collectors_ctx_destroy(ctx);
}

static void test_collectors_network(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    snprintf(cfg.public_interfaces, sizeof(cfg.public_interfaces), "eth0,eth1");
    snprintf(cfg.internal_interfaces, sizeof(cfg.internal_interfaces),
             "tailscale0,missing0");
    collectors_paths_t paths;
    set_missing_paths(&paths);
    fixture_path_into("net_dev_a.txt", paths.proc_net_dev, sizeof(paths.proc_net_dev));

    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];

    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.net_public_tx_mbps));
    CHECK(isnan(snap.net_internal_tx_mbps));

    fixture_path_into("net_dev_b.txt", paths.proc_net_dev, sizeof(paths.proc_net_dev));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(snap.net_public_tx_mbps, 2.0));
    CHECK(near(snap.net_internal_tx_mbps, 1.0));

    /* Existing interfaces with zero delta report 0, not unavailable. */
    CHECK(test_collect_at(ctx, 103.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(snap.net_public_tx_mbps, 0.0));
    CHECK(near(snap.net_internal_tx_mbps, 0.0));

    /* Counter rollback discards the sample and rebuilds baselines. */
    fixture_path_into("net_dev_rollback.txt", paths.proc_net_dev,
                      sizeof(paths.proc_net_dev));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.net_public_tx_mbps));
    CHECK(isnan(snap.net_internal_tx_mbps));

    fixture_path_into("net_dev_b.txt", paths.proc_net_dev, sizeof(paths.proc_net_dev));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
    double pub_expected = ((1500000.0 - 100.0) + (2000000.0 - 100.0)) * 8.0 / 1e6;
    double int_expected = (750000.0 - 100.0) * 8.0 / 1e6;
    CHECK(near(snap.net_public_tx_mbps, pub_expected));
    CHECK(near(snap.net_internal_tx_mbps, int_expected));
    collectors_ctx_destroy(ctx);

    /* lo is ignored; missing interfaces degrade to unavailable. */
    config_set_defaults(&cfg);
    snprintf(cfg.public_interfaces, sizeof(cfg.public_interfaces), "lo");
    snprintf(cfg.internal_interfaces, sizeof(cfg.internal_interfaces), "eth99");
    collectors_ctx_t *ctx2 = test_ctx_create(&cfg);
    CHECK(ctx2 != NULL);
    if (ctx2) {
        set_missing_paths(&paths);
        fixture_path_into("net_dev_a.txt", paths.proc_net_dev,
                          sizeof(paths.proc_net_dev));
        collectors_ctx_set_paths(ctx2, &paths);
        CHECK(test_collect_at(ctx2, 100.0, &snap, err, sizeof(err)) == 0);
        fixture_path_into("net_dev_b.txt", paths.proc_net_dev,
                          sizeof(paths.proc_net_dev));
        collectors_ctx_set_paths(ctx2, &paths);
        CHECK(test_collect_at(ctx2, 102.0, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.net_public_tx_mbps));
        CHECK(isnan(snap.net_internal_tx_mbps));
        collectors_ctx_destroy(ctx2);
    }
}

static void test_collectors_disk_io(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    fixture_path_into("diskstats_a.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    snprintf(paths.sys_block_root, sizeof(paths.sys_block_root),
             "tests/fixtures/sys_block");

    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];

    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 1);
    CHECK(snap.disk_io_count == 1 && strcmp(snap.disks[0].name, "vda") == 0);
    CHECK(isnan(snap.disks[0].read_kbps));
    CHECK(isnan(snap.disk_read_kbps));
    CHECK(isnan(snap.io_busy_pct));

    fixture_path_into("diskstats_b.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 1);
    CHECK(near(snap.disks[0].read_kbps, 500.0));
    CHECK(near(snap.disks[0].write_kbps, 250.0));
    CHECK(near(snap.disks[0].await_ms, 35.0));
    CHECK(near(snap.disks[0].svctm_ms, 30.0));
    CHECK(near(snap.disks[0].busy_pct, 30.0));
    CHECK(near(snap.disk_read_kbps, 500.0));
    CHECK(near(snap.disk_write_kbps, 250.0));
    CHECK(near(snap.io_await_ms, 35.0));
    CHECK(near(snap.io_svctm_ms, 30.0));
    CHECK(near(snap.io_busy_pct, 30.0));

    /* Zero IO denominator: await/svctm unavailable, busy/rates 0. */
    CHECK(test_collect_at(ctx, 103.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 1);
    CHECK(near(snap.disks[0].read_kbps, 0.0));
    CHECK(near(snap.disks[0].write_kbps, 0.0));
    CHECK(isnan(snap.disks[0].await_ms));
    CHECK(isnan(snap.disks[0].svctm_ms));
    CHECK(near(snap.disks[0].busy_pct, 0.0));
    CHECK(isnan(snap.io_await_ms));
    CHECK(isnan(snap.io_svctm_ms));
    CHECK(near(snap.io_busy_pct, 0.0));

    /* Rollback discards the sample. */
    fixture_path_into("diskstats_rollback.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 1);
    CHECK(isnan(snap.disks[0].read_kbps));
    CHECK(isnan(snap.disks[0].write_kbps));
    CHECK(isnan(snap.disks[0].await_ms));
    CHECK(isnan(snap.disks[0].busy_pct));
    CHECK(isnan(snap.disk_read_kbps));
    CHECK(isnan(snap.io_busy_pct));

    /* Rebuild baseline from rollback sample, then valid rates again. */
    fixture_path_into("diskstats_b.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 1);
    CHECK(near(snap.disks[0].read_kbps, 3900.0 * 512.0 / 1024.0));
    CHECK(near(snap.disks[0].write_kbps, 1950.0 * 512.0 / 1024.0));
    CHECK(near(snap.disks[0].await_ms, (1450.0 + 680.0) / 155.0));
    CHECK(near(snap.disks[0].svctm_ms, 1770.0 / 155.0));
    /* Raw busy would be 177%; busy% is clamped to 0..100 on both pages. */
    CHECK(near(snap.disks[0].busy_pct, 100.0));
    CHECK(near(snap.io_busy_pct, 100.0));
    CHECK(snap.disks[0].busy_pct >= 0.0 && snap.disks[0].busy_pct <= 100.0);

    /* Missing diskstats clears per-disk state. */
    snprintf(paths.proc_diskstats, sizeof(paths.proc_diskstats),
             "tests/fixtures/no_such_diskstats.txt");
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 106.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 0);
    CHECK(isnan(snap.disk_read_kbps));
    collectors_ctx_destroy(ctx);
}

static void test_collectors_disk_read_clock(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.sys_block_root, sizeof(paths.sys_block_root),
             "tests/fixtures/sys_block");
    fixture_path_into("diskstats_a.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];

    /* Event tick timestamps (100/101) differ from diskstats read clock
     * (200/202): rates must use the read-time clock, so dt=2. */
    g_test_clock_value = 200.0;
    CHECK(collectors_ctx_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    fixture_path_into("diskstats_b.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_set_paths(ctx, &paths);
    g_test_clock_value = 202.0;
    CHECK(collectors_ctx_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(snap.disks[0].read_kbps, 500.0));
    CHECK(near(snap.disks[0].write_kbps, 250.0));
    CHECK(near(snap.disks[0].busy_pct, 30.0));
    CHECK(near(snap.fast_timestamp, 101.0));
    collectors_ctx_destroy(ctx);
}

static void test_collectors_disk_io_overflow_sum(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dpath[1024];
    snprintf(dpath, sizeof(dpath), "%.900s/diskstats_overflow.txt", root);
    write_text_file(
        dpath,
        " 8 0 vda 0 0 1000 100 0 0 100 10 0 100 0 0 0 0 0 0 0\n");
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_diskstats, sizeof(paths.proc_diskstats), "%.500s",
             dpath);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        /* Each delta passes its own rollback check but their unsigned sum
         * overflows to exactly 0; await/svctm must use double addition. */
        write_text_file(
            dpath,
            " 8 0 vda 18446744073709551615 0 2000 200 1 0 200 200 0 200 0 0 0 0 0 0 0\n");
        CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
        const metrics_disk_io_t *d = find_disk_io(&snap, "vda");
        CHECK(d != NULL);
        if (d) {
            CHECK(isfinite(d->await_ms) && d->await_ms > 0.0);
            CHECK(isfinite(d->svctm_ms) && d->svctm_ms > 0.0);
            CHECK(near(d->busy_pct, 10.0));
        }
        CHECK(isfinite(snap.io_await_ms) && snap.io_await_ms > 0.0);
        CHECK(isfinite(snap.io_svctm_ms) && snap.io_svctm_ms > 0.0);
        collectors_ctx_destroy(ctx);
        usleep(20000);
    }
    remove_tree(root);
}

static const metrics_disk_usage_t *find_mount(const metrics_snapshot_t *snap,
                                              const char *key) {
    for (size_t i = 0; i < snap->disk_usage_count; i++) {
        if (strcmp(snap->disk_usages[i].mount_key, key) == 0) {
            return &snap->disk_usages[i];
        }
    }
    return NULL;
}

static void test_collectors_mount_probe_async(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 10;
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    char mounts_one[1024], helper[1024], marker[1024], logpath[1024];
    snprintf(mounts_one, sizeof(mounts_one), "%.900s/mounts_one.txt", root);
    snprintf(helper, sizeof(helper), "%.900s/helper.sh", root);
    snprintf(marker, sizeof(marker), "%.900s/hang_marker", root);
    snprintf(logpath, sizeof(logpath), "%.900s/helper.log", root);
    write_text_file(mounts_one, "/dev/vda2 / ext4 rw 0 0\n");
    char script[2048];
    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "if [ -f '%s' ]; then exec sleep 30; fi\n"
             "sleep 0.12\n"
             "printf 'OK 12345 1000 600 500 4096\\n'\n",
             marker);
    write_exec_script(helper, script);

    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts_one);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];

        double t0 = test_mono_s();
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(test_mono_s() - t0 < 0.05);
        CHECK(snap.disk_usage_count == 0);
        CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) == 0);
        CHECK(wait_disk_usage_update(ctx, 100.0, &snap, err, sizeof(err)) == 1);
        CHECK(snap.disk_usage_count == 1);
        if (snap.disk_usage_count == 1) {
            const metrics_disk_usage_t *u = &snap.disk_usages[0];
            CHECK(strcmp(u->mount, "/") == 0);
            CHECK(strcmp(u->mount_key, "/") == 0);
            CHECK(u->stale == 0);
            CHECK(near(u->total_bytes, 1000.0 * 4096.0));
            CHECK(near(u->used_bytes, 400.0 * 4096.0));
            CHECK(near(u->avail_bytes, 500.0 * 4096.0));
            CHECK(near(u->use_pct, 400.0 / 900.0 * 100.0));
        }

        /* Helper hangs on next probe: event loop never waits, previous fresh
         * result stays until timeout marks the entry stale/unavailable. */
        write_text_file(marker, "1\n");
        t0 = test_mono_s();
        CHECK(test_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
        CHECK(test_mono_s() - t0 < 0.05);
        CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) == 0);
        CHECK(snap.disk_usage_count == 1 && snap.disk_usages[0].stale == 0);
        for (int i = 0; i < 5; i++) {
            t0 = test_mono_s();
            CHECK(test_collect_at(ctx, 105.1 + (double)i * 0.01, &snap, err,
                                  sizeof(err)) == 0);
            CHECK(test_mono_s() - t0 < 0.05);
            CHECK(snap.disk_usage_count == 1 &&
                  snap.disk_usages[0].stale == 0);
        }
        int stale_seen = 0;
        for (int i = 0; i < 150; i++) {
            usleep(10000);
            CHECK(test_collect_at(ctx, 105.4, &snap, err, sizeof(err)) == 0);
            if ((snap.updated & METRICS_UPDATE_DISK_USAGE) != 0 &&
                snap.disk_usage_count == 1 && snap.disk_usages[0].stale) {
                stale_seen = 1;
                break;
            }
        }
        CHECK(stale_seen == 1);
        if (snap.disk_usage_count == 1) {
            CHECK(strcmp(snap.disk_usages[0].mount_key, "/") == 0);
            CHECK(isnan(snap.disk_usages[0].total_bytes));
            CHECK(isnan(snap.disk_usages[0].use_pct));
        }
        t0 = test_mono_s();
        collectors_ctx_destroy(ctx);
        CHECK(test_mono_s() - t0 < 0.05);
        usleep(30000);
    }

    /* Decoded mount path overflow (> PATH_MAX-1) is skipped before any
     * helper is spawned; healthy path still publishes normally. */
    char mounts_over[1024], over_script[2048];
    snprintf(mounts_over, sizeof(mounts_over), "%.900s/mounts_over.txt", root);
    char over_text[PATH_MAX + 128];
    int pos = snprintf(over_text, sizeof(over_text), "none /");
    for (int i = 0; i < PATH_MAX + 4 && pos < (int)sizeof(over_text) - 32;
         i++) {
        over_text[pos++] = 'a';
    }
    snprintf(over_text + pos, sizeof(over_text) - (size_t)pos,
             " ext4 rw 0 0\n/dev/vda2 / ext4 rw 0 0\n");
    write_text_file(mounts_over, over_text);
    snprintf(over_script, sizeof(over_script),
             "#!/bin/sh\n"
             "echo \"$2\" >> '%s'\n"
             "printf 'OK 7 100 50 40 4096\\n'\n",
             logpath);
    write_exec_script(helper, over_script);
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts_over);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx2 = test_ctx_create(&cfg);
    CHECK(ctx2 != NULL);
    if (ctx2) {
        collectors_ctx_set_paths(ctx2, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx2, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx2, 100.0, &snap, err, sizeof(err)) == 1);
        CHECK(snap.disk_usage_count == 1);
        CHECK(find_mount(&snap, "/") != NULL);
        CHECK(count_file_lines(logpath) == 1);
        char logtext[2048];
        CHECK(read_text_file_test(logpath, logtext, sizeof(logtext)) >= 0);
        CHECK(strstr(logtext, "aaaa") == NULL);
        collectors_ctx_destroy(ctx2);
        usleep(20000);
    }

    /* Magic mismatch: /proc recorded as ext4; real helper must reject it and
     * publish a stale/unavailable entry instead of procfs capacity. */
    char mounts_mismatch[1024];
    snprintf(mounts_mismatch, sizeof(mounts_mismatch),
             "%.900s/mounts_mismatch.txt", root);
    write_text_file(mounts_mismatch, "none /proc ext4 rw 0 0\n");
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s",
             mounts_mismatch);
    collectors_ctx_t *ctx3 = test_ctx_create(&cfg);
    CHECK(ctx3 != NULL);
    if (ctx3) {
        collectors_ctx_set_paths(ctx3, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx3, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx3, 100.0, &snap, err, sizeof(err)) == 1);
        CHECK(snap.disk_usage_count == 1);
        if (snap.disk_usage_count == 1) {
            CHECK(strcmp(snap.disk_usages[0].mount_key, "/proc") == 0);
            CHECK(snap.disk_usages[0].stale == 1);
            CHECK(isnan(snap.disk_usages[0].total_bytes));
            CHECK(isnan(snap.disk_usages[0].use_pct));
        }
        collectors_ctx_destroy(ctx3);
        usleep(20000);
    }

    /* One hung mount must not block publication of healthy mounts; after
     * timeout the bad entry becomes stale while the healthy one stays fresh. */
    char mounts_two[1024], indep_script[2048];
    snprintf(mounts_two, sizeof(mounts_two), "%.900s/mounts_two.txt", root);
    write_text_file(mounts_two,
                    "/dev/vda2 / ext4 rw 0 0\n"
                    "/dev/vdb2 /mnt/ok ext4 rw 0 0\n");
    snprintf(indep_script, sizeof(indep_script),
             "#!/bin/sh\n"
             "case \"$2\" in\n"
             "  /) exec sleep 30 ;;\n"
             "  *) printf 'OK 222 2000 500 500 4096\\n' ;;\n"
             "esac\n");
    write_exec_script(helper, indep_script);
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts_two);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx4 = test_ctx_create(&cfg);
    CHECK(ctx4 != NULL);
    if (ctx4) {
        collectors_ctx_set_paths(ctx4, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx4, 100.0, &snap, err, sizeof(err)) == 0);
        int healthy = 0;
        for (int i = 0; i < 100; i++) {
            usleep(5000);
            CHECK(test_collect_at(ctx4, 100.1, &snap, err, sizeof(err)) == 0);
            const metrics_disk_usage_t *ok = find_mount(&snap, "/mnt/ok");
            if (ok && !ok->stale && isfinite(ok->use_pct)) {
                healthy = 1;
                break;
            }
        }
        CHECK(healthy == 1);
        const metrics_disk_usage_t *ok = find_mount(&snap, "/mnt/ok");
        CHECK(ok != NULL && ok->stale == 0 &&
              near(ok->total_bytes, 2000.0 * 4096.0));
        int stale_seen = 0;
        for (int i = 0; i < 150; i++) {
            usleep(10000);
            CHECK(test_collect_at(ctx4, 100.2, &snap, err, sizeof(err)) == 0);
            const metrics_disk_usage_t *bad = find_mount(&snap, "/");
            ok = find_mount(&snap, "/mnt/ok");
            if (bad && bad->stale && ok && !ok->stale &&
                isfinite(ok->use_pct)) {
                stale_seen = 1;
                break;
            }
        }
        CHECK(stale_seen == 1);
        collectors_ctx_destroy(ctx4);
        usleep(30000);
    }
    remove_tree(root);
}

static void test_collectors_mount_probe_slots(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char mounts_one[1024], helper[1024], logpath[1024], script[2048];
    snprintf(mounts_one, sizeof(mounts_one), "%.900s/mounts_one.txt", root);
    snprintf(helper, sizeof(helper), "%.900s/slow_helper.sh", root);
    snprintf(logpath, sizeof(logpath), "%.900s/slow.log", root);
    write_text_file(mounts_one, "/dev/vda2 / ext4 rw 0 0\n");
    /* Ignores SIGTERM so reset/'r' must keep the occupied slot and not spawn
     * a second helper until timeout SIGKILL reaps the first one. */
    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "echo \"$2\" >> '%s'\n"
             "trap '' TERM\n"
             "while :; do :; done\n",
             logpath);
    write_exec_script(helper, script);
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 10;
    cfg.disk_usage_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts_one);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    for (int i = 0; i < 100 && count_file_lines(logpath) == 0; i++) {
        usleep(2000);
    }
    CHECK(count_file_lines(logpath) == 1);
    /* Next due while helper still running (before timeout) must not spawn a
     * second helper for the same mount. */
    CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
    usleep(30000);
    CHECK(count_file_lines(logpath) == 1);
    double t0 = test_mono_s();
    collectors_ctx_reset(ctx);
    CHECK(test_mono_s() - t0 < 0.05);
    /* Reset sent SIGTERM only and did not wait; helper ignores TERM, so the
     * slot stays occupied and another due cycle still spawns nothing new. */
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    usleep(30000);
    CHECK(count_file_lines(logpath) == 1);
    /* Wait past the probe timeout: SIGKILL + nonblocking reap kills the
     * TERM-ignoring helper; the occupied slot still did not spawn a second
     * helper before the next due tick. */
    usleep(600000);
    CHECK(test_collect_at(ctx, 102.5, &snap, err, sizeof(err)) == 0);
    CHECK(count_file_lines(logpath) == 1);
    const metrics_disk_usage_t *u = find_mount(&snap, "/");
    CHECK(u != NULL && u->stale == 1);
    usleep(30000);
    /* After the reaped slot becomes free, a later due tick may retry. */
    for (int i = 0; i < 100 && count_file_lines(logpath) < 2; i++) {
        CHECK(test_collect_at(ctx, 104.0 + (double)i, &snap, err,
                              sizeof(err)) == 0);
        usleep(5000);
    }
    CHECK(count_file_lines(logpath) == 2);
    t0 = test_mono_s();
    collectors_ctx_destroy(ctx);
    CHECK(test_mono_s() - t0 < 0.05);
    usleep(30000);
    remove_tree(root);
}

static void test_collectors_mount_helper_shorter_response(void) {
    char *bad_args[] = {"mtrtool", "--mount-probe-helper",
                        "/no/such/mtrtool/mount", "ext4", "none", NULL};
    CHECK(collectors_mount_probe_helper_main(5, bad_args) != 0);
    char *short_args[] = {"mtrtool", "--mount-probe-helper", NULL};
    CHECK(collectors_mount_probe_helper_main(2, short_args) != 0);
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char mounts[1024], helper[1024], script[4096], countpath[1024];
    snprintf(mounts, sizeof(mounts), "%.900s/mounts.txt", root);
    snprintf(helper, sizeof(helper), "%.900s/shorter.sh", root);
    snprintf(countpath, sizeof(countpath), "%.900s/count", root);
    write_text_file(mounts, "/dev/vda2 / ext4 rw 0 0\n");
    snprintf(script, sizeof(script),
             "#!/bin/sh\n"
             "c='%s'\n"
             "echo x >> \"$c\"\n"
             "n=$(wc -l < \"$c\")\n"
             "if [ \"$n\" -eq 1 ]; then "
             "printf 'OK 111 1000 600 500 4096\\n'; "
             "else printf 'OK 222 900 500 400 4096\\n'; fi\n",
             countpath);
    write_exec_script(helper, script);
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 10;
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx, 100.0, &snap, err, sizeof(err)) == 1);
        const metrics_disk_usage_t *u = find_mount(&snap, "/");
        CHECK(u != NULL && u->stale == 0);
        if (u) {
            CHECK(strcmp(u->device, "/dev/vda2") == 0);
            CHECK(near(u->total_bytes, 1000.0 * 4096.0));
            CHECK(near(u->used_bytes, 400.0 * 4096.0));
            CHECK(near(u->use_pct, 400.0 / 900.0 * 100.0));
            CHECK(u->updated == 1 && near(u->timestamp, 100.0));
        }
        CHECK(test_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx, 105.0, &snap, err, sizeof(err)) == 1);
        u = find_mount(&snap, "/");
        CHECK(u != NULL && u->stale == 0);
        if (u) {
            CHECK(strcmp(u->device, "/dev/vda2") == 0);
            CHECK(near(u->total_bytes, 900.0 * 4096.0));
            CHECK(near(u->used_bytes, 400.0 * 4096.0));
            CHECK(near(u->avail_bytes, 400.0 * 4096.0));
            CHECK(near(u->use_pct, 50.0));
            CHECK(u->updated == 1 && near(u->timestamp, 105.0));
        }
        CHECK(count_file_lines(countpath) == 2);
        collectors_ctx_destroy(ctx);
        usleep(20000);
    }
    remove_tree(root);
}

static void test_collectors_mount_identity_change(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char mounts[1024], helper[1024];
    snprintf(mounts, sizeof(mounts), "%.900s/mounts.txt", root);
    snprintf(helper, sizeof(helper), "%.900s/delayed.sh", root);
    write_text_file(mounts, "/dev/vda2 / ext4 rw 0 0\n");
    write_exec_script(helper,
                      "#!/bin/sh\nsleep 0.12\n"
                      "printf 'OK 333 800 400 400 4096\\n'\n");
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 10;
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx, 200.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx, 200.0, &snap, err, sizeof(err)) == 1);
        const metrics_disk_usage_t *u = find_mount(&snap, "/");
        CHECK(u != NULL && u->stale == 0 &&
              near(u->total_bytes, 800.0 * 4096.0));
        write_text_file(mounts, "/dev/vdb2 / xfs rw 0 0\n");
        CHECK(test_collect_at(ctx, 205.0, &snap, err, sizeof(err)) == 0);
        u = find_mount(&snap, "/");
        CHECK(u != NULL);
        if (u) {
            CHECK(u->stale == 1);
            CHECK(strcmp(u->device, "/dev/vdb2") == 0);
            CHECK(strcmp(u->fstype, "xfs") == 0);
            CHECK(isnan(u->total_bytes) && isnan(u->use_pct));
            CHECK(u->updated == 1 && near(u->timestamp, 205.0));
        }
        CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) != 0);
        int fresh = 0;
        for (int i = 0; i < 150; i++) {
            usleep(5000);
            CHECK(test_collect_at(ctx, 205.2, &snap, err, sizeof(err)) == 0);
            u = find_mount(&snap, "/");
            if (u && !u->stale && isfinite(u->total_bytes)) {
                fresh = 1;
                break;
            }
        }
        CHECK(fresh == 1);
        u = find_mount(&snap, "/");
        CHECK(u != NULL && u->stale == 0);
        if (u) {
            CHECK(strcmp(u->device, "/dev/vdb2") == 0);
            CHECK(strcmp(u->fstype, "xfs") == 0);
            CHECK(near(u->total_bytes, 800.0 * 4096.0));
            CHECK(u->updated == 1 && near(u->timestamp, 205.2));
        }
        collectors_ctx_destroy(ctx);
        usleep(30000);
    }
    remove_tree(root);
}

static void test_collectors_mount_aliases_dedup(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char mounts[1024], helper[1024], content[4096];
    snprintf(mounts, sizeof(mounts), "%.900s/mounts_alias.txt", root);
    snprintf(helper, sizeof(helper), "%.900s/alias.sh", root);
    size_t pos = 0;
    for (int i = 0; i < 20; i++) {
        int n = snprintf(content + pos, sizeof(content) - pos,
                         "/dev/vda2 /mnt/a%02d ext4 rw 0 0\n", i);
        if (n < 0 || (size_t)n >= sizeof(content) - pos) break;
        pos += (size_t)n;
    }
    snprintf(content + pos, sizeof(content) - pos,
             "/dev/vdb2 /data xfs rw 0 0\n");
    write_text_file(mounts, content);
    write_exec_script(helper,
                      "#!/bin/sh\n"
                      "case \"$2\" in\n"
                      "  /data) printf 'OK 999 2000 1000 1000 4096\\n' ;;\n"
                      "  *) printf 'OK 555 5000 2500 2500 4096\\n' ;;\n"
                      "esac\n");
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 10;
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx, 300.0, &snap, err, sizeof(err)) == 0);
        int ready = 0;
        for (int i = 0; i < 200; i++) {
            usleep(5000);
            CHECK(test_collect_at(ctx, 300.2, &snap, err, sizeof(err)) == 0);
            const metrics_disk_usage_t *a00 = find_mount(&snap, "/mnt/a00");
            const metrics_disk_usage_t *data = find_mount(&snap, "/data");
            if (a00 && !a00->stale && isfinite(a00->total_bytes) && data &&
                !data->stale && isfinite(data->total_bytes)) {
                ready = 1;
                break;
            }
        }
        CHECK(ready == 1);
        CHECK(snap.disk_usage_count == 2);
        const metrics_disk_usage_t *a00 = find_mount(&snap, "/mnt/a00");
        const metrics_disk_usage_t *data = find_mount(&snap, "/data");
        CHECK(a00 != NULL && data != NULL);
        if (a00) CHECK(near(a00->total_bytes, 5000.0 * 4096.0));
        if (data) CHECK(near(data->total_bytes, 2000.0 * 4096.0));
        CHECK(find_mount(&snap, "/mnt/a15") == NULL);
        collectors_ctx_destroy(ctx);
        usleep(30000);
    }
    remove_tree(root);
}

static void test_collectors_disk_usage(void) {
    /* Fixed-count formula test (no dependency on live filesystem state). */
    double total = 0.0, used = 0.0, avail = 0.0, pct = 0.0;
    collectors_disk_usage_math(1000, 600, 500, 4096, &total, &used, &avail,
                               &pct);
    CHECK(near(total, 1000.0 * 4096.0));
    CHECK(near(used, 400.0 * 4096.0));
    CHECK(near(avail, 500.0 * 4096.0));
    double denom = used + avail;
    CHECK(near(pct, used / denom * 100.0));
    CHECK(near(pct, 400.0 / 900.0 * 100.0)); /* df-style used/(used+bavail) */
    collectors_disk_usage_math(100, 100, 0, 4096, &total, &used, &avail, &pct);
    CHECK(near(total, 100.0 * 4096.0));
    CHECK(near(used, 0.0));
    CHECK(isnan(pct));

    config_t cfg;
    config_set_defaults(&cfg);
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    set_ok_probe_helper(&paths);
    fixture_path_into("mounts.txt", paths.proc_mounts, sizeof(paths.proc_mounts));

    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(wait_disk_usage_update(ctx, 100.0, &snap, err, sizeof(err)) == 1);
    CHECK(snap.disk_usage_count == 1);
    if (snap.disk_usage_count == 1) {
        const metrics_disk_usage_t *u = &snap.disk_usages[0];
        CHECK(strcmp(u->mount, "/") == 0);
        CHECK(strcmp(u->mount_key, "/") == 0);
        CHECK(strcmp(u->device, "/dev/vda2") == 0);
        CHECK(strcmp(u->fstype, "ext4") == 0);
        /* Deterministic injected helper reply, independent of host root fs. */
        CHECK(u->stale == 0);
        CHECK(near(u->total_bytes, 1000000.0 * 4096.0));
        CHECK(near(u->used_bytes, 400000.0 * 4096.0));
        CHECK(near(u->avail_bytes, 400000.0 * 4096.0));
        CHECK(near(u->use_pct, 50.0));
        CHECK(u->updated == 1);
        CHECK(near(u->timestamp, 100.0));
    }
    /* Disk usage is cached until disk_usage_seconds elapses. */
    CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_usage_count == 1);
    collectors_ctx_destroy(ctx);
}

static void test_collectors_mount_filter(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    set_ok_probe_helper(&paths);
    fixture_path_into("mounts_remote.txt", paths.proc_mounts,
                      sizeof(paths.proc_mounts));
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(wait_disk_usage_update(ctx, 100.0, &snap, err, sizeof(err)) == 1);
    /* nfs entry first used "/" as mountpoint; it must be skipped before
     * stat(), leaving the local ext4 "/" entry. */
    CHECK(snap.disk_usage_count == 1);
    if (snap.disk_usage_count == 1) {
        CHECK(strcmp(snap.disk_usages[0].mount, "/") == 0);
        CHECK(strcmp(snap.disk_usages[0].fstype, "ext4") == 0);
        CHECK(strcmp(snap.disk_usages[0].device, "/dev/vda2") == 0);
    }
    collectors_ctx_destroy(ctx);
}

static const metrics_service_t *find_service(const metrics_snapshot_t *snap,
                                             const char *name) {
    for (size_t i = 0; i < snap->service_count; i++) {
        if (strcmp(snap->services[i].name, name) == 0) return &snap->services[i];
    }
    return NULL;
}

typedef struct {
    size_t count;
    char want_path[4096];
    int found_want;
    uint64_t found_hash;
    unsigned int found_tasks;
    unsigned int found_pid;
    double found_cpu;
    double found_input;
} svc_iter_test_t;

static int svc_iter_test_cb(const collectors_service_sample_t *sample,
                            const char *path, void *user) {
    svc_iter_test_t *it = (svc_iter_test_t *)user;
    it->count++;
    if (it->want_path[0] != '\0' && strcmp(path, it->want_path) == 0) {
        it->found_want = 1;
        it->found_hash = sample->svc.path_hash;
        it->found_tasks = sample->svc.tasks;
        it->found_pid = sample->svc.pid;
        it->found_cpu = sample->svc.cpu_pct;
        it->found_input = sample->svc.input_bps;
    }
    return 0;
}

static void write_cgroup_files(const char *root, const char *rel,
                               const char *pids, const char *mem,
                               const char *usage_usec, const char *io_stat) {
    char path[4096];
    if (pids) {
        snprintf(path, sizeof(path), "%.700s/%.3300s/pids.current", root, rel);
        write_nested_file(path, pids);
    }
    if (mem) {
        snprintf(path, sizeof(path), "%.700s/%.3300s/memory.current", root, rel);
        write_nested_file(path, mem);
    }
    if (usage_usec) {
        snprintf(path, sizeof(path), "%.700s/%.3300s/cpu.stat", root, rel);
        write_nested_file(path, usage_usec);
    }
    if (io_stat) {
        snprintf(path, sizeof(path), "%.700s/%.3300s/io.stat", root, rel);
        write_nested_file(path, io_stat);
    }
}

static void write_cgroup_procs(const char *root, const char *rel,
                               const char *procs) {
    char path[4096];
    if (!procs) return;
    snprintf(path, sizeof(path), "%.700s/%.3300s/cgroup.procs", root, rel);
    write_nested_file(path, procs);
}

static int recreate_cgroup_with_new_inode(const char *root, const char *rel,
                                          const char *pids, const char *mem,
                                          const char *usage,
                                          const char *io_stat) {
    char path[1024];
    snprintf(path, sizeof(path), "%.700s/%.300s", root, rel);
    struct stat oldst;
    if (lstat(path, &oldst) != 0) return -1;
    remove_tree(path);
    for (int attempt = 0; attempt < 8; attempt++) {
        char filler[1024];
        snprintf(filler, sizeof(filler), "%.700s/system.slice/filler%d.service",
                 root, attempt);
        if (mkdir(filler, 0755) != 0 && errno != EEXIST) return -1;
        write_cgroup_files(root, rel, pids, mem, usage, io_stat);
        struct stat newst;
        int changed = (lstat(path, &newst) == 0 &&
                       (newst.st_ino != oldst.st_ino ||
                        newst.st_dev != oldst.st_dev));
        rmdir(filler);
        if (changed) return 0;
        remove_tree(path);
    }
    return -1;
}

static void test_collectors_services(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;

    const char *docker_rel =
        "system.slice/docker-5685cce13ad0537840bf414bf0e8c1dfc6168d58192c9732f8a22b67a14b2443.scope";
    const char *serve_rel = "system.slice/orca-serve.service";
    const char *mihomo_rel =
        "user.slice/user-1000.slice/user@1000.service/app.slice/mihomo.service";
    const char *daemon_rel =
        "user.slice/user-1000.slice/user@1000.service/app.slice/orca-daemon.scope";
    const char *empty_rel = "system.slice/empty.service";
    const char *emptyio_rel = "system.slice/emptyio.service";
    const char *malformed_rel = "system.slice/malformed.service";

    write_cgroup_files(root, serve_rel, "4\n", "104857600\n",
                       "usage_usec 1000000\nuser_usec 500000\n",
                       "8:0 rbytes=1000 wbytes=2000 rios=1 wios=2\n");
    write_cgroup_files(root, docker_rel, "2\n", "52428800\n",
                       "usage_usec 500000\n",
                       "8:0 rbytes=0 wbytes=500\n");
    write_cgroup_files(root, mihomo_rel, "9\n", "20971520\n",
                       "usage_usec 200000\n",
                       "8:0 rbytes=100 wbytes=200\n");
    write_cgroup_files(root, daemon_rel, "3\n", "1000\n",
                       "usage_usec 100000\n",
                       "8:0 rbytes=10 wbytes=20\n");
    write_cgroup_files(root, empty_rel, "1\n", "1048576\n", NULL, NULL);
    write_cgroup_files(root, emptyio_rel, "2\n", "2048\n",
                       "usage_usec 100000\n", "");
    write_cgroup_files(root, malformed_rel, "1\n", "1024\n",
                       "usage_usec -1\n", "8:0 rbytes=-5 wbytes=10\n");
    write_cgroup_files(root, "system.slice/inter.slice", "99\n", NULL,
                       "usage_usec 100\n", NULL);
    write_cgroup_files(root, "system.slice/ssh.socket", "3\n", NULL, NULL, NULL);
    write_cgroup_files(root, "system.slice/zero.service", "0\n", NULL, NULL, NULL);
    write_cgroup_files(root, "system.slice/init.scope", "1\n", NULL, NULL, NULL);
    write_cgroup_files(root, "YunJing", "5\n", NULL, "usage_usec 100\n", NULL);
    write_cgroup_procs(root, serve_rel, "1111\n4321\n2222\n");
    write_cgroup_procs(root, docker_rel, "5555\n");

    config_t cfg;
    config_set_defaults(&cfg);
    cfg.services_seconds = 2;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);

    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];

    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count == 7);
    const metrics_service_t *s = find_service(&snap, "orca-serve.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(s->tasks == 4);
        CHECK(s->pid == 1111);
        CHECK(near(s->memory_bytes, 104857600.0));
        CHECK(isnan(s->cpu_pct));
        CHECK(isnan(s->input_bps));
        CHECK(isnan(s->output_bps));
    }
    const metrics_service_t *d = find_service(&snap, "docker:5685cce13ad0");
    CHECK(d != NULL);
    if (d) {
        CHECK(d->tasks == 2);
        CHECK(d->pid == 5555);
        CHECK(near(d->memory_bytes, 52428800.0));
        CHECK(isnan(d->cpu_pct));
        CHECK(isnan(d->input_bps));
        CHECK(isnan(d->output_bps));
    }
    const metrics_service_t *e = find_service(&snap, "empty.service");
    CHECK(e != NULL);
    if (e) {
        CHECK(e->tasks == 1);
        CHECK(e->pid == 0);
        CHECK(near(e->memory_bytes, 1048576.0));
        CHECK(isnan(e->cpu_pct));
        CHECK(isnan(e->input_bps));
        CHECK(isnan(e->output_bps));
    }
    const metrics_service_t *eio = find_service(&snap, "emptyio.service");
    CHECK(eio != NULL);
    if (eio) {
        CHECK(eio->tasks == 2);
        CHECK(near(eio->memory_bytes, 2048.0));
        CHECK(isnan(eio->cpu_pct));
        CHECK(isnan(eio->input_bps));
        CHECK(isnan(eio->output_bps));
    }
    const metrics_service_t *bad = find_service(&snap, "malformed.service");
    CHECK(bad != NULL);
    if (bad) {
        CHECK(bad->tasks == 1);
        CHECK(near(bad->memory_bytes, 1024.0));
        CHECK(isnan(bad->cpu_pct));
        CHECK(isnan(bad->input_bps));
        CHECK(isnan(bad->output_bps));
    }
    CHECK(find_service(&snap, "mihomo.service") != NULL);
    CHECK(find_service(&snap, "orca-daemon.scope") != NULL);
    CHECK(find_service(&snap, "inter.slice") == NULL);
    CHECK(find_service(&snap, "ssh.socket") == NULL);
    CHECK(find_service(&snap, "zero.service") == NULL);
    CHECK(find_service(&snap, "init.scope") == NULL);
    CHECK(find_service(&snap, "YunJing") == NULL);

    /* Second sample: deltas over 2 s, one new cgroup, one disappeared. */
    write_cgroup_files(root, serve_rel, "4\n", "104857600\n",
                       "usage_usec 3000000\n",
                       "8:0 rbytes=5000 wbytes=10000\n");
    write_cgroup_files(root, docker_rel, "2\n", "52428800\n",
                       "usage_usec 1500000\n",
                       "8:0 rbytes=2000 wbytes=2500\n");
    write_cgroup_files(root, mihomo_rel, "9\n", "20971520\n",
                       "usage_usec 600000\n",
                       "8:0 rbytes=500 wbytes=700\n");
    write_cgroup_files(root, daemon_rel, "0\n", "1000\n",
                       "usage_usec 100000\n",
                       "8:0 rbytes=10 wbytes=20\n");
    write_cgroup_files(root, emptyio_rel, NULL, NULL,
                       "usage_usec 300000\n", NULL);
    write_cgroup_files(root, "system.slice/new.service", "7\n", "4096\n",
                       "usage_usec 999999\n",
                       "8:0 rbytes=1234 wbytes=5678\n");

    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count == 7);
    s = find_service(&snap, "orca-serve.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(near(s->cpu_pct, 100.0));
        CHECK(near(s->input_bps, 2000.0));
        CHECK(near(s->output_bps, 4000.0));
    }
    d = find_service(&snap, "docker:5685cce13ad0");
    CHECK(d != NULL);
    if (d) {
        CHECK(near(d->cpu_pct, 50.0));
        CHECK(near(d->input_bps, 1000.0));
        CHECK(near(d->output_bps, 1000.0));
    }
    const metrics_service_t *m = find_service(&snap, "mihomo.service");
    CHECK(m != NULL);
    if (m) {
        CHECK(near(m->cpu_pct, 20.0));
        CHECK(near(m->input_bps, 200.0));
        CHECK(near(m->output_bps, 250.0));
    }
    const metrics_service_t *nw = find_service(&snap, "new.service");
    CHECK(nw != NULL);
    if (nw) {
        CHECK(nw->tasks == 7);
        CHECK(near(nw->memory_bytes, 4096.0));
        CHECK(isnan(nw->cpu_pct));
        CHECK(isnan(nw->input_bps));
        CHECK(isnan(nw->output_bps));
    }
    CHECK(find_service(&snap, "orca-daemon.scope") == NULL);
    e = find_service(&snap, "empty.service");
    CHECK(e != NULL);
    if (e) {
        CHECK(isnan(e->cpu_pct));
        CHECK(isnan(e->input_bps));
    }
    /* Readable empty io.stat is valid zero traffic after the baseline. */
    eio = find_service(&snap, "emptyio.service");
    CHECK(eio != NULL);
    if (eio) {
        CHECK(near(eio->cpu_pct, 10.0));
        CHECK(near(eio->input_bps, 0.0));
        CHECK(near(eio->output_bps, 0.0));
    }
    /* Malformed files stay unavailable and never produce wrapped spikes. */
    bad = find_service(&snap, "malformed.service");
    CHECK(bad != NULL);
    if (bad) {
        CHECK(isnan(bad->cpu_pct));
        CHECK(isnan(bad->input_bps));
        CHECK(isnan(bad->output_bps));
    }

    /* Missing io.stat field: only that direction is unavailable. */
    write_cgroup_files(root, "system.slice/new.service", NULL, NULL, NULL,
                       "8:0 rbytes=2000\n");
    CHECK(test_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    nw = find_service(&snap, "new.service");
    CHECK(nw != NULL);
    if (nw) {
        CHECK(near(nw->input_bps, 383.0));
        CHECK(isnan(nw->output_bps));
    }

    /* Rollback: discard and rebuild baseline for that cgroup. */
    write_cgroup_files(root, serve_rel, NULL, NULL, "usage_usec 100000\n",
                       "8:0 rbytes=10 wbytes=20\n");
    CHECK(test_collect_at(ctx, 106.0, &snap, err, sizeof(err)) == 0);
    s = find_service(&snap, "orca-serve.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(isnan(s->cpu_pct));
        CHECK(isnan(s->input_bps));
        CHECK(isnan(s->output_bps));
    }
    write_cgroup_files(root, serve_rel, NULL, NULL, "usage_usec 1100000\n",
                       "8:0 rbytes=510 wbytes=520\n");
    CHECK(test_collect_at(ctx, 108.0, &snap, err, sizeof(err)) == 0);
    s = find_service(&snap, "orca-serve.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(near(s->cpu_pct, 50.0));
        CHECK(near(s->input_bps, 250.0));
        CHECK(near(s->output_bps, 250.0));
    }

    /* Cgroup deleted and recreated at the same path: identity change resets
     * baselines, so the first sample is unavailable (no pseudo rate). */
    int recreated = recreate_cgroup_with_new_inode(
        root, serve_rel, "4\n", "2048\n", "usage_usec 10000000\n",
        "8:0 rbytes=10000 wbytes=20000\n");
    CHECK(recreated == 0);
    CHECK(test_collect_at(ctx, 110.0, &snap, err, sizeof(err)) == 0);
    s = find_service(&snap, "orca-serve.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(s->tasks == 4);
        CHECK(near(s->memory_bytes, 2048.0));
        CHECK(isnan(s->cpu_pct));
        CHECK(isnan(s->input_bps));
        CHECK(isnan(s->output_bps));
    }
    write_cgroup_files(root, serve_rel, NULL, NULL, "usage_usec 11000000\n",
                       "8:0 rbytes=10500 wbytes=21000\n");
    CHECK(test_collect_at(ctx, 112.0, &snap, err, sizeof(err)) == 0);
    s = find_service(&snap, "orca-serve.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(near(s->cpu_pct, 50.0));
        CHECK(near(s->input_bps, 250.0));
        CHECK(near(s->output_bps, 500.0));
    }

    /* Nested cgroup relative path longer than 2047 bytes is still traversed
     * via openat and tracked by its full-path hash (no path_join truncation). */
    char deep_rel[4096];
    int pos = snprintf(deep_rel, sizeof(deep_rel), "system.slice");
    for (int i = 0; i < 14 && pos > 0 &&
                    (size_t)pos + 154 < sizeof(deep_rel);
         i++) {
        deep_rel[pos++] = '/';
        for (int k = 0; k < 150; k++) deep_rel[pos++] = 'a';
    }
    snprintf(deep_rel + pos, sizeof(deep_rel) - (size_t)pos, "/deep.service");
    CHECK(strlen(deep_rel) > 2047);
    write_cgroup_files(root, deep_rel, "2\n", "4096\n",
                       "usage_usec 1000000\n",
                       "8:0 rbytes=100 wbytes=200\n");
    CHECK(test_collect_at(ctx, 114.0, &snap, err, sizeof(err)) == 0);
    const metrics_service_t *deep = find_service(&snap, "deep.service");
    CHECK(deep != NULL);
    if (deep) {
        CHECK(deep->tasks == 2);
        CHECK(isnan(deep->cpu_pct));
        CHECK(isnan(deep->input_bps));
    }
    write_cgroup_files(root, deep_rel, NULL, NULL, "usage_usec 3000000\n",
                       "8:0 rbytes=1100 wbytes=2200\n");
    CHECK(test_collect_at(ctx, 116.0, &snap, err, sizeof(err)) == 0);
    deep = find_service(&snap, "deep.service");
    CHECK(deep != NULL);
    if (deep) {
        CHECK(near(deep->cpu_pct, 100.0));
        CHECK(near(deep->input_bps, 500.0));
        CHECK(near(deep->output_bps, 1000.0));
    }
    /* Full path/identity API: no truncation, truncation rejected, iterator
       exposes the same full path/hash/latest values for persistence. */
    if (deep) {
        char pathbuf[4096];
        CHECK(collectors_ctx_service_path(ctx, deep->path_hash, pathbuf,
                                          sizeof(pathbuf)) == 0);
        CHECK(strcmp(pathbuf, deep_rel) == 0);
        char small[256];
        CHECK(collectors_ctx_service_path(ctx, deep->path_hash, small,
                                          sizeof(small)) == -1);
        svc_iter_test_t sit;
        memset(&sit, 0, sizeof(sit));
        memcpy(sit.want_path, deep_rel, strlen(deep_rel) + 1);
        CHECK(collectors_ctx_for_each_service(ctx, svc_iter_test_cb, &sit) ==
              MTRTOOL_OK);
        CHECK(sit.found_want == 1);
        CHECK(sit.found_hash == deep->path_hash);
        CHECK(sit.found_tasks == 2);
        CHECK(near(sit.found_cpu, 100.0));
        CHECK(near(sit.found_input, 500.0));
        CHECK(sit.count >= 1);
    }
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_services_many(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    const int count = 140;
    char rel[128];
    for (int i = 0; i < count; i++) {
        snprintf(rel, sizeof(rel), "system.slice/svc%03d.service", i);
        write_cgroup_files(root, rel, "1\n", "1024\n",
                           "usage_usec 100000\n", "8:0 rbytes=10 wbytes=20\n");
    }
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.services_seconds = 2;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count == (size_t)count);
    /* Only the last-scanned service becomes busy on the second sample. */
    write_cgroup_files(root, "system.slice/svc139.service", NULL, NULL,
                       "usage_usec 300000\n", NULL);
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count == (size_t)count);
    const metrics_service_t *busy = find_service(&snap, "svc139.service");
    CHECK(busy != NULL);
    if (busy) CHECK(near(busy->cpu_pct, 10.0));
    CHECK(snap.service_count > 0 &&
          strcmp(snap.services[0].name, "svc139.service") == 0);
    CHECK(find_service(&snap, "svc000.service") != NULL);
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static size_t read_service_dir_order(const char *root, char names[][64],
                                      size_t max) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%.1000s/system.slice", root);
    DIR *dir = opendir(path);
    if (!dir) return 0;
    size_t count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && count < max) {
        if (ent->d_name[0] == '.') continue;
        if (!strstr(ent->d_name, ".service")) continue;
        snprintf(names[count], 64, "%.63s", ent->d_name);
        count++;
    }
    closedir(dir);
    return count;
}

static void test_collectors_services_beyond_512(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    const int count = 520;
    char rel[256];
    for (int i = 0; i < count; i++) {
        snprintf(rel, sizeof(rel), "system.slice/svc%03d.service", i);
        write_cgroup_files(root, rel, "1\n", "1024\n", NULL, NULL);
    }
    /* Pick the 513th entry in the actual readdir traversal order: the old
     * implementation truncated candidates at scan position 512, so choosing
     * by lexicographic name (e.g. svc519) was not guaranteed to catch it. */
    char names[520][64];
    size_t ordered = read_service_dir_order(root, names, count);
    CHECK(ordered == (size_t)count);
    char target[128] = "";
    if (ordered > 512) snprintf(target, sizeof(target), "%s", names[512]);
    CHECK(target[0] != '\0');
    if (target[0] != '\0') {
        snprintf(rel, sizeof(rel), "system.slice/%s", target);
        write_cgroup_files(root, rel, NULL, "2048\n",
                           "usage_usec 100000\n",
                           "8:0 rbytes=100 wbytes=200\n");
    }
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.services_seconds = 2;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count >= METRICS_SERVICE_TOP_K &&
          snap.service_count <= METRICS_MAX_SERVICES);
    if (target[0] != '\0') {
        snprintf(rel, sizeof(rel), "system.slice/%s", target);
        write_cgroup_files(root, rel, NULL, NULL, "usage_usec 300000\n", NULL);
    }
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count >= METRICS_SERVICE_TOP_K &&
          snap.service_count <= METRICS_MAX_SERVICES);
    const metrics_service_t *busy = find_service(&snap, target);
    CHECK(busy != NULL);
    if (busy) CHECK(near(busy->cpu_pct, 10.0));
    CHECK(snap.service_count > 0 &&
          strcmp(snap.services[0].name, target) == 0);
    /* Independent persistence iterator sees all active services, including
       those outside the top-K snapshot union. */
    svc_iter_test_t sit;
    memset(&sit, 0, sizeof(sit));
    snprintf(sit.want_path, sizeof(sit.want_path), "system.slice/%s", target);
    CHECK(collectors_ctx_for_each_service(ctx, svc_iter_test_cb, &sit) ==
          MTRTOOL_OK);
    CHECK(sit.count == (size_t)count);
    CHECK(sit.found_want == 1);
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_services_topk_union(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    const int count = 520;
    char rel[128];
    for (int i = 0; i < count; i++) {
        snprintf(rel, sizeof(rel), "system.slice/svc%03d.service", i);
        write_cgroup_files(root, rel, "1\n", "1024\n", NULL, NULL);
    }
    char names[520][64];
    size_t ordered = read_service_dir_order(root, names, count);
    CHECK(ordered == (size_t)count && ordered >= 515);
    if (ordered < 515) {
        remove_tree(root);
        return;
    }
    char cpu_name[64], mem_name[64], io_name[64];
    snprintf(cpu_name, sizeof(cpu_name), "%.63s", names[512]);
    snprintf(mem_name, sizeof(mem_name), "%.63s", names[513]);
    snprintf(io_name, sizeof(io_name), "%.63s", names[514]);
    snprintf(rel, sizeof(rel), "system.slice/%s", cpu_name);
    write_cgroup_files(root, rel, NULL, NULL, "usage_usec 100000\n",
                       "8:0 rbytes=1000000 wbytes=1000000\n");
    snprintf(rel, sizeof(rel), "system.slice/%s", mem_name);
    write_cgroup_files(root, rel, NULL, "1073741824\n",
                       "usage_usec 100000\n",
                       "8:0 rbytes=1000000 wbytes=1000000\n");
    snprintf(rel, sizeof(rel), "system.slice/%s", io_name);
    write_cgroup_files(root, rel, NULL, NULL, "usage_usec 100000\n",
                       "8:0 rbytes=1000000 wbytes=1000000\n");

    config_t cfg;
    config_set_defaults(&cfg);
    cfg.services_seconds = 2;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    /* Second sample: CPU-heavy gets +10% CPU, IO-heavy +1 MB/s each way,
     * memory-heavy stays 1 GiB at 0% CPU and 0 IO/s. All three are beyond
     * readdir position 512 and must be retained via the per-key top-K union. */
    snprintf(rel, sizeof(rel), "system.slice/%s", cpu_name);
    write_cgroup_files(root, rel, NULL, NULL, "usage_usec 300000\n", NULL);
    snprintf(rel, sizeof(rel), "system.slice/%s", io_name);
    write_cgroup_files(root, rel, NULL, NULL, NULL,
                       "8:0 rbytes=3000000 wbytes=3000000\n");
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    const metrics_service_t *c = find_service(&snap, cpu_name);
    const metrics_service_t *m = find_service(&snap, mem_name);
    const metrics_service_t *o = find_service(&snap, io_name);
    CHECK(c != NULL);
    CHECK(m != NULL);
    CHECK(o != NULL);
    if (c) CHECK(near(c->cpu_pct, 10.0));
    if (m) CHECK(near(m->memory_bytes, 1073741824.0));
    if (o) {
        CHECK(near(o->input_bps, 1000000.0));
        CHECK(near(o->output_bps, 1000000.0));
    }
    CHECK(snap.service_count >= METRICS_SERVICE_TOP_K &&
          snap.service_count <= METRICS_MAX_SERVICES);
    metrics_service_t *copy = (metrics_service_t *)malloc(
        snap.service_count * sizeof(metrics_service_t));
    CHECK(copy != NULL);
    if (copy) {
        memcpy(copy, snap.services,
               snap.service_count * sizeof(metrics_service_t));
        metrics_sort_services(copy, snap.service_count, METRICS_SORT_CPU);
        CHECK(strcmp(copy[0].name, cpu_name) == 0);
        memcpy(copy, snap.services,
               snap.service_count * sizeof(metrics_service_t));
        metrics_sort_services(copy, snap.service_count, METRICS_SORT_MEMORY);
        CHECK(strcmp(copy[0].name, mem_name) == 0);
        memcpy(copy, snap.services,
               snap.service_count * sizeof(metrics_service_t));
        metrics_sort_services(copy, snap.service_count, METRICS_SORT_IO);
        CHECK(strcmp(copy[0].name, io_name) == 0);
        free(copy);
    }
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_services_same_name_slices(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    const char *rel_a = "system.slice/sliceA/worker.service";
    const char *rel_b = "system.slice/sliceB/worker.service";
    write_cgroup_files(root, rel_a, "1\n", "1024\n",
                       "usage_usec 100000\n",
                       "8:0 rbytes=1000 wbytes=1000\n");
    write_cgroup_files(root, rel_b, "1\n", "1024\n",
                       "usage_usec 100000\n",
                       "8:0 rbytes=1000 wbytes=1000\n");
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 1;
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        int count0 = 0;
        for (size_t i = 0; i < snap.service_count; i++) {
            if (strcmp(snap.services[i].name, "worker.service") == 0) count0++;
        }
        CHECK(count0 == 2);
        write_cgroup_files(root, rel_a, NULL, NULL, "usage_usec 300000\n",
                           NULL);
        write_cgroup_files(root, rel_b, NULL, "1073741824\n", NULL, NULL);
        CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
        const metrics_service_t *high_cpu = NULL;
        const metrics_service_t *high_mem = NULL;
        int matches = 0;
        for (size_t i = 0; i < snap.service_count; i++) {
            const metrics_service_t *v = &snap.services[i];
            if (strcmp(v->name, "worker.service") != 0) continue;
            matches++;
            if (near(v->cpu_pct, 20.0) && near(v->memory_bytes, 1024.0)) {
                high_cpu = v;
            }
            if (near(v->cpu_pct, 0.0) &&
                near(v->memory_bytes, 1073741824.0)) {
                high_mem = v;
            }
        }
        CHECK(matches == 2);
        CHECK(high_cpu != NULL && high_mem != NULL);
        if (high_cpu && high_mem) {
            CHECK(high_cpu->path_hash != high_mem->path_hash);
            CHECK(strcmp(snap.services[0].name, "worker.service") == 0);
            CHECK(near(snap.services[0].cpu_pct, 20.0));
        }
        collectors_ctx_destroy(ctx);
    }
    remove_tree(root);
}

static void test_collectors_services_many_refresh(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    const int count = 700;
    char rel[128];
    for (int i = 0; i < count; i++) {
        snprintf(rel, sizeof(rel), "system.slice/svc%03d.service", i);
        write_cgroup_files(root, rel, "1\n", "1024\n", NULL, NULL);
    }
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 1;
    cfg.disk_usage_seconds = 10;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(snap.service_count >= METRICS_SERVICE_TOP_K &&
              snap.service_count <= METRICS_MAX_SERVICES);
        double t0 = test_mono_s();
        CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
        double d1 = test_mono_s() - t0;
        t0 = test_mono_s();
        CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
        double d2 = test_mono_s() - t0;
        CHECK(d1 < 1.5);
        CHECK(d2 < 1.5);
        CHECK(snap.service_count >= METRICS_SERVICE_TOP_K &&
              snap.service_count <= METRICS_MAX_SERVICES);
        collectors_ctx_destroy(ctx);
    }
    remove_tree(root);
}

static void build_large_io_stat(char *buf, size_t bufsz, size_t *len_out,
                                unsigned long long final_r,
                                unsigned long long final_w) {
    size_t pos = 0;
    int idx = 0;
    while (pos < 8191 - 64) {
        char line[128];
        int n = snprintf(line, sizeof(line), "8:%d rbytes=100 wbytes=200\n",
                         idx++);
        if (n <= 0 || (size_t)n >= sizeof(line)) break;
        if (pos + (size_t)n >= bufsz - 64) break;
        memcpy(buf + pos, line, (size_t)n);
        pos += (size_t)n;
    }
    /* Padding record line (trailing spaces are valid io.stat whitespace) makes
     * the first 8191 bytes end exactly at a record boundary. */
    char pad[128];
    int pn = snprintf(pad, sizeof(pad), "9:%d rbytes=100 wbytes=200", idx++);
    if (pn > 0 && (size_t)pn < sizeof(pad) && pos + (size_t)pn + 2 <= 8191) {
        memcpy(buf + pos, pad, (size_t)pn);
        pos += (size_t)pn;
        while (pos + 1 < 8191) buf[pos++] = ' ';
        buf[pos++] = '\n';
    }
    char tail[128];
    int tn = snprintf(tail, sizeof(tail),
                      "99:999 rbytes=%llu wbytes=%llu\n", final_r, final_w);
    if (tn > 0 && pos + (size_t)tn < bufsz) {
        memcpy(buf + pos, tail, (size_t)tn);
        pos += (size_t)tn;
    }
    buf[pos] = '\0';
    if (len_out) *len_out = pos;
}

static void test_collectors_services_io_stat_large(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    const char *rel = "system.slice/large-io.service";
    write_cgroup_files(root, rel, "1\n", "4096\n", "usage_usec 100000\n", NULL);
    char path[2048];
    snprintf(path, sizeof(path), "%.1500s/%.300s/io.stat", root, rel);
    char *content = (char *)malloc(12000);
    CHECK(content != NULL);
    if (!content) {
        remove_tree(root);
        return;
    }
    size_t len = 0;
    build_large_io_stat(content, 12000, &len, 1000, 2000);
    CHECK(len > 8191);
    CHECK(len > 8191 && content[8191 - 1] == '\n');
    write_nested_file(path, content);

    config_t cfg;
    config_set_defaults(&cfg);
    cfg.services_seconds = 2;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        free(content);
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    const metrics_service_t *s = find_service(&snap, "large-io.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(s->tasks == 1);
        CHECK(isnan(s->input_bps) && isnan(s->output_bps));
    }
    /* Full streamed file must include the record beyond 8191 bytes; delta of
     * that final record is 100/200 bytes over dt=2 s. */
    build_large_io_stat(content, 12000, &len, 1100, 2200);
    write_nested_file(path, content);
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    s = find_service(&snap, "large-io.service");
    CHECK(s != NULL);
    if (s) {
        CHECK(near(s->input_bps, 50.0));
        CHECK(near(s->output_bps, 100.0));
    }
    free(content);
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_gpu_absent(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.gpu_present == 0);
    CHECK(isnan(snap.gpu_util_pct));
    CHECK(isnan(snap.gpu_mem_used_mb));
    CHECK(isnan(snap.gpu_temp_c));
    CHECK(collectors_monotonic_now() > 0.0);
    collectors_ctx_destroy(ctx);
}

static void test_collectors_malformed(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    metrics_snapshot_t snap;
    char err[128];

    /* CPU: negative, overflow and unparseable tokens are rejected and clear
     * the baseline instead of wrapping to ULLONG_MAX. */
    collectors_paths_t paths;
    set_missing_paths(&paths);
    fixture_path_into("proc_stat_a.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));
    const char *bad_cpu_files[] = {
        "proc_stat_negative.txt", "proc_stat_overflow.txt",
        "proc_stat_malformed.txt"
    };
    double t = 101.0;
    for (size_t i = 0; i < 3; i++) {
        fixture_path_into(bad_cpu_files[i], paths.proc_stat,
                          sizeof(paths.proc_stat));
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, t, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.cpu_util_pct));
        t += 1.0;
    }
    fixture_path_into("proc_stat_a.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    CHECK(isnan(snap.cpu_util_pct));
    fixture_path_into("proc_stat_b.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(snap.cpu_util_pct, 100.0 * 150.0 / 450.0));
    collectors_ctx_destroy(ctx);

    /* Memory: negative MemTotal rejected (Swap still parsed independently). */
    config_set_defaults(&cfg);
    set_missing_paths(&paths);
    fixture_path_into("meminfo_negative.txt", paths.proc_meminfo,
                      sizeof(paths.proc_meminfo));
    ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.mem_used_mb));
        CHECK(isnan(snap.mem_util_pct));
        CHECK(near(snap.swap_util_pct, 75.0));
        collectors_ctx_destroy(ctx);
    }

    /* Network: a "-1" tx token drops that interface sample (no spike) while
     * other valid interfaces still produce rates. */
    config_set_defaults(&cfg);
    set_missing_paths(&paths);
    fixture_path_into("net_dev_a.txt", paths.proc_net_dev,
                      sizeof(paths.proc_net_dev));
    ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.net_public_tx_mbps));
        fixture_path_into("net_dev_negative.txt", paths.proc_net_dev,
                          sizeof(paths.proc_net_dev));
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.net_public_tx_mbps));
        CHECK(near(snap.net_internal_tx_mbps, 2.0));
        CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.net_public_tx_mbps));
        CHECK(near(snap.net_internal_tx_mbps, 0.0));
        fixture_path_into("net_dev_b.txt", paths.proc_net_dev,
                          sizeof(paths.proc_net_dev));
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 103.0, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.net_public_tx_mbps));
        CHECK(test_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
        CHECK(near(snap.net_public_tx_mbps, 0.0));
        collectors_ctx_destroy(ctx);
    }

    /* Disk IO: malformed line is ignored, then a fresh baseline is built. */
    config_set_defaults(&cfg);
    set_missing_paths(&paths);
    snprintf(paths.sys_block_root, sizeof(paths.sys_block_root),
             "tests/fixtures/sys_block");
    fixture_path_into("diskstats_negative.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(snap.disk_io_count == 0);
        CHECK(isnan(snap.disk_read_kbps));
        fixture_path_into("diskstats_a.txt", paths.proc_diskstats,
                          sizeof(paths.proc_diskstats));
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
        CHECK(snap.disk_io_count == 1);
        CHECK(isnan(snap.disk_read_kbps));
        fixture_path_into("diskstats_b.txt", paths.proc_diskstats,
                          sizeof(paths.proc_diskstats));
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
        CHECK(near(snap.disk_read_kbps, 1000.0));
        collectors_ctx_destroy(ctx);
    }
}

static void test_collectors_network_many(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char netpath[1024];
    snprintf(netpath, sizeof(netpath), "%.900s/net_dev_many.txt", root);
    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_net_dev, sizeof(paths.proc_net_dev), "%.500s", netpath);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    for (int pass = 0; pass < 2; pass++) {
        FILE *fp = fopen(netpath, "w");
        CHECK(fp != NULL);
        if (!fp) {
            collectors_ctx_destroy(ctx);
            remove_tree(root);
            return;
        }
        fputs("Inter-|   Receive |  Transmit\n", fp);
        fputs(" face |bytes |bytes\n", fp);
        for (int i = 0; i < 70; i++) {
            fprintf(fp, "dummy%03d: 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n", i);
        }
        unsigned long long eth_tx = pass == 0 ? 1000000ULL : 1500000ULL;
        unsigned long long ts_tx = pass == 0 ? 500000ULL : 750000ULL;
        fprintf(fp, "eth0: 100 10 0 0 0 0 0 0 %llu 10 0 0 0 0 0 0\n",
                eth_tx);
        fprintf(fp, "tailscale0: 100 10 0 0 0 0 0 0 %llu 10 0 0 0 0 0 0\n",
                ts_tx);
        fclose(fp);

        double now = pass == 0 ? 100.0 : 102.0;
        CHECK(test_collect_at(ctx, now, &snap, err, sizeof(err)) == 0);
        if (pass == 0) {
            CHECK(isnan(snap.net_public_tx_mbps));
            CHECK(isnan(snap.net_internal_tx_mbps));
        } else {
            CHECK(near(snap.net_public_tx_mbps, 2.0));
            CHECK(near(snap.net_internal_tx_mbps, 1.0));
        }
    }
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_disk_multi(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.sys_block_root, sizeof(paths.sys_block_root),
             "tests/fixtures/sys_block");
    fixture_path_into("diskstats_multi_a.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 2);
    CHECK(find_disk_io(&snap, "vda") != NULL);
    CHECK(find_disk_io(&snap, "vdb") != NULL);

    fixture_path_into("diskstats_multi_b.txt", paths.proc_diskstats,
                      sizeof(paths.proc_diskstats));
    collectors_ctx_set_paths(ctx, &paths);
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.disk_io_count == 2);
    const metrics_disk_io_t *vda = find_disk_io(&snap, "vda");
    const metrics_disk_io_t *vdb = find_disk_io(&snap, "vdb");
    CHECK(vda != NULL && vdb != NULL);
    if (vda) {
        CHECK(near(vda->read_kbps, 500.0));
        CHECK(near(vda->write_kbps, 250.0));
        CHECK(near(vda->await_ms, 35.0));
        CHECK(near(vda->svctm_ms, 30.0));
        CHECK(near(vda->busy_pct, 30.0));
    }
    if (vdb) {
        CHECK(near(vdb->read_kbps, 1000.0));
        CHECK(near(vdb->write_kbps, 500.0));
        CHECK(near(vdb->await_ms, 30.0));
        CHECK(near(vdb->svctm_ms, 40.0));
        CHECK(near(vdb->busy_pct, 80.0));
    }
    CHECK(near(snap.disk_read_kbps, 1500.0));
    CHECK(near(snap.disk_write_kbps, 750.0));
    CHECK(near(snap.io_await_ms, 1900.0 / 60.0));
    CHECK(near(snap.io_svctm_ms, 2200.0 / 60.0));
    /* Host-wide busy is the busiest disk's busy% (0..100), never the sum. */
    CHECK(near(snap.io_busy_pct, 80.0));
    CHECK(snap.io_busy_pct <= 100.0);
    collectors_ctx_destroy(ctx);
}

typedef struct {
    int count;
    int saw_sdt;
} disk_iter_check_t;

static int disk_iter_check_cb(const collectors_disk_sample_t *sample,
                              void *user) {
    disk_iter_check_t *c = (disk_iter_check_t *)user;
    c->count++;
    if (sample && strcmp(sample->disk.name, "sdt") == 0) c->saw_sdt = 1;
    return 0;
}

static void test_collectors_disk_many(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dpath[1024];
    snprintf(dpath, sizeof(dpath), "%.900s/diskstats_many.txt", root);
    const int disk_count = 20;

    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_diskstats, sizeof(paths.proc_diskstats), "%.500s", dpath);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    for (int pass = 0; pass < 2; pass++) {
        FILE *fp = fopen(dpath, "w");
        CHECK(fp != NULL);
        if (!fp) break;
        for (int i = 0; i < disk_count; i++) {
            char letter = (char)('a' + i);
            if (pass == 0) {
                fprintf(fp,
                        " 8 %d sd%c 100 0 1000 100 10 0 100 10 0 100 0 0 0 0 0 0 0\n",
                        i, letter);
            } else {
                unsigned long long msio = (i == disk_count - 1) ? 1100ULL : 200ULL;
                fprintf(fp,
                        " 8 %d sd%c 110 0 2000 200 20 0 200 200 0 %llu 0 0 0 0 0 0 0\n",
                        i, letter, msio);
            }
        }
        fclose(fp);
        double now = pass == 0 ? 100.0 : 101.0;
        CHECK(test_collect_at(ctx, now, &snap, err, sizeof(err)) == 0);
        if (pass == 0) {
            /* Detail list is capped at 16; all-disk baselines still tracked. */
            CHECK(snap.disk_io_count == 16);
        } else {
            CHECK(snap.disk_io_count == 16);
            CHECK(find_disk_io(&snap, "sda") != NULL);
            CHECK(find_disk_io(&snap, "sdt") == NULL); /* 20th not in details */
            /* all-disk iterator must expose all 20 disks, including sdt */
            disk_iter_check_t iter_state = {0, 0};
            CHECK(collectors_ctx_for_each_disk(ctx, disk_iter_check_cb,
                                               &iter_state) == MTRTOOL_OK);
            CHECK(iter_state.count == 20);
            CHECK(iter_state.saw_sdt == 1);
            /* Aggregate covers all 20 physical disks, including busiest sdt. */
            CHECK(near(snap.disk_read_kbps, 10000.0));
            CHECK(near(snap.disk_write_kbps, 1000.0));
            CHECK(near(snap.io_busy_pct, 100.0));
            CHECK(snap.io_busy_pct >= 0.0 && snap.io_busy_pct <= 100.0);
            const metrics_disk_io_t *first = find_disk_io(&snap, "sda");
            if (first) {
                CHECK(near(first->busy_pct, 10.0));
                CHECK(near(first->read_kbps, 500.0));
            }
        }
    }
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_disk_usage_long_and_dedup(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;

    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;

    /* Plain long path >127: full path kept in mount_key, label truncated. */
    char long_path[PATH_MAX];
    int pos = snprintf(long_path, sizeof(long_path), "%s", root);
    for (int i = 0; i < 7; i++) {
        pos += snprintf(long_path + pos, sizeof(long_path) - (size_t)pos,
                        "/longmountseg%03d", i);
    }
    CHECK(strlen(long_path) > 127);
    char dir_copy[PATH_MAX];
    snprintf(dir_copy, sizeof(dir_copy), "%s", long_path);
    CHECK(mkdir_path_parts(dir_copy) == 0);
    char mounts1[1024];
    snprintf(mounts1, sizeof(mounts1), "%.900s/mounts_long.txt", root);
    char content[PATH_MAX + 128];
    snprintf(content, sizeof(content), "none %s ext4 rw 0 0\n", long_path);
    write_text_file(mounts1, content);

    set_missing_paths(&paths);
    set_ok_probe_helper(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts1);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx, 100.0, &snap, err, sizeof(err)) == 1);
        CHECK(snap.disk_usage_count == 1);
        if (snap.disk_usage_count == 1) {
            const metrics_disk_usage_t *u = &snap.disk_usages[0];
            CHECK(strlen(u->mount) == sizeof(u->mount) - 1);
            CHECK(strncmp(u->mount, long_path, sizeof(u->mount) - 1) == 0);
            CHECK(strcmp(u->mount_key, long_path) == 0);
            CHECK(u->total_bytes > 0.0);
            CHECK(isfinite(u->use_pct));
            double den = u->used_bytes + u->avail_bytes;
            CHECK(den > 0.0);
            CHECK(fabs(u->use_pct - u->used_bytes / den * 100.0) < 1e-6);
        }
        collectors_ctx_destroy(ctx);
    }

    /* Escaped mount record longer than 4096 bytes: /proc/mounts line is read
     * completely (getline) and octal escapes decode before stat/statvfs. */
    char escaped_path[PATH_MAX];
    pos = snprintf(escaped_path, sizeof(escaped_path), "%s", root);
    char seg[181];
    memset(seg, ' ', 180);
    seg[180] = '\0';
    for (int i = 0; i < 8; i++) {
        pos += snprintf(escaped_path + pos, sizeof(escaped_path) - (size_t)pos,
                        "/%s", seg);
    }
    CHECK(strlen(escaped_path) > 127 && strlen(escaped_path) < PATH_MAX);
    char escaped_copy[PATH_MAX];
    snprintf(escaped_copy, sizeof(escaped_copy), "%s", escaped_path);
    CHECK(mkdir_path_parts(escaped_copy) == 0);
    char escaped_token[PATH_MAX * 4];
    escape_mount_token(escaped_path, escaped_token, sizeof(escaped_token));
    CHECK(strlen(escaped_token) > 4096);
    char mounts_long[1024];
    snprintf(mounts_long, sizeof(mounts_long), "%.900s/mounts_escaped.txt", root);
    char *escaped_content = (char *)malloc(strlen(escaped_token) + 64);
    CHECK(escaped_content != NULL);
    if (escaped_content) {
        snprintf(escaped_content, strlen(escaped_token) + 64,
                 "none %s ext4 rw 0 0\n", escaped_token);
        write_text_file(mounts_long, escaped_content);
        free(escaped_content);
    }
    set_missing_paths(&paths);
    set_ok_probe_helper(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts_long);
    collectors_ctx_t *ctx_esc = test_ctx_create(&cfg);
    CHECK(ctx_esc != NULL);
    if (ctx_esc) {
        collectors_ctx_set_paths(ctx_esc, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx_esc, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx_esc, 100.0, &snap, err, sizeof(err)) == 1);
        CHECK(snap.disk_usage_count == 1);
        if (snap.disk_usage_count == 1) {
            const metrics_disk_usage_t *u = &snap.disk_usages[0];
            CHECK(strlen(u->mount) == sizeof(u->mount) - 1);
            CHECK(strncmp(u->mount, escaped_path, sizeof(u->mount) - 1) == 0);
            CHECK(strcmp(u->mount_key, escaped_path) == 0);
            CHECK(u->total_bytes > 0.0);
            CHECK(isfinite(u->use_pct));
            double den = u->used_bytes + u->avail_bytes;
            CHECK(den > 0.0 && fabs(u->use_pct - u->used_bytes / den * 100.0) < 1e-6);
        }
        collectors_ctx_destroy(ctx_esc);
    }

    /* Dedup by observed filesystem identity: "/" and "/." are the same fs
     * even though the source strings differ. */
    char mounts2[1024];
    snprintf(mounts2, sizeof(mounts2), "%.900s/mounts_dedup.txt", root);
    write_text_file(mounts2,
                    "/dev/vda2 / ext4 rw 0 0\n"
                    "/dev/alias /. ext4 rw 0 0\n");
    set_missing_paths(&paths);
    set_ok_probe_helper(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts2);
    collectors_ctx_t *ctx2 = test_ctx_create(&cfg);
    CHECK(ctx2 != NULL);
    if (ctx2) {
        collectors_ctx_set_paths(ctx2, &paths);
        metrics_snapshot_t snap;
        char err[128];
        CHECK(test_collect_at(ctx2, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx2, 100.0, &snap, err, sizeof(err)) == 1);
        CHECK(snap.disk_usage_count == 1);
        if (snap.disk_usage_count == 1) {
            CHECK(strcmp(snap.disk_usages[0].mount, "/") == 0);
            CHECK(strcmp(snap.disk_usages[0].mount_key, "/") == 0);
            CHECK(strcmp(snap.disk_usages[0].device, "/dev/vda2") == 0);
        }
        collectors_ctx_destroy(ctx2);
    }
    remove_tree(root);
}

static void test_collectors_schedule(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    const char *rel = "system.slice/sched.service";
    write_cgroup_files(root, rel, "2\n", "4096\n",
                       "usage_usec 1000000\n", "8:0 rbytes=100 wbytes=200\n");

    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 3;
    cfg.services_seconds = 2;
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    set_ok_probe_helper(&paths);
    fixture_path_into("proc_stat_a.txt", paths.proc_stat, sizeof(paths.proc_stat));
    fixture_path_into("mounts.txt", paths.proc_mounts, sizeof(paths.proc_mounts));
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", root);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_store_t store;
    CHECK(metrics_store_init(&store, 8) == 0);
    metrics_snapshot_t snap;
    char err[128];
    double arr[8];
    double tsarr[8];

    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK((snap.updated & METRICS_UPDATE_FAST) != 0);
    CHECK((snap.updated & METRICS_UPDATE_SERVICES) != 0);
    /* Mount probing is asynchronous: not published yet on the start tick. */
    CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) == 0);
    CHECK(near(snap.fast_timestamp, 100.0));
    metrics_store_push(&store, &snap);
    const metric_ring_t *cpu =
        metrics_store_series(&store, METRICS_SERIES_CPU_PCT);
    CHECK(cpu != NULL && metric_ring_count(cpu) == 1);
    CHECK(wait_disk_usage_update(ctx, 100.0, &snap, err, sizeof(err)) == 1);
    CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) != 0);
    CHECK(snap.disk_usage_count == 1);
    metrics_store_push(&store, &snap);
    CHECK(cpu != NULL && metric_ring_count(cpu) == 1);
    CHECK(near(collectors_ctx_next_due(ctx), 102.0));
    fixture_path_into("proc_stat_b.txt", paths.proc_stat, sizeof(paths.proc_stat));
    collectors_ctx_set_paths(ctx, &paths);
    write_cgroup_files(root, rel, NULL, NULL, "usage_usec 3000000\n", NULL);

    /* Services due at 102 even though fast interval is 3 s. */
    CHECK(test_collect_at(ctx, 102.0, &snap, err, sizeof(err)) == 0);
    CHECK((snap.updated & METRICS_UPDATE_FAST) == 0);
    CHECK((snap.updated & METRICS_UPDATE_SERVICES) != 0);
    CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) == 0);
    CHECK(isnan(snap.cpu_util_pct));
    const metrics_service_t *s = find_service(&snap, "sched.service");
    CHECK(s != NULL);
    if (s) CHECK(near(s->cpu_pct, 100.0));
    CHECK(near(collectors_ctx_next_due(ctx), 103.0));
    /* Service-only wake must not append a duplicate CPU sample. */
    metrics_store_push(&store, &snap);
    CHECK(cpu != NULL && metric_ring_count(cpu) == 1);

    /* Fast collector due at 103. */
    CHECK(test_collect_at(ctx, 103.0, &snap, err, sizeof(err)) == 0);
    CHECK((snap.updated & METRICS_UPDATE_FAST) != 0);
    CHECK(near(snap.cpu_util_pct, 100.0 * 150.0 / 450.0));
    CHECK(near(collectors_ctx_next_due(ctx), 104.0));
    metrics_store_push(&store, &snap);
    CHECK(cpu != NULL && metric_ring_count(cpu) == 2);
    CHECK(metric_ring_window_timed(cpu, 200.0, 200.0, arr, tsarr, 8) == 2);
    CHECK(tsarr[0] == 100.0 && tsarr[1] == 103.0);

    CHECK(test_collect_at(ctx, 104.0, &snap, err, sizeof(err)) == 0);
    CHECK(near(collectors_ctx_next_due(ctx), 105.0));

    /* Disk usage due at 105 (5 s), fast next at 106, services at 106. */
    CHECK(test_collect_at(ctx, 105.0, &snap, err, sizeof(err)) == 0);
    CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) == 0);
    CHECK(snap.disk_usage_count == 1); /* previous result retained while probing */
    CHECK(wait_disk_usage_update(ctx, 105.0, &snap, err, sizeof(err)) == 1);
    CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) != 0);
    CHECK(snap.disk_usage_count == 1);
    CHECK(near(snap.disk_usage_timestamp, 105.0));
    CHECK(near(collectors_ctx_next_due(ctx), 106.0));
    metrics_store_free(&store);
    collectors_ctx_destroy(ctx);
    remove_tree(root);
}

static void test_collectors_gpu_nvidia_fake(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dev_dir[1024], drm_dir[1024], devnode[1024];
    char script[1024], na_script[1024], hang_script[1024];
    char multi_script[1024];
    snprintf(dev_dir, sizeof(dev_dir), "%.900s/dev", root);
    snprintf(drm_dir, sizeof(drm_dir), "%.900s/drm", root);
    snprintf(devnode, sizeof(devnode), "%.900s/dev/nvidia0", root);
    snprintf(script, sizeof(script), "%.900s/fake_smi.sh", root);
    snprintf(na_script, sizeof(na_script), "%.900s/na_smi.sh", root);
    snprintf(hang_script, sizeof(hang_script), "%.900s/hang_smi.sh", root);
    snprintf(multi_script, sizeof(multi_script), "%.900s/multi_smi.sh", root);
    CHECK(write_nested_file(devnode, "1\n") == 0);
    CHECK(mkdir(drm_dir, 0755) == 0 || errno == EEXIST);
    CHECK(write_text_file(script,
                          "#!/bin/sh\nprintf '42, 1024, 4096, 55\\n'\n") == 0);
    CHECK(write_text_file(na_script,
                          "#!/bin/sh\nprintf '[N/A], 1024, 4096, 55\\n'\n") == 0);
    CHECK(write_text_file(hang_script,
                          "#!/bin/sh\nprintf '42, 1024, 4096, 55\\n'\nexec sleep 5\n") == 0);
    CHECK(write_text_file(
              multi_script,
              "#!/bin/sh\nprintf '42, 1024, 4096, 55\\n'\n"
              "i=0\nwhile [ $i -lt 300 ]; do\n"
              "  echo '7, 8, 9, 10'\n  i=$((i+1))\ndone\n") == 0);
    CHECK(chmod(script, 0755) == 0);
    CHECK(chmod(na_script, 0755) == 0);
    CHECK(chmod(hang_script, 0755) == 0);
    CHECK(chmod(multi_script, 0755) == 0);

    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.dev_root, sizeof(paths.dev_root), "%.500s", dev_dir);
    snprintf(paths.sys_drm_root, sizeof(paths.sys_drm_root), "%.500s", drm_dir);
    snprintf(paths.nvidia_smi_path, sizeof(paths.nvidia_smi_path), "%.500s", script);

    /* Normal fake query completes asynchronously across event-loop polls;
     * each collect call returns without waiting for nvidia-smi. */
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double max_call = 0.0;
        CHECK(pump_gpu_until_update(ctx, 100.0, &snap, err, sizeof(err), 1.0,
                                    &max_call) == 1);
        CHECK(max_call < 0.2);
        CHECK(snap.gpu_present == 1);
        CHECK(near(snap.gpu_util_pct, 42.0));
        CHECK(near(snap.gpu_mem_used_mb, 1024.0));
        CHECK(near(snap.gpu_mem_total_mb, 4096.0));
        CHECK(near(snap.gpu_temp_c, 55.0));
        collectors_ctx_destroy(ctx);
    }

    /* Per-field "[N/A]" (e.g. MIG utilization) must not discard the valid
     * memory/temperature fields. */
    snprintf(paths.nvidia_smi_path, sizeof(paths.nvidia_smi_path), "%.500s",
             na_script);
    collectors_ctx_t *ctx_na = test_ctx_create(&cfg);
    CHECK(ctx_na != NULL);
    if (ctx_na) {
        collectors_ctx_set_paths(ctx_na, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double max_call = 0.0;
        CHECK(pump_gpu_until_update(ctx_na, 100.0, &snap, err, sizeof(err),
                                    1.0, &max_call) == 1);
        CHECK(max_call < 0.2);
        CHECK(snap.gpu_present == 1);
        CHECK(isnan(snap.gpu_util_pct));
        CHECK(near(snap.gpu_mem_used_mb, 1024.0));
        CHECK(near(snap.gpu_mem_total_mb, 4096.0));
        CHECK(near(snap.gpu_temp_c, 55.0));
        collectors_ctx_destroy(ctx_na);
    }

    /* Multi-GPU output >255 bytes: first line retained, trailing lines are
     * drained with bounded scratch before checking child status. */
    snprintf(paths.nvidia_smi_path, sizeof(paths.nvidia_smi_path), "%.500s",
             multi_script);
    collectors_ctx_t *ctx_multi = test_ctx_create(&cfg);
    CHECK(ctx_multi != NULL);
    if (ctx_multi) {
        collectors_ctx_set_paths(ctx_multi, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double max_call = 0.0;
        CHECK(pump_gpu_until_update(ctx_multi, 100.0, &snap, err,
                                    sizeof(err), 1.0, &max_call) == 1);
        CHECK(max_call < 0.2);
        CHECK(snap.gpu_present == 1);
        CHECK(near(snap.gpu_util_pct, 42.0));
        CHECK(near(snap.gpu_mem_used_mb, 1024.0));
        CHECK(near(snap.gpu_mem_total_mb, 4096.0));
        CHECK(near(snap.gpu_temp_c, 55.0));
        collectors_ctx_destroy(ctx_multi);
    }

    /* A hanging nvidia-smi times out via nonblocking polling: the main loop
     * keeps returning promptly; no single collect call blocks for 500 ms. */
    snprintf(paths.nvidia_smi_path, sizeof(paths.nvidia_smi_path), "%.500s",
             hang_script);
    collectors_ctx_t *ctx2 = test_ctx_create(&cfg);
    CHECK(ctx2 != NULL);
    if (ctx2) {
        collectors_ctx_set_paths(ctx2, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double t0 = test_mono_s();
        double max_call = 0.0;
        int got = pump_gpu_until_update(ctx2, 100.0, &snap, err, sizeof(err),
                                        1.5, &max_call);
        double elapsed = test_mono_s() - t0;
        CHECK(got == 1);
        CHECK(elapsed >= 0.4);
        CHECK(elapsed < 1.5);
        CHECK(max_call < 0.2);
        CHECK(snap.gpu_present == 1);
        CHECK(isnan(snap.gpu_util_pct));
        CHECK(isnan(snap.gpu_mem_used_mb));
        CHECK(isnan(snap.gpu_temp_c));
        collectors_ctx_destroy(ctx2);
    }

    /* In-flight query schedules a short poll wake; signals/destroy do not
     * block the caller. */
    collectors_ctx_t *ctx3 = test_ctx_create(&cfg);
    CHECK(ctx3 != NULL);
    if (ctx3) {
        collectors_ctx_set_paths(ctx3, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double base = collectors_monotonic_now();
        double a = test_mono_s();
        CHECK(test_collect_at(ctx3, base, &snap, err, sizeof(err)) == 0);
        double call_dur = test_mono_s() - a;
        CHECK(call_dur < 0.2);
        double wall_now = test_mono_s();
        double next_due = collectors_ctx_next_due(ctx3);
        CHECK(next_due > wall_now && next_due < wall_now + 0.3);
        CHECK(snap.gpu_present == 1);
        CHECK(isnan(snap.gpu_util_pct));
        struct sigaction sa;
        struct sigaction old;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = test_alarm_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        CHECK(sigaction(SIGALRM, &sa, &old) == 0);
        g_test_alarm = 0;
        struct itimerval it;
        memset(&it, 0, sizeof(it));
        it.it_value.tv_usec = 50000;
        CHECK(setitimer(ITIMER_REAL, &it, NULL) == 0);
        usleep(120000);
        struct itimerval zero;
        memset(&zero, 0, sizeof(zero));
        (void)setitimer(ITIMER_REAL, &zero, NULL);
        sigaction(SIGALRM, &old, NULL);
        CHECK(g_test_alarm == 1);
        a = test_mono_s();
        CHECK(test_collect_at(ctx3, base + 0.1, &snap, err, sizeof(err)) == 0);
        CHECK(test_mono_s() - a < 0.2);
        a = test_mono_s();
        collectors_ctx_destroy(ctx3);
        CHECK(test_mono_s() - a < 0.2);
    }
    remove_tree(root);
}

static void test_collectors_gpu_pause_async(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dev_dir[1024], drm_dir[1024], devnode[1024], script[1024];
    snprintf(dev_dir, sizeof(dev_dir), "%.900s/dev", root);
    snprintf(drm_dir, sizeof(drm_dir), "%.900s/drm", root);
    snprintf(devnode, sizeof(devnode), "%.900s/dev/nvidia0", root);
    snprintf(script, sizeof(script), "%.900s/hang_smi.sh", root);
    CHECK(write_nested_file(devnode, "1\n") == 0);
    CHECK(mkdir(drm_dir, 0755) == 0 || errno == EEXIST);
    CHECK(write_text_file(script, "#!/bin/sh\nexec sleep 5\n") == 0);
    CHECK(chmod(script, 0755) == 0);

    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.dev_root, sizeof(paths.dev_root), "%.500s", dev_dir);
    snprintf(paths.sys_drm_root, sizeof(paths.sys_drm_root), "%.500s", drm_dir);
    snprintf(paths.nvidia_smi_path, sizeof(paths.nvidia_smi_path), "%.500s",
             script);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double base = collectors_monotonic_now();
        CHECK(test_collect_at(ctx, base, &snap, err, sizeof(err)) == 0);
        CHECK(snap.gpu_present == 1);
        CHECK(isnan(snap.gpu_util_pct));
        CHECK(collectors_ctx_has_async_work(ctx) == 1);

        /* Paused UI loop polls async work: timeout cancels the child and
         * reaps it without needing an unpaused collect/sample. */
        double t0 = test_mono_s();
        int captured = 0;
        for (int i = 0; i < 100; i++) {
            usleep(20000);
            if (collectors_ctx_poll_async(ctx)) {
                captured = 1;
                break;
            }
        }
        double elapsed = test_mono_s() - t0;
        CHECK(captured == 1);
        CHECK(elapsed >= 0.4 && elapsed < 1.5);
        double completion_seen = test_mono_s();
        for (int i = 0; i < 50 && collectors_ctx_has_async_work(ctx); i++) {
            usleep(10000);
            (void)collectors_ctx_poll_async(ctx);
        }
        CHECK(collectors_ctx_has_async_work(ctx) == 0);
        usleep(120000);
        double resume_at = collectors_monotonic_now();
        CHECK(resume_at > completion_seen + 0.1);

        /* Resume: captured timeout result publishes as a GPU update stamped
         * with the completion/timeout time, not the resume time. */
        CHECK(test_collect_at(ctx, resume_at, &snap, err, sizeof(err)) == 0);
        CHECK((snap.updated & METRICS_UPDATE_GPU) != 0);
        CHECK(isnan(snap.gpu_util_pct));
        CHECK(isnan(snap.gpu_mem_used_mb));
        CHECK(snap.gpu_timestamp <= completion_seen + 0.05);
        CHECK(snap.gpu_timestamp >= base + 0.4);
        CHECK(snap.gpu_timestamp < resume_at - 0.1);
        CHECK(near(snap.timestamp, resume_at));
        collectors_ctx_destroy(ctx);
    }
    remove_tree(root);
}

static void test_collectors_gpu_pause_timestamp(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dev_dir[1024], drm_dir[1024], devnode[1024], script[1024];
    snprintf(dev_dir, sizeof(dev_dir), "%.900s/dev", root);
    snprintf(drm_dir, sizeof(drm_dir), "%.900s/drm", root);
    snprintf(devnode, sizeof(devnode), "%.900s/dev/nvidia0", root);
    snprintf(script, sizeof(script), "%.900s/slow_smi.sh", root);
    CHECK(write_nested_file(devnode, "1\n") == 0);
    CHECK(mkdir(drm_dir, 0755) == 0 || errno == EEXIST);
    CHECK(write_text_file(script,
                          "#!/bin/sh\nsleep 0.15\n"
                          "printf '42, 1024, 4096, 55\\n'\n") == 0);
    CHECK(chmod(script, 0755) == 0);
    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.dev_root, sizeof(paths.dev_root), "%.500s", dev_dir);
    snprintf(paths.sys_drm_root, sizeof(paths.sys_drm_root), "%.500s", drm_dir);
    snprintf(paths.nvidia_smi_path, sizeof(paths.nvidia_smi_path), "%.500s",
             script);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_store_t store;
        CHECK(metrics_store_init(&store, 16) == 0);
        metrics_snapshot_t snap;
        char err[128];
        double base = collectors_monotonic_now();
        CHECK(test_collect_at(ctx, base, &snap, err, sizeof(err)) == 0);
        CHECK(snap.gpu_present == 1);
        int captured = 0;
        for (int i = 0; i < 100; i++) {
            usleep(10000);
            if (collectors_ctx_poll_async(ctx)) {
                captured = 1;
                break;
            }
        }
        CHECK(captured == 1);
        double completion_seen = test_mono_s();
        usleep(220000);
        double resume_at = collectors_monotonic_now();
        CHECK(test_collect_at(ctx, resume_at, &snap, err, sizeof(err)) == 0);
        CHECK((snap.updated & METRICS_UPDATE_GPU) != 0);
        CHECK(near(snap.gpu_util_pct, 42.0));
        CHECK(near(snap.gpu_mem_used_mb, 1024.0));
        CHECK(snap.gpu_timestamp >= base + 0.1);
        CHECK(snap.gpu_timestamp <= completion_seen + 0.05);
        CHECK(snap.gpu_timestamp < resume_at - 0.15);
        CHECK(near(snap.timestamp, resume_at));
        metrics_store_push(&store, &snap);
        const metric_ring_t *gpu =
            metrics_store_series(&store, METRICS_SERIES_GPU_UTIL_PCT);
        CHECK(gpu != NULL && metric_ring_count(gpu) >= 1);
        double val = 0.0, ts = 0.0;
        if (gpu && metric_ring_count(gpu) >= 1) {
            CHECK(metric_ring_get(gpu, metric_ring_count(gpu) - 1, &val,
                                  &ts) == 0);
            CHECK(near(ts, snap.gpu_timestamp));
            CHECK(fabs(ts - resume_at) > 0.15);
        }
        metrics_store_free(&store);
        collectors_ctx_destroy(ctx);
    }
    remove_tree(root);
}

static void test_collectors_gpu_flood(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dev_dir[1024], drm_dir[1024], devnode[1024], script[1024];
    snprintf(dev_dir, sizeof(dev_dir), "%.900s/dev", root);
    snprintf(drm_dir, sizeof(drm_dir), "%.900s/drm", root);
    snprintf(devnode, sizeof(devnode), "%.900s/dev/nvidia0", root);
    snprintf(script, sizeof(script), "%.900s/flood_smi.sh", root);
    CHECK(write_nested_file(devnode, "1\n") == 0);
    CHECK(mkdir(drm_dir, 0755) == 0 || errno == EEXIST);
    CHECK(write_text_file(script,
                          "#!/bin/sh\nexec yes '7, 8, 9, 10'\n") == 0);
    CHECK(chmod(script, 0755) == 0);
    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.dev_root, sizeof(paths.dev_root), "%.500s", dev_dir);
    snprintf(paths.sys_drm_root, sizeof(paths.sys_drm_root), "%.500s", drm_dir);
    snprintf(paths.nvidia_smi_path, sizeof(paths.nvidia_smi_path), "%.500s",
             script);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double base = collectors_monotonic_now();
        double max_call = 0.0;
        double t0 = test_mono_s();
        int got = pump_gpu_until_update(ctx, base, &snap, err, sizeof(err),
                                        1.5, &max_call);
        double elapsed = test_mono_s() - t0;
        CHECK(got == 1);
        CHECK(elapsed >= 0.4 && elapsed < 1.5);
        CHECK(max_call < 0.2);
        CHECK(isnan(snap.gpu_util_pct));
        CHECK(isnan(snap.gpu_mem_used_mb));
        collectors_ctx_destroy(ctx);
    }
    remove_tree(root);
}

/* ---------------- metrics store and sorting ---------------- */

static void test_metrics_store_window_reset(void) {
    metrics_store_t store;
    CHECK(metrics_store_init(&store, 10) == 0);
    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);
    double arr[16];
    double tsarr[16];

    for (int i = 1; i <= 15; i++) {
        snap.timestamp = (double)i;
        snap.cpu_util_pct = (double)i;
        snap.mem_used_mb = 100.0 + (double)i;
        metrics_snapshot_mark_all(&snap);
        metrics_store_push(&store, &snap);
    }
    const metric_ring_t *cpu = metrics_store_series(&store, METRICS_SERIES_CPU_PCT);
    CHECK(cpu != NULL);
    if (cpu) {
        CHECK(metric_ring_count(cpu) == 10);
        size_t n = metric_ring_window(cpu, 15.0, 5.0, arr, 16);
        CHECK(n == 6);
        CHECK(n == 6 && arr[0] == 10.0 && arr[5] == 15.0);
        n = metric_ring_window(cpu, 15.0, 1.0, arr, 16);
        CHECK(n == 2 && arr[0] == 14.0 && arr[1] == 15.0);
        n = metric_ring_window(cpu, 15.0, 5.0, arr, 3);
        CHECK(n == 3 && arr[0] == 13.0 && arr[1] == 14.0 && arr[2] == 15.0);
        n = metric_ring_window_timed(cpu, 15.0, 5.0, arr, tsarr, 16);
        CHECK(n == 6);
        CHECK(n == 6 && tsarr[0] == 10.0 && tsarr[5] == 15.0);
        CHECK(n == 6 && arr[0] == 10.0 && arr[5] == 15.0);
        CHECK(metric_ring_window_timed(cpu, 15.0, 5.0, NULL, tsarr, 16) == 6);
        CHECK(tsarr[0] == 10.0);
        CHECK(metric_ring_window_timed(cpu, 15.0, 5.0, arr, NULL, 16) == 6);
        CHECK(metric_ring_window_timed(cpu, 15.0, 5.0, NULL, NULL, 16) == 0);
        n = metric_ring_window(cpu, 100.0, 5.0, arr, 16);
        CHECK(n == 0);
        n = metric_ring_window(cpu, 15.0, 0.0, arr, 16);
        CHECK(n == 0);
        CHECK(metric_ring_window(NULL, 15.0, 5.0, arr, 16) == 0);
        CHECK(metric_ring_window(cpu, 15.0, 5.0, arr, 0) == 0);
    }
    metrics_store_clear(&store);
    CHECK(cpu != NULL && metric_ring_count(cpu) == 0);
    CHECK(metric_ring_window(cpu, 15.0, 5.0, arr, 16) == 0);

    /* Mount and disk slots are matched by name; missing items become gaps. */
    metrics_store_t store2;
    CHECK(metrics_store_init(&store2, 5) == 0);
    metrics_snapshot_t s2;
    metrics_snapshot_init(&s2);
    s2.timestamp = 1.0;
    s2.disk_usage_count = 1;
    snprintf(s2.disk_usages[0].mount, sizeof(s2.disk_usages[0].mount), "/");
    snprintf(s2.disk_usages[0].mount_key, sizeof(s2.disk_usages[0].mount_key),
             "/");
    snprintf(s2.disk_usages[0].device, sizeof(s2.disk_usages[0].device), "/dev/vda2");
    snprintf(s2.disk_usages[0].fstype, sizeof(s2.disk_usages[0].fstype), "ext4");
    s2.disk_usages[0].used_bytes = 500.0;
    s2.disk_usages[0].total_bytes = 1000.0;
    s2.disk_usages[0].use_pct = 50.0;
    s2.disk_io_count = 1;
    snprintf(s2.disks[0].name, sizeof(s2.disks[0].name), "vda");
    s2.disks[0].read_kbps = 10.0;
    s2.disks[0].write_kbps = 20.0;
    s2.disks[0].await_ms = 1.0;
    s2.disks[0].svctm_ms = 2.0;
    s2.disks[0].busy_pct = 3.0;
    metrics_snapshot_mark_all(&s2);
    metrics_store_push(&store2, &s2);
    const metric_ring_t *mp = metrics_store_mount_series(&store2, "/", 0);
    const metric_ring_t *mu = metrics_store_mount_series(&store2, "/", 1);
    const metric_ring_t *dr = metrics_store_disk_series(&store2, "vda",
                                                        METRICS_DISK_SERIES_READ);
    CHECK(mp != NULL && mu != NULL && dr != NULL);
    CHECK(metric_ring_to_array(mp, arr, 16) == 1 && arr[0] == 50.0);
    CHECK(metric_ring_to_array(mu, arr, 16) == 1 && arr[0] == 500.0);
    CHECK(metric_ring_to_array(dr, arr, 16) == 1 && arr[0] == 10.0);
    CHECK(metrics_store_mount_series(&store2, "/nope", 0) == NULL);
    CHECK(metrics_store_disk_series(&store2, "nope", METRICS_DISK_SERIES_READ) == NULL);

    s2.timestamp = 2.0;
    s2.disk_usage_count = 0;
    s2.disk_io_count = 0;
    metrics_snapshot_mark_all(&s2);
    metrics_store_push(&store2, &s2);
    CHECK(metric_ring_window(mp, 2.0, 5.0, arr, 16) == 2);
    CHECK(isfinite(arr[0]) && isnan(arr[1]));
    CHECK(metric_ring_window(dr, 2.0, 5.0, arr, 16) == 2);
    CHECK(isfinite(arr[0]) && isnan(arr[1]));
    metrics_store_clear(&store2);
    CHECK(metric_ring_count(mp) == 0);
    CHECK(metrics_store_mount_series(&store2, "/", 0) == NULL);
    CHECK(metrics_store_disk_series(&store2, "vda",
                                    METRICS_DISK_SERIES_READ) == NULL);
    metrics_store_free(&store);
    metrics_store_free(&store2);
    CHECK(metrics_store_init(NULL, 5) == -1);
    CHECK(metrics_store_init(&store, 0) == -1);
}

static void test_metrics_store_recycling(void) {
    metrics_store_t store;
    CHECK(metrics_store_init(&store, 4) == 0);
    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);
    double arr[8];

    for (int i = 0; i < 20; i++) {
        snap.timestamp = (double)(i + 1);
        snap.disk_usage_count = 1;
        snprintf(snap.disk_usages[0].mount, sizeof(snap.disk_usages[0].mount),
                 "m%02d", i);
        snprintf(snap.disk_usages[0].mount_key,
                 sizeof(snap.disk_usages[0].mount_key), "m%02d", i);
        snprintf(snap.disk_usages[0].fstype,
                 sizeof(snap.disk_usages[0].fstype), "ext4");
        snap.disk_usages[0].use_pct = (double)i;
        snap.disk_usages[0].used_bytes = (double)(i * 10);
        snap.disk_io_count = 1;
        snprintf(snap.disks[0].name, sizeof(snap.disks[0].name), "d%02d", i);
        snap.disks[0].read_kbps = (double)i;
        snap.disks[0].busy_pct = (double)i;
        metrics_snapshot_mark_all(&snap);
        metrics_store_push(&store, &snap);
    }
    const metric_ring_t *latest_m = metrics_store_mount_series(&store, "m19", 0);
    const metric_ring_t *latest_d =
        metrics_store_disk_series(&store, "d19", METRICS_DISK_SERIES_READ);
    CHECK(latest_m != NULL);
    CHECK(latest_d != NULL);
    if (latest_m) {
        CHECK(metric_ring_count(latest_m) == 1);
        CHECK(metric_ring_to_array(latest_m, arr, 8) == 1 &&
              arr[0] == 19.0);
    }
    if (latest_d) {
        CHECK(metric_ring_count(latest_d) == 1);
        CHECK(metric_ring_to_array(latest_d, arr, 8) == 1 &&
              arr[0] == 19.0);
    }
    /* Oldest names were recycled after all fixed slots were used. */
    CHECK(metrics_store_mount_series(&store, "m00", 0) == NULL);
    CHECK(metrics_store_disk_series(&store, "d00",
                                    METRICS_DISK_SERIES_READ) == NULL);

    /* Clear/reset releases slot names too, so names can be reused cleanly. */
    metrics_store_clear(&store);
    CHECK(metrics_store_mount_series(&store, "m19", 0) == NULL);
    CHECK(metrics_store_disk_series(&store, "d19",
                                    METRICS_DISK_SERIES_READ) == NULL);
    snap.timestamp = 30.0;
    snap.disk_usage_count = 1;
    snprintf(snap.disk_usages[0].mount, sizeof(snap.disk_usages[0].mount),
             "m19");
    snprintf(snap.disk_usages[0].mount_key, sizeof(snap.disk_usages[0].mount_key),
             "m19");
    snap.disk_usages[0].use_pct = 42.0;
    snap.disk_io_count = 1;
    snprintf(snap.disks[0].name, sizeof(snap.disks[0].name), "d19");
    snap.disks[0].read_kbps = 7.0;
    metrics_snapshot_mark_all(&snap);
    metrics_store_push(&store, &snap);
    latest_m = metrics_store_mount_series(&store, "m19", 0);
    latest_d = metrics_store_disk_series(&store, "d19",
                                         METRICS_DISK_SERIES_READ);
    CHECK(latest_m != NULL && metric_ring_count(latest_m) == 1);
    CHECK(latest_m && metric_ring_to_array(latest_m, arr, 8) == 1 &&
          arr[0] == 42.0);
    CHECK(latest_d != NULL && metric_ring_count(latest_d) == 1);
    metrics_store_free(&store);
}

static void test_metrics_store_identity_and_group_masks(void) {
    metrics_store_t store;
    CHECK(metrics_store_init(&store, 5) == 0);
    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);
    double arr[8];
    double tsarr[8];

    /* Two long mount paths sharing the first 127 display bytes must not
     * collide: history uses the full mount_key, not the truncated label. */
    char prefix[160];
    memset(prefix, 'p', 130);
    prefix[130] = '\0';
    char key1[256], key2[256];
    snprintf(key1, sizeof(key1), "/%s/one", prefix);
    snprintf(key2, sizeof(key2), "/%s/two", prefix);
    snap.timestamp = 1.0;
    snap.disk_usage_count = 2;
    for (int i = 0; i < 2; i++) {
        const char *key = i == 0 ? key1 : key2;
        snprintf(snap.disk_usages[i].mount, sizeof(snap.disk_usages[i].mount),
                 "%.127s", key);
        snprintf(snap.disk_usages[i].mount_key,
                 sizeof(snap.disk_usages[i].mount_key), "%.255s", key);
        snprintf(snap.disk_usages[i].fstype,
                 sizeof(snap.disk_usages[i].fstype), "ext4");
        snap.disk_usages[i].use_pct = i == 0 ? 10.0 : 20.0;
        snap.disk_usages[i].used_bytes = i == 0 ? 100.0 : 200.0;
    }
    snap.cpu_util_pct = 5.0;
    metrics_snapshot_mark_all(&snap);
    metrics_store_push(&store, &snap);
    const metric_ring_t *m1 = metrics_store_mount_series(&store, key1, 0);
    const metric_ring_t *m2 = metrics_store_mount_series(&store, key2, 0);
    CHECK(m1 != NULL && m2 != NULL && m1 != m2);
    CHECK(metric_ring_to_array(m1, arr, 8) == 1 && arr[0] == 10.0);
    CHECK(metric_ring_to_array(m2, arr, 8) == 1 && arr[0] == 20.0);
    const metric_ring_t *cpu = metrics_store_series(&store, METRICS_SERIES_CPU_PCT);
    CHECK(cpu != NULL && metric_ring_count(cpu) == 1);

    /* Services-only wake does not append duplicate fast scalar samples. */
    snap.timestamp = 2.0;
    snap.cpu_util_pct = 99.0;
    snap.updated = METRICS_UPDATE_SERVICES;
    snap.services_timestamp = 2.0;
    metrics_store_push(&store, &snap);
    CHECK(metric_ring_count(cpu) == 1);
    CHECK(metric_ring_to_array(cpu, arr, 8) == 1 && arr[0] == 5.0);
    CHECK(metric_ring_count(m1) == 1);

    /* GPU-only wake only appends GPU series at its timestamp. */
    snap.timestamp = 3.0;
    snap.updated = METRICS_UPDATE_GPU;
    snap.gpu_timestamp = 3.5;
    snap.gpu_util_pct = 42.0;
    metrics_store_push(&store, &snap);
    const metric_ring_t *gpu =
        metrics_store_series(&store, METRICS_SERIES_GPU_UTIL_PCT);
    /* Initial mark_all snapshot pushed GPU NAN at t=1; GPU-only wake adds a
     * second point at gpu_timestamp=3.5 without touching other series. */
    CHECK(gpu != NULL && metric_ring_count(gpu) == 2);
    CHECK(metric_ring_get(gpu, 1, &arr[0], &tsarr[0]) == 0 &&
          arr[0] == 42.0 && tsarr[0] == 3.5);
    CHECK(metric_ring_count(cpu) == 1 && metric_ring_count(m1) == 1);

    /* Fast-only wake appends scalar/disk samples with fast_timestamp. */
    snap.timestamp = 4.0;
    snap.updated = METRICS_UPDATE_FAST;
    snap.fast_timestamp = 4.25;
    snap.cpu_util_pct = 50.0;
    snap.disk_usage_count = 0;
    metrics_store_push(&store, &snap);
    CHECK(metric_ring_count(cpu) == 2);
    CHECK(metric_ring_window_timed(cpu, 10.0, 10.0, arr, tsarr, 8) == 2);
    CHECK(tsarr[0] == 1.0 && tsarr[1] == 4.25 && arr[1] == 50.0);
    CHECK(metric_ring_count(m1) == 1);

    /* Disk-usage-only wake appends mount history at disk_usage_timestamp. */
    snap.timestamp = 5.0;
    snap.updated = METRICS_UPDATE_DISK_USAGE;
    snap.disk_usage_timestamp = 5.5;
    snap.disk_usage_count = 1;
    snprintf(snap.disk_usages[0].mount, sizeof(snap.disk_usages[0].mount),
             "%.127s", key1);
    snprintf(snap.disk_usages[0].mount_key,
             sizeof(snap.disk_usages[0].mount_key), "%.255s", key1);
    snap.disk_usages[0].use_pct = 30.0;
    snap.disk_usages[0].updated = 1;
    snap.disk_usages[0].timestamp = 5.5;
    metrics_store_push(&store, &snap);
    CHECK(metric_ring_count(m1) == 2);
    CHECK(metric_ring_count(m2) == 2); /* disappeared -> NAN gap */
    CHECK(metric_ring_window(m1, 10.0, 10.0, arr, 8) == 2);
    CHECK(arr[0] == 10.0 && arr[1] == 30.0);
    CHECK(metric_ring_window_timed(m1, 10.0, 10.0, arr, tsarr, 8) == 2);
    CHECK(tsarr[0] == 1.0 && tsarr[1] == 5.5);
    CHECK(metric_ring_window(m2, 10.0, 10.0, arr, 8) == 2);
    CHECK(arr[0] == 20.0 && isnan(arr[1]));
    metrics_store_free(&store);
}

static void test_metrics_mount_per_update_timestamps(void) {
    metrics_store_t store;
    CHECK(metrics_store_init(&store, 8) == 0);
    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);
    double vals[8], ts[8];

    snap.timestamp = 20.0;
    snap.updated = METRICS_UPDATE_DISK_USAGE;
    snap.disk_usage_timestamp = 20.0;
    snap.disk_usage_count = 2;
    snprintf(snap.disk_usages[0].mount_key,
             sizeof(snap.disk_usages[0].mount_key), "/a");
    snap.disk_usages[0].use_pct = 11.0;
    snap.disk_usages[0].used_bytes = 110.0;
    snap.disk_usages[0].updated = 1;
    snap.disk_usages[0].timestamp = 10.0;
    snprintf(snap.disk_usages[1].mount_key,
             sizeof(snap.disk_usages[1].mount_key), "/b");
    snap.disk_usages[1].use_pct = 22.0;
    snap.disk_usages[1].used_bytes = 220.0;
    snap.disk_usages[1].updated = 0;
    snap.disk_usages[1].timestamp = 5.0;
    metrics_store_push(&store, &snap);
    const metric_ring_t *a = metrics_store_mount_series(&store, "/a", 0);
    const metric_ring_t *b = metrics_store_mount_series(&store, "/b", 0);
    CHECK(a != NULL && b != NULL);
    CHECK(metric_ring_to_array(a, vals, 8) == 1 && vals[0] == 11.0);
    CHECK(metric_ring_get(a, 0, &vals[0], &ts[0]) == 0 && ts[0] == 10.0);
    CHECK(metric_ring_count(b) == 0);

    snap.timestamp = 40.0;
    snap.disk_usage_timestamp = 40.0;
    snap.disk_usage_count = 2;
    snap.disk_usages[0].use_pct = 11.0;
    snap.disk_usages[0].updated = 0;
    snap.disk_usages[0].timestamp = 10.0;
    snap.disk_usages[1].use_pct = 33.0;
    snap.disk_usages[1].used_bytes = 330.0;
    snap.disk_usages[1].updated = 1;
    snap.disk_usages[1].timestamp = 30.0;
    metrics_store_push(&store, &snap);
    CHECK(metric_ring_count(a) == 1);
    CHECK(metric_ring_count(b) == 1);
    CHECK(metric_ring_get(b, 0, &vals[0], &ts[0]) == 0 &&
          vals[0] == 33.0 && ts[0] == 30.0);

    snap.timestamp = 50.0;
    snap.disk_usage_timestamp = 50.0;
    snap.disk_usage_count = 1;
    snap.disk_usages[0].use_pct = 12.0;
    snap.disk_usages[0].used_bytes = 120.0;
    snap.disk_usages[0].updated = 1;
    snap.disk_usages[0].timestamp = 45.0;
    metrics_store_push(&store, &snap);
    CHECK(metric_ring_window_timed(a, 100.0, 100.0, vals, ts, 8) == 2);
    CHECK(near(ts[0], 10.0) && near(ts[1], 45.0));
    CHECK(near(vals[0], 11.0) && near(vals[1], 12.0));
    CHECK(metric_ring_window_timed(b, 100.0, 100.0, vals, ts, 8) == 2);
    CHECK(near(ts[0], 30.0) && near(ts[1], 50.0));
    CHECK(near(vals[0], 33.0) && isnan(vals[1]));
    metrics_store_free(&store);
}

static void test_collectors_mount_pause_timestamp(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char mounts[1024], helper[1024];
    snprintf(mounts, sizeof(mounts), "%.900s/mounts.txt", root);
    snprintf(helper, sizeof(helper), "%.900s/pause_slow.sh", root);
    write_text_file(mounts, "/dev/vda2 / ext4 rw 0 0\n");
    write_exec_script(helper,
                      "#!/bin/sh\nsleep 0.15\n"
                      "printf 'OK 777 1200 600 500 4096\\n'\n");
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 10;
    cfg.services_seconds = 10;
    cfg.disk_usage_seconds = 5;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.proc_mounts, sizeof(paths.proc_mounts), "%.500s", mounts);
    snprintf(paths.mount_probe_helper, sizeof(paths.mount_probe_helper),
             "%.500s", helper);
    collectors_ctx_t *ctx = collectors_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        metrics_snapshot_t snap;
        char err[128];
        double base = test_mono_s();
        CHECK(collectors_ctx_collect_at(ctx, base, &snap, err,
                                        sizeof(err)) == 0);
        CHECK(snap.disk_usage_count == 0);
        int looped = 0;
        for (int i = 0; i < 120; i++) {
            usleep(5000);
            (void)collectors_ctx_poll_async(ctx);
            if (test_mono_s() - base > 0.30) {
                looped = 1;
                break;
            }
        }
        CHECK(looped == 1);
        usleep(150000);
        double resume_at = collectors_monotonic_now();
        CHECK(resume_at > base + 0.35);
        CHECK(collectors_ctx_collect_at(ctx, resume_at, &snap, err,
                                        sizeof(err)) == 0);
        CHECK((snap.updated & METRICS_UPDATE_DISK_USAGE) != 0);
        const metrics_disk_usage_t *u = find_mount(&snap, "/");
        CHECK(u != NULL && u->stale == 0 && u->updated == 1);
        CHECK(near(snap.disk_usage_timestamp, resume_at));
        if (u) {
            CHECK(u->timestamp >= base + 0.1);
            CHECK(u->timestamp < resume_at - 0.08);
            metrics_store_t store;
            CHECK(metrics_store_init(&store, 8) == 0);
            metrics_store_push(&store, &snap);
            const metric_ring_t *mp =
                metrics_store_mount_series(&store, "/", 0);
            CHECK(mp != NULL && metric_ring_count(mp) == 1);
            double val = 0.0, ts = 0.0;
            if (mp && metric_ring_count(mp) == 1) {
                CHECK(metric_ring_get(mp, 0, &val, &ts) == 0);
                CHECK(near(ts, u->timestamp));
                CHECK(ts < resume_at - 0.08);
            }
            metrics_store_free(&store);
        }
        collectors_ctx_destroy(ctx);
        usleep(20000);
    }
    remove_tree(root);
}

static void test_metrics_history_capacity(void) {
    /* Required explicit case: fast interval 10 s with history 900 s must
     * still hold full 15-minute windows for GPU (2 s) and mount usage (5 s). */
    size_t cap = metrics_store_capacity_for_history(900.0, 10.0, 5.0, 2.0, 2.0);
    CHECK(cap >= 452); /* ceil(900/2)+2 boundary samples */
    CHECK(metrics_store_capacity_for_history(900.0, 10.0, 0.0, 0.0, 0.0) >=
          92); /* fast-only fallback */
    CHECK(metrics_store_capacity_for_history(60.0, 1.0, 5.0, 2.0, 2.0) >= 62);

    metrics_store_t store;
    CHECK(metrics_store_init(&store, cap) == 0);
    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);
    double vals[512];
    double ts[512];

    /* Simulate a full 900 s history at fast=10 s, disk usage=5 s, GPU=2 s. */
    for (int i = 0; i < 450; i++) {
        double t = 2.0 + (double)i * 2.0;
        snap.timestamp = t;
        snap.updated = METRICS_UPDATE_GPU;
        snap.gpu_timestamp = t;
        snap.gpu_util_pct = (double)i;
        metrics_store_push(&store, &snap);
    }
    for (int i = 0; i < 180; i++) {
        double t = 5.0 + (double)i * 5.0;
        snap.timestamp = t;
        snap.updated = METRICS_UPDATE_DISK_USAGE;
        snap.disk_usage_timestamp = t;
        snap.disk_usage_count = 1;
        snprintf(snap.disk_usages[0].mount,
                 sizeof(snap.disk_usages[0].mount), "/");
        snprintf(snap.disk_usages[0].mount_key,
                 sizeof(snap.disk_usages[0].mount_key), "/");
        snap.disk_usages[0].use_pct = (double)i;
        snap.disk_usages[0].used_bytes = (double)i;
        snap.disk_usages[0].updated = 1;
        snap.disk_usages[0].timestamp = t;
        metrics_store_push(&store, &snap);
    }
    for (int i = 0; i < 90; i++) {
        double t = 10.0 + (double)i * 10.0;
        snap.timestamp = t;
        snap.updated = METRICS_UPDATE_FAST;
        snap.fast_timestamp = t;
        snap.cpu_util_pct = (double)i;
        metrics_store_push(&store, &snap);
    }
    const metric_ring_t *gpu =
        metrics_store_series(&store, METRICS_SERIES_GPU_UTIL_PCT);
    const metric_ring_t *cpu =
        metrics_store_series(&store, METRICS_SERIES_CPU_PCT);
    const metric_ring_t *mount =
        metrics_store_mount_series(&store, "/", 0);
    CHECK(gpu != NULL && metric_ring_count(gpu) == 450);
    CHECK(cpu != NULL && metric_ring_count(cpu) == 90);
    CHECK(mount != NULL && metric_ring_count(mount) == 180);
    size_t n = metric_ring_window_timed(gpu, 900.0, 900.0, vals, ts, 512);
    CHECK(n == 450 && near(ts[0], 2.0) && near(ts[449], 900.0));
    n = metric_ring_window_timed(mount, 900.0, 900.0, vals, ts, 512);
    CHECK(n == 180 && near(ts[0], 5.0) && near(ts[179], 900.0));
    n = metric_ring_window_timed(cpu, 900.0, 900.0, vals, ts, 512);
    CHECK(n == 90 && near(ts[0], 10.0) && near(ts[89], 900.0));
    metrics_store_free(&store);
}

static void test_metrics_sort_services(void) {
    metrics_service_t src[4];
    memset(src, 0, sizeof(src));
    snprintf(src[0].name, sizeof(src[0].name), "a");
    src[0].cpu_pct = 50.0;
    src[0].memory_bytes = 10.0;
    src[0].input_bps = 100.0;
    src[0].output_bps = NAN;
    snprintf(src[1].name, sizeof(src[1].name), "b");
    src[1].cpu_pct = NAN;
    src[1].memory_bytes = 30.0;
    src[1].input_bps = NAN;
    src[1].output_bps = NAN;
    snprintf(src[2].name, sizeof(src[2].name), "c");
    src[2].cpu_pct = 10.0;
    src[2].memory_bytes = 20.0;
    src[2].input_bps = 50.0;
    src[2].output_bps = 50.0;
    snprintf(src[3].name, sizeof(src[3].name), "d");
    src[3].cpu_pct = 30.0;
    src[3].memory_bytes = NAN;
    src[3].input_bps = 10.0;
    src[3].output_bps = 100.0;

    metrics_service_t arr[5];
    memcpy(arr, src, sizeof(src));
    metrics_sort_services(arr, 4, METRICS_SORT_CPU);
    CHECK(strcmp(arr[0].name, "a") == 0);
    CHECK(strcmp(arr[1].name, "d") == 0);
    CHECK(strcmp(arr[2].name, "c") == 0);
    CHECK(strcmp(arr[3].name, "b") == 0);

    memcpy(arr, src, sizeof(src));
    metrics_sort_services(arr, 4, METRICS_SORT_MEMORY);
    CHECK(strcmp(arr[0].name, "b") == 0);
    CHECK(strcmp(arr[1].name, "c") == 0);
    CHECK(strcmp(arr[2].name, "a") == 0);
    CHECK(strcmp(arr[3].name, "d") == 0);

    memcpy(arr, src, sizeof(src));
    metrics_sort_services(arr, 4, METRICS_SORT_IO);
    CHECK(strcmp(arr[0].name, "d") == 0);
    CHECK(strcmp(arr[1].name, "a") == 0);
    CHECK(strcmp(arr[2].name, "c") == 0);
    CHECK(strcmp(arr[3].name, "b") == 0);

    memcpy(arr, src, sizeof(src));
    metrics_sort_services(arr, 4, METRICS_SORT_NAME);
    CHECK(strcmp(arr[0].name, "a") == 0);
    CHECK(strcmp(arr[1].name, "b") == 0);
    CHECK(strcmp(arr[2].name, "c") == 0);
    CHECK(strcmp(arr[3].name, "d") == 0);
    metrics_sort_services(NULL, 4, METRICS_SORT_CPU);

    /* v0.4b: every column sortable ascending/descending; missing values
     * (pid == 0 or non-finite numerics) always last; ties deterministic. */
    metrics_service_t col_src[5];
    memset(col_src, 0, sizeof(col_src));
    snprintf(col_src[0].name, sizeof(col_src[0].name), "zeta");
    col_src[0].pid = 300; col_src[0].tasks = 5; col_src[0].cpu_pct = 20.0;
    col_src[0].memory_bytes = 300.0; col_src[0].input_bps = 30.0;
    col_src[0].output_bps = 300.0; col_src[0].path_hash = 10;
    snprintf(col_src[1].name, sizeof(col_src[1].name), "alpha");
    col_src[1].pid = 0; col_src[1].tasks = 3; col_src[1].cpu_pct = NAN;
    col_src[1].memory_bytes = 100.0; col_src[1].input_bps = 100.0;
    col_src[1].output_bps = 50.0; col_src[1].path_hash = 1;
    snprintf(col_src[2].name, sizeof(col_src[2].name), "beta");
    col_src[2].pid = 100; col_src[2].tasks = 5; col_src[2].cpu_pct = 20.0;
    col_src[2].memory_bytes = 100.0; col_src[2].input_bps = 50.0;
    col_src[2].output_bps = 300.0; col_src[2].path_hash = 2;
    snprintf(col_src[3].name, sizeof(col_src[3].name), "gamma");
    col_src[3].pid = 200; col_src[3].tasks = 1; col_src[3].cpu_pct = 90.0;
    col_src[3].memory_bytes = NAN; col_src[3].input_bps = 10.0;
    col_src[3].output_bps = 10.0; col_src[3].path_hash = 3;
    snprintf(col_src[4].name, sizeof(col_src[4].name), "alpha");
    col_src[4].pid = 50; col_src[4].tasks = 3; col_src[4].cpu_pct = 20.0;
    col_src[4].memory_bytes = 100.0; col_src[4].input_bps = 100.0;
    col_src[4].output_bps = 50.0; col_src[4].path_hash = 4;

    /* CPU desc/asc: 20.0 ties break by name (alpha < beta < zeta) then hash;
     * the NaN CPU row sorts last in both directions. */
    memcpy(arr, col_src, sizeof(arr));
    metrics_sort_services_by(arr, 5, METRICS_SVC_SORT_CPU, 1);
    /* gamma (90) first, then 20.0 ties alpha/beta/zeta, NaN last. */
    CHECK(arr[0].path_hash == 3 && arr[1].path_hash == 4 &&
          arr[2].path_hash == 2 && arr[3].path_hash == 10);
    CHECK(!isfinite(arr[4].cpu_pct));
    memcpy(arr, col_src, sizeof(arr));
    metrics_sort_services_by(arr, 5, METRICS_SVC_SORT_CPU, 0);
    CHECK(arr[0].path_hash == 4 && arr[1].path_hash == 2 &&
          arr[2].path_hash == 10 && arr[3].path_hash == 3);
    CHECK(!isfinite(arr[4].cpu_pct));

    /* PID asc/desc: PID 0 (missing) is last in both directions. */
    memcpy(arr, col_src, sizeof(arr));
    metrics_sort_services_by(arr, 5, METRICS_SVC_SORT_PID, 0);
    CHECK(arr[0].pid == 50 && arr[1].pid == 100 && arr[2].pid == 200 &&
          arr[3].pid == 300 && arr[4].pid == 0);
    memcpy(arr, col_src, sizeof(arr));
    metrics_sort_services_by(arr, 5, METRICS_SVC_SORT_PID, 1);
    CHECK(arr[0].pid == 300 && arr[1].pid == 200 && arr[2].pid == 100 &&
          arr[3].pid == 50 && arr[4].pid == 0);

    /* Tasks desc/asc: ties by name then cgroup identity. */
    memcpy(arr, col_src, sizeof(arr));
    metrics_sort_services_by(arr, 5, METRICS_SVC_SORT_TASKS, 1);
    CHECK(arr[0].path_hash == 2 && arr[1].path_hash == 10 &&
          arr[2].path_hash == 1 && arr[3].path_hash == 4 &&
          arr[4].path_hash == 3);
    memcpy(arr, col_src, sizeof(arr));
    metrics_sort_services_by(arr, 5, METRICS_SVC_SORT_TASKS, 0);
    CHECK(arr[0].path_hash == 3 && arr[1].path_hash == 1 &&
          arr[2].path_hash == 4 && arr[3].path_hash == 2 &&
          arr[4].path_hash == 10);

    /* Memory desc: NaN (gamma) last; input/output/name both directions. */
    memcpy(arr, col_src, sizeof(arr));
    metrics_sort_services_by(arr, 5, METRICS_SVC_SORT_MEMORY, 1);
    CHECK(arr[0].path_hash == 10 && arr[1].path_hash == 1 &&
          arr[2].path_hash == 4 && arr[3].path_hash == 2);
    CHECK(!isfinite(arr[4].memory_bytes));
    memcpy(arr, col_src, sizeof(arr));
    metrics_sort_services_by(arr, 5, METRICS_SVC_SORT_INPUT, 1);
    CHECK(arr[0].path_hash == 1 && arr[1].path_hash == 4 &&
          arr[2].path_hash == 2 && arr[3].path_hash == 10 &&
          arr[4].path_hash == 3);
    memcpy(arr, col_src, sizeof(arr));
    metrics_sort_services_by(arr, 5, METRICS_SVC_SORT_INPUT, 0);
    CHECK(arr[0].path_hash == 3 && arr[1].path_hash == 10 &&
          arr[2].path_hash == 2 && arr[3].path_hash == 1 &&
          arr[4].path_hash == 4);
    memcpy(arr, col_src, sizeof(arr));
    metrics_sort_services_by(arr, 5, METRICS_SVC_SORT_OUTPUT, 1);
    CHECK(arr[0].path_hash == 2 && arr[1].path_hash == 10 &&
          arr[2].path_hash == 1 && arr[3].path_hash == 4 &&
          arr[4].path_hash == 3);
    memcpy(arr, col_src, sizeof(arr));
    metrics_sort_services_by(arr, 5, METRICS_SVC_SORT_OUTPUT, 0);
    CHECK(arr[0].path_hash == 3 && arr[1].path_hash == 1 &&
          arr[2].path_hash == 4 && arr[3].path_hash == 2 &&
          arr[4].path_hash == 10);
    memcpy(arr, col_src, sizeof(arr));
    metrics_sort_services_by(arr, 5, METRICS_SVC_SORT_NAME, 0);
    CHECK(arr[0].path_hash == 1 && arr[1].path_hash == 4 &&
          arr[2].path_hash == 2 && arr[3].path_hash == 3 &&
          arr[4].path_hash == 10);
    memcpy(arr, col_src, sizeof(arr));
    metrics_sort_services_by(arr, 5, METRICS_SVC_SORT_NAME, 1);
    CHECK(arr[0].path_hash == 10 && arr[1].path_hash == 3 &&
          arr[2].path_hash == 2 && arr[3].path_hash == 1 &&
          arr[4].path_hash == 4);

    /* Strict weak ordering helper and large-input sanity (O(n log n)). */
    CHECK(metrics_service_column_less(&col_src[0], &col_src[2],
                                      METRICS_SVC_SORT_CPU, 1) == 0);
    CHECK(metrics_service_column_less(&col_src[3], &col_src[0],
                                      METRICS_SVC_SORT_CPU, 1) == 1);
    CHECK(metrics_service_column_less(&col_src[1], &col_src[3],
                                      METRICS_SVC_SORT_MEMORY, 0) == 1);
    CHECK(metrics_service_column_less(&col_src[3], &col_src[1],
                                      METRICS_SVC_SORT_MEMORY, 0) == 0);
    enum { BIG_N = 2000 };
    metrics_service_t *big = (metrics_service_t *)calloc(BIG_N, sizeof(*big));
    CHECK(big != NULL);
    if (big) {
        for (int i = 0; i < BIG_N; i++) {
            snprintf(big[i].name, sizeof(big[i].name), "svc-%04d",
                     (i * 7919) % BIG_N);
            big[i].pid = (unsigned int)((i * 37) % 5000);
            big[i].tasks = (unsigned int)(i % 17);
            big[i].cpu_pct = (double)((i * 53) % 1000) / 10.0;
            big[i].memory_bytes = (double)((i * 29) % 4096) * 1024.0;
            big[i].input_bps = (i % 13 == 0) ? NAN : (double)i;
            big[i].output_bps = (double)((i * 11) % 200);
            big[i].path_hash = (uint64_t)(i + 1);
        }
        metrics_sort_services_by(big, BIG_N, METRICS_SVC_SORT_CPU, 1);
        int monotone = 1;
        for (int i = 1; i < BIG_N; i++) {
            if (big[i].cpu_pct > big[i - 1].cpu_pct) monotone = 0;
        }
        CHECK(monotone == 1);
        metrics_sort_services_by(big, BIG_N, METRICS_SVC_SORT_OUTPUT, 0);
        monotone = 1;
        for (int i = 1; i < BIG_N; i++) {
            if (big[i].output_bps < big[i - 1].output_bps) monotone = 0;
        }
        CHECK(monotone == 1);
        /* Non-finite input values sort last in ascending order too. */
        metrics_sort_services_by(big, BIG_N, METRICS_SVC_SORT_INPUT, 0);
        int saw_missing = 0, finite_after_missing = 0;
        for (int i = 0; i < BIG_N; i++) {
            if (!isfinite(big[i].input_bps)) saw_missing = 1;
            else if (saw_missing) finite_after_missing = 1;
        }
        CHECK(saw_missing == 1 && finite_after_missing == 0);
        free(big);
    }
    metrics_sort_services_by(NULL, 4, METRICS_SVC_SORT_PID, 1);
}

/* ---------------- i18n / width / chart extras ---------------- */

static void test_i18n_extra_keys(void) {
    static const char *const keys[] = {
        "label.mem_used", "label.mem_pct", "label.swap_used", "label.swap_pct",
        "page.overview", "page.services", "page.disk", "table.service",
        "status.paused", "status.running", "status.sort", "sort.memory",
        "keys.hint", "help.title", "help.key.page", "help.key.pause",
        "help.key.quit", "services.empty", "disk.empty", "mount.header",
        "label.gpu.none", "error.notty", "error.term_dumb",
        "label.io.busy.overview", "help.net.note", "help.disk.note",
        "mount.stale",
        "help.net.public_list", "help.net.internal_list",
        "error.no_utf8", "error.terminfo",
        "alert.rule.cpu", "alert.rule.memory", "alert.rule.swap",
        "alert.rule.disk", "alert.rule.io_busy", "alert.rule.await",
        "alert.level.ok", "alert.level.warn", "alert.level.crit",
        "alert.event.pending", "alert.event.firing",
        "alert.event.escalated", "alert.event.recovered",
        "alert.msg.title", "alert.msg.host", "alert.msg.rule",
        "alert.msg.level", "alert.msg.event", "alert.msg.value",
        "alert.msg.threshold", "alert.msg.duration",
        "alert.msg.duration_fmt", "alert.msg.time", "alert.msg.time_fmt",
        "alert.msg.note", "alert.msg.none",
        "feishu.test.title", "feishu.test.success", "feishu.result.ok",
        "feishu.err.webhook_missing", "feishu.err.webhook_invalid",
        "feishu.err.webhook_insecure",
        "feishu.err.timeout_invalid", "feishu.err.busy",
        "feishu.err.curl_missing", "feishu.err.launch_failed",
        "feishu.err.sign", "feishu.err.payload_buffer",
        "feishu.err.curl_signal", "feishu.err.curl_exit_snippet",
        "feishu.err.curl_exit", "feishu.err.response_empty",
        "feishu.err.response_truncated", "feishu.err.response_nul",
        "feishu.err.http_status", "feishu.err.http_status_missing",
        "feishu.err.response_not_ok", "feishu.err.timeout",
        "feishu.err.redacted",
        "watch.err.alerts_disabled", "watch.err.webhook_missing",
        "watch.err.webhook_invalid", "watch.err.timeout_invalid",
        "watch.err.init_failed", "watch.err.oom",
        "watch.started", "watch.event.sent", "watch.event.failed"
    };
    i18n_set_lang(I18N_LANG_ZH);
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const char *zh = i18n_get(keys[i]);
        CHECK(zh != NULL && strcmp(zh, keys[i]) != 0 && zh[0] != '\0');
    }
    CHECK(strcmp(i18n_get("label.mem_used"), "\xE5\x86\x85\xE5\xAD\x98\xE4\xBD\xBF\xE7\x94\xA8\xE9\x87\x8F") == 0);
    CHECK(strcmp(i18n_get("status.paused"), "\xE5\xB7\xB2\xE6\x9A\x82\xE5\x81\x9C") == 0);
    i18n_set_lang(I18N_LANG_EN);
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const char *en = i18n_get(keys[i]);
        CHECK(en != NULL && strcmp(en, keys[i]) != 0 && en[0] != '\0');
    }
    CHECK(strcmp(i18n_get("label.mem_used"), "Memory Used") == 0);
    CHECK(strcmp(i18n_get("status.paused"), "PAUSED") == 0);
    CHECK(strstr(i18n_get("keys.hint"), "Quit") != NULL);
    i18n_set_lang(I18N_LANG_ZH);
    CHECK(strcmp(i18n_get("status.running"), "\xE8\xBF\x90\xE8\xA1\x8C\xE4\xB8\xAD") == 0);
}

static void test_utf8_truncate_width(void) {
    char buf[32];
    const char *mixed = "\xE4\xB8\xAD\xE6\x96\x87" "abc"; /* 中文abc */
    CHECK(utf8_truncate_to_width(mixed, 5, buf, sizeof(buf)) == 7);
    CHECK(strcmp(buf, "\xE4\xB8\xAD\xE6\x96\x87" "a") == 0);
    CHECK(utf8_display_width(buf) == 5);
    CHECK(utf8_truncate_to_width(mixed, 3, buf, sizeof(buf)) == 3);
    CHECK(strcmp(buf, "\xE4\xB8\xAD") == 0);
    CHECK(utf8_truncate_to_width(mixed, 0, buf, sizeof(buf)) == 0 && buf[0] == '\0');
    CHECK(utf8_truncate_to_width(NULL, 5, buf, sizeof(buf)) == 0 && buf[0] == '\0');
    CHECK(utf8_truncate_to_width(mixed, 10, buf, 4) == 3);
    CHECK(strcmp(buf, "\xE4\xB8\xAD") == 0);
    CHECK(utf8_truncate_to_width(mixed, 10, buf, 1) == 0 && buf[0] == '\0');
    CHECK(utf8_truncate_to_width(mixed, 4, NULL, 16) == 0);
    CHECK(utf8_truncate_to_width("abc", 2, buf, sizeof(buf)) == 2);
    CHECK(strcmp(buf, "ab") == 0);
}

static void test_locale_helpers(void) {
    char old_lcall[128] = "";
    char old_lang[128] = "";
    int had_lcall = 0;
    int had_lang = 0;
    const char *v = getenv("LC_ALL");
    if (v) {
        had_lcall = 1;
        snprintf(old_lcall, sizeof(old_lcall), "%s", v);
    }
    v = getenv("LANG");
    if (v) {
        had_lang = 1;
        snprintf(old_lang, sizeof(old_lang), "%s", v);
    }
    setenv("LC_ALL", "C", 1);
    CHECK(setlocale(LC_ALL, "") != NULL);
    CHECK(util_locale_is_utf8() == 0);
    const char *bad[] = {"xx_YY.invalid", "no_such.UTF-8"};
    CHECK(util_locale_ensure_utf8_candidates(bad, 2) == -1);
    CHECK(util_locale_is_utf8() == 0);
    CHECK(util_locale_ensure_utf8() == 0);
    CHECK(util_locale_is_utf8() != 0);
    const char *one_ok[] = {"C.UTF-8"};
    CHECK(util_locale_ensure_utf8_candidates(one_ok, 1) == 0);
    CHECK(util_locale_ensure_utf8_candidates(NULL, 0) == 0);
    if (had_lcall) {
        setenv("LC_ALL", old_lcall, 1);
    } else {
        unsetenv("LC_ALL");
    }
    if (had_lang) {
        setenv("LANG", old_lang, 1);
    } else {
        unsetenv("LANG");
    }
    setlocale(LC_ALL, "");
    CHECK(util_locale_ensure_utf8() == 0);
    CHECK(util_locale_is_utf8() != 0);
}

static int chart_col_has_dots(const char *out, int width, int height, int col) {
    size_t row_len = (size_t)width * 3u;
    for (int r = 0; r < height; r++) {
        const unsigned char *p =
            (const unsigned char *)(out + (size_t)r * (row_len + 1u) +
                                    (size_t)col * 3u);
        unsigned int mask = 0;
        if (!decode_braille_at(p, &mask)) return 0;
        if (mask != 0) return 1;
    }
    return 0;
}

static void test_braille_chart_extras(void) {
    char out[4096];
    int dots = 0;
    const double one[1] = {7.0};
    CHECK(braille_chart_render(one, 1, 1, 1, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 1, 1, &dots) == 1);
    CHECK(dots == 1);

    double neg[21];
    for (int i = 0; i < 21; i++) neg[i] = (double)(i - 10) * 2.5;
    CHECK(braille_chart_render(neg, 21, 20, 4, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 20, 4, &dots) == 1);
    CHECK(dots == 1);

    double big[4] = {1e12, 1e12 + 5e11, 1e12, 1e12 + 1e11};
    CHECK(braille_chart_render(big, 4, 12, 3, out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 12, 3, &dots) == 1);
    CHECK(dots == 1);
}

static void test_braille_chart_timed(void) {
    char out[4096];
    int dots = 0;
    CHECK(braille_chart_render_timed(NULL, NULL, 0, 0.0, 60.0, 2.0, 10, 3,
                                     out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 10, 3, &dots) == 1);
    CHECK(dots == 0);

    const double ts1[3] = {100.0, 102.0, 104.0};
    const double v1[3] = {1.0, 2.0, 3.0};
    CHECK(braille_chart_render_timed(ts1, v1, 3, 100.0, 160.0, 5.0, 10, 3,
                                     out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 10, 3, &dots) == 1);
    CHECK(dots == 1);
    CHECK(chart_col_has_dots(out, 10, 3, 0) == 1);
    int any_right = 0;
    for (int c = 1; c < 10; c++) {
        if (chart_col_has_dots(out, 10, 3, c)) any_right = 1;
    }
    CHECK(any_right == 0);

    /* Pause/resume style gap must not draw a connecting segment. */
    const double ts2[4] = {100.0, 101.0, 150.0, 151.0};
    const double v2[4] = {10.0, 20.0, 30.0, 40.0};
    CHECK(braille_chart_render_timed(ts2, v2, 4, 100.0, 160.0, 1.8, 20, 4,
                                     out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 20, 4, &dots) == 1);
    CHECK(dots == 1);
    for (int c = 3; c <= 13; c++) {
        CHECK(chart_col_has_dots(out, 20, 4, c) == 0);
    }
    CHECK(chart_col_has_dots(out, 20, 4, 16) == 1);

    /* Argument validation. */
    CHECK(braille_chart_render_timed(NULL, v1, 3, 100.0, 160.0, 5.0, 10, 3,
                                     out, sizeof(out)) == -1);
    CHECK(braille_chart_render_timed(ts1, NULL, 3, 100.0, 160.0, 5.0, 10, 3,
                                     out, sizeof(out)) == -1);
    CHECK(braille_chart_render_timed(ts1, v1, 3, 160.0, 100.0, 5.0, 10, 3,
                                     out, sizeof(out)) == -1);
    CHECK(braille_chart_render_timed(ts1, v1, 3, 100.0, 100.0, 5.0, 10, 3,
                                     out, sizeof(out)) == -1);
    CHECK(braille_chart_render_timed(ts1, v1, 3, 100.0, 160.0, -1.0, 10, 3,
                                     out, sizeof(out)) == -1);
    CHECK(braille_chart_render_timed(ts1, v1, 3, 100.0, 160.0, 5.0, 0, 3,
                                     out, sizeof(out)) == -1);
    CHECK(braille_chart_render_timed(ts1, v1, 3, 100.0, 160.0, 5.0, 10, 3,
                                     NULL, sizeof(out)) == -1);

    /* Out-of-window and all-NaN series render blank. */
    const double ts3[2] = {0.0, 10.0};
    const double v3[2] = {5.0, 6.0};
    CHECK(braille_chart_render_timed(ts3, v3, 2, 100.0, 160.0, 5.0, 10, 3,
                                     out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 10, 3, &dots) == 1);
    CHECK(dots == 0);
    const double vnan[2] = {NAN, NAN};
    CHECK(braille_chart_render_timed(ts1, vnan, 2, 100.0, 160.0, 5.0, 10, 3,
                                     out, sizeof(out)) == 0);
    CHECK(validate_chart(out, 10, 3, &dots) == 1);
    CHECK(dots == 0);
}

static void test_braille_chart_thresholds(void) {
    char out[4096];
    char out2[4096];
    unsigned char flags[32 * 8];
    int dots = 0;
    const double ts[5] = {100.0, 101.0, 102.0, 103.0, 104.0};
    const double vals[5] = {10.0, 50.0, 90.0, 100.0, 20.0};
    CHECK(braille_chart_render_timed_thresholds(
              ts, vals, 5, 100.0, 105.0, 2.7, 1, 80.0, 1, 95.0, 20, 6, out,
              sizeof(out), flags) == 0);
    CHECK(validate_chart(out, 20, 6, &dots) == 1);
    CHECK(dots == 1);
    int data_cells = 0, warn_line = 0, crit_line = 0;
    int breach_warn = 0, breach_crit = 0;
    for (int i = 0; i < 20 * 6; i++) {
        if (flags[i] & BRAILLE_CELL_DATA) data_cells++;
        if (flags[i] & BRAILLE_CELL_WARN_LINE) warn_line++;
        if (flags[i] & BRAILLE_CELL_CRIT_LINE) crit_line++;
        if (flags[i] & BRAILLE_CELL_BREACH_WARN) breach_warn++;
        if (flags[i] & BRAILLE_CELL_BREACH_CRIT) breach_crit++;
    }
    CHECK(data_cells > 0);
    CHECK(warn_line > 8);
    CHECK(crit_line > 8);
    CHECK(breach_warn > 0); /* 90 >= warn 80, < crit 95 */
    CHECK(breach_crit > 0); /* 100 >= crit 95 */

    /* Below-threshold data still shows threshold lines, but no breach flags. */
    const double low_ts[4] = {100.0, 101.0, 102.0, 103.0};
    const double low_vals[4] = {10.0, 12.0, 11.0, 13.0};
    memset(flags, 0, sizeof(flags));
    CHECK(braille_chart_render_timed_thresholds(
              low_ts, low_vals, 4, 100.0, 105.0, 2.7, 1, 80.0, 1, 95.0, 20,
              6, out, sizeof(out), flags) == 0);
    CHECK(validate_chart(out, 20, 6, &dots) == 1);
    CHECK(dots == 1);
    int any_breach = 0, lines = 0;
    for (int i = 0; i < 20 * 6; i++) {
        if (flags[i] & (BRAILLE_CELL_BREACH_WARN | BRAILLE_CELL_BREACH_CRIT)) {
            any_breach = 1;
        }
        if (flags[i] & (BRAILLE_CELL_WARN_LINE | BRAILLE_CELL_CRIT_LINE)) {
            lines++;
        }
    }
    CHECK(any_breach == 0);
    CHECK(lines > 8);

    /* Without thresholds the output/flags match the plain timed renderer. */
    unsigned char flags2[20 * 6];
    CHECK(braille_chart_render_timed_thresholds(
              ts, vals, 5, 100.0, 105.0, 2.7, 0, 0.0, 0, 0.0, 20, 6, out,
              sizeof(out), flags2) == 0);
    for (int i = 0; i < 20 * 6; i++) {
        CHECK((flags2[i] & ~BRAILLE_CELL_DATA) == 0);
    }
    CHECK(braille_chart_render_timed(ts, vals, 5, 100.0, 105.0, 2.7, 20, 6,
                                     out2, sizeof(out2)) == 0);
    CHECK(strcmp(out, out2) == 0);

    /* Empty data with thresholds still renders blank and no flags. */
    memset(flags, 0xAA, sizeof(flags));
    CHECK(braille_chart_render_timed_thresholds(
              NULL, NULL, 0, 100.0, 105.0, 2.7, 1, 80.0, 1, 95.0, 20, 6, out,
              sizeof(out), flags) == 0);
    CHECK(validate_chart(out, 20, 6, &dots) == 1);
    CHECK(dots == 0);
    int any_flag = 0;
    for (int i = 0; i < 20 * 6; i++) {
        if (flags[i] != 0) any_flag = 1;
    }
    CHECK(any_flag == 0);
    CHECK(braille_chart_render_timed_thresholds(
              ts, vals, 5, 100.0, 105.0, 2.7, 1, 80.0, 1, 95.0, 0, 6, out,
              sizeof(out), flags) == -1);
}

static void test_gpu_memory_format(void) {
    char out[128];
    ui_format_gpu_memory(1024.0, NAN, out, sizeof(out));
    CHECK(strstr(out, "/--") != NULL);
    CHECK(strncmp(out, "--/", 3) != 0);
    CHECK(strstr(out, "--/--") == NULL);
    ui_format_gpu_memory(NAN, 4096.0, out, sizeof(out));
    CHECK(strncmp(out, "--/", 3) == 0);
    CHECK(strstr(out, "/--") == NULL);
    CHECK(strstr(out, "GB") != NULL);
    ui_format_gpu_memory(1024.0, 4096.0, out, sizeof(out));
    CHECK(strchr(out, '/') != NULL);
    CHECK(strstr(out, "--") == NULL);
    ui_format_gpu_memory(NAN, NAN, out, sizeof(out));
    CHECK(strcmp(out, "--/--") == 0);
}

static void test_braille_chart_threshold_split(void) {
    const int w = 24, h = 6;
    unsigned char flags[24 * 6];
    char out[4096];
    int dots = 0;
    const double ts[2] = {100.0, 105.0};

    /* Rising 10 -> 100 with crit=95: only the tail near the high endpoint
     * may be marked crit; the normal 10 endpoint/cell must not be red. */
    const double rise[2] = {10.0, 100.0};
    CHECK(braille_chart_render_timed_thresholds(
              ts, rise, 2, 100.0, 105.0, 10.0, 0, 0.0, 1, 95.0, w, h, out,
              sizeof(out), flags) == 0);
    CHECK(validate_chart(out, w, h, &dots) == 1);
    CHECK(dots == 1);
    int breach_left = 0, breach_right = 0;
    for (int r = 0; r < h; r++) {
        for (int c = 0; c < w; c++) {
            unsigned char f = flags[r * w + c];
            if (f & (BRAILLE_CELL_BREACH_WARN | BRAILLE_CELL_BREACH_CRIT)) {
                if (c < w / 2) breach_left++;
                if (c >= w - 2) breach_right++;
            }
        }
    }
    CHECK(breach_left == 0);
    CHECK(breach_right > 0);
    /* Low endpoint cell (bottom-left) has data but no breach flag. */
    CHECK((flags[(h - 1) * w + 0] & BRAILLE_CELL_DATA) != 0);
    CHECK((flags[(h - 1) * w + 0] &
           (BRAILLE_CELL_BREACH_WARN | BRAILLE_CELL_BREACH_CRIT)) == 0);

    /* Falling 100 -> 10: only the starting high side is crit; right endpoint
     * cell remains unmarked. */
    const double fall[2] = {100.0, 10.0};
    memset(flags, 0, sizeof(flags));
    CHECK(braille_chart_render_timed_thresholds(
              ts, fall, 2, 100.0, 105.0, 10.0, 0, 0.0, 1, 95.0, w, h, out,
              sizeof(out), flags) == 0);
    CHECK(validate_chart(out, w, h, &dots) == 1);
    CHECK((flags[0 * w + 0] & BRAILLE_CELL_BREACH_CRIT) != 0);
    CHECK((flags[(h - 1) * w + (w - 1)] &
           (BRAILLE_CELL_BREACH_WARN | BRAILLE_CELL_BREACH_CRIT)) == 0);
}

static void test_chart_reference_line_class(void) {
    const int w = 24, h = 2;
    unsigned char flags[24 * 2];
    char out[4096];
    int dots = 0;
    const double ts[2] = {100.0, 105.0};
    const double vals[2] = {0.0, 84.0};
    /* With warn=85/crit=95 and a 2-row chart, the normal 84 sample endpoint
     * and the critical reference line land in the same Braille cell. */
    CHECK(braille_chart_render_timed_thresholds(
              ts, vals, 2, 100.0, 105.0, 10.0, 1, 85.0, 1, 95.0, w, h, out,
              sizeof(out), flags) == 0);
    CHECK(validate_chart(out, w, h, &dots) == 1);
    CHECK(dots == 1);
    unsigned char endpoint = flags[0 * w + (w - 1)];
    CHECK((endpoint & BRAILLE_CELL_DATA) != 0);
    CHECK((endpoint & BRAILLE_CELL_CRIT_LINE) != 0);
    CHECK((endpoint & (BRAILLE_CELL_BREACH_WARN |
                       BRAILLE_CELL_BREACH_CRIT)) == 0);
    /* Normal data in a reference-line cell must stay normal-colored. */
    CHECK(ui_chart_cell_class(endpoint) == 0);
    CHECK(ui_chart_cell_class(BRAILLE_CELL_WARN_LINE) == 3);
    CHECK(ui_chart_cell_class(BRAILLE_CELL_CRIT_LINE) == 4);
    CHECK(ui_chart_cell_class(BRAILLE_CELL_DATA | BRAILLE_CELL_WARN_LINE) == 0);
    CHECK(ui_chart_cell_class(BRAILLE_CELL_DATA |
                              BRAILLE_CELL_BREACH_WARN) == 1);
    CHECK(ui_chart_cell_class(BRAILLE_CELL_DATA |
                              BRAILLE_CELL_BREACH_WARN |
                              BRAILLE_CELL_CRIT_LINE) == 1);
    CHECK(ui_chart_cell_class(BRAILLE_CELL_DATA |
                              BRAILLE_CELL_BREACH_CRIT) == 2);
}

/* ---------------- v0.3 alert state machine tests ---------------- */

static void test_status_strings(void) {
    CHECK(strcmp(mtrtool_status_str(MTRTOOL_OK), "ok") == 0);
    CHECK(strcmp(mtrtool_status_str(MTRTOOL_ERR_INVALID_ARG),
                 "invalid argument") == 0);
    CHECK(strcmp(mtrtool_status_str(MTRTOOL_ERR_IO), "I/O error") == 0);
    CHECK(strcmp(mtrtool_status_str(MTRTOOL_ERR_BUFFER),
                 "output buffer too small") == 0);
    CHECK(strcmp(mtrtool_status_str(MTRTOOL_ERR_BUSY), "resource busy") == 0);
    CHECK(strcmp(mtrtool_status_str(MTRTOOL_ERR_NO_TTY),
                 "interactive terminal required") == 0);
}

static void test_alerts_state_machine(void) {
    config_rule_t rule = make_rule(1, 80.0, 90.0, 5, 10);
    alert_rule_state_t st;
    alert_event_t ev;

    /* init validation */
    CHECK(alerts_init_rule(NULL, 0, &rule) < 0);
    CHECK(alerts_init_rule(&st, 0, NULL) < 0);
    CHECK(alerts_init_rule(&st, -1, &rule) < 0);
    CHECK(alerts_init_rule(&st, CONFIG_RULE_COUNT, &rule) < 0);
    config_rule_t bad = make_rule(1, 80.0, 90.0, 0, 10);
    CHECK(alerts_init_rule(&st, 0, &bad) < 0);
    bad = make_rule(1, 80.0, 90.0, 5, 0);
    CHECK(alerts_init_rule(&st, 0, &bad) < 0);
    bad = make_rule(1, 90.0, 90.0, 5, 10);
    CHECK(alerts_init_rule(&st, 0, &bad) < 0);
    bad = make_rule(1, -1.0, 90.0, 5, 10);
    CHECK(alerts_init_rule(&st, 0, &bad) < 0);
    bad = make_rule(1, NAN, 90.0, 5, 10);
    CHECK(alerts_init_rule(&st, 0, &bad) < 0);
    bad = make_rule(1, 80.0, INFINITY, 5, 10);
    CHECK(alerts_init_rule(&st, 0, &bad) < 0);

    /* init values */
    CHECK(alerts_init_rule(&st, CONFIG_RULE_MEMORY, &rule) == MTRTOOL_OK);
    CHECK(st.rule_index == CONFIG_RULE_MEMORY);
    CHECK(st.state == ALERT_STATE_OK);
    CHECK(st.level == ALERT_LEVEL_OK);
    CHECK(st.pending_since == 0.0);
    CHECK(st.firing_since == 0.0);
    CHECK(st.last_sent_time == 0.0);
    CHECK(st.last_sent_level == ALERT_LEVEL_OK);

    /* evaluate argument validation */
    CHECK(alerts_evaluate(NULL, &st, 90.0, 1.0, &ev) < 0);
    CHECK(alerts_evaluate(&rule, NULL, 90.0, 1.0, &ev) < 0);
    CHECK(alerts_evaluate(&rule, &st, 90.0, 1.0, NULL) < 0);

    /* disabled rule: no events, state reset to OK */
    config_rule_t dis = make_rule(0, 80.0, 90.0, 5, 10);
    CHECK(alerts_evaluate(&dis, &st, 95.0, 10.0, &ev) == 0);
    CHECK(st.state == ALERT_STATE_OK && st.level == ALERT_LEVEL_OK);
    CHECK(st.pending_since == 0.0 && st.firing_since == 0.0);
    CHECK(st.last_sent_time == 0.0 && st.last_sent_level == ALERT_LEVEL_OK);

    /* OK -> PENDING at exact warn boundary; value below warn stays OK */
    CHECK(alerts_init_rule(&st, CONFIG_RULE_CPU, &rule) == MTRTOOL_OK);
    CHECK(alerts_evaluate(&rule, &st, 79.999, 100.0, &ev) == 0);
    CHECK(st.state == ALERT_STATE_OK);
    memset(&ev, 0xAA, sizeof(ev));
    CHECK(alerts_evaluate(&rule, &st, 80.0, 100.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_PENDING);
    CHECK(ev.level == ALERT_LEVEL_WARN);
    CHECK(ev.value == 80.0);
    CHECK(ev.threshold == 80.0);
    CHECK(ev.duration_seconds == 0.0);
    CHECK(ev.rule_index == CONFIG_RULE_CPU);
    CHECK(st.state == ALERT_STATE_PENDING);
    CHECK(st.level == ALERT_LEVEL_OK);
    CHECK(st.pending_since == 100.0);

    /* PENDING at exactly warn does not cancel; below warn cancels quietly */
    CHECK(alerts_evaluate(&rule, &st, 80.0, 101.0, &ev) == 0);
    CHECK(st.state == ALERT_STATE_PENDING && st.pending_since == 100.0);
    CHECK(alerts_evaluate(&rule, &st, 79.999, 102.0, &ev) == 0);
    CHECK(st.state == ALERT_STATE_OK && st.pending_since == 0.0);
    CHECK(st.firing_since == 0.0);

    /* PENDING -> FIRING(WARN) at for_seconds boundary (>=) */
    CHECK(alerts_init_rule(&st, CONFIG_RULE_CPU, &rule) == MTRTOOL_OK);
    CHECK(alerts_evaluate(&rule, &st, 85.0, 100.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_PENDING && ev.level == ALERT_LEVEL_WARN);
    CHECK(alerts_evaluate(&rule, &st, 85.0, 104.999, &ev) == 0);
    CHECK(st.state == ALERT_STATE_PENDING);
    /* non-finite value while PENDING does not cancel or advance */
    CHECK(alerts_evaluate(&rule, &st, NAN, 105.0, &ev) == 0);
    CHECK(alerts_evaluate(&rule, &st, INFINITY, 105.0, &ev) == 0);
    CHECK(st.state == ALERT_STATE_PENDING && st.pending_since == 100.0);
    CHECK(alerts_evaluate(&rule, &st, 85.0, 105.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_FIRING);
    CHECK(ev.level == ALERT_LEVEL_WARN);
    CHECK(ev.value == 85.0);
    CHECK(ev.threshold == 80.0);
    CHECK(ev.duration_seconds == 5.0);
    CHECK(ev.rule_index == CONFIG_RULE_CPU);
    CHECK(st.state == ALERT_STATE_FIRING && st.level == ALERT_LEVEL_WARN);
    CHECK(st.firing_since == 105.0);
    CHECK(st.last_sent_time == 105.0);
    CHECK(st.last_sent_level == ALERT_LEVEL_WARN);

    /* non-finite samples while FIRING leave state untouched */
    CHECK(alerts_evaluate(&rule, &st, NAN, 106.0, &ev) == 0);
    CHECK(alerts_evaluate(&rule, &st, INFINITY, 106.0, &ev) == 0);
    CHECK(st.state == ALERT_STATE_FIRING && st.level == ALERT_LEVEL_WARN);
    CHECK(st.last_sent_time == 105.0);

    /* same-level cooldown: no re-notify before, re-notify at/after cooldown */
    CHECK(alerts_evaluate(&rule, &st, 85.0, 114.999, &ev) == 0);
    CHECK(st.state == ALERT_STATE_FIRING && st.level == ALERT_LEVEL_WARN);
    CHECK(alerts_evaluate(&rule, &st, 85.0, 115.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_FIRING);
    CHECK(ev.level == ALERT_LEVEL_WARN);
    CHECK(ev.value == 85.0);
    CHECK(ev.threshold == 80.0);
    CHECK(ev.duration_seconds == 15.0);
    CHECK(st.last_sent_time == 115.0);
    CHECK(st.last_sent_level == ALERT_LEVEL_WARN);

    /* WARN -> CRIT escalation bypasses cooldown */
    CHECK(alerts_evaluate(&rule, &st, 95.0, 116.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_ESCALATED);
    CHECK(ev.level == ALERT_LEVEL_CRIT);
    CHECK(ev.value == 95.0);
    CHECK(ev.threshold == 90.0);
    CHECK(ev.duration_seconds == 16.0);
    CHECK(ev.rule_index == CONFIG_RULE_CPU);
    CHECK(st.state == ALERT_STATE_FIRING && st.level == ALERT_LEVEL_CRIT);
    CHECK(st.last_sent_time == 116.0);
    CHECK(st.last_sent_level == ALERT_LEVEL_CRIT);

    /* CRIT cooldown re-notify */
    CHECK(alerts_evaluate(&rule, &st, 95.0, 125.999, &ev) == 0);
    CHECK(alerts_evaluate(&rule, &st, 95.0, 126.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_FIRING);
    CHECK(ev.level == ALERT_LEVEL_CRIT);
    CHECK(ev.value == 95.0);
    CHECK(ev.threshold == 90.0);
    CHECK(ev.duration_seconds == 26.0);
    CHECK(st.last_sent_time == 126.0);
    CHECK(st.last_sent_level == ALERT_LEVEL_CRIT);

    /* CRIT -> WARN downgrade at <= crit without immediate send inside cooldown */
    CHECK(alerts_evaluate(&rule, &st, 85.0, 127.0, &ev) == 0);
    CHECK(st.state == ALERT_STATE_FIRING && st.level == ALERT_LEVEL_WARN);
    CHECK(st.last_sent_time == 126.0);
    CHECK(st.last_sent_level == ALERT_LEVEL_CRIT);
    /* after cooldown, fires WARN notification */
    CHECK(alerts_evaluate(&rule, &st, 85.0, 136.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_FIRING);
    CHECK(ev.level == ALERT_LEVEL_WARN);
    CHECK(ev.value == 85.0);
    CHECK(ev.threshold == 80.0);
    CHECK(ev.duration_seconds == 36.0);
    CHECK(st.last_sent_time == 136.0);
    CHECK(st.last_sent_level == ALERT_LEVEL_WARN);

    /* WARN recovery uses hysteresis value <= warn (exact warn recovers) */
    CHECK(alerts_evaluate(&rule, &st, 80.001, 137.0, &ev) == 0);
    CHECK(st.state == ALERT_STATE_FIRING && st.level == ALERT_LEVEL_WARN);
    CHECK(alerts_evaluate(&rule, &st, 80.0, 138.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_RECOVERED);
    CHECK(ev.level == ALERT_LEVEL_OK);
    CHECK(ev.value == 80.0);
    CHECK(ev.threshold == 80.0);
    CHECK(ev.duration_seconds == 33.0); /* 138 - firing_since(105) */
    CHECK(ev.rule_index == CONFIG_RULE_CPU);
    CHECK(st.state == ALERT_STATE_OK && st.level == ALERT_LEVEL_OK);
    CHECK(st.pending_since == 0.0 && st.firing_since == 0.0);
    CHECK(st.last_sent_time == 0.0 && st.last_sent_level == ALERT_LEVEL_OK);

    /* PENDING -> FIRING(CRIT) when value is already >= crit */
    CHECK(alerts_init_rule(&st, CONFIG_RULE_IO_BUSY, &rule) == MTRTOOL_OK);
    CHECK(alerts_evaluate(&rule, &st, 95.0, 10.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_PENDING && ev.level == ALERT_LEVEL_CRIT);
    CHECK(ev.threshold == 90.0);
    CHECK(alerts_evaluate(&rule, &st, 95.0, 15.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_FIRING && ev.level == ALERT_LEVEL_CRIT);
    CHECK(ev.threshold == 90.0);
    CHECK(ev.duration_seconds == 5.0);
    CHECK(ev.rule_index == CONFIG_RULE_IO_BUSY);
    CHECK(st.state == ALERT_STATE_FIRING && st.level == ALERT_LEVEL_CRIT);
    CHECK(st.last_sent_level == ALERT_LEVEL_CRIT && st.last_sent_time == 15.0);
    CHECK(st.firing_since == 15.0);

    /* CRIT recovery directly (value <= warn) */
    CHECK(alerts_evaluate(&rule, &st, 80.0, 20.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_RECOVERED);
    CHECK(ev.level == ALERT_LEVEL_OK);
    CHECK(ev.threshold == 80.0);
    CHECK(ev.duration_seconds == 5.0);
    CHECK(st.state == ALERT_STATE_OK);

    /* CRIT -> WARN downgrade with cooldown already elapsed: notify WARN now */
    CHECK(alerts_init_rule(&st, CONFIG_RULE_DISK, &rule) == MTRTOOL_OK);
    CHECK(alerts_evaluate(&rule, &st, 95.0, 10.0, &ev) == 1);
    CHECK(alerts_evaluate(&rule, &st, 95.0, 15.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_FIRING && ev.level == ALERT_LEVEL_CRIT);
    CHECK(alerts_evaluate(&rule, &st, 90.0, 25.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_FIRING && ev.level == ALERT_LEVEL_WARN);
    CHECK(ev.threshold == 80.0);
    CHECK(ev.value == 90.0);
    CHECK(ev.duration_seconds == 15.0);
    CHECK(st.state == ALERT_STATE_FIRING && st.level == ALERT_LEVEL_WARN);
    CHECK(st.last_sent_time == 25.0 && st.last_sent_level == ALERT_LEVEL_WARN);

    /* CRIT exactly at crit downgrades (not CRIT re-notify); > crit stays CRIT */
    CHECK(alerts_init_rule(&st, CONFIG_RULE_AWAIT, &rule) == MTRTOOL_OK);
    CHECK(alerts_evaluate(&rule, &st, 95.0, 10.0, &ev) == 1);
    CHECK(alerts_evaluate(&rule, &st, 95.0, 15.0, &ev) == 1);
    CHECK(alerts_evaluate(&rule, &st, 90.5, 16.0, &ev) == 0);
    CHECK(st.level == ALERT_LEVEL_CRIT);
    CHECK(alerts_evaluate(&rule, &st, 90.0, 25.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_FIRING && ev.level == ALERT_LEVEL_WARN);
    CHECK(ev.rule_index == CONFIG_RULE_AWAIT);

    /* disabled rule resets a FIRING rule to OK without an event */
    config_rule_t on = make_rule(1, 80.0, 90.0, 5, 10);
    CHECK(alerts_init_rule(&st, CONFIG_RULE_SWAP, &on) == MTRTOOL_OK);
    CHECK(alerts_evaluate(&on, &st, 85.0, 1.0, &ev) == 1);
    CHECK(alerts_evaluate(&on, &st, 85.0, 6.0, &ev) == 1);
    CHECK(st.state == ALERT_STATE_FIRING);
    config_rule_t off = make_rule(0, 80.0, 90.0, 5, 10);
    CHECK(alerts_evaluate(&off, &st, 99.0, 7.0, &ev) == 0);
    CHECK(st.state == ALERT_STATE_OK && st.level == ALERT_LEVEL_OK);
    CHECK(st.pending_since == 0.0 && st.firing_since == 0.0);
    CHECK(st.last_sent_time == 0.0 && st.last_sent_level == ALERT_LEVEL_OK);

    /* recovery notification only fires once */
    CHECK(alerts_init_rule(&st, CONFIG_RULE_CPU, &rule) == MTRTOOL_OK);
    CHECK(alerts_evaluate(&rule, &st, 85.0, 1.0, &ev) == 1);
    CHECK(alerts_evaluate(&rule, &st, 85.0, 6.0, &ev) == 1);
    CHECK(alerts_evaluate(&rule, &st, 70.0, 7.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_RECOVERED);
    CHECK(alerts_evaluate(&rule, &st, 70.0, 8.0, &ev) == 0);
    CHECK(st.state == ALERT_STATE_OK);
}

static void test_alerts_zero_timestamp_boundary(void) {
    config_rule_t rule = make_rule(1, 80.0, 90.0, 5, 10);
    alert_rule_state_t st;
    alert_event_t ev;
    memset(&ev, 0, sizeof(ev));
    CHECK(alerts_init_rule(&st, CONFIG_RULE_MEMORY, &rule) == MTRTOOL_OK);

    /* PENDING starts at monotonic now == 0.0; 0 must not be treated as unset. */
    CHECK(alerts_evaluate(&rule, &st, 85.0, 0.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_PENDING);
    CHECK(ev.duration_seconds == 0.0);
    CHECK(st.state == ALERT_STATE_PENDING);
    CHECK(st.pending_since == 0.0);
    CHECK(alerts_evaluate(&rule, &st, 85.0, 4.999, &ev) == 0);
    CHECK(st.state == ALERT_STATE_PENDING);

    /* At now == for_seconds the FIRING duration must be exactly for_seconds. */
    CHECK(alerts_evaluate(&rule, &st, 85.0, 5.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_FIRING);
    CHECK(ev.level == ALERT_LEVEL_WARN);
    CHECK(ev.threshold == 80.0);
    CHECK(ev.duration_seconds == 5.0);
    CHECK(st.state == ALERT_STATE_FIRING);
    CHECK(st.pending_since == 0.0);
    CHECK(st.firing_since == 5.0);
    CHECK(st.last_sent_time == 5.0);

    /* Cooldown re-notify still measures breach duration from pending_since=0. */
    CHECK(alerts_evaluate(&rule, &st, 85.0, 15.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_FIRING);
    CHECK(ev.duration_seconds == 15.0);
    CHECK(st.last_sent_time == 15.0);

    /* Recovery duration uses firing_since (20 - 5 = 15). */
    CHECK(alerts_evaluate(&rule, &st, 80.0, 20.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_RECOVERED);
    CHECK(ev.level == ALERT_LEVEL_OK);
    CHECK(ev.duration_seconds == 15.0);

    /* firing_since == 0.0 is also valid when the rule is in FIRING. */
    CHECK(alerts_init_rule(&st, CONFIG_RULE_CPU, &rule) == MTRTOOL_OK);
    st.state = ALERT_STATE_FIRING;
    st.level = ALERT_LEVEL_WARN;
    st.pending_since = 0.0;
    st.firing_since = 0.0;
    st.last_sent_time = 10.0;
    st.last_sent_level = ALERT_LEVEL_WARN;
    CHECK(alerts_evaluate(&rule, &st, 80.0, 10.0, &ev) == 1);
    CHECK(ev.type == ALERT_EVENT_RECOVERED);
    CHECK(ev.duration_seconds == 10.0);
}

static void test_config_apply_env_overrides(void) {
    saved_env_t saved_webhook = save_env_var("MTRTOOL_FEISHU_WEBHOOK");
    saved_env_t saved_secret = save_env_var("MTRTOOL_FEISHU_SECRET");
    config_t cfg;
    config_set_defaults(&cfg);
    snprintf(cfg.feishu_webhook, sizeof(cfg.feishu_webhook), "%s",
             "https://keep.invalid/hook");
    snprintf(cfg.feishu_secret, sizeof(cfg.feishu_secret), "%s", "keepsecret");
    char err[256];

    /* Empty env vars do not override existing values. */
    setenv("MTRTOOL_FEISHU_WEBHOOK", "", 1);
    setenv("MTRTOOL_FEISHU_SECRET", "", 1);
    CHECK(config_apply_env_overrides(&cfg, err, sizeof(err)) == 0);
    CHECK(strcmp(cfg.feishu_webhook, "https://keep.invalid/hook") == 0);
    CHECK(strcmp(cfg.feishu_secret, "keepsecret") == 0);

    /* Non-empty env vars override both fields (config_load uses the same helper). */
    setenv("MTRTOOL_FEISHU_WEBHOOK", "https://env.invalid/hook", 1);
    setenv("MTRTOOL_FEISHU_SECRET", "envsecret", 1);
    CHECK(config_apply_env_overrides(&cfg, err, sizeof(err)) == 0);
    CHECK(strcmp(cfg.feishu_webhook, "https://env.invalid/hook") == 0);
    CHECK(strcmp(cfg.feishu_secret, "envsecret") == 0);

    char big[700];
    memset(big, 'b', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    setenv("MTRTOOL_FEISHU_WEBHOOK", big, 1);
    CHECK(config_apply_env_overrides(&cfg, err, sizeof(err)) == -1);
    CHECK(strstr(err, "MTRTOOL_FEISHU_WEBHOOK is too long") != NULL);
    setenv("MTRTOOL_FEISHU_WEBHOOK", "https://env.invalid/hook", 1);
    setenv("MTRTOOL_FEISHU_SECRET", big, 1);
    CHECK(config_apply_env_overrides(&cfg, err, sizeof(err)) == -1);
    CHECK(strstr(err, "MTRTOOL_FEISHU_SECRET is too long") != NULL);
    CHECK(config_apply_env_overrides(NULL, err, sizeof(err)) == -1);

    restore_env_var("MTRTOOL_FEISHU_WEBHOOK", &saved_webhook);
    restore_env_var("MTRTOOL_FEISHU_SECRET", &saved_secret);
}

/* ---------------- v0.3 Feishu signing / payload tests ---------------- */

static void test_feishu_sign_and_payload(void) {
    /* Known HMAC-SHA256 vector: timestamp="1700000000", secret="secret",
     * Feishu custom bot: key = "1700000000\nsecret", message = ""
     * (cross-checked with Python hmac). */
    char signbuf[128];
    CHECK(feishu_sign("1700000000", "secret", signbuf, sizeof(signbuf)) ==
          MTRTOOL_OK);
    CHECK(strcmp(signbuf, "fiWS2+gh28DOydAv7hzONH/mDn9+b1Y4Y5ivXWXy8vA=") == 0);
    CHECK(feishu_sign("1700000000", "secret", signbuf, 44) < 0);
    CHECK(feishu_sign("1700000000", "secret", signbuf, 45) == MTRTOOL_OK);
    CHECK(strcmp(signbuf, "fiWS2+gh28DOydAv7hzONH/mDn9+b1Y4Y5ivXWXy8vA=") == 0);
    CHECK(feishu_sign(NULL, "secret", signbuf, sizeof(signbuf)) < 0);
    CHECK(feishu_sign("1700000000", NULL, signbuf, sizeof(signbuf)) < 0);
    CHECK(feishu_sign("1700000000", "secret", NULL, sizeof(signbuf)) < 0);
    CHECK(feishu_sign("", "secret", signbuf, sizeof(signbuf)) < 0);
    CHECK(feishu_sign("1700000000", "", signbuf, sizeof(signbuf)) < 0);
    CHECK(feishu_sign("1700000000", "secret", signbuf, 0) < 0);

    /* Webhook validation / redaction: scheme, host syntax and port syntax */
    static const char *const valid_webhooks[] = {
        "https://open.feishu.cn/open-apis/bot/v2/hook/x",
        "https://example.com:443/hook",
        "https://example.com:65535/hook",
        "https://localhost:8080/hook",
        "https://192.168.1.10:8443/hook",
        "https://[::1]/hook",
        "https://[2001:db8::1]:8443/open-apis/bot/v2/hook/x",
        "https://sub-domain.example.com/hook?x=1#frag",
        "https://example.com",
    };
    for (size_t i = 0; i < sizeof(valid_webhooks) / sizeof(valid_webhooks[0]); i++) {
        CHECK(feishu_validate_webhook(valid_webhooks[i]) == 1);
    }
    static const char *const invalid_webhooks[] = {
        "",
        "http://example.invalid/hook",
        "HTTP://example.invalid/hook",
        "ftp://example.invalid/hook",
        "https://",
        "https:///path",
        "https://:443/hook",
        "https://@/hook",
        "https://user@example.com/hook",
        "https://user:pass@example.com/hook",
        "https://user@/hook",
        "https://[abc/hook",
        "https://[::1/hook",
        "https://[]/hook",
        "https://[gg::1]/hook",
        "https://[::1]x/hook",
        "https://[::1]:0/hook",
        "https://[::1]:65536/hook",
        "https://[::1]:abc/hook",
        "https://example.com:/hook",
        "https://example.com:0/hook",
        "https://example.com:65536/hook",
        "https://example.com:abc/hook",
        "https://example.com:443:80/hook",
        "https://example.com:00443:1/hook",
        "https://999.999.999.999/hook",
        "https://256.1.1.1/hook",
        "https://1.2.3/hook",
        "https://-bad.example/hook",
        "https://bad-.example/hook",
        "https://exa_mple.com/hook",
        "https://a..b/hook",
        "https://.example.com/hook",
        "https://example.com./hook",
        "https://example.invalid/a b",
        "https://example.invalid/a\nb",
        "https://example.invalid/a\tb",
        "https://example.invalid/a\x01b",
    };
    CHECK(feishu_validate_webhook(NULL) == 0);
    for (size_t i = 0; i < sizeof(invalid_webhooks) / sizeof(invalid_webhooks[0]); i++) {
        CHECK(feishu_validate_webhook(invalid_webhooks[i]) == 0);
    }
    char redacted[256];
    CHECK(feishu_redact_webhook("https://open.feishu.cn/open-apis/bot/v2/hook/secret-token?x=1",
                                redacted, sizeof(redacted)) == 0);
    CHECK(strstr(redacted, "https://open.feishu.cn") != NULL);
    CHECK(strstr(redacted, "secret-token") == NULL);
    CHECK(strstr(redacted, "hook") == NULL);
    CHECK(feishu_redact_webhook("not a url", redacted, sizeof(redacted)) == 0);
    CHECK(strstr(redacted, "not a url") == NULL);

    /* Unsigned payload (no secret): JSON structure, escaping, localized text */
    config_t cfg;
    config_set_defaults(&cfg);
    snprintf(cfg.language, sizeof(cfg.language), "%s", "en");
    cfg.feishu_secret[0] = '\0';
    feishu_alert_t alert;
    memset(&alert, 0, sizeof(alert));
    snprintf(alert.hostname, sizeof(alert.hostname), "%s", "node-test");
    snprintf(alert.rule_name, sizeof(alert.rule_name), "%s", "memory");
    alert.level = ALERT_LEVEL_WARN;
    alert.value = 91.5;
    alert.threshold = 80.0;
    alert.duration_seconds = 12.5;
    alert.timestamp = 1700000000.0;
    snprintf(alert.message, sizeof(alert.message), "%s",
             "hello \"quote\" \\slash\nline\x01中文");
    char buf[8192];
    memset(buf, 0xCC, sizeof(buf));
    CHECK(feishu_build_payload(&alert, &cfg, buf, sizeof(buf)) == MTRTOOL_OK);
    CHECK(json_is_valid(buf));
    CHECK(strstr(buf, "\"msg_type\":\"text\"") != NULL);
    CHECK(strstr(buf, "\"content\":{\"text\":\"") != NULL);
    CHECK(strstr(buf, "\"timestamp\"") == NULL);
    CHECK(strstr(buf, "\"sign\"") == NULL);
    CHECK(strstr(buf, "node-test") != NULL);
    CHECK(strstr(buf, "Rule: Memory") != NULL);
    CHECK(strstr(buf, "Level: WARN") != NULL);
    CHECK(strstr(buf, "91.50") != NULL);
    CHECK(strstr(buf, "80.00") != NULL);
    CHECK(strstr(buf, "12.50 s") != NULL);
    CHECK(strstr(buf, "1700000000") != NULL);
    CHECK(strstr(buf, "Host: node-test") != NULL);
    CHECK(strstr(buf, "hello \\\"quote\\\"") != NULL);
    CHECK(strstr(buf, "\\\\slash") != NULL);
    CHECK(strstr(buf, "\\nline") != NULL);
    CHECK(strstr(buf, "\\u0001") != NULL);
    CHECK(strstr(buf, "中文") != NULL);
    CHECK(strstr(buf, "Note: hello") != NULL);

    /* zh payload and rule localization, independent of global i18n language */
    i18n_set_lang(I18N_LANG_EN);
    snprintf(cfg.language, sizeof(cfg.language), "%s", "zh");
    snprintf(alert.rule_name, sizeof(alert.rule_name), "%s", "disk");
    alert.level = ALERT_LEVEL_CRIT;
    alert.message[0] = '\0';
    memset(buf, 0, sizeof(buf));
    CHECK(feishu_build_payload(&alert, &cfg, buf, sizeof(buf)) == MTRTOOL_OK);
    CHECK(json_is_valid(buf));
    CHECK(strstr(buf, "主机: node-test") != NULL);
    CHECK(strstr(buf, "规则: 磁盘") != NULL);
    CHECK(strstr(buf, "级别: 严重 (CRIT)") != NULL);
    CHECK(strstr(buf, "阈值: 80.00") != NULL);
    CHECK(strstr(buf, "持续时长: 12.50 秒") != NULL);
    CHECK(strstr(buf, "Host:") == NULL);
    CHECK(strstr(buf, "[mtrtool 告警]") != NULL);

    /* All localized rule names (zh/en) */
    static const char *const k_rules[6] = {"cpu", "memory", "swap",
                                           "disk", "io_busy", "await"};
    static const char *const k_zh_rules[6] = {"CPU", "内存", "Swap",
                                              "磁盘", "IO 繁忙", "IO 等待"};
    static const char *const k_en_rules[6] = {"CPU", "Memory", "Swap",
                                              "Disk", "IO Busy", "IO Await"};
    for (int i = 0; i < 6; i++) {
        snprintf(alert.rule_name, sizeof(alert.rule_name), "%s", k_rules[i]);
        snprintf(cfg.language, sizeof(cfg.language), "%s", "zh");
        CHECK(feishu_build_payload(&alert, &cfg, buf, sizeof(buf)) == MTRTOOL_OK);
        char needle[64];
        snprintf(needle, sizeof(needle), "规则: %s", k_zh_rules[i]);
        CHECK(strstr(buf, needle) != NULL);
        snprintf(cfg.language, sizeof(cfg.language), "%s", "en");
        CHECK(feishu_build_payload(&alert, &cfg, buf, sizeof(buf)) == MTRTOOL_OK);
        snprintf(needle, sizeof(needle), "Rule: %s", k_en_rules[i]);
        CHECK(strstr(buf, needle) != NULL);
    }
    snprintf(cfg.language, sizeof(cfg.language), "%s", "en");
    snprintf(alert.rule_name, sizeof(alert.rule_name), "%s", "memory");

    /* Explicit signed payload with known timestamp and signature */
    snprintf(cfg.feishu_secret, sizeof(cfg.feishu_secret), "%s", "secret");
    alert.timestamp = 1700000000.0;
    CHECK(feishu_build_signed_payload(&alert, &cfg, "1700000000", buf,
                                      sizeof(buf)) == MTRTOOL_OK);
    CHECK(json_is_valid(buf));
    CHECK(strstr(buf, "\"timestamp\":\"1700000000\"") != NULL);
    CHECK(strstr(buf,
                 "\"sign\":\"fiWS2+gh28DOydAv7hzONH/mDn9+b1Y4Y5ivXWXy8vA=\"") !=
          NULL);
    char ts[64], sig[128], expect[128];
    CHECK(json_extract_string_field(buf, "timestamp", ts, sizeof(ts)) == 1);
    CHECK(strcmp(ts, "1700000000") == 0);
    CHECK(json_extract_string_field(buf, "sign", sig, sizeof(sig)) == 1);
    CHECK(feishu_sign(ts, "secret", expect, sizeof(expect)) == MTRTOOL_OK);
    CHECK(strcmp(sig, expect) == 0);
    CHECK(feishu_build_signed_payload(&alert, &cfg, "1700000000", buf, 16) < 0);
    CHECK(feishu_build_signed_payload(&alert, &cfg, "", buf, sizeof(buf)) < 0);
    CHECK(feishu_build_signed_payload(&alert, &cfg, NULL, buf, sizeof(buf)) < 0);
    config_t nosec = cfg;
    nosec.feishu_secret[0] = '\0';
    CHECK(feishu_build_signed_payload(&alert, &nosec, "1700000000", buf,
                                      sizeof(buf)) < 0);

    /* build_payload with a secret signs using the current epoch timestamp */
    cfg.feishu_secret[0] = '\0';
    CHECK(feishu_build_payload(&alert, &cfg, buf, sizeof(buf)) == MTRTOOL_OK);
    CHECK(strstr(buf, "\"timestamp\"") == NULL);
    snprintf(cfg.feishu_secret, sizeof(cfg.feishu_secret), "%s", "secret");
    CHECK(feishu_build_payload(&alert, &cfg, buf, sizeof(buf)) == MTRTOOL_OK);
    CHECK(json_is_valid(buf));
    CHECK(json_extract_string_field(buf, "timestamp", ts, sizeof(ts)) == 1);
    CHECK(json_extract_string_field(buf, "sign", sig, sizeof(sig)) == 1);
    CHECK(strlen(ts) > 0);
    for (const char *p = ts; *p; p++) CHECK(*p >= '0' && *p <= '9');
    CHECK(feishu_sign(ts, "secret", expect, sizeof(expect)) == MTRTOOL_OK);
    CHECK(strcmp(sig, expect) == 0);

    /* Buffer overflow / argument validation */
    char small[32];
    memset(small, 0xAA, sizeof(small));
    CHECK(feishu_build_payload(&alert, &cfg, small, sizeof(small)) ==
          MTRTOOL_ERR_BUFFER);
    CHECK(small[0] == '\0');
    CHECK(feishu_build_payload(NULL, &cfg, buf, sizeof(buf)) < 0);
    CHECK(feishu_build_payload(&alert, NULL, buf, sizeof(buf)) < 0);
    CHECK(feishu_build_payload(&alert, &cfg, NULL, sizeof(buf)) < 0);
    CHECK(feishu_build_payload(&alert, &cfg, buf, 0) < 0);

    /* Test message payload (localized, signed when secret set) */
    nosec = cfg;
    nosec.feishu_secret[0] = '\0';
    snprintf(nosec.language, sizeof(nosec.language), "%s", "en");
    CHECK(feishu_build_test_payload(&nosec, buf, sizeof(buf)) == MTRTOOL_OK);
    CHECK(json_is_valid(buf));
    CHECK(strstr(buf, "mtrtool test message") != NULL);
    CHECK(strstr(buf, "Host: ") != NULL);
    CHECK(strstr(buf, "\"timestamp\"") == NULL);
    CHECK(strstr(buf, "\"sign\"") == NULL);
    snprintf(nosec.language, sizeof(nosec.language), "%s", "zh");
    CHECK(feishu_build_test_payload(&nosec, buf, sizeof(buf)) == MTRTOOL_OK);
    CHECK(json_is_valid(buf));
    CHECK(strstr(buf, "mtrtool 测试消息") != NULL);
    CHECK(strstr(buf, "主机: ") != NULL);
    CHECK(feishu_build_test_payload(&cfg, buf, sizeof(buf)) == MTRTOOL_OK);
    CHECK(json_is_valid(buf));
    CHECK(strstr(buf, "\"timestamp\":\"") != NULL);
    CHECK(strstr(buf, "\"sign\":\"") != NULL);
    CHECK(feishu_build_test_payload(NULL, buf, sizeof(buf)) < 0);
    CHECK(feishu_build_test_payload(&cfg, buf, 8) == MTRTOOL_ERR_BUFFER);
    CHECK(strstr(buf, "secret") == NULL);

    i18n_set_lang(I18N_LANG_ZH);
}

/* ---------------- v0.3 Feishu send / fake curl tests ---------------- */

static void test_feishu_send_fake_curl(void) {
    saved_env_t saved[FAKE_ENV_COUNT];
    save_fake_env_all(saved);
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) {
        write_fake_env_restore_all(saved);
        return;
    }
    char script[1024], log[1024], pidlog[1024], outfile[1024];
    char binscript[1024], binfile[1024];
    snprintf(script, sizeof(script), "%.900s/fake_curl.sh", root);
    snprintf(log, sizeof(log), "%.900s/curl.log", root);
    snprintf(pidlog, sizeof(pidlog), "%.900s/curl.pids", root);
    snprintf(outfile, sizeof(outfile), "%.900s/stdout.txt", root);
    snprintf(binscript, sizeof(binscript), "%.900s/fake_curl_bin.sh", root);
    snprintf(binfile, sizeof(binfile), "%.900s/response.bin", root);
    write_fake_curl_script(script);
    configure_fake_curl_env(script, log);

    config_t cfg;
    config_set_defaults(&cfg);
    snprintf(cfg.language, sizeof(cfg.language), "%s", "en");
    snprintf(cfg.feishu_webhook, sizeof(cfg.feishu_webhook), "%s",
             "https://example.invalid/hook?token=wsecret");
    snprintf(cfg.feishu_secret, sizeof(cfg.feishu_secret), "%s",
             "topsecret123");
    cfg.feishu_timeout_seconds = 2;
    char err[512];

    /* Precondition validation: no child process should be spawned. */
    config_t badcfg = cfg;
    badcfg.feishu_webhook[0] = '\0';
    CHECK(feishu_send_test(&badcfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "webhook is not configured") != NULL);
    CHECK(strstr(err, "example.invalid") == NULL);
    snprintf(badcfg.feishu_webhook, sizeof(badcfg.feishu_webhook), "%s",
             "ftp://example.invalid/hook");
    CHECK(feishu_send_test(&badcfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "invalid Feishu webhook") != NULL);
    snprintf(badcfg.feishu_webhook, sizeof(badcfg.feishu_webhook), "%s",
             "http://example.invalid/hook");
    CHECK(feishu_send_test(&badcfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "https://") != NULL);
    CHECK(strstr(err, "insecure http:// is rejected") != NULL);
    snprintf(badcfg.language, sizeof(badcfg.language), "%s", "zh");
    CHECK(feishu_send_test(&badcfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "https://") != NULL);
    snprintf(badcfg.language, sizeof(badcfg.language), "%s", "en");
    snprintf(badcfg.feishu_webhook, sizeof(badcfg.feishu_webhook), "%s",
             "https://example.invalid/a b");
    CHECK(feishu_send_test(&badcfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "invalid Feishu webhook") != NULL);
    badcfg = cfg;
    badcfg.feishu_timeout_seconds = 0;
    CHECK(feishu_send_test(&badcfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "timeout_seconds must be positive") != NULL);
    badcfg = cfg;
    snprintf(badcfg.language, sizeof(badcfg.language), "%s", "zh");
    badcfg.feishu_webhook[0] = '\0';
    CHECK(feishu_send_test(&badcfg, err, sizeof(err)) < 0);
    CHECK(strcmp(err, i18n_get_for(I18N_LANG_ZH,
                                   "feishu.err.webhook_missing")) == 0);
    feishu_alert_t alert;
    memset(&alert, 0, sizeof(alert));
    snprintf(alert.hostname, sizeof(alert.hostname), "%s", "node-alert");
    snprintf(alert.rule_name, sizeof(alert.rule_name), "%s", "cpu");
    alert.level = ALERT_LEVEL_WARN;
    alert.value = 95.0;
    alert.threshold = 90.0;
    alert.duration_seconds = 7.0;
    alert.timestamp = 1700000000.0;
    snprintf(alert.message, sizeof(alert.message), "%s", "FIRING");
    CHECK(feishu_send_alert(&badcfg, &alert, err, sizeof(err)) < 0);
    CHECK(strcmp(err, i18n_get_for(I18N_LANG_ZH,
                                   "feishu.err.webhook_missing")) == 0);

    /* Successful synchronous test send via fake curl. */
    CHECK(write_text_file(log, "") == 0);
    setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    unsetenv("FAKE_CURL_EXIT");
    unsetenv("FAKE_CURL_SLEEP");
    unsetenv("FAKE_CURL_PIDLOG");
    int saved_stdout = -1;
    CHECK(capture_stdout_begin(outfile, &saved_stdout) == 0);
    int rc = feishu_send_test(&cfg, err, sizeof(err));
    capture_stdout_end(saved_stdout);
    CHECK(rc == MTRTOOL_OK);
    char outbuf[4096];
    CHECK(read_text_file_test(outfile, outbuf, sizeof(outbuf)) > 0);
    CHECK(strstr(outbuf, "Feishu test message sent successfully") != NULL);
    CHECK(strstr(outbuf, "topsecret123") == NULL);
    CHECK(strstr(outbuf, "example.invalid") == NULL);
    char logbuf[65536];
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(strstr(logbuf, "ARGS: [-q]") == logbuf);
    CHECK(strstr(logbuf, "[--globoff]") != NULL);
    CHECK(strstr(logbuf, "[--proto] [=https]") != NULL);
    CHECK(strstr(logbuf, "[--proto-redir] [=https]") != NULL);
    CHECK(strstr(logbuf, "[--max-redirs] [0]") != NULL);
    CHECK(strstr(logbuf, "[--silent]") != NULL);
    CHECK(strstr(logbuf, "[--show-error]") != NULL);
    CHECK(strstr(logbuf, "[--max-time] [2]") != NULL);
    CHECK(strstr(logbuf, "[-X] [POST]") != NULL);
    CHECK(strstr(logbuf, "[Content-Type: application/json]") != NULL);
    CHECK(strstr(logbuf, "[-K] [-]") != NULL);
    CHECK(strstr(logbuf, "[--data-binary] [@/dev/fd/3]") != NULL);
    CHECK(strstr(logbuf, "[https://example.invalid/hook?token=wsecret]") == NULL);
    CHECK(strstr(logbuf, "CFG:url = \"https://example.invalid/hook?token=wsecret\"") != NULL);
    CHECK(strstr(logbuf, "topsecret123") == NULL);
    char body[16384];
    CHECK(extract_body_from_log(logbuf, body, sizeof(body)) == 1);
    CHECK(json_is_valid(body));
    CHECK(strstr(body, "\"msg_type\":\"text\"") != NULL);
    CHECK(strstr(body, "mtrtool test message") != NULL);
    char host[128];
    CHECK(gethostname(host, sizeof(host)) == 0);
    host[sizeof(host) - 1] = '\0';
    CHECK(strstr(body, "Host: ") != NULL);
    CHECK(strstr(body, host) != NULL);
    CHECK(strstr(body, "topsecret123") == NULL);
    char ts[64], sig[128], expect[128];
    CHECK(json_extract_string_field(body, "timestamp", ts, sizeof(ts)) == 1);
    CHECK(json_extract_string_field(body, "sign", sig, sizeof(sig)) == 1);
    CHECK(feishu_sign(ts, "topsecret123", expect, sizeof(expect)) == MTRTOOL_OK);
    CHECK(strcmp(sig, expect) == 0);

    /* Transport hardening: HTTP status participates in delivery judgement and
     * the curl child gets a minimal environment (no credentials). */
    {
        char envlog[1024];
        snprintf(envlog, sizeof(envlog), "%.900s/curl.env", root);
        saved_env_t sv_proxy = save_env_var("https_proxy");
        saved_env_t sv_unrelated = save_env_var("UNRELATED_TEST_SECRET");
        setenv("FAKE_CURL_ENVLOG", envlog, 1);
        setenv("https_proxy", "http://proxy.invalid:3128", 1);
        setenv("UNRELATED_TEST_SECRET", "must-not-leak", 1);
        setenv("MTRTOOL_FEISHU_SECRET", "envsecret-should-not-pass", 1);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        setenv("FAKE_CURL_STATUS", "500", 1);
        unsetenv("FAKE_CURL_EXIT");
        err[0] = '\0';
        rc = feishu_send_test(&cfg, err, sizeof(err));
        CHECK(rc < 0);
        CHECK(strstr(err, "HTTP status 500") != NULL);
        CHECK(strstr(err, "topsecret123") == NULL);
        char envbuf[16384];
        CHECK(read_text_file_test(envlog, envbuf, sizeof(envbuf)) > 0);
        CHECK(strstr(envbuf, "PATH=") != NULL);
        CHECK(strstr(envbuf, "https_proxy=http://proxy.invalid:3128") != NULL);
        CHECK(strstr(envbuf, "FAKE_CURL_STATUS=500") != NULL);
        CHECK(strstr(envbuf, "MTRTOOL_FEISHU_WEBHOOK=") == NULL);
        CHECK(strstr(envbuf, "MTRTOOL_FEISHU_SECRET=") == NULL);
        CHECK(strstr(envbuf, "MTRTOOL_CURL_PATH=") == NULL);
        CHECK(strstr(envbuf, "UNRELATED_TEST_SECRET=") == NULL);
        CHECK(strstr(envbuf, "HOME=") == NULL);
        CHECK(strstr(envbuf, "envsecret-should-not-pass") == NULL);

        /* Redirects are not followed and non-2xx statuses never succeed even
         * with a Feishu success-shaped body. */
        setenv("FAKE_CURL_STATUS", "302", 1);
        err[0] = '\0';
        CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
        CHECK(strstr(err, "HTTP status 302") != NULL);
        setenv("FAKE_CURL_STATUS", "201", 1);
        setenv("FAKE_CURL_BODY", "{\"code\":0}", 1);
        int saved_stdout2 = -1;
        CHECK(capture_stdout_begin(outfile, &saved_stdout2) == 0);
        rc = feishu_send_test(&cfg, err, sizeof(err));
        capture_stdout_end(saved_stdout2);
        CHECK(rc == MTRTOOL_OK);
        unsetenv("FAKE_CURL_STATUS");
        unsetenv("FAKE_CURL_ENVLOG");
        restore_env_var("https_proxy", &sv_proxy);
        restore_env_var("UNRELATED_TEST_SECRET", &sv_unrelated);
        unsetenv("MTRTOOL_FEISHU_SECRET");
        unsetenv("FAKE_CURL_BODY");
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    }

    /* Missing/malformed HTTP status suffix is a failure even with exit 0 and
       a valid success-shaped JSON body. */
    {
        char nostatus[1024];
        snprintf(nostatus, sizeof(nostatus), "%.900s/nostatus_curl.sh", root);
        write_exec_script(nostatus,
            "#!/bin/sh\n"
            "cat >/dev/null\n"
            "printf '%s' '{\"code\":0,\"msg\":\"success\"}'\n"
            "exit 0\n");
        saved_env_t sv_curl = save_env_var("MTRTOOL_CURL_PATH");
        setenv("MTRTOOL_CURL_PATH", nostatus, 1);
        err[0] = '\0';
        CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
        CHECK(strstr(err, "no valid HTTP status") != NULL);
        restore_env_var("MTRTOOL_CURL_PATH", &sv_curl);
    }

    /* Strict JSON response validation: require valid JSON with top-level
     * numeric code == 0 or StatusCode == 0; reject nested/string/malformed. */
    struct {
        const char *body;
        int expect_ok;
    } resp_cases[] = {
        {"{\"StatusCode\":0,\"StatusMessage\":\"success\"}", 1},
        {"{\"code\":0.0}", 1},
        {"{\"StatusCode\": 0 }", 1},
        {"{\"code\":0e0}", 1},
        {"{\"code\":-0}", 1},
        {"{\"code\":0,\"data\":{\"code\":1}}", 1},
        {"{\"code\":1,\"StatusCode\":0}", 1},
        {"{\"code\":0,\"StatusCode\":1}", 1},
        {"{\"code\":0,\"arr\":[1,2,{\"code\":0}]}", 1},
        {"{\"cod\\u0065\":0}", 1},
        {"{\"code\":0,\"big\":123456789012345678901234567890,"
         "\"neg\":-1.25e-3}", 1},
        {"{\"code\":1,\"data\":{\"code\":0}}", 0},
        {"{\"StatusCode\":1,\"data\":{\"code\":0}}", 0},
        {"{\"data\":{\"code\":0}}", 0},
        {"{\"code\":\"0\"}", 0},
        {"{\"StatusCode\":\"0\"}", 0},
        {"{\"code\":true}", 0},
        {"{\"code\":null}", 0},
        {"{\"code\":{}}", 0},
        {"{\"code\":0,}", 0},
        {"{\"code\":0", 0},
        {"{\"code\":00}", 0},
        {"{\"code\":01}", 0},
        {"{\"code\":0.}", 0},
        {"{\"code\":0e}", 0},
        {"{\"code\":+0}", 0},
        {"{\"code\":0} trailing", 0},
        {"{\"code\":0,\"x\":}", 0},
        {"{\"code\":0,\"msg\":\"unterminated}", 0},
        {"not json code:0", 0},
        {"[{\"code\":0}]", 0},
        {"null", 0},
        {"{\"code\":0,\"bad\":\"\x01\"}", 0},
    };
    CHECK(capture_stdout_begin(outfile, &saved_stdout) == 0);
    for (size_t i = 0; i < sizeof(resp_cases) / sizeof(resp_cases[0]); i++) {
        setenv("FAKE_CURL_BODY", resp_cases[i].body, 1);
        unsetenv("FAKE_CURL_EXIT");
        err[0] = '\0';
        rc = feishu_send_test(&cfg, err, sizeof(err));
        if (resp_cases[i].expect_ok) {
            CHECK(rc == MTRTOOL_OK);
        } else {
            CHECK(rc != MTRTOOL_OK);
            CHECK(err[0] != '\0');
            CHECK(strstr(err, "topsecret123") == NULL);
            CHECK(strstr(err, "example.invalid") == NULL);
        }
    }
    capture_stdout_end(saved_stdout);

    /* Response capture limits and embedded NUL bytes: truncated/oversized or
     * NUL-containing responses must fail even when the captured prefix is
     * complete valid JSON such as {"code":0}. */
    write_exec_script(binscript,
        "#!/bin/sh\n"
        "cat >/dev/null\n"
        "cat \"${FAKE_CURL_BIN_FILE}\"\nprintf '\\n200'\n");
    setenv("MTRTOOL_CURL_PATH", binscript, 1);
    setenv("FAKE_CURL_BIN_FILE", binfile, 1);
    char bigbody[6000];
    const char prefix[] = "{\"code\":0}";
    size_t plen = strlen(prefix);
    memcpy(bigbody, prefix, plen);
    /* Under capture cap: 10 + 4000 spaces = 4010 bytes -> complete JSON + ws */
    memset(bigbody + plen, ' ', 4000);
    CHECK(write_binary_file(binfile, bigbody, plen + 4000) == 0);
    CHECK(capture_stdout_begin(outfile, &saved_stdout) == 0);
    rc = feishu_send_test(&cfg, err, sizeof(err));
    capture_stdout_end(saved_stdout);
    CHECK(rc == MTRTOOL_OK);
    /* Exact captured maximum 4095 bytes (10 + 4085 spaces) -> complete */
    memset(bigbody + plen, ' ', 4085);
    CHECK(write_binary_file(binfile, bigbody, plen + 4085) == 0);
    CHECK(capture_stdout_begin(outfile, &saved_stdout) == 0);
    rc = feishu_send_test(&cfg, err, sizeof(err));
    capture_stdout_end(saved_stdout);
    CHECK(rc == MTRTOOL_OK);
    /* 4096 bytes (10 + 4086 spaces) -> truncated; prefix is valid JSON but
     * must not be parsed as success. */
    memset(bigbody + plen, ' ', 4086);
    CHECK(write_binary_file(binfile, bigbody, plen + 4086) == 0);
    err[0] = '\0';
    CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "truncated") != NULL);
    CHECK(strstr(err, "topsecret123") == NULL);
    CHECK(strstr(err, "example.invalid") == NULL);
    /* {"code":0} followed by >4096 bytes of trailing data -> fail */
    memset(bigbody + plen, ' ', 5000);
    CHECK(write_binary_file(binfile, bigbody, plen + 5000) == 0);
    CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "truncated") != NULL);
    /* >4096-byte complete-looking padded JSON is truncated -> fail */
    {
        char jsonbody[5200];
        int jn = snprintf(jsonbody, sizeof(jsonbody), "{\"code\":0,\"pad\":\"");
        CHECK(jn > 0 && jn < 100);
        memset(jsonbody + jn, 'a', 5000);
        jsonbody[jn + 5000] = '"';
        jsonbody[jn + 5001] = '}';
        CHECK(write_binary_file(binfile, jsonbody, (size_t)jn + 5002) == 0);
        CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
        CHECK(strstr(err, "truncated") != NULL);
    }
    /* Embedded NUL after valid {"code":0} must fail (no prefix parsing). */
    {
        const char nulbody[] = "{\"code\":0}\0{\"code\":0}";
        CHECK(write_binary_file(binfile, nulbody, sizeof(nulbody) - 1) == 0);
        err[0] = '\0';
        CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
        CHECK(strstr(err, "NUL") != NULL);
        CHECK(strstr(err, "topsecret123") == NULL);
    }
    /* Embedded NUL inside a JSON string followed by code:0 -> fail. */
    {
        const char nulbody2[] = "{\"msg\":\"a\0b\",\"code\":0}";
        CHECK(write_binary_file(binfile, nulbody2, sizeof(nulbody2) - 1) == 0);
        CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
        CHECK(strstr(err, "NUL") != NULL);
    }
    /* Leading NUL before valid JSON -> fail. */
    {
        const char nulbody3[] = "\0{\"code\":0}";
        CHECK(write_binary_file(binfile, nulbody3, sizeof(nulbody3) - 1) == 0);
        CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
        CHECK(strstr(err, "NUL") != NULL);
    }
    /* Async path applies the same overflow/NUL rejection. */
    {
        memset(bigbody + plen, ' ', 5000);
        CHECK(write_binary_file(binfile, bigbody, plen + 5000) == 0);
        err[0] = '\0';
        CHECK(feishu_send_alert(&cfg, &alert, err, sizeof(err)) == MTRTOOL_OK);
        int adone = 0;
        for (int i = 0; i < 300; i++) {
            if (feishu_poll_async() == 1) {
                adone = 1;
                break;
            }
            usleep(10000);
        }
        CHECK(adone == 1);
        CHECK(feishu_async_state() == FEISHU_ASYNC_FAILED);
        CHECK(strstr(feishu_async_message(), "truncated") != NULL);
    }
    /* stdout is the response body; stderr is captured separately and used
     * only for redacted diagnostics. */
    {
        char stream_script[1024];
        snprintf(stream_script, sizeof(stream_script), "%.900s/stream_curl.sh",
                 root);
        /* stdout empty + stderr contains success-looking JSON -> failure */
        write_exec_script(stream_script,
            "#!/bin/sh\n"
            "cat >/dev/null\n"
            "printf '\\n200'\nprintf '%s' '{\"code\":0,\"msg\":\"success\"}' >&2\n"
            "exit 0\n");
        setenv("MTRTOOL_CURL_PATH", stream_script, 1);
        err[0] = '\0';
        CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
        CHECK(strstr(err, "empty response") != NULL);
        CHECK(strstr(err, "topsecret123") == NULL);
        /* stdout success JSON + stderr plain text -> success (stderr ignored) */
        write_exec_script(stream_script,
            "#!/bin/sh\n"
            "cat >/dev/null\n"
            "printf '%s' '{\"code\":0}'\nprintf '\\n200'\n"
            "printf '%s' 'diagnostic warning' >&2\n"
            "exit 0\n");
        CHECK(capture_stdout_begin(outfile, &saved_stdout) == 0);
        rc = feishu_send_test(&cfg, err, sizeof(err));
        capture_stdout_end(saved_stdout);
        CHECK(rc == MTRTOOL_OK);
        /* stdout success JSON + stderr non-success JSON -> success */
        write_exec_script(stream_script,
            "#!/bin/sh\n"
            "cat >/dev/null\n"
            "printf '%s' '{\"code\":0}'\nprintf '\\n200'\n"
            "printf '%s' '{\"code\":1}' >&2\n"
            "exit 0\n");
        CHECK(capture_stdout_begin(outfile, &saved_stdout) == 0);
        rc = feishu_send_test(&cfg, err, sizeof(err));
        capture_stdout_end(saved_stdout);
        CHECK(rc == MTRTOOL_OK);
        /* curl non-zero, stdout empty, stderr diagnostic echoes secret/webhook:
         * failure reason comes from redacted stderr. */
        write_exec_script(stream_script,
            "#!/bin/sh\n"
            "cat >/dev/null\n"
            "printf '%s' '{\"code\":1,\"msg\":\"bad topsecret123 "
            "https://example.invalid/hook?token=wsecret\"}' >&2\n"
            "exit 1\n");
        err[0] = '\0';
        CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
        CHECK(strstr(err, "curl exit code 1") != NULL);
        CHECK(strstr(err, "[redacted]") != NULL);
        CHECK(strstr(err, "topsecret123") == NULL);
        CHECK(strstr(err, "example.invalid/hook") == NULL);
        CHECK(strstr(err, "wsecret") == NULL);

        /* Both stdout and stderr over capture limits: must drain both without
         * deadlock and fail because stdout response is truncated. */
        char errbig[1024];
        snprintf(errbig, sizeof(errbig), "%.900s/response.err", root);
        char *bigbuf = malloc(100000);
        CHECK(bigbuf != NULL);
        if (bigbuf) {
            memcpy(bigbuf, "{\"code\":0}", 10);
            memset(bigbuf + 10, 'o', 100000 - 10);
            CHECK(write_binary_file(binfile, bigbuf, 100000) == 0);
            memset(bigbuf, 'e', 100000);
            CHECK(write_binary_file(errbig, bigbuf, 100000) == 0);
            write_exec_script(stream_script,
                "#!/bin/sh\n"
                "cat >/dev/null\n"
                "cat \"$FAKE_OUT_FILE\"\n"
                "printf '\\n200'\n"
                "cat \"$FAKE_ERR_FILE\" >&2\n");
            setenv("FAKE_OUT_FILE", binfile, 1);
            setenv("FAKE_ERR_FILE", errbig, 1);
            setenv("MTRTOOL_CURL_PATH", stream_script, 1);
            double t0 = test_mono_s();
            err[0] = '\0';
            rc = feishu_send_test(&cfg, err, sizeof(err));
            double dt = test_mono_s() - t0;
            CHECK(rc < 0);
            CHECK(strstr(err, "truncated") != NULL);
            CHECK(dt < 4.0);

            /* stdout success JSON + stderr over limit: stdout alone decides
             * success, stderr excess is discarded while keeping the pipe
             * drained (no deadlock). */
            CHECK(write_binary_file(binfile, "{\"code\":0}", 10) == 0);
            t0 = test_mono_s();
            CHECK(capture_stdout_begin(outfile, &saved_stdout) == 0);
            rc = feishu_send_test(&cfg, err, sizeof(err));
            capture_stdout_end(saved_stdout);
            dt = test_mono_s() - t0;
            CHECK(rc == MTRTOOL_OK);
            CHECK(dt < 4.0);
            free(bigbuf);
        }
        unsetenv("FAKE_OUT_FILE");
        unsetenv("FAKE_ERR_FILE");
        setenv("MTRTOOL_CURL_PATH", binscript, 1);
    }

    /* Response JSON must be valid UTF-8: reject invalid raw bytes, overlong
     * forms, encoded surrogates, out-of-range sequences and unpaired \u
     * surrogates; accept valid UTF-8 and surrogate pairs. */
    {
        static const struct {
            const char *body;
            int expect_ok;
        } utf8_cases[] = {
            {"{\"code\":0,\"message\":\"\xff\"}", 0},
            {"{\"code\":0,\"message\":\"\xc3\x28\"}", 0},
            {"{\"code\":0,\"message\":\"\xe2\x82\"}", 0},
            {"{\"code\":0,\"message\":\"\xed\xa0\x80\"}", 0},
            {"{\"code\":0,\"message\":\"\xf0\x82\x82\xac\"}", 0},
            {"{\"code\":0,\"message\":\"\xf5\x80\x80\x80\"}", 0},
            {"{\"\xff\":1,\"code\":0}", 0},
            {"{\"code\":0,\"message\":\"\\ud800\"}", 0},
            {"{\"code\":0,\"message\":\"\\udc00\"}", 0},
            {"{\"code\":0,\"message\":\"\\ud800\\u0041\"}", 0},
            {"{\"code\":0,\"message\":\"中文\"}", 1},
            {"{\"code\":0,\"message\":\"\xf0\x9f\x98\x80\"}", 1},
            {"{\"code\":0,\"message\":\"\\ud83d\\ude00\"}", 1},
            {"{\"code\":0,\"message\":\"\\u00e9\"}", 1},
        };
        setenv("MTRTOOL_CURL_PATH", binscript, 1);
        setenv("FAKE_CURL_BIN_FILE", binfile, 1);
        CHECK(capture_stdout_begin(outfile, &saved_stdout) == 0);
        for (size_t i = 0; i < sizeof(utf8_cases) / sizeof(utf8_cases[0]);
             i++) {
            size_t blen = strlen(utf8_cases[i].body);
            CHECK(write_binary_file(binfile, utf8_cases[i].body, blen) == 0);
            err[0] = '\0';
            rc = feishu_send_test(&cfg, err, sizeof(err));
            if (utf8_cases[i].expect_ok) {
                CHECK(rc == MTRTOOL_OK);
            } else {
                CHECK(rc != MTRTOOL_OK);
                CHECK(err[0] != '\0');
                CHECK(strstr(err, "topsecret123") == NULL);
            }
        }
        capture_stdout_end(saved_stdout);
    }

    setenv("MTRTOOL_CURL_PATH", script, 1);
    unsetenv("FAKE_CURL_BIN_FILE");

    /* Empty response with exit 0 is a failure. */
    setenv("FAKE_CURL_BODY", "", 1);
    CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "empty response") != NULL);
    CHECK(strstr(err, "topsecret123") == NULL);
    CHECK(strstr(err, "example.invalid") == NULL);
    CHECK(strstr(err, "wsecret") == NULL);

    /* Response with code != 0 and echoed secret/webhook is redacted. */
    setenv("FAKE_CURL_BODY",
           "{\"code\":1,\"msg\":\"bad topsecret123 "
           "https://example.invalid/hook?token=wsecret\"}", 1);
    unsetenv("FAKE_CURL_EXIT");
    CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "did not confirm success") != NULL);
    CHECK(strstr(err, "[redacted]") != NULL);
    CHECK(strstr(err, "topsecret123") == NULL);
    CHECK(strstr(err, "example.invalid/hook") == NULL);
    CHECK(strstr(err, "wsecret") == NULL);

    /* Response with code:0 but non-zero curl exit is still a failure. */
    setenv("FAKE_CURL_BODY", "{\"code\":0}", 1);
    setenv("FAKE_CURL_EXIT", "1", 1);
    CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "curl exit code 1") != NULL);
    setenv("FAKE_CURL_BODY", "", 1);
    setenv("FAKE_CURL_EXIT", "3", 1);
    CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "curl exit code 3") != NULL);

    /* Non-JSON response with exit 0 fails. */
    setenv("FAKE_CURL_BODY", "not json at all", 1);
    unsetenv("FAKE_CURL_EXIT");
    CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "did not confirm success") != NULL);
    CHECK(strstr(err, "not json at all") != NULL);

    /* Async alert send: and single in-flight busy rejection. */
    CHECK(write_text_file(log, "") == 0);
    setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    unsetenv("FAKE_CURL_EXIT");
    err[0] = '\0';
    CHECK(feishu_send_alert(&cfg, &alert, err, sizeof(err)) == MTRTOOL_OK);
    CHECK(feishu_has_async() == 1);
    CHECK(feishu_async_state() == FEISHU_ASYNC_RUNNING);
    CHECK(feishu_send_alert(&cfg, &alert, err, sizeof(err)) ==
          MTRTOOL_ERR_BUSY);
    CHECK(strstr(err, "already in progress") != NULL);
    int done = 0;
    for (int i = 0; i < 300; i++) {
        if (feishu_poll_async() == 1) {
            done = 1;
            break;
        }
        usleep(10000);
    }
    CHECK(done == 1);
    CHECK(feishu_has_async() == 0);
    CHECK(feishu_async_state() == FEISHU_ASYNC_SUCCESS);
    CHECK(feishu_async_message()[0] != '\0');
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(extract_body_from_log(logbuf, body, sizeof(body)) == 1);
    CHECK(json_is_valid(body));
    CHECK(strstr(body, "node-alert") != NULL);
    CHECK(strstr(body, "Rule: CPU") != NULL);
    CHECK(strstr(body, "Level: WARN") != NULL);
    CHECK(strstr(body, "95.00") != NULL);
    CHECK(strstr(body, "90.00") != NULL);
    CHECK(strstr(body, "Note: FIRING") != NULL);

    /* Async alert entry point also rejects HTTP 500 + success-shaped JSON. */
    setenv("FAKE_CURL_STATUS", "500", 1);
    setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    unsetenv("FAKE_CURL_EXIT");
    err[0] = '\0';
    CHECK(feishu_send_alert(&cfg, &alert, err, sizeof(err)) == MTRTOOL_OK);
    done = 0;
    for (int i = 0; i < 300; i++) {
        if (feishu_poll_async() == 1) {
            done = 1;
            break;
        }
        usleep(10000);
    }
    CHECK(done == 1);
    CHECK(feishu_async_state() == FEISHU_ASYNC_FAILED);
    CHECK(strstr(feishu_async_message(), "HTTP status 500") != NULL);
    unsetenv("FAKE_CURL_STATUS");
    setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);

    /* Async cancel kills and reaps an in-flight child (no lingering pid). */
    CHECK(write_text_file(log, "") == 0);
    CHECK(write_text_file(pidlog, "") == 0);
    setenv("FAKE_CURL_SLEEP", "5", 1);
    setenv("FAKE_CURL_PIDLOG", pidlog, 1);
    err[0] = '\0';
    CHECK(feishu_send_alert(&cfg, &alert, err, sizeof(err)) == MTRTOOL_OK);
    char pidbuf[128] = {0};
    for (int i = 0; i < 200; i++) {
        (void)feishu_poll_async();
        if (read_text_file_test(pidlog, pidbuf, sizeof(pidbuf)) > 0) break;
        usleep(10000);
    }
    CHECK(pidbuf[0] != '\0');
    pid_t hanging_pid = (pid_t)strtol(pidbuf, NULL, 10);
    CHECK(hanging_pid > 0);
    CHECK(pid_is_alive(hanging_pid) == 1);
    feishu_cancel_async();
    CHECK(feishu_has_async() == 0);
    CHECK(feishu_async_state() == FEISHU_ASYNC_IDLE);
    for (int i = 0; i < 200 && pid_is_alive(hanging_pid); i++) usleep(5000);
    CHECK(pid_is_alive(hanging_pid) == 0);

    /* Synchronous timeout kills the fake curl child and reports a timeout. */
    config_t tcfg = cfg;
    tcfg.feishu_timeout_seconds = 1;
    CHECK(write_text_file(log, "") == 0);
    CHECK(write_text_file(pidlog, "") == 0);
    double t0 = test_mono_s();
    rc = feishu_send_test(&tcfg, err, sizeof(err));
    double elapsed = test_mono_s() - t0;
    CHECK(rc < 0);
    CHECK(strstr(err, "timed out") != NULL);
    CHECK(elapsed >= 0.8 && elapsed < 4.0);
    CHECK(read_text_file_test(pidlog, pidbuf, sizeof(pidbuf)) > 0);
    hanging_pid = (pid_t)strtol(pidbuf, NULL, 10);
    for (int i = 0; i < 200 && pid_is_alive(hanging_pid); i++) usleep(5000);
    CHECK(pid_is_alive(hanging_pid) == 0);

    /* Async timeout is handled by feishu_poll_async (SIGKILL + reap). */
    CHECK(write_text_file(pidlog, "") == 0);
    setenv("FAKE_CURL_BODY", "", 1);
    unsetenv("FAKE_CURL_EXIT");
    t0 = test_mono_s();
    CHECK(feishu_send_alert(&tcfg, &alert, err, sizeof(err)) == MTRTOOL_OK);
    done = 0;
    for (int i = 0; i < 500; i++) {
        if (feishu_poll_async() == 1) {
            done = 1;
            break;
        }
        usleep(10000);
    }
    elapsed = test_mono_s() - t0;
    CHECK(done == 1);
    CHECK(feishu_async_state() == FEISHU_ASYNC_FAILED);
    CHECK(strstr(feishu_async_message(), "timed out") != NULL);
    CHECK(elapsed >= 0.8 && elapsed < 4.0);
    CHECK(read_text_file_test(pidlog, pidbuf, sizeof(pidbuf)) > 0);
    hanging_pid = (pid_t)strtol(pidbuf, NULL, 10);
    for (int i = 0; i < 200 && pid_is_alive(hanging_pid); i++) usleep(5000);
    CHECK(pid_is_alive(hanging_pid) == 0);
    CHECK(feishu_has_async() == 0);

    /* Missing curl executable is reported without leaking secrets. */
    char missing[1024];
    snprintf(missing, sizeof(missing), "%.900s/no_such_curl", root);
    setenv("MTRTOOL_CURL_PATH", missing, 1);
    CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "curl executable not found") != NULL);
    CHECK(strstr(err, "topsecret123") == NULL);
    CHECK(strstr(err, "example.invalid") == NULL);

    write_fake_env_restore_all(saved);
}

/* ---------------- v0.3 CLI / test-feishu integration tests ---------------- */

static int run_mtrtool_capture_helper(const char *const argv[],
                                      int timeout_ms, const char *out_path,
                                      const char *err_path, int *code,
                                      int *sig) {
    pid_t pid = spawn_capture_argv(argv, out_path, err_path);
    if (pid < 0) return 0;
    return wait_child_exit(pid, timeout_ms, code, sig);
}

static int write_feishu_config_file(const char *path, const char *lang,
                                    const char *webhook, const char *secret,
                                    int timeout) {
    char buf[2048];
    int n = snprintf(buf, sizeof(buf),
        "[general]\nlanguage = %s\n\n"
        "[alerts]\nenabled = false\n\n"
        "[alerts.feishu]\nwebhook = %s\nsecret = %s\ntimeout_seconds = %d\n",
        lang, webhook, secret, timeout);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return -1;
    if (write_text_file(path, buf) != 0) return -1;
    chmod(path, 0600);
    return 0;
}

static void test_cli_help_version(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char out[1024], err[1024];
    snprintf(out, sizeof(out), "%.900s/out.txt", root);
    snprintf(err, sizeof(err), "%.900s/err.txt", root);
    char buf[16384];

    const char *v_argv[] = {MTRTOOL_TEST_BIN, "--version", NULL};
    int code = -1, sig = 0;
    CHECK(run_mtrtool_capture_helper(v_argv, 5000, out, err, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(out, buf, sizeof(buf)) > 0);
    CHECK(strstr(buf, "mtrtool 0.5.3") != NULL);

    const char *h_en[] = {MTRTOOL_TEST_BIN, "--help", "--lang", "en", NULL};
    CHECK(run_mtrtool_capture_helper(h_en, 5000, out, err, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(out, buf, sizeof(buf)) > 0);
    CHECK(strstr(buf, "Run as the persistent monitoring daemon") != NULL);
    CHECK(strstr(buf, "Export stored history as CSV") != NULL);
    CHECK(strstr(buf, "Generate the past-24h health report") != NULL);
    CHECK(strstr(buf, "Compatibility alias for daemon") != NULL);
    CHECK(strstr(buf, "Send a test message to the configured Feishu webhook") != NULL);
    CHECK(strstr(buf, "v0.3") == NULL);
    CHECK(strstr(buf, "not implemented") == NULL);

    const char *h_zh[] = {MTRTOOL_TEST_BIN, "--help", "--lang", "zh", NULL};
    CHECK(run_mtrtool_capture_helper(h_zh, 5000, out, err, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(out, buf, sizeof(buf)) > 0);
    CHECK(strstr(buf, "常驻监控守护进程") != NULL);
    CHECK(strstr(buf, "导出为 CSV") != NULL);
    CHECK(strstr(buf, "体检报告") != NULL);
    CHECK(strstr(buf, "daemon 的兼容别名") != NULL);
    CHECK(strstr(buf, "发送测试消息") != NULL);
    CHECK(strstr(buf, "v0.3") == NULL);
}

static void test_feishu_cli_integration(void) {
    saved_env_t saved[FAKE_ENV_COUNT];
    save_fake_env_all(saved);
    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) {
        write_fake_env_restore_all(saved);
        return;
    }
    char script[1024], log[1024], out[1024], err[1024];
    char cfg_en[1024], cfg_zh[1024], cfg_badhost_en[1024], cfg_badhost_zh[1024];
    snprintf(script, sizeof(script), "%.900s/fake_curl.sh", root);
    snprintf(log, sizeof(log), "%.900s/curl.log", root);
    snprintf(out, sizeof(out), "%.900s/out.txt", root);
    snprintf(err, sizeof(err), "%.900s/err.txt", root);
    snprintf(cfg_en, sizeof(cfg_en), "%.900s/feishu_en.ini", root);
    snprintf(cfg_zh, sizeof(cfg_zh), "%.900s/feishu_zh.ini", root);
    snprintf(cfg_badhost_en, sizeof(cfg_badhost_en),
             "%.900s/feishu_badhost_en.ini", root);
    snprintf(cfg_badhost_zh, sizeof(cfg_badhost_zh),
             "%.900s/feishu_badhost_zh.ini", root);
    write_fake_curl_script(script);
    configure_fake_curl_env(script, log);
    const char *webhook = "https://example.invalid/hook?token=clisecret";
    const char *secret = "clisecretval";
    CHECK(write_feishu_config_file(cfg_en, "en", webhook, secret, 2) == 0);
    CHECK(write_feishu_config_file(cfg_zh, "zh", webhook, secret, 2) == 0);
    CHECK(write_feishu_config_file(cfg_badhost_en, "en",
                                   "https://:443/hook", secret, 2) == 0);
    CHECK(write_feishu_config_file(cfg_badhost_zh, "zh",
                                   "https://[abc/hook", secret, 2) == 0);

    int code = -1, sig = 0;
    char outbuf[8192], errbuf[8192], logbuf[65536], body[8192];

    /* test-feishu en success */
    CHECK(write_text_file(log, "") == 0);
    setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    unsetenv("FAKE_CURL_EXIT");
    unsetenv("FAKE_CURL_SLEEP");
    const char *argv_en[] = {MTRTOOL_TEST_BIN, "test-feishu", "--config", cfg_en, NULL};
    CHECK(run_mtrtool_capture_helper(argv_en, 5000, out, err, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(out, outbuf, sizeof(outbuf)) > 0);
    CHECK(strstr(outbuf, "Feishu test message sent successfully") != NULL);
    CHECK(strstr(outbuf, "clisecretval") == NULL);
    CHECK(strstr(outbuf, "example.invalid") == NULL);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) >= 0);
    CHECK(strstr(errbuf, "clisecretval") == NULL);
    CHECK(strstr(errbuf, "example.invalid/hook") == NULL);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(strstr(logbuf, "ARGS: [-q]") == logbuf);
    CHECK(strstr(logbuf, "[https://example.invalid/hook?token=clisecret]") ==
          NULL);
    CHECK(strstr(logbuf,
                 "url = \"https://example.invalid/hook?token=clisecret\"") !=
          NULL);
    CHECK(extract_body_from_log(logbuf, body, sizeof(body)) == 1);
    CHECK(json_is_valid(body));
    CHECK(strstr(body, "mtrtool test message") != NULL);
    CHECK(strstr(body, "\"sign\":\"") != NULL);

    /* test-feishu zh success */
    CHECK(write_text_file(log, "") == 0);
    const char *argv_zh[] = {MTRTOOL_TEST_BIN, "test-feishu", "--config", cfg_zh, NULL};
    CHECK(run_mtrtool_capture_helper(argv_zh, 5000, out, err, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(out, outbuf, sizeof(outbuf)) > 0);
    CHECK(strstr(outbuf, "飞书测试消息发送成功") != NULL);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(extract_body_from_log(logbuf, body, sizeof(body)) == 1);
    CHECK(json_is_valid(body));
    CHECK(strstr(body, "mtrtool 测试消息") != NULL);

    /* test-feishu HTTP non-2xx with success-shaped body fails (exit 1). */
    CHECK(write_text_file(log, "") == 0);
    setenv("FAKE_CURL_STATUS", "500", 1);
    setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    unsetenv("FAKE_CURL_EXIT");
    CHECK(run_mtrtool_capture_helper(argv_en, 5000, out, err, &code, &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "HTTP status 500") != NULL);
    CHECK(strstr(errbuf, "clisecretval") == NULL);
    unsetenv("FAKE_CURL_STATUS");

    /* test-feishu en failure: exit 1, localized redacted stderr */
    setenv("FAKE_CURL_EXIT", "1", 1);
    setenv("FAKE_CURL_BODY",
           "{\"code\":1,\"msg\":\"bad clisecretval "
           "https://example.invalid/hook?token=clisecret\"}", 1);
    CHECK(run_mtrtool_capture_helper(argv_en, 5000, out, err, &code, &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(out, outbuf, sizeof(outbuf)) >= 0);
    CHECK(strstr(outbuf, "sent successfully") == NULL);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "execution failed") != NULL);
    CHECK(strstr(errbuf, "curl exit code 1") != NULL);
    CHECK(strstr(errbuf, "clisecretval") == NULL);
    CHECK(strstr(errbuf, "example.invalid/hook") == NULL);
    CHECK(strstr(errbuf, "clisecret") == NULL);

    /* test-feishu zh failure */
    CHECK(run_mtrtool_capture_helper(argv_zh, 5000, out, err, &code, &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "执行失败") != NULL);
    CHECK(strstr(errbuf, "curl 退出码 1") != NULL);
    CHECK(strstr(errbuf, "clisecretval") == NULL);
    CHECK(strstr(errbuf, "example.invalid/hook") == NULL);

    /* Invalid webhook host/port syntax fails as a localized precondition
     * error before spawning curl (en and zh). */
    unsetenv("FAKE_CURL_EXIT");
    CHECK(write_text_file(log, "") == 0);
    const char *argv_badhost_en[] = {MTRTOOL_TEST_BIN, "test-feishu", "--config",
                                     cfg_badhost_en, NULL};
    CHECK(run_mtrtool_capture_helper(argv_badhost_en, 5000, out, err, &code,
                                     &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(out, outbuf, sizeof(outbuf)) >= 0);
    CHECK(strstr(outbuf, "sent successfully") == NULL);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "invalid Feishu webhook URL") != NULL);
    CHECK(strstr(errbuf, "clisecretval") == NULL);
    const char *argv_badhost_zh[] = {MTRTOOL_TEST_BIN, "test-feishu", "--config",
                                     cfg_badhost_zh, NULL};
    CHECK(run_mtrtool_capture_helper(argv_badhost_zh, 5000, out, err, &code,
                                     &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "飞书 webhook 地址无效") != NULL);
    CHECK(strstr(errbuf, "clisecretval") == NULL);
    CHECK(write_text_file(log, "") == 0);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) == 0);

    write_fake_env_restore_all(saved);
}

/* ---------------- v0.3 watch integration tests ---------------- */

static void test_watch_integration(void) {
    saved_env_t saved[FAKE_ENV_COUNT];
    save_fake_env_all(saved);
    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) {
        write_fake_env_restore_all(saved);
        return;
    }
    char script[1024], log[1024], pidlog[1024], out[1024], err[1024];
    char cfg_en[1024], cfg_zh[1024], cfg_off[1024], cfg_off_zh[1024];
    char cfg_noweb[1024], cfg_badurl[1024], cfg_norules[1024];
    char cfg_badhost_en[1024], cfg_badhost_zh[1024];
    snprintf(script, sizeof(script), "%.900s/fake_curl.sh", root);
    snprintf(log, sizeof(log), "%.900s/curl.log", root);
    snprintf(pidlog, sizeof(pidlog), "%.900s/curl.pids", root);
    snprintf(out, sizeof(out), "%.900s/out.txt", root);
    snprintf(err, sizeof(err), "%.900s/err.txt", root);
    snprintf(cfg_en, sizeof(cfg_en), "%.900s/watch_en.ini", root);
    snprintf(cfg_zh, sizeof(cfg_zh), "%.900s/watch_zh.ini", root);
    snprintf(cfg_off, sizeof(cfg_off), "%.900s/watch_off.ini", root);
    snprintf(cfg_off_zh, sizeof(cfg_off_zh), "%.900s/watch_off_zh.ini", root);
    snprintf(cfg_noweb, sizeof(cfg_noweb), "%.900s/watch_noweb.ini", root);
    snprintf(cfg_badurl, sizeof(cfg_badurl), "%.900s/watch_badurl.ini", root);
    snprintf(cfg_norules, sizeof(cfg_norules), "%.900s/watch_norules.ini", root);
    snprintf(cfg_badhost_en, sizeof(cfg_badhost_en),
             "%.900s/watch_badhost_en.ini", root);
    snprintf(cfg_badhost_zh, sizeof(cfg_badhost_zh),
             "%.900s/watch_badhost_zh.ini", root);
    write_fake_curl_script(script);
    configure_fake_curl_env(script, log);
    const char *webhook = "https://example.invalid/hook?token=watchsecret";
    const char *secret = "watchsecretvalue";
    CHECK(write_watch_config_file(cfg_en, "en", 1, webhook, secret, 1, 0.1, 99.0,
                                  1, 60) == 0);
    CHECK(write_watch_config_file(cfg_zh, "zh", 1, webhook, secret, 1, 0.1, 99.0,
                                  1, 60) == 0);
    CHECK(write_watch_config_file(cfg_off, "en", 0, webhook, secret, 1, 0.1, 99.0,
                                  1, 60) == 0);
    CHECK(write_watch_config_file(cfg_off_zh, "zh", 0, webhook, secret, 1, 0.1,
                                  99.0, 1, 60) == 0);
    CHECK(write_watch_config_file(cfg_noweb, "en", 1, "", "", 1, 0.1, 99.0, 1,
                                  60) == 0);
    CHECK(write_watch_config_file(cfg_badurl, "en", 1, "ftp://example.invalid/h",
                                  "", 1, 0.1, 99.0, 1, 60) == 0);
    CHECK(write_watch_config_file(cfg_badhost_en, "en", 1,
                                  "https://:443/hook", "", 1, 0.1, 99.0, 1,
                                  60) == 0);
    CHECK(write_watch_config_file(cfg_badhost_zh, "zh", 1,
                                  "https://@/hook", "", 1, 0.1, 99.0, 1,
                                  60) == 0);
    CHECK(write_watch_config_file(cfg_norules, "en", 1, webhook, "", 0, 0.1,
                                  99.0, 1, 60) == 0);

    char errbuf[65536], outbuf[8192], logbuf[65536], body[16384];
    int code = -1, sig = 0;

    /* v0.4a: watch is an alias for daemon. Alerts-disabled / no-webhook /
     * no-rules configs start the daemon (recording warnings/failures) instead
     * of failing preconditions; storage is disabled in these configs. */
    {
        const char *off_argv[] = {MTRTOOL_TEST_BIN, "watch", "--config", cfg_off,
                                  NULL};
        pid_t p = spawn_capture_argv(off_argv, out, err);
        CHECK(p > 0);
        CHECK(wait_file_contains(err, "daemon started", 3000));
        CHECK(pid_is_alive(p) == 1);
        CHECK(kill(p, SIGTERM) == 0);
        CHECK(wait_child_exit(p, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "rules=0") != NULL);
        CHECK(strstr(errbuf, "watchsecret") == NULL);
        CHECK(strstr(errbuf, "example.invalid") == NULL);
    }
    {
        const char *off_zh_argv[] = {MTRTOOL_TEST_BIN, "watch", "--config",
                                     cfg_off_zh, NULL};
        pid_t p = spawn_capture_argv(off_zh_argv, out, err);
        CHECK(p > 0);
        CHECK(wait_file_contains(err, "daemon 已启动", 3000));
        CHECK(kill(p, SIGTERM) == 0);
        CHECK(wait_child_exit(p, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
    }
    {
        const char *noweb_argv[] = {MTRTOOL_TEST_BIN, "watch", "--config", cfg_noweb,
                                    NULL};
        pid_t p = spawn_capture_argv(noweb_argv, out, err);
        CHECK(p > 0);
        CHECK(wait_file_contains(err, "no Feishu webhook is configured", 3000));
        CHECK(wait_file_contains(err, "alert send failed", 9000));
        CHECK(pid_is_alive(p) == 1);
        CHECK(kill(p, SIGTERM) == 0);
        CHECK(wait_child_exit(p, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "alert send failed") != NULL);
    }
    {
        const char *badurl_argv[] = {MTRTOOL_TEST_BIN, "watch", "--config",
                                     cfg_badurl, NULL};
        pid_t p = spawn_capture_argv(badurl_argv, out, err);
        CHECK(p > 0);
        CHECK(wait_file_contains(err, "invalid Feishu webhook URL", 3000));
        CHECK(kill(p, SIGTERM) == 0);
        CHECK(wait_child_exit(p, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
    }
    {
        const char *badhost_argv[] = {MTRTOOL_TEST_BIN, "watch", "--config",
                                      cfg_badhost_en, NULL};
        pid_t p = spawn_capture_argv(badhost_argv, out, err);
        CHECK(p > 0);
        CHECK(wait_file_contains(err, "invalid Feishu webhook URL", 3000));
        CHECK(kill(p, SIGTERM) == 0);
        CHECK(wait_child_exit(p, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "execution failed") == NULL);
    }
    {
        const char *badhost_zh_argv[] = {MTRTOOL_TEST_BIN, "watch", "--config",
                                         cfg_badhost_zh, NULL};
        pid_t p = spawn_capture_argv(badhost_zh_argv, out, err);
        CHECK(p > 0);
        CHECK(wait_file_contains(err, "飞书 webhook 地址无效", 3000));
        CHECK(kill(p, SIGTERM) == 0);
        CHECK(wait_child_exit(p, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
    }
    {
        const char *norules_argv[] = {MTRTOOL_TEST_BIN, "watch", "--config",
                                      cfg_norules, NULL};
        pid_t p = spawn_capture_argv(norules_argv, out, err);
        CHECK(p > 0);
        CHECK(wait_file_contains(err, "daemon started", 3000));
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "rules=0") != NULL);
        CHECK(kill(p, SIGTERM) == 0);
        CHECK(wait_child_exit(p, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
    }

    /* Main watch run: triggers FIRING on memory, sends via fake curl, SIGTERM
     * exits 0 with no leaked webhook/secret and no residual curl child. */
    CHECK(write_text_file(log, "") == 0);
    CHECK(write_text_file(pidlog, "") == 0);
    setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    unsetenv("FAKE_CURL_EXIT");
    unsetenv("FAKE_CURL_SLEEP");
    setenv("FAKE_CURL_PIDLOG", pidlog, 1);
    const char *watch_argv[] = {MTRTOOL_TEST_BIN, "watch", "--config", cfg_en, NULL};
    pid_t pid = spawn_capture_argv(watch_argv, out, err);
    CHECK(pid > 0);
    CHECK(wait_file_contains(err, "alert sent: rule=Memory event=FIRING level=WARN", 9000));
    CHECK(pid_is_alive(pid) == 1);
    CHECK(kill(pid, SIGTERM) == 0);
    CHECK(wait_child_exit(pid, 5000, &code, &sig));
    CHECK(code == 0 && sig == 0);

    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(strstr(logbuf, "[--max-time] [2]") != NULL);
    CHECK(strstr(logbuf, "[Content-Type: application/json]") != NULL);
    CHECK(strstr(logbuf, "[https://example.invalid/hook?token=watchsecret]") == NULL);
    CHECK(strstr(logbuf,
                 "url = \"https://example.invalid/hook?token=watchsecret\"") != NULL);
    CHECK(extract_body_from_log(logbuf, body, sizeof(body)) == 1);
    CHECK(json_is_valid(body));
    CHECK(strstr(body, "\"msg_type\":\"text\"") != NULL);
    char host[128];
    CHECK(gethostname(host, sizeof(host)) == 0);
    host[sizeof(host) - 1] = '\0';
    CHECK(strstr(body, host) != NULL);
    CHECK(strstr(body, "Rule: Memory") != NULL);
    CHECK(strstr(body, "Level: WARN") != NULL);
    CHECK(strstr(body, "Threshold: 0.10") != NULL);
    CHECK(strstr(body, "Value: ") != NULL);
    CHECK(strstr(body, "Note: FIRING") != NULL);
    char ts[64], sigstr[128], expect[128];
    CHECK(json_extract_string_field(body, "timestamp", ts, sizeof(ts)) == 1);
    CHECK(json_extract_string_field(body, "sign", sigstr, sizeof(sigstr)) == 1);
    CHECK(feishu_sign(ts, secret, expect, sizeof(expect)) == MTRTOOL_OK);
    CHECK(strcmp(sigstr, expect) == 0);

    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "daemon started") != NULL);
    CHECK(strstr(errbuf, "host=") != NULL);
    CHECK(strstr(errbuf, "rules=1") != NULL);
    CHECK(strstr(errbuf, "alert sent: rule=Memory event=FIRING level=WARN") != NULL);
    CHECK(strstr(errbuf, "example.invalid/hook") == NULL);
    CHECK(strstr(errbuf, "watchsecret") == NULL);
    CHECK(strstr(errbuf, "watchsecretvalue") == NULL);
    CHECK(read_text_file_test(out, outbuf, sizeof(outbuf)) >= 0);
    CHECK(strstr(outbuf, "ALERT") == NULL);

    /* Fake curl pids recorded by the script are gone (no residual child). */
    char pidbuf[1024];
    CHECK(read_text_file_test(pidlog, pidbuf, sizeof(pidbuf)) > 0);
    char *savep = NULL;
    for (char *tok = strtok_r(pidbuf, "\n", &savep); tok != NULL;
         tok = strtok_r(NULL, "\n", &savep)) {
        pid_t cpid = (pid_t)strtol(tok, NULL, 10);
        if (cpid <= 0) continue;
        for (int i = 0; i < 200 && pid_is_alive(cpid); i++) usleep(5000);
        CHECK(pid_is_alive(cpid) == 0);
    }

    /* SIGINT also exits gracefully with code 0. */
    CHECK(write_text_file(log, "") == 0);
    CHECK(write_text_file(pidlog, "") == 0);
    pid_t pid2 = spawn_capture_argv(watch_argv, out, err);
    CHECK(pid2 > 0);
    CHECK(wait_file_contains(err, "daemon started", 3000));
    usleep(200000);
    CHECK(kill(pid2, SIGINT) == 0);
    CHECK(wait_child_exit(pid2, 5000, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "example.invalid/hook") == NULL);
    CHECK(strstr(errbuf, "watchsecret") == NULL);

    /* Failing fake curl: watch keeps running, logs a redacted failure, and
     * still exits cleanly on SIGTERM. */
    CHECK(write_text_file(log, "") == 0);
    CHECK(write_text_file(pidlog, "") == 0);
    setenv("FAKE_CURL_EXIT", "1", 1);
    setenv("FAKE_CURL_BODY",
           "{\"code\":1,\"msg\":\"bad watchsecretvalue "
           "https://example.invalid/hook?token=watchsecret\"}", 1);
    pid_t pid3 = spawn_capture_argv(watch_argv, out, err);
    CHECK(pid3 > 0);
    CHECK(wait_file_contains(err, "alert send failed", 9000));
    int st3 = 0;
    CHECK(waitpid(pid3, &st3, WNOHANG) == 0);
    CHECK(kill(pid3, 0) == 0);
    CHECK(kill(pid3, SIGTERM) == 0);
    CHECK(wait_child_exit(pid3, 5000, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "alert send failed") != NULL);
    CHECK(strstr(errbuf, "Memory") != NULL);
    CHECK(strstr(errbuf, "curl exit code 1") != NULL);
    CHECK(strstr(errbuf, "example.invalid/hook") == NULL);
    CHECK(strstr(errbuf, "watchsecret") == NULL);
    CHECK(strstr(errbuf, "watchsecretvalue") == NULL);
    CHECK(strstr(errbuf, "[redacted]") != NULL);
    if (read_text_file_test(pidlog, pidbuf, sizeof(pidbuf)) > 0) {
        savep = NULL;
        for (char *tok = strtok_r(pidbuf, "\n", &savep); tok != NULL;
             tok = strtok_r(NULL, "\n", &savep)) {
            pid_t cpid = (pid_t)strtol(tok, NULL, 10);
            if (cpid <= 0) continue;
            for (int i = 0; i < 200 && pid_is_alive(cpid); i++) usleep(5000);
            CHECK(pid_is_alive(cpid) == 0);
        }
    }

    /* zh warning text for disabled alerts was checked above; sanity check the
     * zh watch start message too by running briefly and sending SIGINT. */
    const char *watch_zh_argv[] = {MTRTOOL_TEST_BIN, "watch", "--config", cfg_zh, NULL};
    pid_t pid4 = spawn_capture_argv(watch_zh_argv, out, err);
    CHECK(pid4 > 0);
    CHECK(wait_file_contains(err, "daemon 已启动", 3000));
    CHECK(kill(pid4, SIGINT) == 0);
    CHECK(wait_child_exit(pid4, 5000, &code, &sig));
    CHECK(code == 0 && sig == 0);

    write_fake_env_restore_all(saved);
}

/* ---------------- v0.3 default-config env fallback tests ---------------- */

static void test_default_config_env_fallback(void) {
    saved_env_t saved[FAKE_ENV_COUNT];
    save_fake_env_all(saved);
    saved_env_t saved_home = save_env_var("HOME");
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) {
        restore_env_var("HOME", &saved_home);
        write_fake_env_restore_all(saved);
        return;
    }
    char home[1024], script[1024], log[1024], out[1024], err[1024];
    char cfg[1024];
    snprintf(home, sizeof(home), "%.900s/home", root);
    snprintf(script, sizeof(script), "%.900s/fake_curl.sh", root);
    snprintf(log, sizeof(log), "%.900s/curl.log", root);
    snprintf(out, sizeof(out), "%.900s/out.txt", root);
    snprintf(err, sizeof(err), "%.900s/err.txt", root);
    snprintf(cfg, sizeof(cfg), "%.900s/watch_env.ini", root);
    CHECK(mkdir(home, 0755) == 0);
    write_fake_curl_script(script);
    configure_fake_curl_env(script, log);
    setenv("HOME", home, 1);
    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    unsetenv("FAKE_CURL_EXIT");
    unsetenv("FAKE_CURL_SLEEP");
    unsetenv("FAKE_CURL_PIDLOG");
    const char *webhook = "https://example.invalid/hook?token=envtoken";
    const char *secret = "envsecretval";
    setenv("MTRTOOL_FEISHU_WEBHOOK", webhook, 1);
    setenv("MTRTOOL_FEISHU_SECRET", secret, 1);
    CHECK(write_text_file(log, "") == 0);

    /* No default config file exists under HOME: test-feishu must work from
     * env-only credentials (default config fallback applies env overrides). */
    const char *test_argv[] = {MTRTOOL_TEST_BIN, "test-feishu", NULL};
    int code = -1, sig = 0;
    CHECK(run_mtrtool_capture_helper(test_argv, 5000, out, err, &code, &sig));
    CHECK(code == 0 && sig == 0);
    char outbuf[8192], errbuf[8192], logbuf[65536], body[16384];
    CHECK(read_text_file_test(out, outbuf, sizeof(outbuf)) > 0);
    CHECK(strstr(outbuf, "飞书测试消息发送成功") != NULL);
    CHECK(strstr(outbuf, "envsecretval") == NULL);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) >= 0);
    CHECK(strstr(errbuf, "envsecretval") == NULL);
    CHECK(strstr(errbuf, "example.invalid/hook") == NULL);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(strstr(logbuf,
                 "[https://example.invalid/hook?token=envtoken]") == NULL);
    CHECK(strstr(logbuf,
                 "url = \"https://example.invalid/hook?token=envtoken\"") != NULL);
    CHECK(extract_body_from_log(logbuf, body, sizeof(body)) == 1);
    CHECK(json_is_valid(body));
    char ts[64], sigv[128], expect[128];
    CHECK(json_extract_string_field(body, "timestamp", ts, sizeof(ts)) == 1);
    CHECK(json_extract_string_field(body, "sign", sigv, sizeof(sigv)) == 1);
    CHECK(feishu_sign(ts, secret, expect, sizeof(expect)) == MTRTOOL_OK);
    CHECK(strcmp(sigv, expect) == 0);

    /* Explicit --lang overrides even the default-config fallback language. */
    CHECK(write_text_file(log, "") == 0);
    const char *test_argv_en[] = {MTRTOOL_TEST_BIN, "test-feishu", "--lang", "en",
                                  NULL};
    CHECK(run_mtrtool_capture_helper(test_argv_en, 5000, out, err, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(out, outbuf, sizeof(outbuf)) > 0);
    CHECK(strstr(outbuf, "Feishu test message sent successfully") != NULL);
    CHECK(strstr(outbuf, "飞书测试消息发送成功") == NULL);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(extract_body_from_log(logbuf, body, sizeof(body)) == 1);
    CHECK(json_is_valid(body));
    CHECK(strstr(body, "mtrtool test message") != NULL);
    CHECK(strstr(body, "mtrtool 测试消息") == NULL);

    /* Watch default fallback also applies env overrides: an over-long env
     * webhook fails during config loading instead of reaching watch checks. */
    char big[700];
    memset(big, 'c', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    setenv("MTRTOOL_FEISHU_WEBHOOK", big, 1);
    const char *watch_fallback_argv[] = {MTRTOOL_TEST_BIN, "watch", "--lang", "en",
                                         NULL};
    CHECK(run_mtrtool_capture_helper(watch_fallback_argv, 4000, out, err, &code,
                                     &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "failed to load config") != NULL);
    CHECK(strstr(errbuf, "MTRTOOL_FEISHU_WEBHOOK is too long") != NULL);
    CHECK(strstr(errbuf, "alerts are disabled") == NULL);

    /* Environment-only credentials also work for the watch flow when a
     * config file enables alerts/rules and leaves webhook/secret blank. */
    setenv("MTRTOOL_FEISHU_WEBHOOK", webhook, 1);
    setenv("MTRTOOL_FEISHU_SECRET", secret, 1);
    CHECK(write_watch_config_file(cfg, "en", 1, "", "", 1, 0.1, 99.0, 1, 60) ==
          0);
    CHECK(write_text_file(log, "") == 0);
    const char *watch_env_argv[] = {MTRTOOL_TEST_BIN, "watch", "--config", cfg, NULL};
    pid_t pid = spawn_capture_argv(watch_env_argv, out, err);
    CHECK(pid > 0);
    CHECK(wait_file_contains(err,
                             "alert sent: rule=Memory event=FIRING level=WARN",
                             9000));
    CHECK(kill(pid, SIGTERM) == 0);
    CHECK(wait_child_exit(pid, 5000, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "envsecretval") == NULL);
    CHECK(strstr(errbuf, "example.invalid/hook") == NULL);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(strstr(logbuf,
                 "[https://example.invalid/hook?token=envtoken]") == NULL);
    CHECK(strstr(logbuf,
                 "url = \"https://example.invalid/hook?token=envtoken\"") != NULL);
    CHECK(extract_body_from_log(logbuf, body, sizeof(body)) == 1);
    CHECK(json_is_valid(body));
    CHECK(json_extract_string_field(body, "sign", sigv, sizeof(sigv)) == 1);
    CHECK(json_extract_string_field(body, "timestamp", ts, sizeof(ts)) == 1);
    CHECK(feishu_sign(ts, secret, expect, sizeof(expect)) == MTRTOOL_OK);
    CHECK(strcmp(sigv, expect) == 0);

    restore_env_var("HOME", &saved_home);
    write_fake_env_restore_all(saved);
}

/* ---------------- v0.3 --lang runtime override tests ---------------- */

static void test_lang_override_runtime(void) {
    saved_env_t saved[FAKE_ENV_COUNT];
    save_fake_env_all(saved);
    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) {
        write_fake_env_restore_all(saved);
        return;
    }
    char script[1024], log[1024], out[1024], err[1024];
    char cfg_feishu_zh[1024], cfg_feishu_en[1024];
    char cfg_feishu_noweb_zh[1024], cfg_feishu_noweb_en[1024];
    char cfg_watch_zh[1024], cfg_watch_en[1024];
    snprintf(script, sizeof(script), "%.900s/fake_curl.sh", root);
    snprintf(log, sizeof(log), "%.900s/curl.log", root);
    snprintf(out, sizeof(out), "%.900s/out.txt", root);
    snprintf(err, sizeof(err), "%.900s/err.txt", root);
    snprintf(cfg_feishu_zh, sizeof(cfg_feishu_zh), "%.900s/feishu_zh.ini",
             root);
    snprintf(cfg_feishu_en, sizeof(cfg_feishu_en), "%.900s/feishu_en.ini",
             root);
    snprintf(cfg_feishu_noweb_zh, sizeof(cfg_feishu_noweb_zh),
             "%.900s/feishu_noweb_zh.ini", root);
    snprintf(cfg_feishu_noweb_en, sizeof(cfg_feishu_noweb_en),
             "%.900s/feishu_noweb_en.ini", root);
    snprintf(cfg_watch_zh, sizeof(cfg_watch_zh), "%.900s/watch_zh.ini", root);
    snprintf(cfg_watch_en, sizeof(cfg_watch_en), "%.900s/watch_en.ini", root);
    write_fake_curl_script(script);
    configure_fake_curl_env(script, log);
    const char *webhook = "https://example.invalid/hook?token=langtoken";
    const char *secret = "langsecret";
    CHECK(write_feishu_config_file(cfg_feishu_zh, "zh", webhook, secret, 2) ==
          0);
    CHECK(write_feishu_config_file(cfg_feishu_en, "en", webhook, secret, 2) ==
          0);
    CHECK(write_feishu_config_file(cfg_feishu_noweb_zh, "zh", "", "", 2) == 0);
    CHECK(write_feishu_config_file(cfg_feishu_noweb_en, "en", "", "", 2) == 0);
    CHECK(write_watch_config_file(cfg_watch_zh, "zh", 1, webhook, secret, 1,
                                  0.1, 99.0, 1, 60) == 0);
    CHECK(write_watch_config_file(cfg_watch_en, "en", 1, webhook, secret, 1,
                                  0.1, 99.0, 1, 60) == 0);
    setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    unsetenv("FAKE_CURL_EXIT");
    unsetenv("FAKE_CURL_SLEEP");
    unsetenv("FAKE_CURL_PIDLOG");

    char outbuf[8192], errbuf[16384], logbuf[65536], body[16384];
    int code = -1, sig = 0;

    /* test-feishu: config language=zh + --lang en -> English output/body */
    CHECK(write_text_file(log, "") == 0);
    const char *tf_zh_en[] = {MTRTOOL_TEST_BIN, "test-feishu", "--config",
                              cfg_feishu_zh, "--lang", "en", NULL};
    CHECK(run_mtrtool_capture_helper(tf_zh_en, 5000, out, err, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(out, outbuf, sizeof(outbuf)) > 0);
    CHECK(strstr(outbuf, "Feishu test message sent successfully") != NULL);
    CHECK(strstr(outbuf, "飞书测试消息发送成功") == NULL);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(extract_body_from_log(logbuf, body, sizeof(body)) == 1);
    CHECK(json_is_valid(body));
    CHECK(strstr(body, "mtrtool test message") != NULL);
    CHECK(strstr(body, "Host: ") != NULL);
    CHECK(strstr(body, "mtrtool 测试消息") == NULL);
    CHECK(strstr(body, "主机: ") == NULL);

    /* test-feishu: config language=en + --lang zh -> Chinese output/body */
    CHECK(write_text_file(log, "") == 0);
    const char *tf_en_zh[] = {MTRTOOL_TEST_BIN, "test-feishu", "--config",
                              cfg_feishu_en, "--lang", "zh", NULL};
    CHECK(run_mtrtool_capture_helper(tf_en_zh, 5000, out, err, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(out, outbuf, sizeof(outbuf)) > 0);
    CHECK(strstr(outbuf, "飞书测试消息发送成功") != NULL);
    CHECK(strstr(outbuf, "Feishu test message sent successfully") == NULL);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(extract_body_from_log(logbuf, body, sizeof(body)) == 1);
    CHECK(json_is_valid(body));
    CHECK(strstr(body, "mtrtool 测试消息") != NULL);
    CHECK(strstr(body, "主机: ") != NULL);
    CHECK(strstr(body, "mtrtool test message") == NULL);
    CHECK(strstr(body, "Host: ") == NULL);

    /* test-feishu error localization also follows --lang override. */
    const char *tf_noweb_zh_en[] = {MTRTOOL_TEST_BIN, "test-feishu", "--config",
                                    cfg_feishu_noweb_zh, "--lang", "en", NULL};
    CHECK(run_mtrtool_capture_helper(tf_noweb_zh_en, 5000, out, err, &code,
                                     &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "execution failed") != NULL);
    CHECK(strstr(errbuf, "webhook is not configured") != NULL);
    CHECK(strstr(errbuf, "执行失败") == NULL);
    CHECK(strstr(errbuf, "飞书 webhook 未配置") == NULL);
    const char *tf_noweb_en_zh[] = {MTRTOOL_TEST_BIN, "test-feishu", "--config",
                                    cfg_feishu_noweb_en, "--lang", "zh", NULL};
    CHECK(run_mtrtool_capture_helper(tf_noweb_en_zh, 5000, out, err, &code,
                                     &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "执行失败") != NULL);
    CHECK(strstr(errbuf, "飞书 webhook 未配置") != NULL);
    CHECK(strstr(errbuf, "execution failed") == NULL);

    /* watch: config language=zh + --lang en -> English logs and payload */
    CHECK(write_text_file(log, "") == 0);
    const char *watch_zh_en[] = {MTRTOOL_TEST_BIN, "watch", "--config",
                                 cfg_watch_zh, "--lang", "en", NULL};
    pid_t pid = spawn_capture_argv(watch_zh_en, out, err);
    CHECK(pid > 0);
    CHECK(wait_file_contains(err,
                             "alert sent: rule=Memory event=FIRING level=WARN",
                             9000));
    CHECK(kill(pid, SIGTERM) == 0);
    CHECK(wait_child_exit(pid, 5000, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "mtrtool daemon started") != NULL);
    CHECK(strstr(errbuf, "daemon 已启动") == NULL);
    CHECK(strstr(errbuf, "alert sent: rule=Memory event=FIRING level=WARN") !=
          NULL);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(extract_body_from_log(logbuf, body, sizeof(body)) == 1);
    CHECK(json_is_valid(body));
    CHECK(strstr(body, "[mtrtool ALERT]") != NULL);
    CHECK(strstr(body, "Rule: Memory") != NULL);
    CHECK(strstr(body, "Level: WARN") != NULL);
    CHECK(strstr(body, "Host: ") != NULL);
    CHECK(strstr(body, "[mtrtool 告警]") == NULL);
    CHECK(strstr(body, "规则: 内存") == NULL);

    /* watch: config language=en + --lang zh -> Chinese logs and payload */
    CHECK(write_text_file(log, "") == 0);
    const char *watch_en_zh[] = {MTRTOOL_TEST_BIN, "watch", "--config",
                                 cfg_watch_en, "--lang", "zh", NULL};
    pid = spawn_capture_argv(watch_en_zh, out, err);
    CHECK(pid > 0);
    CHECK(wait_file_contains(err, "已发送告警：规则=内存", 9000));
    CHECK(kill(pid, SIGTERM) == 0);
    CHECK(wait_child_exit(pid, 5000, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "daemon 已启动") != NULL);
    CHECK(strstr(errbuf, "mtrtool daemon started") == NULL);
    CHECK(strstr(errbuf, "已发送告警：规则=内存") != NULL);
    CHECK(strstr(errbuf, "事件=触发 (FIRING)") != NULL);
    CHECK(strstr(errbuf, "级别=警告 (WARN)") != NULL);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(extract_body_from_log(logbuf, body, sizeof(body)) == 1);
    CHECK(json_is_valid(body));
    CHECK(strstr(body, "[mtrtool 告警]") != NULL);
    CHECK(strstr(body, "规则: 内存") != NULL);
    CHECK(strstr(body, "级别: 警告 (WARN)") != NULL);
    CHECK(strstr(body, "主机: ") != NULL);
    CHECK(strstr(body, "[mtrtool ALERT]") == NULL);
    CHECK(strstr(body, "Rule: Memory") == NULL);

    write_fake_env_restore_all(saved);
}

/* ---------------- v0.4a test helpers ---------------- */

static int file_exists_test(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static long file_size_test(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (long)st.st_size;
}

static int64_t local_epoch(int y, int mo, int d, int h, int mi, int s) {
    return util_epoch_from_local(y, mo, d, h, mi, s);
}

static int write_role_config_ex(const char *path, const char *lang,
                                const char *storage_dir, int storage_enabled,
                                int raw_interval, int sampling_interval,
                                const char *daily_time, int report_enabled,
                                int alerts_enabled, const char *webhook,
                                const char *secret, int memory_enabled,
                                double mem_warn, double mem_crit, int mem_for,
                                int mem_cooldown) {
    char buf[4096];
    int n = snprintf(
        buf, sizeof(buf),
        "[general]\nlanguage = %s\n\n"
        "[sampling]\ninterval_seconds = %d\nhistory_seconds = 60\n"
        "disk_usage_seconds = 1\nservices_seconds = 1\n\n"
        "[network]\npublic_interfaces = eth0\n"
        "internal_interfaces = tailscale0\n\n"
        "[storage]\nenabled = %s\ndir = %s\nraw_interval_seconds = %d\n"
        "raw_retention_days = 7\nevent_retention_days = 30\n"
        "report_retention_days = 30\n\n"
        "[report]\nenabled = %s\ndaily_time = %s\n\n"
        "[alerts]\nenabled = %s\n\n"
        "[alerts.feishu]\nwebhook = %s\nsecret = %s\ntimeout_seconds = 2\n\n"
        "[rules.cpu]\nenabled = false\n\n"
        "[rules.memory]\nenabled = %s\nwarn = %.2f\ncrit = %.2f\n"
        "for_seconds = %d\ncooldown_seconds = %d\n\n"
        "[rules.swap]\nenabled = false\n\n"
        "[rules.disk]\nenabled = false\n\n"
        "[rules.io_busy]\nenabled = false\n\n"
        "[rules.await]\nenabled = false\n",
        lang, sampling_interval, storage_enabled ? "true" : "false",
        storage_dir, raw_interval,
        report_enabled ? "true" : "false", daily_time,
        alerts_enabled ? "true" : "false", webhook ? webhook : "",
        secret ? secret : "", memory_enabled ? "true" : "false", mem_warn,
        mem_crit, mem_for, mem_cooldown);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return -1;
    if (write_text_file(path, buf) != 0) return -1;
    chmod(path, 0600);
    return 0;
}

static int write_role_config(const char *path, const char *lang,
                             const char *storage_dir, int storage_enabled,
                             int raw_interval, const char *daily_time,
                             int report_enabled, int alerts_enabled,
                             const char *webhook, const char *secret,
                             int memory_enabled, double mem_warn,
                             double mem_crit, int mem_for,
                             int mem_cooldown) {
    return write_role_config_ex(path, lang, storage_dir, storage_enabled,
                                raw_interval, 1, daily_time, report_enabled,
                                alerts_enabled, webhook, secret,
                                memory_enabled, mem_warn, mem_crit, mem_for,
                                mem_cooldown);
}

static storage_host_record_t host_rec_default(int64_t epoch, double cpu,
                                              double mem_used_mb,
                                              double mem_pct) {
    storage_host_record_t r;
    memset(&r, 0, sizeof(r));
    r.epoch = epoch;
    r.cpu_pct = cpu;
    r.mem_used_mb = mem_used_mb;
    r.mem_total_mb = 4000.0;
    r.mem_util_pct = mem_pct;
    r.swap_used_mb = 100.0;
    r.swap_total_mb = 1000.0;
    r.swap_util_pct = 10.0;
    r.net_public_tx_mbps = 5.0;
    r.net_internal_tx_mbps = 1.0;
    r.disk_read_kbps = 10.0;
    r.disk_write_kbps = 20.0;
    r.io_await_ms = 1.5;
    r.io_svctm_ms = 1.2;
    r.io_busy_pct = 10.0;
    r.load1 = 1.0;
    r.load5 = 0.5;
    r.load15 = 0.25;
    return r;
}

typedef struct {
    size_t count;
    int64_t first;
    int64_t last;
    double first_cpu;
    double last_cpu;
    double sum_cpu;
} host_collect_t;

static int collect_host_cb(const storage_host_record_t *rec, void *user) {
    host_collect_t *c = (host_collect_t *)user;
    if (c->count == 0) {
        c->first = rec->epoch;
        c->first_cpu = rec->cpu_pct;
    }
    c->last = rec->epoch;
    c->last_cpu = rec->cpu_pct;
    if (isfinite(rec->cpu_pct)) c->sum_cpu += rec->cpu_pct;
    c->count++;
    return 0;
}

static size_t count_host_records(const char *dir, int64_t start, int64_t end) {
    host_collect_t c;
    memset(&c, 0, sizeof(c));
    storage_read_stats_t st;
    storage_read_stats_reset(&st);
    if (storage_read_host_range(dir, start, end, collect_host_cb, &c, &st) !=
        STORAGE_OK) {
        return 0;
    }
    return c.count;
}

static void fmt_path_buf(char *out, size_t outsz, const char *fmt, ...);
static void abs_from_cwd(const char *path, char *out, size_t outsz);
static int count_substr_test(const char *hay, const char *needle);
static int count_dir_entries(const char *dirpath);
static int noop_event_line_cb(const char *line, void *user);
static int wait_file_exists_test(const char *path, int timeout_ms);

static int text_line_has(const char *text, const char *prefix,
                         const char *needle) {
    if (!text || !prefix || !needle) return 0;
    const char *p = strstr(text, prefix);
    if (!p) return 0;
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    char buf[2048];
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    memcpy(buf, p, len);
    buf[len] = '\0';
    return strstr(buf, needle) != NULL;
}

static int is_valid_utf8_test(const unsigned char *s) {
    if (!s) return 0;
    while (*s) {
        unsigned char c = *s;
        size_t len = 0;
        if (c < 0x80) {
            len = 1;
        } else if (c >= 0xC2 && c <= 0xDF) {
            if ((s[1] & 0xC0) != 0x80) return 0;
            len = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            if ((s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80) return 0;
            if (c == 0xE0 && s[1] < 0xA0) return 0;
            if (c == 0xED && s[1] >= 0xA0) return 0;
            len = 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            if ((s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80 ||
                (s[3] & 0xC0) != 0x80) {
                return 0;
            }
            if (c == 0xF0 && s[1] < 0x90) return 0;
            if (c == 0xF4 && s[1] >= 0x90) return 0;
            len = 4;
        } else {
            return 0;
        }
        s += len;
    }
    return 1;
}

/* ---------------- v0.4a storage codec tests ---------------- */

static void test_storage_codec(void) {
    storage_host_record_t h;
    memset(&h, 0, sizeof(h));
    h.epoch = 0x0102030405060708LL;
    h.cpu_pct = 1.0;
    h.mem_used_mb = 100.5;
    h.mem_total_mb = 200.25;
    h.mem_util_pct = 50.125;
    h.swap_used_mb = NAN;
    h.swap_total_mb = 0.0;
    h.swap_util_pct = NAN;
    h.net_public_tx_mbps = 2.5;
    h.net_internal_tx_mbps = 3.5;
    h.disk_read_kbps = 4.5;
    h.disk_write_kbps = 5.5;
    h.io_await_ms = 6.5;
    h.io_svctm_ms = 7.5;
    h.io_busy_pct = 8.5;
    h.load1 = 9.5;
    h.load5 = 10.5;
    h.load15 = 11.5;
    uint8_t buf[STORAGE_HOST_RECORD_SIZE];
    CHECK(sizeof(buf) == 144);
    memset(buf, 0xaa, sizeof(buf));
    storage_host_encode(&h, buf);
    /* Explicit little-endian epoch bytes. */
    CHECK(buf[0] == 0x08 && buf[1] == 0x07 && buf[2] == 0x06 &&
          buf[3] == 0x05 && buf[4] == 0x04 && buf[5] == 0x03 &&
          buf[6] == 0x02 && buf[7] == 0x01);
    /* IEEE-754 double 1.0 little-endian at offset 8. */
    CHECK(buf[8] == 0x00 && buf[9] == 0x00 && buf[10] == 0x00 &&
          buf[11] == 0x00 && buf[12] == 0x00 && buf[13] == 0x00 &&
          buf[14] == 0xf0 && buf[15] == 0x3f);
    storage_host_record_t hd;
    memset(&hd, 0, sizeof(hd));
    CHECK(storage_host_decode(buf, &hd) == STORAGE_OK);
    CHECK(hd.epoch == h.epoch);
    CHECK(near(hd.cpu_pct, 1.0));
    CHECK(near(hd.mem_used_mb, 100.5));
    CHECK(isnan(hd.swap_used_mb));
    CHECK(isnan(hd.swap_util_pct));
    CHECK(near(hd.load15, 11.5));
    CHECK(storage_host_decode(NULL, &hd) == STORAGE_ERR_INVALID);
    CHECK(storage_host_decode(buf, NULL) == STORAGE_ERR_INVALID);

    storage_disk_record_t d;
    memset(&d, 0, sizeof(d));
    d.epoch = 1700000000;
    d.read_kbps = 11.25;
    d.write_kbps = 22.5;
    d.await_ms = 33.75;
    d.svctm_ms = 44.125;
    d.busy_pct = 55.0625;
    uint8_t dbuf[STORAGE_DISK_RECORD_SIZE];
    CHECK(sizeof(dbuf) == 48);
    storage_disk_encode(&d, dbuf);
    storage_disk_record_t dd;
    CHECK(storage_disk_decode(dbuf, &dd) == STORAGE_OK);
    CHECK(dd.epoch == d.epoch && near(dd.read_kbps, 11.25) &&
          near(dd.write_kbps, 22.5) && near(dd.await_ms, 33.75) &&
          near(dd.svctm_ms, 44.125) && near(dd.busy_pct, 55.0625));

    storage_mount_record_t m;
    memset(&m, 0, sizeof(m));
    m.epoch = 1700000001;
    m.used_bytes = 1024.0;
    m.total_bytes = 4096.0;
    m.avail_bytes = 3072.0;
    m.use_pct = 25.5;
    m.flags = STORAGE_MOUNT_FLAG_STALE;
    uint8_t mbuf[STORAGE_MOUNT_RECORD_SIZE];
    CHECK(sizeof(mbuf) == 44);
    storage_mount_encode(&m, mbuf);
    storage_mount_record_t md;
    CHECK(storage_mount_decode(mbuf, &md) == STORAGE_OK);
    CHECK(md.epoch == m.epoch && near(md.used_bytes, 1024.0) &&
          near(md.total_bytes, 4096.0) && near(md.avail_bytes, 3072.0) &&
          near(md.use_pct, 25.5) && md.flags == STORAGE_MOUNT_FLAG_STALE);

    storage_service_record_t s;
    memset(&s, 0, sizeof(s));
    s.epoch = 1700000002;
    s.tasks = 7;
    s.cpu_pct = 12.5;
    s.memory_bytes = 1048576.0;
    s.input_bps = 111.0;
    s.output_bps = 222.0;
    uint8_t sbuf[STORAGE_SERVICE_RECORD_SIZE];
    CHECK(sizeof(sbuf) == 44);
    storage_service_encode(&s, sbuf);
    storage_service_record_t sd;
    CHECK(storage_service_decode(sbuf, &sd) == STORAGE_OK);
    CHECK(sd.epoch == s.epoch && sd.tasks == 7 && near(sd.cpu_pct, 12.5) &&
          near(sd.memory_bytes, 1048576.0) && near(sd.input_bps, 111.0) &&
          near(sd.output_bps, 222.0));

    uint8_t hdr[STORAGE_HEADER_SIZE];
    CHECK(sizeof(hdr) == 20);
    storage_header_encode(STORAGE_MAGIC_HOST, STORAGE_HOST_RECORD_SIZE, 0, hdr);
    CHECK(memcmp(hdr, "MTRHOST1", 8) == 0);
    CHECK(hdr[8] == 1 && hdr[9] == 0 && hdr[10] == 0 && hdr[11] == 0);
    CHECK(hdr[12] == (144 & 0xff) && hdr[13] == 0 && hdr[14] == 0 &&
          hdr[15] == 0);
    uint32_t ver = 0, rs = 0, res = 99;
    CHECK(storage_header_decode(hdr, STORAGE_MAGIC_HOST,
                                STORAGE_HOST_RECORD_SIZE, &ver, &rs, &res) ==
          STORAGE_OK);
    CHECK(ver == 1 && rs == 144 && res == 0);
    CHECK(storage_header_decode(hdr, STORAGE_MAGIC_DISK,
                                STORAGE_HOST_RECORD_SIZE, NULL, NULL, NULL) ==
          STORAGE_ERR_MAGIC);
    uint8_t bad[STORAGE_HEADER_SIZE];
    memcpy(bad, hdr, sizeof(bad));
    bad[8] = 2;
    CHECK(storage_header_decode(bad, STORAGE_MAGIC_HOST,
                                STORAGE_HOST_RECORD_SIZE, NULL, NULL, NULL) ==
          STORAGE_ERR_VERSION);
    memcpy(bad, hdr, sizeof(bad));
    bad[12] = 100;
    CHECK(storage_header_decode(bad, STORAGE_MAGIC_HOST,
                                STORAGE_HOST_RECORD_SIZE, NULL, NULL, NULL) ==
          STORAGE_ERR_RECORD_SIZE);
    CHECK(storage_header_decode(NULL, STORAGE_MAGIC_HOST, 144, NULL, NULL,
                                NULL) == STORAGE_ERR_INVALID);

    CHECK(storage_hash_fnv1a64("") == 14695981039346656037ULL);
    CHECK(storage_hash_fnv1a64("a") == 0xaf63dc4c8601ec8cULL);
    char hex[STORAGE_HASH_HEX_SIZE];
    storage_hash_hex("a", hex);
    CHECK(strcmp(hex, "af63dc4c8601ec8c") == 0);
    CHECK(strlen(hex) == 16);
    CHECK(storage_is_hash_hex("af63dc4c8601ec8c") == 1);
    CHECK(storage_is_hash_hex("AF63DC4C8601EC8C") == 1);
    CHECK(storage_is_hash_hex("af63dc4c8601ec8") == 0);
    CHECK(storage_is_hash_hex("zzzzzzzzzzzzzzzz") == 0);
    CHECK(strcmp(storage_strerror(STORAGE_OK), "ok") == 0);
    CHECK(strcmp(storage_strerror(STORAGE_ERR_LOCKED),
                 "storage is locked by another instance") == 0);
}

/* ---------------- v0.4a storage files / meta / events / state / lock ---------------- */

static int count_never_cb(const char *date, void *user) {
    (void)date;
    (void)user;
    return 0;
}

typedef struct {
    char dates[16][STORAGE_DATE_LEN];
    size_t count;
    char names[16][64];
    size_t name_count;
} list_collect_t;

static int collect_date_cb(const char *date, void *user) {
    list_collect_t *c = (list_collect_t *)user;
    if (c->count < 16) snprintf(c->dates[c->count], 9, "%s", date);
    c->count++;
    return 0;
}

static int collect_name_cb(const char *name, void *user) {
    list_collect_t *c = (list_collect_t *)user;
    if (c->name_count < 16) snprintf(c->names[c->name_count], 64, "%s", name);
    c->name_count++;
    return 0;
}

static void test_storage_files(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s/storage", root);
    char err[512];
    CHECK(storage_ensure_dirs(dir, err, sizeof(err)) == STORAGE_OK);
    CHECK(strcmp(err, "") == 0);
    /* Freshly created directories are 0700. */
    struct stat st;
    CHECK(stat(dir, &st) == 0 && S_ISDIR(st.st_mode));
    CHECK((st.st_mode & 0777) == 0700);
    char hist[1100], meta[1100], eventsdir[1100], reports[1100];
    snprintf(hist, sizeof(hist), "%s/history", dir);
    snprintf(meta, sizeof(meta), "%s/meta", dir);
    snprintf(eventsdir, sizeof(eventsdir), "%s/events", dir);
    snprintf(reports, sizeof(reports), "%s/reports", dir);
    CHECK(stat(hist, &st) == 0 && (st.st_mode & 0777) == 0700);
    CHECK(stat(meta, &st) == 0 && (st.st_mode & 0777) == 0700);
    CHECK(stat(eventsdir, &st) == 0 && (st.st_mode & 0777) == 0700);
    CHECK(stat(reports, &st) == 0 && (st.st_mode & 0777) == 0700);

    /* ensure_dirs rejects a path whose component is a regular file. */
    char blocker[1100];
    snprintf(blocker, sizeof(blocker), "%s/notadir", root);
    CHECK(write_text_file(blocker, "x") == 0);
    char badpath[1200];
    snprintf(badpath, sizeof(badpath), "%s/sub", blocker);
    err[0] = '\0';
    CHECK(storage_ensure_dirs(badpath, err, sizeof(err)) == STORAGE_ERR_IO);
    CHECK(err[0] != '\0');
    CHECK(storage_ensure_dirs(NULL, err, sizeof(err)) ==
          STORAGE_ERR_INVALID);

    /* Append across local dates. */
    int64_t d1 = local_epoch(2026, 12, 21, 23, 59, 50);
    int64_t d2 = local_epoch(2026, 12, 22, 0, 0, 5);
    CHECK(d1 > 0 && d2 > d1);
    storage_host_record_t r1 = host_rec_default(d1, 10.0, 1000.0, 25.0);
    storage_host_record_t r2 = host_rec_default(d2, 20.0, 1100.0, 27.5);
    CHECK(storage_append_host(dir, &r1) == STORAGE_OK);
    CHECK(storage_append_host(dir, &r2) == STORAGE_OK);
    char hpath1[1200], hpath2[1200];
    snprintf(hpath1, sizeof(hpath1), "%s/host-20261221.bin", hist);
    snprintf(hpath2, sizeof(hpath2), "%s/host-20261222.bin", hist);
    CHECK(file_size_test(hpath1) ==
          (long)(STORAGE_HEADER_SIZE + STORAGE_HOST_RECORD_SIZE));
    CHECK(file_size_test(hpath2) ==
          (long)(STORAGE_HEADER_SIZE + STORAGE_HOST_RECORD_SIZE));
    CHECK(stat(hpath1, &st) == 0 && (st.st_mode & 0777) == 0600);
    uint32_t ver = 0, rs = 0;
    size_t fsz = 0;
    CHECK(storage_validate_file(hpath1, STORAGE_MAGIC_HOST,
                                STORAGE_HOST_RECORD_SIZE, &ver, &rs, &fsz) ==
          STORAGE_OK);
    CHECK(ver == 1 && rs == STORAGE_HOST_RECORD_SIZE &&
          fsz == STORAGE_HEADER_SIZE + STORAGE_HOST_RECORD_SIZE);
    CHECK(storage_validate_file(hpath1, STORAGE_MAGIC_DISK,
                                STORAGE_HOST_RECORD_SIZE, NULL, NULL, NULL) ==
          STORAGE_ERR_MAGIC);
    CHECK(storage_validate_file("/no/such/file.bin", STORAGE_MAGIC_HOST,
                                STORAGE_HOST_RECORD_SIZE, NULL, NULL, NULL) ==
          STORAGE_ERR_IO);

    /* Disk / mount / service filenames + sizes. */
    storage_disk_record_t drec;
    memset(&drec, 0, sizeof(drec));
    drec.epoch = d2;
    drec.read_kbps = 1.0;
    drec.write_kbps = 2.0;
    drec.await_ms = 3.0;
    drec.svctm_ms = 4.0;
    drec.busy_pct = 5.0;
    CHECK(storage_append_disk(dir, "vda", &drec) == STORAGE_OK);
    CHECK(storage_append_disk(dir, "bad/dev", &drec) == STORAGE_ERR_INVALID);
    char dpath[1200];
    snprintf(dpath, sizeof(dpath), "%s/disk-vda-20261222.bin", hist);
    CHECK(file_size_test(dpath) ==
          (long)(STORAGE_HEADER_SIZE + STORAGE_DISK_RECORD_SIZE));
    storage_mount_record_t mrec;
    memset(&mrec, 0, sizeof(mrec));
    mrec.epoch = d2;
    mrec.used_bytes = 10.0;
    mrec.total_bytes = 100.0;
    mrec.avail_bytes = 90.0;
    mrec.use_pct = 10.0;
    char mh[STORAGE_HASH_HEX_SIZE];
    storage_hash_hex("/", mh);
    CHECK(storage_append_mount(dir, mh, &mrec) == STORAGE_OK);
    CHECK(storage_append_mount(dir, "nothex", &mrec) == STORAGE_ERR_INVALID);
    char mpath[1200];
    snprintf(mpath, sizeof(mpath), "%s/mount-%s-20261222.bin", hist, mh);
    CHECK(file_size_test(mpath) ==
          (long)(STORAGE_HEADER_SIZE + STORAGE_MOUNT_RECORD_SIZE));
    storage_service_record_t srec;
    memset(&srec, 0, sizeof(srec));
    srec.epoch = d2;
    srec.tasks = 3;
    srec.cpu_pct = 1.5;
    srec.memory_bytes = 2048.0;
    srec.input_bps = 10.0;
    srec.output_bps = 20.0;
    char sh[STORAGE_HASH_HEX_SIZE];
    storage_hash_hex("system.slice/test.service", sh);
    CHECK(storage_append_service(dir, sh, &srec) == STORAGE_OK);
    char spath[1200];
    snprintf(spath, sizeof(spath), "%s/svc-%s-20261222.bin", hist, sh);
    CHECK(file_size_test(spath) ==
          (long)(STORAGE_HEADER_SIZE + STORAGE_SERVICE_RECORD_SIZE));

    /* Append to existing valid file keeps records and appends. */
    storage_host_record_t r3 = host_rec_default(d2 + 5, 30.0, 1200.0, 30.0);
    CHECK(storage_append_host(dir, &r3) == STORAGE_OK);
    CHECK(file_size_test(hpath2) ==
          (long)(STORAGE_HEADER_SIZE + 2 * STORAGE_HOST_RECORD_SIZE));

    /* Range reads across dates and per-type reads. */
    host_collect_t hc;
    memset(&hc, 0, sizeof(hc));
    storage_read_stats_t stats;
    storage_read_stats_reset(&stats);
    CHECK(storage_read_host_range(dir, d1 - 100, d2 + 100, collect_host_cb,
                                  &hc, &stats) == STORAGE_OK);
    CHECK(hc.count == 3 && hc.first == d1 && hc.last == d2 + 5);
    CHECK(near(hc.first_cpu, 10.0) && near(hc.last_cpu, 30.0));
    CHECK(stats.files_opened == 2 && stats.files_missing == 0 &&
          stats.files_corrupt == 0 && stats.records_in_range == 3);
    memset(&hc, 0, sizeof(hc));
    storage_read_stats_reset(&stats);
    CHECK(storage_read_host_range(dir, d2 - 10, d2 + 5, collect_host_cb, &hc,
                                  &stats) == STORAGE_OK);
    CHECK(hc.count == 2 && hc.first == d2 && stats.files_opened == 2);
    memset(&hc, 0, sizeof(hc));
    storage_read_stats_reset(&stats);
    CHECK(storage_read_host_range(dir, d2 + 100, d2 + 2000, collect_host_cb,
                                  &hc, &stats) == STORAGE_OK);
    CHECK(hc.count == 0 && stats.files_missing == 0 &&
          stats.records_in_range == 0);
    CHECK(storage_read_host_range(dir, d1, d2, NULL, NULL, &stats) ==
          STORAGE_ERR_INVALID);
    CHECK(storage_read_host_range(dir, d2, d1, collect_host_cb, &hc, &stats) ==
          STORAGE_ERR_INVALID);

    /* Use a simple callback-based read via file checks below. */
    CHECK(storage_read_disk_range(dir, "vda", d2, d2, NULL, NULL, NULL) ==
          STORAGE_ERR_INVALID);

    /* List dates and series. */
    list_collect_t lc;
    memset(&lc, 0, sizeof(lc));
    CHECK(storage_list_dates(dir, STORAGE_KIND_HOST, NULL, collect_date_cb,
                             &lc) == STORAGE_OK);
    CHECK(lc.count == 2 && strcmp(lc.dates[0], "20261221") == 0 &&
          strcmp(lc.dates[1], "20261222") == 0);
    memset(&lc, 0, sizeof(lc));
    CHECK(storage_list_series(dir, STORAGE_KIND_DISK, collect_name_cb, &lc) ==
          STORAGE_OK);
    CHECK(lc.name_count == 1 && strcmp(lc.names[0], "vda") == 0);
    memset(&lc, 0, sizeof(lc));
    CHECK(storage_list_series(dir, STORAGE_KIND_MOUNT, collect_name_cb, &lc) ==
          STORAGE_OK);
    CHECK(lc.name_count == 1 && strcmp(lc.names[0], mh) == 0);
    memset(&lc, 0, sizeof(lc));
    CHECK(storage_list_series(dir, STORAGE_KIND_SERVICE, collect_name_cb,
                             &lc) == STORAGE_OK);
    CHECK(lc.name_count == 1 && strcmp(lc.names[0], sh) == 0);
    memset(&lc, 0, sizeof(lc));
    CHECK(storage_list_dates(dir, STORAGE_KIND_DISK, "vda", collect_date_cb,
                             &lc) == STORAGE_OK);
    CHECK(lc.count == 1 && strcmp(lc.dates[0], "20261222") == 0);
    CHECK(storage_list_dates(dir, STORAGE_KIND_HOST, NULL, NULL, NULL) ==
          STORAGE_ERR_INVALID);
    (void)count_never_cb;

    /* Trailing incomplete record is ignored; corrupted header files skipped. */
    char pathbuf[1200];
    snprintf(pathbuf, sizeof(pathbuf), "%s/host-20261222.bin", hist);
    FILE *fp = fopen(pathbuf, "ab");
    CHECK(fp != NULL);
    if (fp) {
        uint8_t junk[37];
        memset(junk, 0x5a, sizeof(junk));
        CHECK(fwrite(junk, 1, sizeof(junk), fp) == sizeof(junk));
        fclose(fp);
    }
    memset(&hc, 0, sizeof(hc));
    storage_read_stats_reset(&stats);
    CHECK(storage_read_host_range(dir, d2 - 1, d2 + 10, collect_host_cb, &hc,
                                  &stats) == STORAGE_OK);
    CHECK(hc.count == 2 && stats.trailing_partial_bytes == 37);

    /* Truncate a copy mid-record: partial tail ignored. */
    char copy_path[1200];
    snprintf(copy_path, sizeof(copy_path), "%s/host-20261221.bin", hist);
    CHECK(file_size_test(copy_path) ==
          (long)(STORAGE_HEADER_SIZE + STORAGE_HOST_RECORD_SIZE));
    CHECK(truncate(copy_path, STORAGE_HEADER_SIZE + 20) == 0);
    memset(&hc, 0, sizeof(hc));
    storage_read_stats_reset(&stats);
    CHECK(storage_read_host_range(dir, d1 - 10, d1 + 10, collect_host_cb, &hc,
                                  &stats) == STORAGE_OK);
    CHECK(hc.count == 0);
    /* 20 trailing bytes in the truncated 20261221 file plus the 37 junk bytes
       previously appended to 20261222 (both date files are in range). */
    CHECK(stats.files_corrupt == 0 && stats.trailing_partial_bytes == 57);

    /* Bad magic / version / record_size files are skipped while good ones
       still parse. */
    char bad1[1200], bad2[1200];
    snprintf(bad1, sizeof(bad1), "%s/host-20261223.bin", hist);
    snprintf(bad2, sizeof(bad2), "%s/host-20261224.bin", hist);
    uint8_t hdrbuf[STORAGE_HEADER_SIZE];
    storage_header_encode(STORAGE_MAGIC_DISK, STORAGE_HOST_RECORD_SIZE, 0,
                          hdrbuf);
    CHECK(write_binary_file(bad1, hdrbuf, sizeof(hdrbuf)) == 0);
    storage_header_encode(STORAGE_MAGIC_HOST, 99, 0, hdrbuf);
    CHECK(write_binary_file(bad2, hdrbuf, sizeof(hdrbuf)) == 0);
    int64_t d23 = local_epoch(2026, 12, 23, 12, 0, 0);
    int64_t d24 = local_epoch(2026, 12, 24, 12, 0, 0);
    memset(&hc, 0, sizeof(hc));
    storage_read_stats_reset(&stats);
    CHECK(storage_read_host_range(dir, d2, d23, collect_host_cb, &hc,
                                  &stats) == STORAGE_OK);
    CHECK(hc.count == 2 && stats.files_corrupt == 1);
    storage_read_stats_reset(&stats);
    memset(&hc, 0, sizeof(hc));
    CHECK(storage_read_host_range(dir, d24, d24, collect_host_cb, &hc,
                                  &stats) == STORAGE_OK);
    CHECK(hc.count == 0 && stats.files_corrupt == 1);

    /* Appending to corrupt existing files reports a specific error. */
    storage_host_record_t rbad = host_rec_default(d23, 1.0, 1.0, 1.0);
    CHECK(storage_append_host(dir, &rbad) == STORAGE_ERR_MAGIC);
    storage_host_record_t rbad2 = host_rec_default(d24, 1.0, 1.0, 1.0);
    CHECK(storage_append_host(dir, &rbad2) == STORAGE_ERR_RECORD_SIZE);
    char shortpath[1200];
    snprintf(shortpath, sizeof(shortpath), "%s/host-20261225.bin", hist);
    uint8_t tiny[5] = {1, 2, 3, 4, 5};
    CHECK(write_binary_file(shortpath, tiny, sizeof(tiny)) == 0);
    int64_t d25 = local_epoch(2026, 12, 25, 12, 0, 0);
    storage_host_record_t rbad3 = host_rec_default(d25, 1.0, 1.0, 1.0);
    CHECK(storage_append_host(dir, &rbad3) == STORAGE_ERR_CORRUPT);

    /* Meta maps: dedupe, update, TSV escaping, lookup. */
    storage_mount_meta_t mm[2];
    memset(mm, 0, sizeof(mm));
    snprintf(mm[0].hash, sizeof(mm[0].hash), "%s", mh);
    snprintf(mm[0].key, sizeof(mm[0].key), "/");
    snprintf(mm[0].mount, sizeof(mm[0].mount), "/");
    snprintf(mm[0].device, sizeof(mm[0].device), "/dev/vda2");
    snprintf(mm[0].fstype, sizeof(mm[0].fstype), "ext4");
    const char *weird_key = "/mnt/a\tb\nc\\d,\"q\"";
    char weird_hash[STORAGE_HASH_HEX_SIZE];
    storage_hash_hex(weird_key, weird_hash);
    snprintf(mm[1].hash, sizeof(mm[1].hash), "%s", weird_hash);
    snprintf(mm[1].key, sizeof(mm[1].key), "%s", weird_key);
    snprintf(mm[1].mount, sizeof(mm[1].mount), "weird,mount");
    snprintf(mm[1].device, sizeof(mm[1].device), "/dev/vdb1");
    snprintf(mm[1].fstype, sizeof(mm[1].fstype), "xfs");
    CHECK(storage_meta_upsert_mounts(dir, mm, 2) == STORAGE_OK);
    storage_mount_meta_t mm_out;
    CHECK(storage_meta_lookup_mount(dir, weird_hash, &mm_out) == 1);
    CHECK(strcmp(mm_out.key, weird_key) == 0);
    CHECK(strcmp(mm_out.mount, "weird,mount") == 0);
    CHECK(strcmp(mm_out.device, "/dev/vdb1") == 0);
    CHECK(strcmp(mm_out.fstype, "xfs") == 0);
    CHECK(storage_meta_lookup_mount(dir, "0000000000000000", &mm_out) == 0);
    CHECK(storage_meta_lookup_mount(dir, "bad", &mm_out) == STORAGE_ERR_INVALID);
    /* Update existing entry (dedupe) + add second; no duplicate lines. */
    snprintf(mm[0].device, sizeof(mm[0].device), "/dev/vda9");
    CHECK(storage_meta_upsert_mounts(dir, mm, 1) == STORAGE_OK);
    char metapath[1200];
    snprintf(metapath, sizeof(metapath), "%s/mounts.tsv", meta);
    CHECK(count_file_lines(metapath) == 2);
    CHECK(storage_meta_lookup_mount(dir, mh, &mm_out) == 1);
    CHECK(strcmp(mm_out.device, "/dev/vda9") == 0);

    storage_service_meta_t sm[2];
    memset(sm, 0, sizeof(sm));
    snprintf(sm[0].hash, sizeof(sm[0].hash), "%s", sh);
    snprintf(sm[0].path, sizeof(sm[0].path), "system.slice/test.service");
    snprintf(sm[0].name, sizeof(sm[0].name), "test.service");
    const char *weird_path = "system.slice/a,b \"q\".scope";
    char weird_svc_hash[STORAGE_HASH_HEX_SIZE];
    storage_hash_hex(weird_path, weird_svc_hash);
    snprintf(sm[1].hash, sizeof(sm[1].hash), "%s", weird_svc_hash);
    snprintf(sm[1].path, sizeof(sm[1].path), "%s", weird_path);
    snprintf(sm[1].name, sizeof(sm[1].name), "display,name");
    CHECK(storage_meta_upsert_services(dir, sm, 2) == STORAGE_OK);
    storage_service_meta_t sm_out;
    CHECK(storage_meta_lookup_service(dir, weird_svc_hash, &sm_out) == 1);
    CHECK(strcmp(sm_out.path, weird_path) == 0);
    CHECK(strcmp(sm_out.name, "display,name") == 0);
    CHECK(storage_meta_upsert_services(dir, sm, 2) == STORAGE_OK);
    char svcpath[1200];
    snprintf(svcpath, sizeof(svcpath), "%s/services.tsv", meta);
    CHECK(count_file_lines(svcpath) == 2);

    /* Events: one valid JSON per line, local ISO time, extra fields. */
    int64_t evts = local_epoch(2026, 12, 22, 12, 0, 0);
    storage_event_extra_t ex;
    memset(&ex, 0, sizeof(ex));
    ex.rule = "memory";
    ex.alert_level = "warn";
    ex.has_value = 1;
    ex.value = 91.5;
    ex.has_threshold = 1;
    ex.threshold = 85.0;
    ex.has_duration = 1;
    ex.duration_seconds = 30.0;
    CHECK(storage_event_append(dir, evts, "alert_triggered", "warn",
                               "msg \"q\" \\ test", &ex) == STORAGE_OK);
    storage_event_extra_t ex2;
    memset(&ex2, 0, sizeof(ex2));
    ex2.has_gap_seconds = 1;
    ex2.gap_seconds = 12.5;
    ex2.has_reason = 1;
    ex2.reason = "reason\twith\\tab";
    CHECK(storage_event_append(dir, evts + 1, "sampling_gap", "bogus-level",
                               "gap", &ex2) == STORAGE_OK);
    storage_event_extra_t ex3;
    memset(&ex3, 0, sizeof(ex3));
    ex3.has_counts = 1;
    ex3.history_removed = 2;
    ex3.events_removed = 1;
    ex3.reports_removed = 1;
    ex3.meta_removed = 3;
    CHECK(storage_event_append(dir, evts + 2, "cleanup", "info", "cleaned",
                               &ex3) == STORAGE_OK);
    CHECK(storage_event_append(dir, evts, "bad", "info", "x", NULL) ==
          STORAGE_OK);
    char evpath[1200];
    snprintf(evpath, sizeof(evpath), "%s/events-20261222.log", eventsdir);
    CHECK(stat(evpath, &st) == 0 && (st.st_mode & 0777) == 0600);
    char evbuf[8192];
    CHECK(read_text_file_test(evpath, evbuf, sizeof(evbuf)) > 0);
    CHECK(strstr(evbuf, "\"rule\":\"memory\"") != NULL);
    CHECK(strstr(evbuf, "\"value\":91.5") != NULL);
    CHECK(strstr(evbuf, "\"gap_seconds\":12.500") != NULL);
    CHECK(strstr(evbuf, "\"history_removed\":2") != NULL);
    CHECK(strstr(evbuf, "msg \\\"q\\\" \\\\ test") != NULL);
    int ev_lines = count_file_lines(evpath);
    CHECK(ev_lines == 4);
    {
        char *savep = NULL;
        char *line = strtok_r(evbuf, "\n", &savep);
        int idx = 0;
        while (line) {
            CHECK(json_is_valid(line));
            char field[256];
            CHECK(json_extract_string_field(line, "time", field,
                                            sizeof(field)) == 1);
            CHECK(strstr(field, "2026-12-22T12:00:0") != NULL);
            CHECK(strchr(field, 'T') != NULL);
            CHECK(json_extract_string_field(line, "type", field,
                                            sizeof(field)) == 1);
            CHECK(json_extract_string_field(line, "level", field,
                                            sizeof(field)) == 1);
            if (idx == 1) CHECK(strcmp(field, "info") == 0);
            idx++;
            line = strtok_r(NULL, "\n", &savep);
        }
        CHECK(idx == 4);
    }

    typedef struct {
        size_t lines;
    } evline_ctx_t;
    evline_ctx_t evc;
    memset(&evc, 0, sizeof(evc));
    storage_read_stats_t estats;
    storage_read_stats_reset(&estats);
    /* Reuse a simple line counter callback via local helper below. */
    (void)evc;
    (void)estats;

    /* State save/load roundtrip. */
    storage_state_t state, loaded;
    storage_state_init(&state);
    snprintf(state.last_report_date, sizeof(state.last_report_date),
             "2026-12-22");
    snprintf(state.pending_report_date, sizeof(state.pending_report_date),
             "2026-12-23");
    state.report_fail_count = 2;
    state.report_last_attempt_epoch = 1700000123;
    CHECK(storage_state_save(dir, &state) == STORAGE_OK);
    char statepath[1200];
    snprintf(statepath, sizeof(statepath), "%s/state", dir);
    CHECK(stat(statepath, &st) == 0 && (st.st_mode & 0777) == 0600);
    CHECK(storage_state_load(dir, &loaded) == STORAGE_OK);
    CHECK(strcmp(loaded.last_report_date, "2026-12-22") == 0);
    CHECK(strcmp(loaded.pending_report_date, "2026-12-23") == 0);
    CHECK(loaded.report_fail_count == 2);
    CHECK(loaded.report_last_attempt_epoch == 1700000123);
    CHECK(write_text_file(statepath,
                          "last_report_date=2026-12-24\nunknown=1\nbadline\n"
                          "report_fail_count=oops\n") == 0);
    CHECK(storage_state_load(dir, &loaded) == STORAGE_OK);
    CHECK(strcmp(loaded.last_report_date, "2026-12-24") == 0);
    CHECK(loaded.report_fail_count == 0);
    CHECK(storage_state_load(NULL, &loaded) == STORAGE_ERR_INVALID);
    CHECK(storage_state_save(dir, NULL) == STORAGE_ERR_INVALID);

    /* Single-instance lock. */
    storage_lock_t l1, l2, l3;
    storage_lock_init(&l1);
    storage_lock_init(&l2);
    storage_lock_init(&l3);
    CHECK(l1.fd == -1);
    CHECK(storage_lock_acquire(dir, &l1) == STORAGE_OK);
    CHECK(storage_lock_acquire(dir, &l2) == STORAGE_ERR_LOCKED);
    storage_lock_release(&l1);
    CHECK(storage_lock_acquire(dir, &l3) == STORAGE_OK);
    storage_lock_release(&l3);
    CHECK(storage_lock_acquire(NULL, &l1) == STORAGE_ERR_INVALID);
    char lockpath[1200];
    snprintf(lockpath, sizeof(lockpath), "%s/lock", dir);
    CHECK(stat(lockpath, &st) == 0 && (st.st_mode & 0777) == 0600);

    /* Out-of-order appends (clock rollback) stay append-only; readers still
       see every record and existing bytes are never overwritten. */
    char ooodir[1200];
    snprintf(ooodir, sizeof(ooodir), "%s/ooo", root);
    CHECK(storage_ensure_dirs(ooodir, err, sizeof(err)) == STORAGE_OK);
    storage_host_record_t o1 = host_rec_default(d2 + 5, 55.0, 1.0, 1.0);
    storage_host_record_t o2 = host_rec_default(d2, 66.0, 2.0, 2.0);
    CHECK(storage_append_host(ooodir, &o1) == STORAGE_OK);
    CHECK(storage_append_host(ooodir, &o2) == STORAGE_OK);
    char oopath[1200];
    fmt_path_buf(oopath, sizeof(oopath), "%s/history/host-20261222.bin",
                 ooodir);
    CHECK(file_size_test(oopath) ==
          (long)(STORAGE_HEADER_SIZE + 2 * STORAGE_HOST_RECORD_SIZE));
    host_collect_t ooc;
    memset(&ooc, 0, sizeof(ooc));
    storage_read_stats_t oost;
    storage_read_stats_reset(&oost);
    CHECK(storage_read_host_range(ooodir, d2 - 10, d2 + 10, collect_host_cb,
                                  &ooc, &oost) == STORAGE_OK);
    CHECK(ooc.count == 2 && ooc.first == d2 + 5 && ooc.last == d2);
    CHECK(near(ooc.first_cpu, 55.0) && near(ooc.last_cpu, 66.0));

    /* Incomplete trailing record repair on next append: truncate to the last
       complete record boundary and append cleanly. */
    char trdir[1200];
    snprintf(trdir, sizeof(trdir), "%s/tailrepair", root);
    CHECK(storage_ensure_dirs(trdir, err, sizeof(err)) == STORAGE_OK);
    storage_host_record_t tr1 = host_rec_default(d2, 11.0, 1.0, 1.0);
    storage_host_record_t tr2 = host_rec_default(d2 + 5, 22.0, 2.0, 2.0);
    storage_host_record_t tr3 = host_rec_default(d2 + 10, 33.0, 3.0, 3.0);
    CHECK(storage_append_host(trdir, &tr1) == STORAGE_OK);
    CHECK(storage_append_host(trdir, &tr2) == STORAGE_OK);
    char trpath[1200];
    fmt_path_buf(trpath, sizeof(trpath), "%s/history/host-20261222.bin",
                 trdir);
    FILE *tfp = fopen(trpath, "ab");
    CHECK(tfp != NULL);
    if (tfp) {
        uint8_t junk[37];
        memset(junk, 0x5a, sizeof(junk));
        CHECK(fwrite(junk, 1, sizeof(junk), tfp) == sizeof(junk));
        fclose(tfp);
    }
    CHECK(file_size_test(trpath) ==
          (long)(STORAGE_HEADER_SIZE + 2 * STORAGE_HOST_RECORD_SIZE + 37));
    CHECK(storage_append_host(trdir, &tr3) == STORAGE_OK);
    CHECK(file_size_test(trpath) ==
          (long)(STORAGE_HEADER_SIZE + 3 * STORAGE_HOST_RECORD_SIZE));
    host_collect_t trc;
    memset(&trc, 0, sizeof(trc));
    storage_read_stats_t trs;
    storage_read_stats_reset(&trs);
    CHECK(storage_read_host_range(trdir, d2 - 10, d2 + 20, collect_host_cb,
                                  &trc, &trs) == STORAGE_OK);
    CHECK(trc.count == 3 && trc.first == d2 && trc.last == d2 + 10);
    CHECK(near(trc.first_cpu, 11.0) && near(trc.last_cpu, 33.0));
    CHECK(trs.trailing_partial_bytes == 0);

    /* First-write header short write (ENOSPC simulation): roll back the new
       file to size 0 while holding the lock so the next append retries a
       clean header; pre-existing non-empty short files stay CORRUPT. */
    char hdrdir[1200], hdrpath[1300];
    snprintf(hdrdir, sizeof(hdrdir), "%s/headershort", root);
    CHECK(storage_ensure_dirs(hdrdir, err, sizeof(err)) == STORAGE_OK);
    fmt_path_buf(hdrpath, sizeof(hdrpath), "%s/history/host-20261222.bin",
                 hdrdir);
    storage_host_record_t hdrrec = host_rec_default(d2, 44.0, 1.0, 1.0);
    saved_env_t s_hdr = save_env_var("MTRTOOL_TEST_HEADER_SHORT_WRITE");
    setenv("MTRTOOL_TEST_HEADER_SHORT_WRITE", "1", 1);
    CHECK(storage_append_host(hdrdir, &hdrrec) == STORAGE_ERR_IO);
    CHECK(file_size_test(hdrpath) == 0);
    unsetenv("MTRTOOL_TEST_HEADER_SHORT_WRITE");
    CHECK(storage_append_host(hdrdir, &hdrrec) == STORAGE_OK);
    CHECK(file_size_test(hdrpath) ==
          (long)(STORAGE_HEADER_SIZE + STORAGE_HOST_RECORD_SIZE));
    host_collect_t hdrc;
    memset(&hdrc, 0, sizeof(hdrc));
    storage_read_stats_t hdrs;
    storage_read_stats_reset(&hdrs);
    CHECK(storage_read_host_range(hdrdir, d2 - 10, d2 + 10, collect_host_cb,
                                  &hdrc, &hdrs) == STORAGE_OK);
    CHECK(hdrc.count == 1 && near(hdrc.first_cpu, 44.0));
    restore_env_var("MTRTOOL_TEST_HEADER_SHORT_WRITE", &s_hdr);
    /* A pre-existing non-empty file shorter than the header is still
       rejected as corrupt (not silently truncated). */
    char badhdr[1200], badhdrpath[1300];
    snprintf(badhdr, sizeof(badhdr), "%s/headercorrupt", root);
    CHECK(storage_ensure_dirs(badhdr, err, sizeof(err)) == STORAGE_OK);
    fmt_path_buf(badhdrpath, sizeof(badhdrpath),
                 "%s/history/host-20261222.bin", badhdr);
    const uint8_t shortjunk[6] = {1, 2, 3, 4, 5, 6};
    CHECK(write_binary_file(badhdrpath, shortjunk, sizeof(shortjunk)) == 0);
    CHECK(storage_append_host(badhdr, &hdrrec) == STORAGE_ERR_CORRUPT);
    CHECK(file_size_test(badhdrpath) == (long)sizeof(shortjunk));

    /* Event JSONL always valid UTF-8/JSON even with invalid/truncated bytes. */
    char sandir[1200];
    snprintf(sandir, sizeof(sandir), "%s/sanitize", root);
    CHECK(storage_ensure_dirs(sandir, err, sizeof(err)) == STORAGE_OK);
    storage_event_extra_t ux;
    memset(&ux, 0, sizeof(ux));
    ux.has_reason = 1;
    const char *bad_reason = "\xff\xfe bad \xe4\xb8 tail \xe4\xb8\xad\xe6\x96\x87";
    ux.reason = bad_reason;
    CHECK(storage_event_append(sandir, d2, "storage_error", "error",
                               "\xff message \xe4\xb8", &ux) == STORAGE_OK);
    char sanpath[1200], sanbuf[4096];
    fmt_path_buf(sanpath, sizeof(sanpath), "%s/events/events-20261222.log",
                 sandir);
    CHECK(read_text_file_test(sanpath, sanbuf, sizeof(sanbuf)) > 0);
    CHECK(is_valid_utf8_test((const unsigned char *)sanbuf) == 1);
    {
        char *copy = strdup(sanbuf);
        CHECK(copy != NULL);
        if (copy) {
            char *nl = strchr(copy, '\n');
            if (nl) *nl = '\0';
            CHECK(json_is_valid(copy));
            CHECK(strstr(copy, "\xEF\xBF\xBD") != NULL);
            CHECK(strstr(copy, "\xE4\xB8\xAD\xE6\x96\x87") != NULL);
            free(copy);
        }
    }

    /* Report lock API (cross-process serialization primitive). */
    storage_lock_t rl1, rl2;
    storage_lock_init(&rl1);
    storage_lock_init(&rl2);
    CHECK(storage_report_lock_acquire(dir, 0, &rl1) == STORAGE_OK);
    CHECK(storage_report_lock_acquire(dir, 0, &rl2) == STORAGE_ERR_LOCKED);
    storage_lock_release(&rl1);
    CHECK(storage_report_lock_acquire(dir, 0, &rl2) == STORAGE_OK);
    storage_lock_release(&rl2);

    /* Event JSONL interrupted/partial tail is repaired before appending. */
    char evr[1200], evrlog[1200];
    snprintf(evr, sizeof(evr), "%s/evrepair", root);
    CHECK(storage_ensure_dirs(evr, err, sizeof(err)) == STORAGE_OK);
    fmt_path_buf(evrlog, sizeof(evrlog), "%s/events/events-20261222.log",
                 evr);
    CHECK(write_text_file(evrlog,
                          "{\"ts\":1,\"type\":\"daemon_start\","
                          "\"level\":\"info\",\"message\":\"ok\"}\n"
                          "{\"ts\":2,\"type\":\"partial") == 0);
    CHECK(storage_event_append(evr, d2, "cleanup", "info", "repaired",
                               NULL) == STORAGE_OK);
    char evrtext[4096];
    CHECK(read_text_file_test(evrlog, evrtext, sizeof(evrtext)) > 0);
    CHECK(count_file_lines(evrlog) == 2);
    CHECK(strstr(evrtext, "partial") == NULL);
    CHECK(strstr(evrtext, "\"message\":\"repaired\"") != NULL);
    {
        char *copy = strdup(evrtext);
        CHECK(copy != NULL);
        if (copy) {
            char *save = NULL;
            for (char *line = strtok_r(copy, "\n", &save); line != NULL;
                 line = strtok_r(NULL, "\n", &save)) {
                CHECK(json_is_valid(line));
            }
            free(copy);
        }
    }
    /* A partial fragment with no newline at all is truncated to 0. */
    CHECK(write_text_file(evrlog, "{\"ts\":3") == 0);
    CHECK(storage_event_append(evr, d2 + 1, "cleanup", "info", "fresh",
                               NULL) == STORAGE_OK);
    CHECK(count_file_lines(evrlog) == 1);
    CHECK(read_text_file_test(evrlog, evrtext, sizeof(evrtext)) > 0);
    CHECK(strstr(evrtext, "\"message\":\"fresh\"") != NULL);
    {
        char *nl = strchr(evrtext, '\n');
        if (nl) *nl = '\0';
        CHECK(json_is_valid(evrtext));
    }

    /* Indexed service-meta upsert: 800 entries, unchanged repeats do not
       rewrite the file, and a single change updates correctly. */
    char msdir[1200], mspath[1300];
    snprintf(msdir, sizeof(msdir), "%s/metaperf", root);
    CHECK(storage_ensure_dirs(msdir, err, sizeof(err)) == STORAGE_OK);
    const size_t nmeta = 800;
    storage_service_meta_t *mdata =
        calloc(nmeta, sizeof(storage_service_meta_t));
    CHECK(mdata != NULL);
    if (mdata) {
        for (size_t i = 0; i < nmeta; i++) {
            snprintf(mdata[i].hash, sizeof(mdata[i].hash), "%016llx",
                     (unsigned long long)(i + 1));
            snprintf(mdata[i].path, sizeof(mdata[i].path),
                     "system.slice/svc-%03zu.service", i);
            snprintf(mdata[i].name, sizeof(mdata[i].name),
                     "svc-%03zu.service", i);
        }
        CHECK(storage_meta_upsert_services(msdir, mdata, nmeta) ==
              STORAGE_OK);
        fmt_path_buf(mspath, sizeof(mspath), "%s/meta/services.tsv", msdir);
        struct stat st1, st2;
        CHECK(stat(mspath, &st1) == 0);
        double t0 = test_mono_s();
        for (int rep = 0; rep < 5; rep++) {
            CHECK(storage_meta_upsert_services(msdir, mdata, nmeta) ==
                  STORAGE_OK);
        }
        double elapsed = test_mono_s() - t0;
        CHECK(elapsed < 5.0);
        CHECK(stat(mspath, &st2) == 0);
        CHECK(st1.st_ino == st2.st_ino && st1.st_size == st2.st_size);
        snprintf(mdata[0].name, sizeof(mdata[0].name), "renamed.service");
        CHECK(storage_meta_upsert_services(msdir, mdata, 1) == STORAGE_OK);
        char msbuf[131072];
        CHECK(read_text_file_test(mspath, msbuf, sizeof(msbuf)) > 0);
        CHECK(strstr(msbuf, "renamed.service") != NULL);
        free(mdata);
    }

    /* ---- Round 3: atomic temp symlink safety, FIFO/symlink read rejection,
       event flock failure propagation and dirfd append directory-swap. ---- */
    {
        char dir[1024], absd[400], external_raw[1200], external[400];
        snprintf(dir, sizeof(dir), "%s/round3_storage", root);
        abs_from_cwd(dir, absd, sizeof(absd));
        fmt_path_buf(external_raw, sizeof(external_raw), "%s/external_target",
                     root);
        abs_from_cwd(external_raw, external, sizeof(external));
        CHECK(write_text_file(external, "KEEP-EXTERNAL") == 0);
        CHECK(storage_ensure_dirs(absd, err, sizeof(err)) == STORAGE_OK);
        char state_path[1300], tmp_old[1400], meta_tmp_old[1400];
        fmt_path_buf(state_path, sizeof(state_path), "%s/state", absd);
        fmt_path_buf(tmp_old, sizeof(tmp_old), "%s/state.tmp.%ld", absd,
                     (long)getpid());
        CHECK(symlink(external, tmp_old) == 0);
        storage_state_t pst;
        storage_state_init(&pst);
        snprintf(pst.last_report_date, sizeof(pst.last_report_date),
                 "2026-12-22");
        CHECK(storage_state_save(absd, &pst) == STORAGE_OK);
        char tbuf[256];
        CHECK(read_text_file_test(external, tbuf, sizeof(tbuf)) > 0);
        CHECK(strcmp(tbuf, "KEEP-EXTERNAL") == 0);
        CHECK(lstat(state_path, &(struct stat){0}) == 0);
        /* Final state symlink entry is replaced, never followed. */
        CHECK(unlink(state_path) == 0);
        CHECK(symlink(external, state_path) == 0);
        pst.report_fail_count = 2;
        CHECK(storage_state_save(absd, &pst) == STORAGE_OK);
        CHECK(read_text_file_test(external, tbuf, sizeof(tbuf)) > 0);
        CHECK(strcmp(tbuf, "KEEP-EXTERNAL") == 0);
        struct stat sst;
        CHECK(lstat(state_path, &sst) == 0 && S_ISREG(sst.st_mode));
        storage_state_t ploaded;
        CHECK(storage_state_load(absd, &ploaded) == STORAGE_OK);
        CHECK(strcmp(ploaded.last_report_date, "2026-12-22") == 0);
        CHECK(ploaded.report_fail_count == 2);
        /* Meta atomic temp entry symlink cannot truncate the target. */
        fmt_path_buf(meta_tmp_old, sizeof(meta_tmp_old),
                     "%s/meta/mounts.tsv.tmp.%ld", absd, (long)getpid());
        CHECK(symlink(external, meta_tmp_old) == 0);
        storage_mount_meta_t pmm;
        memset(&pmm, 0, sizeof(pmm));
        snprintf(pmm.hash, sizeof(pmm.hash), "aaaaaaaaaaaaaaaa");
        snprintf(pmm.key, sizeof(pmm.key), "/p1");
        snprintf(pmm.mount, sizeof(pmm.mount), "/p1");
        snprintf(pmm.device, sizeof(pmm.device), "/dev/p1");
        snprintf(pmm.fstype, sizeof(pmm.fstype), "ext4");
        CHECK(storage_meta_upsert_mounts(absd, &pmm, 1) == STORAGE_OK);
        CHECK(read_text_file_test(external, tbuf, sizeof(tbuf)) > 0);
        CHECK(strcmp(tbuf, "KEEP-EXTERNAL") == 0);
        /* Force the writer's first actual temp candidate to collide with an
           absolute sentinel symlink: O_EXCL|O_NOFOLLOW must fail and retry a
           fresh candidate without ever touching the sentinel target. */
        char forced_state[1400], forced_meta[1400];
        fmt_path_buf(forced_state, sizeof(forced_state),
                     "%s/.forced-state.tmp", absd);
        CHECK(symlink(external, forced_state) == 0);
        setenv("MTRTOOL_TEST_ATOMIC_TEMP_FORCE_NAME", ".forced-state.tmp", 1);
        pst.report_fail_count = 3;
        CHECK(storage_state_save(absd, &pst) == STORAGE_OK);
        unsetenv("MTRTOOL_TEST_ATOMIC_TEMP_FORCE_NAME");
        CHECK(read_text_file_test(external, tbuf, sizeof(tbuf)) > 0);
        CHECK(strcmp(tbuf, "KEEP-EXTERNAL") == 0);
        struct stat fst;
        CHECK(lstat(forced_state, &fst) == 0 && S_ISLNK(fst.st_mode));
        fmt_path_buf(forced_meta, sizeof(forced_meta),
                     "%s/meta/.forced-meta.tmp", absd);
        CHECK(symlink(external, forced_meta) == 0);
        setenv("MTRTOOL_TEST_ATOMIC_TEMP_FORCE_NAME", ".forced-meta.tmp", 1);
        pmm.mount[0] = '\0';
        snprintf(pmm.mount, sizeof(pmm.mount), "/p2");
        CHECK(storage_meta_upsert_mounts(absd, &pmm, 1) == STORAGE_OK);
        unsetenv("MTRTOOL_TEST_ATOMIC_TEMP_FORCE_NAME");
        CHECK(read_text_file_test(external, tbuf, sizeof(tbuf)) > 0);
        CHECK(strcmp(tbuf, "KEEP-EXTERNAL") == 0);
        CHECK(lstat(forced_meta, &fst) == 0 && S_ISLNK(fst.st_mode));

        /* Event writer propagates flock failure without touching the log. */
        int64_t evnow = local_epoch(2026, 12, 22, 12, 0, 0);
        CHECK(storage_event_append(absd, evnow, "daemon_start", "info",
                                   "ok", NULL) == STORAGE_OK);
        char evpath[1300], evbefore[4096], evafter[4096];
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absd);
        CHECK(read_text_file_test(evpath, evbefore, sizeof(evbefore)) > 0);
        setenv("MTRTOOL_TEST_EVENT_FLOCK_FAIL", "1", 1);
        CHECK(storage_event_append(absd, evnow + 1, "daemon_start", "info",
                                   "blocked", NULL) == STORAGE_ERR_IO);
        unsetenv("MTRTOOL_TEST_EVENT_FLOCK_FAIL");
        CHECK(read_text_file_test(evpath, evafter, sizeof(evafter)) > 0);
        CHECK(strcmp(evbefore, evafter) == 0);
        CHECK(storage_event_append(absd, evnow + 2, "daemon_start", "info",
                                   "after", NULL) == STORAGE_OK);

        /* Append history/events through validated dirfd rejects a replaced
           subdir symlink and never writes into the external directory. */
        char dirswap[1024], abs_swap[400], extdir[1024], abs_ext[400];
        snprintf(dirswap, sizeof(dirswap), "%s/round3_dirswap", root);
        snprintf(extdir, sizeof(extdir), "%s/round3_extdir", root);
        abs_from_cwd(dirswap, abs_swap, sizeof(abs_swap));
        abs_from_cwd(extdir, abs_ext, sizeof(abs_ext));
        CHECK(mkdir(extdir, 0755) == 0);
        CHECK(storage_ensure_dirs(abs_swap, err, sizeof(err)) == STORAGE_OK);
        char histdir[1300], evdir[1300];
        fmt_path_buf(histdir, sizeof(histdir), "%s/history", abs_swap);
        fmt_path_buf(evdir, sizeof(evdir), "%s/events", abs_swap);
        CHECK(rmdir(histdir) == 0);
        CHECK(symlink(abs_ext, histdir) == 0);
        storage_host_record_t dhr = host_rec_default(evnow, 1.0, 1.0, 1.0);
        CHECK(storage_append_host(abs_swap, &dhr) == STORAGE_ERR_IO);
        CHECK(rmdir(evdir) == 0);
        CHECK(symlink(abs_ext, evdir) == 0);
        CHECK(storage_event_append(abs_swap, evnow, "daemon_start", "info",
                                   "x", NULL) == STORAGE_ERR_IO);
        CHECK(count_dir_entries(abs_ext) == 0);

        /* Deterministic race: swap history/events after append has opened the
           validated subdir dirfd; the record must land in the original
           renamed directory, not in the newly installed path. */
        char raced[1024], abs_raced[400], barrier[1200], ready[1300], go[1400];
        snprintf(raced, sizeof(raced), "%s/round3_append_race", root);
        abs_from_cwd(raced, abs_raced, sizeof(abs_raced));
        CHECK(storage_ensure_dirs(abs_raced, err, sizeof(err)) == STORAGE_OK);
        fmt_path_buf(barrier, sizeof(barrier), "%s/append_barrier", root);
        CHECK(mkdir(barrier, 0755) == 0);
        fmt_path_buf(ready, sizeof(ready), "%s/ready", barrier);
        fmt_path_buf(go, sizeof(go), "%s/go", barrier);
        saved_env_t sbar = save_env_var("MTRTOOL_TEST_APPEND_DIR_BARRIER");
        setenv("MTRTOOL_TEST_APPEND_DIR_BARRIER", barrier, 1);
        char hist_live[1300], hist_old[1300], ev_live[1300], ev_old[1300];
        fmt_path_buf(hist_live, sizeof(hist_live), "%s/history", abs_raced);
        fmt_path_buf(hist_old, sizeof(hist_old), "%s/history_old", abs_raced);
        fmt_path_buf(ev_live, sizeof(ev_live), "%s/events", abs_raced);
        fmt_path_buf(ev_old, sizeof(ev_old), "%s/events_old", abs_raced);
        pid_t race_pid = fork();
        if (race_pid == 0) {
            storage_host_record_t rr = host_rec_default(evnow, 2.0, 2.0, 2.0);
            int rrc = storage_append_host(abs_raced, &rr);
            _exit(rrc == STORAGE_OK ? 0 : 1);
        }
        CHECK(race_pid > 0);
        double rwait = test_mono_s();
        while (race_pid > 0 && access(ready, F_OK) != 0 &&
               (test_mono_s() - rwait) < 3.0) {
            usleep(5000);
        }
        CHECK(access(ready, F_OK) == 0);
        CHECK(rename(hist_live, hist_old) == 0);
        CHECK(mkdir(hist_live, 0755) == 0);
        CHECK(write_text_file(go, "go") == 0);
        if (race_pid > 0) {
            int rcode = -1, rsig = 0;
            CHECK(wait_child_exit(race_pid, 3000, &rcode, &rsig));
            CHECK(rcode == 0 && rsig == 0);
        }
        char raced_host[1400];
        fmt_path_buf(raced_host, sizeof(raced_host), "%s/host-20261222.bin",
                     hist_old);
        CHECK(storage_validate_file(raced_host, STORAGE_MAGIC_HOST,
                                    STORAGE_HOST_RECORD_SIZE, NULL, NULL,
                                    NULL) == STORAGE_OK);
        CHECK(count_dir_entries(hist_live) == 0);
        CHECK(unlink(ready) == 0 || errno == ENOENT);
        CHECK(unlink(go) == 0 || errno == ENOENT);
        race_pid = fork();
        if (race_pid == 0) {
            int rrc = storage_event_append(abs_raced, evnow, "daemon_start",
                                           "info", "raced", NULL);
            _exit(rrc == STORAGE_OK ? 0 : 1);
        }
        CHECK(race_pid > 0);
        rwait = test_mono_s();
        while (race_pid > 0 && access(ready, F_OK) != 0 &&
               (test_mono_s() - rwait) < 3.0) {
            usleep(5000);
        }
        CHECK(access(ready, F_OK) == 0);
        CHECK(rename(ev_live, ev_old) == 0);
        CHECK(mkdir(ev_live, 0755) == 0);
        CHECK(write_text_file(go, "go") == 0);
        if (race_pid > 0) {
            int rcode = -1, rsig = 0;
            CHECK(wait_child_exit(race_pid, 3000, &rcode, &rsig));
            CHECK(rcode == 0 && rsig == 0);
        }
        char raced_ev[1400], raced_evbuf[4096];
        fmt_path_buf(raced_ev, sizeof(raced_ev),
                     "%s/events-20261222.log", ev_old);
        CHECK(read_text_file_test(raced_ev, raced_evbuf,
                                  sizeof(raced_evbuf)) > 0);
        CHECK(strstr(raced_evbuf, "\"message\":\"raced\"") != NULL);
        CHECK(count_dir_entries(ev_live) == 0);
        restore_env_var("MTRTOOL_TEST_APPEND_DIR_BARRIER", &sbar);

        /* FIFO/symlink read paths must return errors without blocking. */
        char rdir[1024], abs_r[400], fifo[1300], target[1300];
        snprintf(rdir, sizeof(rdir), "%s/round3_reads", root);
        abs_from_cwd(rdir, abs_r, sizeof(abs_r));
        CHECK(storage_ensure_dirs(abs_r, err, sizeof(err)) == STORAGE_OK);
        fmt_path_buf(fifo, sizeof(fifo), "%s/state", abs_r);
        CHECK(mkfifo(fifo, 0600) == 0);
        storage_state_t frst;
        CHECK(storage_state_load(abs_r, &frst) == STORAGE_ERR_IO);
        CHECK(unlink(fifo) == 0);
        CHECK(symlink(external, fifo) == 0);
        CHECK(storage_state_load(abs_r, &frst) == STORAGE_ERR_IO);
        CHECK(unlink(fifo) == 0);
        fmt_path_buf(fifo, sizeof(fifo), "%s/history/host-20261222.bin",
                     abs_r);
        CHECK(mkfifo(fifo, 0600) == 0);
        storage_read_stats_t rst;
        storage_read_stats_reset(&rst);
        host_collect_t fel;
        memset(&fel, 0, sizeof(fel));
        CHECK(storage_read_host_range(abs_r, evnow - 10, evnow + 10,
                                      collect_host_cb, &fel, &rst) ==
              STORAGE_ERR_IO);
        CHECK(unlink(fifo) == 0);
        CHECK(symlink(external, fifo) == 0);
        storage_read_stats_reset(&rst);
        CHECK(storage_read_host_range(abs_r, evnow - 10, evnow + 10,
                                      collect_host_cb, &fel, &rst) ==
              STORAGE_ERR_IO);
        CHECK(unlink(fifo) == 0);
        fmt_path_buf(fifo, sizeof(fifo), "%s/events/events-20261222.log",
                     abs_r);
        CHECK(mkfifo(fifo, 0600) == 0);
        storage_read_stats_reset(&rst);
        CHECK(storage_read_event_lines(abs_r, evnow - 10, evnow + 10,
                                       noop_event_line_cb, NULL, &rst) ==
              STORAGE_ERR_IO);
        CHECK(unlink(fifo) == 0);
        CHECK(symlink(external, fifo) == 0);
        storage_read_stats_reset(&rst);
        CHECK(storage_read_event_lines(abs_r, evnow - 10, evnow + 10,
                                       noop_event_line_cb, NULL, &rst) ==
              STORAGE_ERR_IO);
        CHECK(unlink(fifo) == 0);
        fmt_path_buf(fifo, sizeof(fifo), "%s/meta/mounts.tsv", abs_r);
        CHECK(mkfifo(fifo, 0600) == 0);
        CHECK(storage_meta_lookup_mount(abs_r, "aaaaaaaaaaaaaaaa", NULL) ==
              STORAGE_ERR_IO);
        CHECK(unlink(fifo) == 0);
        CHECK(symlink(external, fifo) == 0);
        CHECK(storage_meta_lookup_mount(abs_r, "aaaaaaaaaaaaaaaa", NULL) ==
              STORAGE_ERR_IO);
        CHECK(storage_meta_upsert_mounts(abs_r, &pmm, 1) == STORAGE_ERR_IO);
        CHECK(read_text_file_test(external, tbuf, sizeof(tbuf)) > 0);
        CHECK(strcmp(tbuf, "KEEP-EXTERNAL") == 0);
        CHECK(unlink(fifo) == 0);
        fmt_path_buf(target, sizeof(target), "%s/validate_fifo", abs_r);
        CHECK(mkfifo(target, 0600) == 0);
        CHECK(storage_validate_file(target, STORAGE_MAGIC_HOST,
                                    STORAGE_HOST_RECORD_SIZE, NULL, NULL,
                                    NULL) == STORAGE_ERR_IO);
        CHECK(unlink(target) == 0);
        CHECK(symlink(external, target) == 0);
        CHECK(storage_validate_file(target, STORAGE_MAGIC_HOST,
                                    STORAGE_HOST_RECORD_SIZE, NULL, NULL,
                                    NULL) == STORAGE_ERR_IO);
    }

    /* Streaming services meta upsert: 4000 retained rows + one new row must
       stay memory/time bounded (no materialized 4000 x 4 KiB path table). */
    {
        char bm[1024], abm[400], bmpath[1400];
        snprintf(bm, sizeof(bm), "%s/meta_big_upsert", root);
        abs_from_cwd(bm, abm, sizeof(abm));
        CHECK(storage_ensure_dirs(abm, err, sizeof(err)) == STORAGE_OK);
        fmt_path_buf(bmpath, sizeof(bmpath), "%s/meta/services.tsv", abm);
        FILE *mf = fopen(bmpath, "wb");
        CHECK(mf != NULL);
        if (mf) (void)fchmod(fileno(mf), 0600);
        for (int i = 0; i < 4000; i++) {
            char h[STORAGE_HASH_HEX_SIZE];
            snprintf(h, sizeof(h), "%016x", (unsigned)(i + 1));
            fprintf(mf, "%s\tsystem.slice/retained-%04d.service\t"
                        "retained-%04d.service\n",
                    h, i, i);
        }
        fclose(mf);
        long r0 = current_rss_kb();
        double t0 = test_mono_s();
        storage_service_meta_t nit;
        memset(&nit, 0, sizeof(nit));
        snprintf(nit.hash, sizeof(nit.hash), "deadbeefdeadbeef");
        snprintf(nit.path, sizeof(nit.path), "system.slice/new-service.service");
        snprintf(nit.name, sizeof(nit.name), "new-service.service");
        CHECK(storage_meta_upsert_services(abm, &nit, 1) == STORAGE_OK);
        double elapsed = test_mono_s() - t0;
        long r1 = current_rss_kb();
        CHECK(elapsed < 3.0);
        if (r0 > 0 && r1 > 0) CHECK(r1 - r0 < 6144);
        CHECK(count_file_lines(bmpath) == 4001);
        char *mb = malloc(400 * 1024);
        CHECK(mb != NULL);
        if (mb) {
            CHECK(read_text_file_test(bmpath, mb, 400 * 1024) > 0);
            CHECK(strstr(mb, "retained-0000.service") != NULL);
            CHECK(strstr(mb, "retained-3999.service") != NULL);
            CHECK(strstr(mb, "new-service.service") != NULL);
            free(mb);
        }
        /* Update an existing retained row in place without growth. */
        memset(&nit, 0, sizeof(nit));
        snprintf(nit.hash, sizeof(nit.hash), "%016x", 1u);
        snprintf(nit.path, sizeof(nit.path), "system.slice/updated.service");
        snprintf(nit.name, sizeof(nit.name), "updated.service");
        CHECK(storage_meta_upsert_services(abm, &nit, 1) == STORAGE_OK);
        CHECK(count_file_lines(bmpath) == 4001);
        char ubuf[4096];
        CHECK(read_text_file_test(bmpath, ubuf, sizeof(ubuf)) > 0);
        CHECK(strstr(ubuf, "updated.service") != NULL);
        storage_service_meta_t lout;
        CHECK(storage_meta_lookup_service(abm, nit.hash, &lout) == 1);
        CHECK(strcmp(lout.name, "updated.service") == 0);
    }

    /* Active lock root handle must not depend on an evictable 32-slot cache:
       churn many other lock acquisitions, then swap the ancestor path to an
       evil tree; appends/state/cleanup must not escape into the evil tree. */
    {
        char lg[1024], anc[1400], storage[1700], abs_lg[1800];
        char anc_moved[1500], evil[1500], evil_storage[1700];
        char evil_hist[1800], evil_ev[1800];
        snprintf(lg, sizeof(lg), "%s/lock_root_guard", root);
        CHECK(mkdir(lg, 0755) == 0);
        snprintf(anc, sizeof(anc), "%s/anc", lg);
        CHECK(mkdir(anc, 0755) == 0);
        snprintf(storage, sizeof(storage), "%s/storage", anc);
        snprintf(anc_moved, sizeof(anc_moved), "%s/anc_moved", lg);
        snprintf(evil, sizeof(evil), "%s/evil", lg);
        snprintf(evil_storage, sizeof(evil_storage), "%s/storage", evil);
        snprintf(evil_hist, sizeof(evil_hist), "%s/history", evil_storage);
        snprintf(evil_ev, sizeof(evil_ev), "%s/events", evil_storage);
        abs_from_cwd(storage, abs_lg, sizeof(abs_lg));
        CHECK(storage_ensure_dirs(abs_lg, err, sizeof(err)) == STORAGE_OK);
        storage_lock_t glock;
        storage_lock_init(&glock);
        CHECK(storage_lock_acquire(abs_lg, &glock) == STORAGE_OK);
        /* Churn far more than the old 32-slot cache capacity. */
        for (int ci = 0; ci < 64; ci++) {
            char od[1400], absod[400];
            snprintf(od, sizeof(od), "%s/other_lock_%02d", root, ci);
            abs_from_cwd(od, absod, sizeof(absod));
            CHECK(storage_ensure_dirs(absod, err, sizeof(err)) ==
                  STORAGE_OK);
            storage_lock_t ol;
            storage_lock_init(&ol);
            CHECK(storage_lock_acquire(absod, &ol) == STORAGE_OK);
            storage_lock_release(&ol);
        }
        CHECK(mkdir(evil, 0755) == 0);
        char abs_evil_storage[400];
        abs_from_cwd(evil_storage, abs_evil_storage,
                     sizeof(abs_evil_storage));
        CHECK(storage_ensure_dirs(abs_evil_storage, err, sizeof(err)) ==
              STORAGE_OK);
        CHECK(rename(anc, anc_moved) == 0);
        CHECK(symlink(abs_evil_storage, anc) == 0);
        int64_t lnow = local_epoch(2026, 12, 22, 12, 0, 0);
        storage_host_record_t lhr = host_rec_default(lnow, 1.0, 1.0, 1.0);
        CHECK(storage_append_host(abs_lg, &lhr) == STORAGE_ERR_IO);
        storage_state_t lst;
        storage_state_init(&lst);
        snprintf(lst.last_report_date, sizeof(lst.last_report_date),
                 "2026-12-22");
        CHECK(storage_state_save(abs_lg, &lst) == STORAGE_ERR_IO);
        storage_cleanup_result_t lcr;
        CHECK(storage_cleanup(abs_lg, 7, 30, 30, lnow, &lcr) ==
              STORAGE_ERR_IO);
        CHECK(storage_event_append(abs_lg, lnow, "daemon_start", "info", "x",
                                   NULL) == STORAGE_ERR_IO);
        CHECK(count_dir_entries(evil_hist) == 0);
        CHECK(count_dir_entries(evil_ev) == 0);
        storage_lock_release(&glock);
    }

    /* Event reader validates full getline bytes: a complete JSON object +
       embedded NUL + trailing garbage must be skipped while later lines are
       still delivered. */
    {
        char bnDir[1024], bnAbs[400], bnEv[1400];
        snprintf(bnDir, sizeof(bnDir), "%s/binary_event_nul", root);
        abs_from_cwd(bnDir, bnAbs, sizeof(bnAbs));
        CHECK(storage_ensure_dirs(bnAbs, err, sizeof(err)) == STORAGE_OK);
        fmt_path_buf(bnEv, sizeof(bnEv), "%s/events/events-20261222.log",
                     bnAbs);
        char blob[1024];
        int bn = snprintf(blob, sizeof(blob),
                          "{\"ts\":1797900000,\"time\":\"2026-12-22T10:00:00+08:00\","
                          "\"type\":\"report_sent\",\"level\":\"info\","
                          "\"message\":\"x\",\"report_date\":\"2026-12-22\"}");
        CHECK(bn > 0 && (size_t)bn + 80 < sizeof(blob));
        blob[bn++] = '\0';
        memcpy(blob + bn, "garbage\n", 8);
        bn += 8;
        const char *goodln =
            "{\"ts\":1797900001,\"time\":\"2026-12-22T10:00:01+08:00\","
            "\"type\":\"daemon_start\",\"level\":\"info\",\"message\":\"ok\"}\n";
        size_t glen = strlen(goodln);
        memcpy(blob + bn, goodln, glen);
        bn += (int)glen;
        CHECK(write_binary_file(bnEv, blob, (size_t)bn) == 0);
        storage_read_stats_t bstats;
        storage_read_stats_reset(&bstats);
        int64_t bnow = local_epoch(2026, 12, 22, 12, 0, 0);
        CHECK(storage_read_event_lines(bnAbs, bnow - 3600, bnow + 3600,
                                       noop_event_line_cb, NULL,
                                       &bstats) == STORAGE_OK);
        CHECK(bstats.records_read == 1);
    }

    /* Large series enumeration uses compact hash dedupe sized by distinct
       names rather than linear scans over all prior names. */
    {
        char lsDir[1024], lsAbs[400], lsHist[1400];
        snprintf(lsDir, sizeof(lsDir), "%s/list_series_many", root);
        abs_from_cwd(lsDir, lsAbs, sizeof(lsAbs));
        CHECK(storage_ensure_dirs(lsAbs, err, sizeof(err)) == STORAGE_OK);
        fmt_path_buf(lsHist, sizeof(lsHist), "%s/history", lsAbs);
        const int lsn = 12000;
        for (int i = 0; i < lsn; i++) {
            char h[32], fp[1500];
            snprintf(h, sizeof(h), "%016x", (unsigned)(i + 1));
            snprintf(fp, sizeof(fp), "%s/svc-%s-20261222.bin", lsHist, h);
            int fd = open(fp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            if (fd < 0) {
                CHECK(0);
                break;
            }
            close(fd);
        }
        long lr0 = current_rss_kb();
        double lt0 = test_mono_s();
        list_collect_t llc;
        memset(&llc, 0, sizeof(llc));
        CHECK(storage_list_series(lsAbs, STORAGE_KIND_SERVICE, collect_name_cb,
                                  &llc) == STORAGE_OK);
        double lelapsed = test_mono_s() - lt0;
        long lr1 = current_rss_kb();
        CHECK(llc.name_count == (size_t)lsn);
        CHECK(strcmp(llc.names[0], "0000000000000001") == 0);
        CHECK(lelapsed < 1.5);
        if (lr0 > 0 && lr1 > 0) CHECK(lr1 - lr0 < 8192);
    }

    remove_tree(root);
}

/* ---------------- v0.4a retention cleanup tests ---------------- */

static void touch_empty_file(const char *dir, const char *name) {
    char path[1200];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    CHECK(write_text_file(path, "") == 0);
}

static void test_storage_cleanup(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s/storage", root);
    char err[256];
    CHECK(storage_ensure_dirs(dir, err, sizeof(err)) == STORAGE_OK);
    char hist[1100], eventsdir[1100], reports[1100], meta[1100];
    snprintf(hist, sizeof(hist), "%s/history", dir);
    snprintf(eventsdir, sizeof(eventsdir), "%s/events", dir);
    snprintf(reports, sizeof(reports), "%s/reports", dir);
    snprintf(meta, sizeof(meta), "%s/meta", dir);
    int64_t now = local_epoch(2026, 12, 22, 12, 0, 0);
    /* Retention = 7: day diff 7 kept, diff 8 deleted. */
    const char *keep_dates[2] = {"20261215", "20261222"};
    const char *drop_dates[2] = {"20261214", "20261201"};
    for (int i = 0; i < 2; i++) {
        char n[128];
        snprintf(n, sizeof(n), "host-%s.bin", keep_dates[i]);
        touch_empty_file(hist, n);
        snprintf(n, sizeof(n), "host-%s.bin", drop_dates[i]);
        touch_empty_file(hist, n);
    }
    /* Events retention = 30: diff 30 kept, diff 31 deleted. */
    char date30[9] = "20261122"; /* 2026-12-22 minus 30 days */
    char date31[9];
    CHECK(util_date_add_days("20261222", -30, date30) == 0);
    CHECK(util_date_add_days("20261222", -31, date31) == 0);
    char n[128];
    snprintf(n, sizeof(n), "events-%s.log", date30);
    touch_empty_file(eventsdir, n);
    snprintf(n, sizeof(n), "events-%s.log", date31);
    touch_empty_file(eventsdir, n);
    /* Reports retention = 30: diff 30 kept, diff 31 deleted. */
    snprintf(n, sizeof(n), "report-%s-1000.txt", date30);
    touch_empty_file(reports, n);
    snprintf(n, sizeof(n), "report-%s-1000.txt", date31);
    touch_empty_file(reports, n);
    /* Future-dated files are kept. */
    touch_empty_file(hist, "host-20261225.bin");
    touch_empty_file(eventsdir, "events-20261225.log");
    touch_empty_file(reports, "report-20261225-1000.txt");
    /* Strict name matching: valid old disk file deleted, unrelated dated
       filenames and invalid formats are never deleted. */
    touch_empty_file(hist, "disk-vda-20261201.bin");
    touch_empty_file(hist, "foo-20261201.bin");
    touch_empty_file(hist, "disk-bad:name-20261201.bin");
    touch_empty_file(hist, "mount-nothex-20261214.bin");
    touch_empty_file(hist, "svc-123-20261214.bin");
    touch_empty_file(hist, "host-20261214.bin.bak");
    touch_empty_file(eventsdir, "events-20261201.log.bak");
    touch_empty_file(reports, "report-20261201-9999.txt");
    /* Unrelated file names ignored. */
    touch_empty_file(hist, "junk.txt");
    touch_empty_file(hist, "host-bad.bin");

    /* Mount/service meta: referenced vs unreferenced. */
    storage_mount_meta_t mm[2];
    memset(mm, 0, sizeof(mm));
    snprintf(mm[0].hash, sizeof(mm[0].hash), "1111111111111111");
    snprintf(mm[0].key, sizeof(mm[0].key), "/keep");
    snprintf(mm[0].mount, sizeof(mm[0].mount), "/keep");
    snprintf(mm[0].device, sizeof(mm[0].device), "/dev/a");
    snprintf(mm[0].fstype, sizeof(mm[0].fstype), "ext4");
    snprintf(mm[1].hash, sizeof(mm[1].hash), "2222222222222222");
    snprintf(mm[1].key, sizeof(mm[1].key), "/drop");
    snprintf(mm[1].mount, sizeof(mm[1].mount), "/drop");
    snprintf(mm[1].device, sizeof(mm[1].device), "/dev/b");
    snprintf(mm[1].fstype, sizeof(mm[1].fstype), "ext4");
    CHECK(storage_meta_upsert_mounts(dir, mm, 2) == STORAGE_OK);
    touch_empty_file(hist, "mount-1111111111111111-20261222.bin");
    touch_empty_file(hist, "mount-2222222222222222-20261215.bin"); /* kept? age 7 kept */
    /* Drop date file for hash 2: age 8 -> removed and meta cleaned. */
    char m2name[128];
    snprintf(m2name, sizeof(m2name), "mount-2222222222222222-%s.bin",
             drop_dates[0]);
    touch_empty_file(hist, m2name);
    /* An old service meta entry with no remaining file. */
    storage_service_meta_t sm;
    memset(&sm, 0, sizeof(sm));
    snprintf(sm.hash, sizeof(sm.hash), "3333333333333333");
    snprintf(sm.path, sizeof(sm.path), "system.slice/gone.service");
    snprintf(sm.name, sizeof(sm.name), "gone.service");
    CHECK(storage_meta_upsert_services(dir, &sm, 1) == STORAGE_OK);
    touch_empty_file(hist, "svc-3333333333333333-20261214.bin");

    storage_cleanup_result_t res;
    CHECK(storage_cleanup(dir, 7, 30, 30, now, &res) == STORAGE_OK);
    char p[1200];
    snprintf(p, sizeof(p), "%s/host-20261215.bin", hist);
    CHECK(file_exists_test(p) == 1);
    snprintf(p, sizeof(p), "%s/host-20261222.bin", hist);
    CHECK(file_exists_test(p) == 1);
    snprintf(p, sizeof(p), "%s/host-20261214.bin", hist);
    CHECK(file_exists_test(p) == 0);
    snprintf(p, sizeof(p), "%s/host-20261201.bin", hist);
    CHECK(file_exists_test(p) == 0);
    snprintf(p, sizeof(p), "%s/host-20261225.bin", hist);
    CHECK(file_exists_test(p) == 1);
    snprintf(p, sizeof(p), "%s/junk.txt", hist);
    CHECK(file_exists_test(p) == 1);
    const char *kept_unrelated[6] = {
        "foo-20261201.bin", "disk-bad:name-20261201.bin",
        "mount-nothex-20261214.bin", "svc-123-20261214.bin",
        "host-20261214.bin.bak", "host-bad.bin"
    };
    for (size_t i = 0; i < 6; i++) {
        snprintf(p, sizeof(p), "%s/%s", hist, kept_unrelated[i]);
        CHECK(file_exists_test(p) == 1);
    }
    snprintf(p, sizeof(p), "%s/events-20261201.log.bak", eventsdir);
    CHECK(file_exists_test(p) == 1);
    snprintf(p, sizeof(p), "%s/report-20261201-9999.txt", reports);
    CHECK(file_exists_test(p) == 1);
    snprintf(p, sizeof(p), "%s/disk-vda-20261201.bin", hist);
    CHECK(file_exists_test(p) == 0);
    snprintf(p, sizeof(p), "%s/events-%s.log", eventsdir, date30);
    CHECK(file_exists_test(p) == 1);
    snprintf(p, sizeof(p), "%s/events-%s.log", eventsdir, date31);
    CHECK(file_exists_test(p) == 0);
    snprintf(p, sizeof(p), "%s/events-20261225.log", eventsdir);
    CHECK(file_exists_test(p) == 1);
    snprintf(p, sizeof(p), "%s/report-%s-1000.txt", reports, date30);
    CHECK(file_exists_test(p) == 1);
    snprintf(p, sizeof(p), "%s/report-%s-1000.txt", reports, date31);
    CHECK(file_exists_test(p) == 0);
    snprintf(p, sizeof(p), "%s/report-20261225-1000.txt", reports);
    CHECK(file_exists_test(p) == 1);
    /* Hash 2222-... on kept 20261215 file stays referenced; 3333 removed. */
    CHECK(res.history_removed == 5); /* 2 host + disk + mount drop + svc */
    CHECK(res.events_removed == 1);
    CHECK(res.reports_removed == 1);
    CHECK(res.service_meta_removed == 1);
    CHECK(res.mount_meta_removed == 0);
    storage_mount_meta_t mo;
    CHECK(storage_meta_lookup_mount(dir, "1111111111111111", &mo) == 1);
    CHECK(storage_meta_lookup_mount(dir, "2222222222222222", &mo) == 1);
    storage_service_meta_t so;
    CHECK(storage_meta_lookup_service(dir, "3333333333333333", &so) == 0);
    /* Now remove hash 2222's remaining date file via retention=0? not allowed
       (min 1); use a later now so its day diff exceeds 7 -> meta cleaned. */
    int64_t later = local_epoch(2026, 12, 30, 12, 0, 0);
    CHECK(storage_cleanup(dir, 7, 30, 30, later, &res) == STORAGE_OK);
    CHECK(storage_meta_lookup_mount(dir, "2222222222222222", &mo) == 0);
    CHECK(storage_meta_lookup_mount(dir, "1111111111111111", &mo) == 0);
    CHECK(res.mount_meta_removed == 2);
    /* Boundary retention=1: today kept, yesterday kept, 2 days ago dropped. */
    touch_empty_file(hist, "host-20261222.bin");
    touch_empty_file(hist, "host-20261221.bin");
    touch_empty_file(hist, "host-20261220.bin");
    CHECK(storage_cleanup(dir, 1, 30, 30, now, &res) == STORAGE_OK);
    snprintf(p, sizeof(p), "%s/host-20261222.bin", hist);
    CHECK(file_exists_test(p) == 1);
    snprintf(p, sizeof(p), "%s/host-20261221.bin", hist);
    CHECK(file_exists_test(p) == 1);
    snprintf(p, sizeof(p), "%s/host-20261220.bin", hist);
    CHECK(file_exists_test(p) == 0);
    CHECK(storage_cleanup(NULL, 7, 30, 30, now, &res) == STORAGE_ERR_INVALID);
    CHECK(storage_cleanup(dir, 0, 30, 30, now, &res) == STORAGE_ERR_INVALID);
    (void)meta;

    /* Large retained service meta set: indexed reference lookup + streaming
       atomic rewrite must stay fast and keep RSS bounded (no per-row 4 KiB
       path structures materialized in memory). */
    {
        char bigdir[1024], absbig[400], bigmeta[1300], bighist[1300];
        snprintf(bigdir, sizeof(bigdir), "%s/clean_big", root);
        abs_from_cwd(bigdir, absbig, sizeof(absbig));
        CHECK(storage_ensure_dirs(absbig, err, sizeof(err)) == STORAGE_OK);
        fmt_path_buf(bigmeta, sizeof(bigmeta), "%s/meta/services.tsv",
                     absbig);
        fmt_path_buf(bighist, sizeof(bighist), "%s/history", absbig);
        const int big_retained = 2500;
        const int big_stale = 50;
        FILE *mf = fopen(bigmeta, "wb");
        CHECK(mf != NULL);
        if (mf) (void)fchmod(fileno(mf), 0600);
        for (int i = 0; i < big_retained; i++) {
            char hash[STORAGE_HASH_HEX_SIZE];
            snprintf(hash, sizeof(hash), "%016x", (unsigned)(i + 1));
            fprintf(mf, "%s\tsystem.slice/clean-svc-%04d.service\t"
                        "clean-svc-%04d.service\n",
                    hash, i, i);
            char hp[1400];
            fmt_path_buf(hp, sizeof(hp), "%s/svc-%s-20261222.bin", bighist,
                         hash);
            int hfd = open(hp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            CHECK(hfd >= 0);
            if (hfd >= 0) close(hfd);
        }
        for (int i = 0; i < big_stale; i++) {
            char hash[STORAGE_HASH_HEX_SIZE];
            snprintf(hash, sizeof(hash), "%016x",
                     (unsigned)(0x70000000u + (unsigned)i));
            fprintf(mf, "%s\tsystem.slice/stale-%04d.service\t"
                        "stale-%04d.service\n",
                    hash, i, i);
        }
        fclose(mf);
        long rss0 = current_rss_kb();
        double t0 = test_mono_s();
        CHECK(storage_cleanup(absbig, 7, 30, 30, now, &res) == STORAGE_OK);
        double elapsed = test_mono_s() - t0;
        long rss1 = current_rss_kb();
        CHECK(res.errors == 0);
        CHECK(res.service_meta_removed == (size_t)big_stale);
        CHECK(elapsed < 5.0);
        if (rss0 > 0 && rss1 > 0) CHECK(rss1 - rss0 < 6144);
        CHECK(count_file_lines(bigmeta) == big_retained);
        char *mbuf = malloc(512 * 1024);
        CHECK(mbuf != NULL);
        if (mbuf) {
            CHECK(read_text_file_test(bigmeta, mbuf, 512 * 1024) > 0);
            CHECK(strstr(mbuf, "clean-svc-0000.service") != NULL);
            CHECK(strstr(mbuf, "clean-svc-2499.service") != NULL);
            CHECK(strstr(mbuf, "stale-0000.service") == NULL);
            free(mbuf);
        }
    }
    remove_tree(root);
}

static void make_external_old_events(const char *extdir) {
    char p[1200];
    snprintf(p, sizeof(p), "%s/old-marker.txt", extdir);
    CHECK(write_text_file(p, "external") == 0);
    snprintf(p, sizeof(p), "%s/events-20261201.log", extdir);
    CHECK(write_text_file(p, "{\"ts\":1}\n") == 0);
}

static void test_storage_symlink_safety(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char ext[1024], absext[400];
    snprintf(ext, sizeof(ext), "%s/external", root);
    abs_from_cwd(ext, absext, sizeof(absext));
    CHECK(mkdir(ext, 0755) == 0);
    make_external_old_events(ext);
    char err[512];
    const char *subs[4] = {"history", "meta", "events", "reports"};
    for (int i = 0; i < 4; i++) {
        char sdir[1024], linkpath[1200];
        snprintf(sdir, sizeof(sdir), "%s/sym_%s", root, subs[i]);
        CHECK(mkdir(sdir, 0755) == 0);
        snprintf(linkpath, sizeof(linkpath), "%s/%s", sdir, subs[i]);
        CHECK(symlink(absext, linkpath) == 0);
        err[0] = '\0';
        CHECK(storage_ensure_dirs(sdir, err, sizeof(err)) ==
              STORAGE_ERR_IO);
        CHECK(err[0] != '\0');
        char marker[1200];
        snprintf(marker, sizeof(marker), "%s/old-marker.txt", ext);
        CHECK(file_exists_test(marker) == 1);
    }

    int64_t now = local_epoch(2026, 12, 22, 12, 0, 0);
    /* Cleanup with symlinked events dir refuses and leaves external files. */
    char c1[1024], events1[1200], ext_events[1200];
    snprintf(c1, sizeof(c1), "%s/clean_events", root);
    CHECK(storage_ensure_dirs(c1, err, sizeof(err)) == STORAGE_OK);
    snprintf(events1, sizeof(events1), "%s/events", c1);
    snprintf(ext_events, sizeof(ext_events), "%s/ext_events", root);
    CHECK(mkdir(ext_events, 0755) == 0);
    make_external_old_events(ext_events);
    CHECK(rmdir(events1) == 0);
    CHECK(symlink(ext_events, events1) == 0);
    storage_cleanup_result_t res;
    CHECK(storage_cleanup(c1, 7, 30, 30, now, &res) == STORAGE_ERR_IO);
    CHECK(res.errors >= 1 && res.events_removed == 0);
    char ep[1200];
    fmt_path_buf(ep, sizeof(ep), "%s/events-20261201.log", ext_events);
    CHECK(file_exists_test(ep) == 1);

    /* Cleanup with symlinked history dir refuses, keeps external history and
       does not prune meta. */
    char c2[1024], hist2[1200], ext_hist[1200];
    snprintf(c2, sizeof(c2), "%s/clean_history", root);
    CHECK(storage_ensure_dirs(c2, err, sizeof(err)) == STORAGE_OK);
    storage_mount_meta_t mm;
    memset(&mm, 0, sizeof(mm));
    snprintf(mm.hash, sizeof(mm.hash), "1111111111111111");
    snprintf(mm.key, sizeof(mm.key), "/keep");
    snprintf(mm.mount, sizeof(mm.mount), "/keep");
    snprintf(mm.device, sizeof(mm.device), "/dev/a");
    snprintf(mm.fstype, sizeof(mm.fstype), "ext4");
    CHECK(storage_meta_upsert_mounts(c2, &mm, 1) == STORAGE_OK);
    snprintf(hist2, sizeof(hist2), "%s/history", c2);
    snprintf(ext_hist, sizeof(ext_hist), "%s/ext_history", root);
    CHECK(mkdir(ext_hist, 0755) == 0);
    char ext_hfile[1200];
    fmt_path_buf(ext_hfile, sizeof(ext_hfile), "%s/host-20261201.bin",
                 ext_hist);
    CHECK(write_text_file(ext_hfile, "external-history") == 0);
    CHECK(rmdir(hist2) == 0);
    CHECK(symlink(ext_hist, hist2) == 0);
    CHECK(storage_cleanup(c2, 7, 30, 30, now, &res) == STORAGE_ERR_IO);
    CHECK(res.errors >= 1 && res.history_removed == 0);
    CHECK(file_exists_test(ext_hfile) == 1);
    storage_mount_meta_t mo;
    CHECK(storage_meta_lookup_mount(c2, "1111111111111111", &mo) == 1);

    /* Incomplete history scan (permission failure) skips meta pruning. */
    char c3[1024], hist3[1200];
    snprintf(c3, sizeof(c3), "%s/clean_perm", root);
    CHECK(storage_ensure_dirs(c3, err, sizeof(err)) == STORAGE_OK);
    CHECK(storage_meta_upsert_mounts(c3, &mm, 1) == STORAGE_OK);
    storage_host_record_t hr = host_rec_default(now - 100, 1.0, 1.0, 1.0);
    CHECK(storage_append_host(c3, &hr) == STORAGE_OK);
    snprintf(hist3, sizeof(hist3), "%s/history", c3);
    CHECK(chmod(hist3, 0000) == 0);
    CHECK(storage_cleanup(c3, 7, 30, 30, now, &res) == STORAGE_ERR_IO);
    CHECK(res.mount_meta_removed == 0);
    CHECK(storage_meta_lookup_mount(c3, "1111111111111111", &mo) == 1);
    CHECK(chmod(hist3, 0755) == 0);

    /* Symlinked meta directory is rejected and external metadata untouched. */
    char c4[1024], meta4[1200], extmeta[1200];
    snprintf(c4, sizeof(c4), "%s/clean_meta", root);
    CHECK(storage_ensure_dirs(c4, err, sizeof(err)) == STORAGE_OK);
    snprintf(meta4, sizeof(meta4), "%s/meta", c4);
    snprintf(extmeta, sizeof(extmeta), "%s/ext_meta", root);
    CHECK(mkdir(extmeta, 0755) == 0);
    char extmeta_file[1300];
    fmt_path_buf(extmeta_file, sizeof(extmeta_file), "%s/mounts.tsv",
                 extmeta);
    CHECK(write_text_file(extmeta_file, "EXTERNAL-META") == 0);
    storage_host_record_t hr4 = host_rec_default(now - 50, 1.0, 1.0, 1.0);
    CHECK(storage_append_host(c4, &hr4) == STORAGE_OK);
    CHECK(rmdir(meta4) == 0);
    CHECK(symlink(extmeta, meta4) == 0);
    CHECK(storage_cleanup(c4, 7, 30, 30, now, &res) == STORAGE_ERR_IO);
    CHECK(read_text_file_test(extmeta_file, ext, sizeof(ext)) > 0);
    CHECK(strcmp(ext, "EXTERNAL-META") == 0);

    /* Lock files reject symlinks, directories and external hard links
       without truncating/overwriting the target. */
    char ldir[1024];
    snprintf(ldir, sizeof(ldir), "%s/lock_sym", root);
    CHECK(storage_ensure_dirs(ldir, err, sizeof(err)) == STORAGE_OK);
    char lockext[1200], locklink[1300];
    snprintf(lockext, sizeof(lockext), "%s/lock_target", root);
    fmt_path_buf(locklink, sizeof(locklink), "%s/lock", ldir);
    CHECK(write_text_file(lockext, "KEEP-LOCK") == 0);
    CHECK(symlink(lockext, locklink) == 0);
    storage_lock_t lk;
    CHECK(storage_lock_acquire(ldir, &lk) != STORAGE_OK);
    CHECK(read_text_file_test(lockext, ext, sizeof(ext)) > 0);
    CHECK(strcmp(ext, "KEEP-LOCK") == 0);
    struct stat lstat_st;
    CHECK(lstat(locklink, &lstat_st) == 0 && S_ISLNK(lstat_st.st_mode));
    char rlink[1300], rext[1200];
    fmt_path_buf(rlink, sizeof(rlink), "%s/report.lock", ldir);
    snprintf(rext, sizeof(rext), "%s/report_lock_target", root);
    CHECK(write_text_file(rext, "KEEP-REPORT-LOCK") == 0);
    CHECK(symlink(rext, rlink) == 0);
    CHECK(storage_report_lock_acquire(ldir, 0, &lk) != STORAGE_OK);
    CHECK(read_text_file_test(rext, ext, sizeof(ext)) > 0);
    CHECK(strcmp(ext, "KEEP-REPORT-LOCK") == 0);
    char hdir[1024], hext[1200], hlink[1300];
    snprintf(hdir, sizeof(hdir), "%s/lock_hard", root);
    CHECK(storage_ensure_dirs(hdir, err, sizeof(err)) == STORAGE_OK);
    snprintf(hext, sizeof(hext), "%s/hard_target", root);
    fmt_path_buf(hlink, sizeof(hlink), "%s/lock", hdir);
    CHECK(write_text_file(hext, "KEEP-HARDLINK") == 0);
    CHECK(link(hext, hlink) == 0);
    CHECK(storage_lock_acquire(hdir, &lk) != STORAGE_OK);
    CHECK(read_text_file_test(hext, ext, sizeof(ext)) > 0);
    CHECK(strcmp(ext, "KEEP-HARDLINK") == 0);
    char ddir[1024];
    snprintf(ddir, sizeof(ddir), "%s/lock_dir", root);
    CHECK(storage_ensure_dirs(ddir, err, sizeof(err)) == STORAGE_OK);
    char dlink[1300];
    fmt_path_buf(dlink, sizeof(dlink), "%s/lock", ddir);
    CHECK(mkdir(dlink, 0755) == 0);
    CHECK(storage_lock_acquire(ddir, &lk) != STORAGE_OK);

    /* Metadata symlink swap during cleanup: the already-open validated meta
       dirfd keeps all reads/atomic renames inside the original directory and
       never rewrites an external target. */
    {
        char c5[1024], meta5[1200], meta5_old[1300], extmeta5[1200];
        char extmeta5_file[1300];
        snprintf(c5, sizeof(c5), "%s/clean_meta_swap", root);
        CHECK(storage_ensure_dirs(c5, err, sizeof(err)) == STORAGE_OK);
        snprintf(meta5, sizeof(meta5), "%s/meta", c5);
        snprintf(meta5_old, sizeof(meta5_old), "%s/meta_old", c5);
        snprintf(extmeta5, sizeof(extmeta5), "%s/ext_meta_swap", root);
        CHECK(mkdir(extmeta5, 0755) == 0);
        fmt_path_buf(extmeta5_file, sizeof(extmeta5_file), "%s/mounts.tsv",
                     extmeta5);
        CHECK(write_text_file(extmeta5_file, "EXTERNAL-SWAP") == 0);
        storage_mount_meta_t swap_mm[2];
        memset(swap_mm, 0, sizeof(swap_mm));
        snprintf(swap_mm[0].hash, sizeof(swap_mm[0].hash),
                 "aaaaaaaaaaaaaaaa");
        snprintf(swap_mm[0].key, sizeof(swap_mm[0].key), "/keep-swap");
        snprintf(swap_mm[0].mount, sizeof(swap_mm[0].mount), "/keep-swap");
        snprintf(swap_mm[0].device, sizeof(swap_mm[0].device), "/dev/a");
        snprintf(swap_mm[0].fstype, sizeof(swap_mm[0].fstype), "ext4");
        snprintf(swap_mm[1].hash, sizeof(swap_mm[1].hash),
                 "bbbbbbbbbbbbbbbb");
        snprintf(swap_mm[1].key, sizeof(swap_mm[1].key), "/drop-swap");
        snprintf(swap_mm[1].mount, sizeof(swap_mm[1].mount), "/drop-swap");
        snprintf(swap_mm[1].device, sizeof(swap_mm[1].device), "/dev/b");
        snprintf(swap_mm[1].fstype, sizeof(swap_mm[1].fstype), "ext4");
        CHECK(storage_meta_upsert_mounts(c5, swap_mm, 2) == STORAGE_OK);
        char h5[1200];
        fmt_path_buf(h5, sizeof(h5),
                     "%s/history/mount-aaaaaaaaaaaaaaaa-20261222.bin", c5);
        CHECK(write_text_file(h5, "") == 0);
        for (int i = 0; i < 2500; i++) {
            char name[64];
            snprintf(name, sizeof(name), "mount-%016llx-20261222.bin",
                     (unsigned long long)(0x100000 + i));
            char p[1300];
            fmt_path_buf(p, sizeof(p), "%s/history/%s", c5, name);
            if (write_text_file(p, "") != 0) {
                CHECK(write_text_file(p, "") == 0);
                break;
            }
        }
        /* Deterministic swap: cleanup opens+validates meta dirfd, touches
           barrier/ready and waits; parent then replaces the path with an
           ABSOLUTE symlink to the external dir and releases cleanup. */
        char barrier[1200], ready[1300], go[1400], abs_extmeta5[600];
        fmt_path_buf(barrier, sizeof(barrier), "%s/meta_swap_barrier", root);
        CHECK(mkdir(barrier, 0755) == 0);
        fmt_path_buf(ready, sizeof(ready), "%s/ready", barrier);
        fmt_path_buf(go, sizeof(go), "%s/go", barrier);
        abs_from_cwd(extmeta5, abs_extmeta5, sizeof(abs_extmeta5));
        saved_env_t sbar = save_env_var("MTRTOOL_TEST_CLEANUP_META_BARRIER");
        setenv("MTRTOOL_TEST_CLEANUP_META_BARRIER", barrier, 1);
        pid_t sw = fork();
        if (sw == 0) {
            storage_cleanup_result_t child_res;
            int crc = storage_cleanup(c5, 7, 30, 30, now, &child_res);
            _exit(crc == STORAGE_OK ? 0 : 1);
        }
        CHECK(sw >= 0);
        if (sw > 0) {
            CHECK(wait_file_exists_test(ready, 3000));
            CHECK(rename(meta5, meta5_old) == 0);
            CHECK(symlink(abs_extmeta5, meta5) == 0);
            CHECK(write_text_file(go, "go") == 0);
            int swst = 0;
            CHECK(waitpid(sw, &swst, 0) == sw);
            CHECK(WIFEXITED(swst) && WEXITSTATUS(swst) == 0);
            struct stat mswap;
            CHECK(lstat(meta5, &mswap) == 0 && S_ISLNK(mswap.st_mode));
            char linktarget[1200];
            ssize_t ltn = readlink(meta5, linktarget, sizeof(linktarget) - 1);
            CHECK(S_ISLNK(mswap.st_mode) && ltn > 0);
            if (ltn > 0) {
                linktarget[ltn] = '\0';
                CHECK(strcmp(linktarget, abs_extmeta5) == 0);
            }
            char swapped_meta[1300], mbuf[4096];
            fmt_path_buf(swapped_meta, sizeof(swapped_meta),
                         "%s/mounts.tsv", meta5_old);
            CHECK(read_text_file_test(swapped_meta, mbuf, sizeof(mbuf)) > 0);
            CHECK(strstr(mbuf, "aaaaaaaaaaaaaaaa") != NULL);
            CHECK(strstr(mbuf, "/keep-swap") != NULL);
            CHECK(strstr(mbuf, "bbbbbbbbbbbbbbbb") == NULL);
            CHECK(strstr(mbuf, "/drop-swap") == NULL);
        }
        restore_env_var("MTRTOOL_TEST_CLEANUP_META_BARRIER", &sbar);
        CHECK(read_text_file_test(extmeta5_file, ext, sizeof(ext)) > 0);
        CHECK(strcmp(ext, "EXTERNAL-SWAP") == 0);
    }

    remove_tree(root);
}

/* ---------------- v0.4a history aggregation tests ---------------- */

static void test_history_aggregation(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s/storage", root);
    char err[256];
    CHECK(storage_ensure_dirs(dir, err, sizeof(err)) == STORAGE_OK);
    CHECK(history_bucket_seconds_for_range(3600) == 10);
    CHECK(history_bucket_seconds_for_range(86400) == 60);
    CHECK(history_bucket_seconds_for_range(604800) == 300);
    CHECK(history_bucket_seconds_for_range(1234) == 0);
    CHECK(strcmp(history_host_metric_name(HISTORY_HOST_CPU_PCT), "cpu_pct") ==
          0);
    CHECK(strcmp(history_host_metric_name(HISTORY_HOST_LOAD15), "load15") ==
          0);
    CHECK(history_host_metric_name(HISTORY_HOST_METRIC_COUNT) == NULL);
    CHECK(strcmp(history_disk_metric_name(HISTORY_DISK_BUSY_PCT), "busy_pct") ==
          0);
    CHECK(strcmp(history_mount_metric_name(HISTORY_MOUNT_USE_PCT), "use_pct") ==
          0);
    CHECK(strcmp(history_service_metric_name(HISTORY_SERVICE_TASKS), "tasks") ==
          0);
    CHECK(history_service_metric_name(-1) == NULL);

    int64_t base = local_epoch(2026, 12, 22, 23, 59, 50);
    CHECK(base > 0);
    int64_t rb = ((base + 9) / 10) * 10; /* next 10s-aligned epoch */
    storage_read_stats_t stats;
    /* Records r0/r1 are on 2026-12-22; r2..r5 roll over to 2026-12-23. */
    storage_host_record_t r0 = host_rec_default(rb + 0, 10.0, 1000.0, 25.0);
    storage_host_record_t r1 = host_rec_default(rb + 5, 30.0, 1100.0, 27.5);
    storage_host_record_t r2 = host_rec_default(rb + 10, NAN, 1200.0, 30.0);
    storage_host_record_t r3 = host_rec_default(rb + 20, 50.0, 1000.0, 25.0);
    storage_host_record_t r4 = host_rec_default(rb + 30, 70.0, 1300.0, 32.5);
    storage_host_record_t r5 = host_rec_default(rb + 50, 90.0, 1400.0, 35.0);
    CHECK(storage_append_host(dir, &r0) == STORAGE_OK);
    CHECK(storage_append_host(dir, &r1) == STORAGE_OK);
    CHECK(storage_append_host(dir, &r2) == STORAGE_OK);
    CHECK(storage_append_host(dir, &r3) == STORAGE_OK);
    CHECK(storage_append_host(dir, &r4) == STORAGE_OK);
    CHECK(storage_append_host(dir, &r5) == STORAGE_OK);
    char day1[9], day2[9];
    util_format_local_date(rb, day1);
    util_format_local_date(rb + 10, day2);
    CHECK(strcmp(day1, "20261222") == 0);
    CHECK(strcmp(day2, "20261223") == 0);
    char p1[1200], p2[1200];
    snprintf(p1, sizeof(p1), "%s/history/host-%s.bin", dir, day1);
    snprintf(p2, sizeof(p2), "%s/history/host-%s.bin", dir, day2);
    CHECK(file_size_test(p1) ==
          (long)(STORAGE_HEADER_SIZE + 2 * STORAGE_HOST_RECORD_SIZE));
    CHECK(file_size_test(p2) ==
          (long)(STORAGE_HEADER_SIZE + 4 * STORAGE_HOST_RECORD_SIZE));

    history_host_bucket_t *hb = NULL;
    size_t hcount = 0;
    storage_read_stats_reset(&stats);
    CHECK(history_aggregate_host(dir, rb, rb + 59, 10, &hb, &hcount, &stats) ==
          STORAGE_OK);
    CHECK(hcount == 6);
    CHECK(stats.files_opened == 2 && stats.records_in_range == 6);
    if (hcount == 6) {
        for (size_t i = 0; i < 6; i++) {
            CHECK(hb[i].bucket_start == rb + (int64_t)i * 10);
        }
        CHECK(hb[0].record_count == 2);
        CHECK(hb[0].stats[HISTORY_HOST_CPU_PCT].count == 2);
        CHECK(near(hb[0].stats[HISTORY_HOST_CPU_PCT].avg, 20.0));
        CHECK(near(hb[0].stats[HISTORY_HOST_CPU_PCT].min, 10.0));
        CHECK(near(hb[0].stats[HISTORY_HOST_CPU_PCT].max, 30.0));
        CHECK(near(hb[0].stats[HISTORY_HOST_MEM_USED_MB].avg, 1050.0));
        CHECK(hb[1].record_count == 1);
        CHECK(hb[1].stats[HISTORY_HOST_CPU_PCT].count == 0);
        CHECK(isnan(hb[1].stats[HISTORY_HOST_CPU_PCT].avg));
        CHECK(isnan(hb[1].stats[HISTORY_HOST_CPU_PCT].min));
        CHECK(isnan(hb[1].stats[HISTORY_HOST_CPU_PCT].max));
        CHECK(hb[1].stats[HISTORY_HOST_MEM_USED_MB].count == 1);
        CHECK(near(hb[1].stats[HISTORY_HOST_MEM_USED_MB].avg, 1200.0));
        CHECK(near(hb[2].stats[HISTORY_HOST_CPU_PCT].avg, 50.0));
        CHECK(near(hb[3].stats[HISTORY_HOST_CPU_PCT].avg, 70.0));
        CHECK(hb[4].record_count == 0);
        CHECK(hb[4].stats[HISTORY_HOST_CPU_PCT].count == 0);
        CHECK(isnan(hb[4].stats[HISTORY_HOST_CPU_PCT].avg));
        CHECK(near(hb[5].stats[HISTORY_HOST_CPU_PCT].avg, 90.0));
    }
    free(hb);
    hb = NULL;

    /* Range filtering + epoch-aligned buckets: r0 is before start and
     * excluded; r3 at end is included. */
    storage_read_stats_reset(&stats);
    CHECK(history_aggregate_host(dir, rb + 3, rb + 27, 10, &hb, &hcount,
                                 &stats) == STORAGE_OK);
    CHECK(hcount == 3);
    CHECK(stats.records_in_range == 3);
    if (hcount == 3) {
        CHECK(hb[0].bucket_start == rb);
        CHECK(hb[0].record_count == 1);
        CHECK(near(hb[0].stats[HISTORY_HOST_CPU_PCT].avg, 30.0));
        CHECK(hb[1].record_count == 1 && hb[1].stats[HISTORY_HOST_CPU_PCT].count == 0);
        CHECK(near(hb[2].stats[HISTORY_HOST_CPU_PCT].avg, 50.0));
    }
    free(hb);
    hb = NULL;

    /* Per-day reads open only the intersecting date file. */
    storage_read_stats_reset(&stats);
    int64_t day1_end = local_epoch(2026, 12, 22, 23, 59, 59);
    CHECK(history_aggregate_host(dir, rb, day1_end, 10, &hb, &hcount,
                                 &stats) == STORAGE_OK);
    CHECK(stats.files_opened == 1 && stats.records_in_range == 2);
    free(hb);
    hb = NULL;
    storage_read_stats_reset(&stats);
    int64_t day2_start = local_epoch(2026, 12, 23, 0, 0, 0);
    CHECK(history_aggregate_host(dir, day2_start, rb + 59, 10, &hb, &hcount,
                                 &stats) == STORAGE_OK);
    CHECK(stats.files_opened == 1 && stats.records_in_range == 4);
    free(hb);
    hb = NULL;

    /* Corrupt file outside the range is never opened; inside range skipped. */
    int64_t old_day = local_epoch(2026, 12, 20, 12, 0, 0);
    char old_date[9];
    util_format_local_date(old_day, old_date);
    char old_path[1200];
    snprintf(old_path, sizeof(old_path), "%s/history/host-%s.bin", dir,
             old_date);
    uint8_t badhdr[STORAGE_HEADER_SIZE];
    storage_header_encode(STORAGE_MAGIC_DISK, STORAGE_HOST_RECORD_SIZE, 0,
                          badhdr);
    CHECK(write_binary_file(old_path, badhdr, sizeof(badhdr)) == 0);
    storage_read_stats_reset(&stats);
    CHECK(history_aggregate_host(dir, day2_start, rb + 59, 10, &hb, &hcount,
                                 &stats) == STORAGE_OK);
    CHECK(stats.files_corrupt == 0);
    free(hb);
    hb = NULL;
    storage_read_stats_reset(&stats);
    CHECK(history_aggregate_host(dir, old_day, rb + 59, 300, &hb, &hcount,
                                 &stats) == STORAGE_OK);
    CHECK(stats.files_corrupt == 1);
    free(hb);
    hb = NULL;

    /* Preset bucket widths (10/60/300) produce full aligned bucket arrays. */
    int widths[3] = {10, 60, 300};
    for (int wi = 0; wi < 3; wi++) {
        int bsec = widths[wi];
        int64_t qstart = rb;
        int64_t qend = rb + 3600;
        storage_read_stats_reset(&stats);
        CHECK(history_aggregate_host(dir, qstart, qend, bsec, &hb, &hcount,
                                     &stats) == STORAGE_OK);
        size_t expect = (size_t)((qend / bsec) - (qstart / bsec) + 1);
        CHECK(hcount == expect);
        CHECK(hcount > 0 && hb[0].bucket_start == (qstart / bsec) * bsec);
        free(hb);
        hb = NULL;
    }
    CHECK(history_aggregate_host(NULL, rb, rb + 10, 10, &hb, &hcount, &stats) ==
          STORAGE_ERR_INVALID);
    CHECK(history_aggregate_host(dir, rb + 10, rb, 10, &hb, &hcount, &stats) ==
          STORAGE_ERR_INVALID);
    CHECK(history_aggregate_host(dir, rb, rb + 10, 0, &hb, &hcount, &stats) ==
          STORAGE_ERR_INVALID);
    CHECK(history_aggregate_host(dir, 0, INT64_MAX, 1, &hb, &hcount,
                                 &stats) == STORAGE_ERR_INVALID);
    CHECK(hb == NULL && hcount == 0);
    CHECK(history_aggregate_host(dir, 0, 10, 1, &hb, &hcount, &stats) ==
          STORAGE_OK);
    CHECK(hcount == 11);
    free(hb);
    hb = NULL;

    /* Disk aggregation. */
    storage_disk_record_t d0, d1, d2;
    memset(&d0, 0, sizeof(d0));
    d0.epoch = rb;
    d0.read_kbps = 10.0;
    d0.write_kbps = 100.0;
    d0.await_ms = 1.0;
    d0.svctm_ms = 2.0;
    d0.busy_pct = 10.0;
    d1 = d0;
    d1.epoch = rb + 5;
    d1.read_kbps = 30.0;
    d1.write_kbps = 300.0;
    d1.await_ms = 3.0;
    d1.svctm_ms = 4.0;
    d1.busy_pct = 30.0;
    d2 = d0;
    d2.epoch = rb + 10;
    d2.read_kbps = 50.0;
    CHECK(storage_append_disk(dir, "vda", &d0) == STORAGE_OK);
    CHECK(storage_append_disk(dir, "vda", &d1) == STORAGE_OK);
    CHECK(storage_append_disk(dir, "vda", &d2) == STORAGE_OK);
    history_disk_bucket_t *db = NULL;
    size_t dcount = 0;
    CHECK(history_aggregate_disk(dir, "vda", rb, rb + 19, 10, &db, &dcount,
                                 NULL) == STORAGE_OK);
    CHECK(dcount == 2);
    if (dcount == 2) {
        CHECK(db[0].record_count == 2);
        CHECK(near(db[0].stats[HISTORY_DISK_READ_KBPS].avg, 20.0));
        CHECK(near(db[0].stats[HISTORY_DISK_READ_KBPS].min, 10.0));
        CHECK(near(db[0].stats[HISTORY_DISK_READ_KBPS].max, 30.0));
        CHECK(near(db[0].stats[HISTORY_DISK_WRITE_KBPS].avg, 200.0));
        CHECK(near(db[0].stats[HISTORY_DISK_AWAIT_MS].max, 3.0));
        CHECK(near(db[0].stats[HISTORY_DISK_SVCTM_MS].avg, 3.0));
        CHECK(near(db[0].stats[HISTORY_DISK_BUSY_PCT].avg, 20.0));
        CHECK(near(db[1].stats[HISTORY_DISK_READ_KBPS].avg, 50.0));
    }
    free(db);
    db = NULL;

    /* Mount aggregation with stale flag and NAN fields. */
    char mhash[STORAGE_HASH_HEX_SIZE];
    storage_hash_hex("/data", mhash);
    storage_mount_record_t m0, m1, m2, m3;
    memset(&m0, 0, sizeof(m0));
    m0.epoch = rb;
    m0.used_bytes = 100.0;
    m0.total_bytes = 1000.0;
    m0.avail_bytes = 900.0;
    m0.use_pct = 10.0;
    m1 = m0;
    m1.epoch = rb + 5;
    m1.used_bytes = 200.0;
    m1.avail_bytes = 800.0;
    m1.use_pct = 20.0;
    m2 = m0;
    m2.epoch = rb + 10;
    m2.used_bytes = NAN;
    m2.total_bytes = NAN;
    m2.avail_bytes = NAN;
    m2.use_pct = NAN;
    m2.flags = STORAGE_MOUNT_FLAG_STALE;
    m3 = m0;
    m3.epoch = rb + 15;
    m3.used_bytes = 300.0;
    m3.avail_bytes = 700.0;
    m3.use_pct = 30.0;
    CHECK(storage_append_mount(dir, mhash, &m0) == STORAGE_OK);
    CHECK(storage_append_mount(dir, mhash, &m1) == STORAGE_OK);
    CHECK(storage_append_mount(dir, mhash, &m2) == STORAGE_OK);
    CHECK(storage_append_mount(dir, mhash, &m3) == STORAGE_OK);
    history_mount_bucket_t *mb = NULL;
    size_t mcount = 0;
    CHECK(history_aggregate_mount(dir, mhash, rb, rb + 19, 10, &mb, &mcount,
                                  NULL) == STORAGE_OK);
    CHECK(mcount == 2);
    if (mcount == 2) {
        CHECK(mb[0].record_count == 2 && mb[0].stale_count == 0);
        CHECK(near(mb[0].stats[HISTORY_MOUNT_USE_PCT].avg, 15.0));
        CHECK(near(mb[0].stats[HISTORY_MOUNT_USE_PCT].min, 10.0));
        CHECK(near(mb[0].stats[HISTORY_MOUNT_USE_PCT].max, 20.0));
        CHECK(near(mb[0].stats[HISTORY_MOUNT_USED_BYTES].avg, 150.0));
        CHECK(mb[1].record_count == 2 && mb[1].stale_count == 1);
        CHECK(mb[1].stats[HISTORY_MOUNT_USE_PCT].count == 1);
        CHECK(near(mb[1].stats[HISTORY_MOUNT_USE_PCT].avg, 30.0));
        CHECK(mb[1].stats[HISTORY_MOUNT_USED_BYTES].count == 1);
        CHECK(near(mb[1].stats[HISTORY_MOUNT_USED_BYTES].avg, 300.0));
    }
    free(mb);
    mb = NULL;

    /* Service aggregation (tasks + cpu/mem/io). */
    char shash[STORAGE_HASH_HEX_SIZE];
    storage_hash_hex("system.slice/test.service", shash);
    storage_service_record_t s0, s1;
    memset(&s0, 0, sizeof(s0));
    s0.epoch = rb;
    s0.tasks = 2;
    s0.cpu_pct = 10.0;
    s0.memory_bytes = 1000.0;
    s0.input_bps = 100.0;
    s0.output_bps = 200.0;
    s1 = s0;
    s1.epoch = rb + 5;
    s1.tasks = 4;
    s1.cpu_pct = 20.0;
    s1.memory_bytes = 2000.0;
    s1.input_bps = 200.0;
    s1.output_bps = 400.0;
    CHECK(storage_append_service(dir, shash, &s0) == STORAGE_OK);
    CHECK(storage_append_service(dir, shash, &s1) == STORAGE_OK);
    history_service_bucket_t *sb = NULL;
    size_t scount = 0;
    CHECK(history_aggregate_service(dir, shash, rb, rb + 19, 10, &sb, &scount,
                                    NULL) == STORAGE_OK);
    CHECK(scount == 2);
    if (scount == 2) {
        CHECK(sb[0].record_count == 2);
        CHECK(near(sb[0].stats[HISTORY_SERVICE_TASKS].avg, 3.0));
        CHECK(near(sb[0].stats[HISTORY_SERVICE_TASKS].min, 2.0));
        CHECK(near(sb[0].stats[HISTORY_SERVICE_TASKS].max, 4.0));
        CHECK(near(sb[0].stats[HISTORY_SERVICE_CPU_PCT].avg, 15.0));
        CHECK(near(sb[0].stats[HISTORY_SERVICE_MEMORY_BYTES].avg, 1500.0));
        CHECK(near(sb[0].stats[HISTORY_SERVICE_INPUT_BPS].avg, 150.0));
        CHECK(near(sb[0].stats[HISTORY_SERVICE_OUTPUT_BPS].avg, 300.0));
        CHECK(sb[1].record_count == 0);
        CHECK(sb[1].stats[HISTORY_SERVICE_CPU_PCT].count == 0);
        CHECK(isnan(sb[1].stats[HISTORY_SERVICE_CPU_PCT].avg));
    }
    free(sb);
    remove_tree(root);
}

/* ---------------- v0.4a CSV export CLI tests ---------------- */

static int run_export_cli(const char *const argv[], const char *out,
                          const char *err, char *errbuf, size_t errsz) {
    int code = -1, sig = 0;
    CHECK(run_mtrtool_capture_helper(argv, 5000, out, err, &code, &sig));
    if (errbuf && errsz > 0) {
        errbuf[0] = '\0';
        read_text_file_test(err, errbuf, errsz);
    }
    CHECK(sig == 0);
    return code;
}

static void test_history_export(void) {
    saved_env_t saved[FAKE_ENV_COUNT];
    save_fake_env_all(saved);
    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    unsetenv("MTRTOOL_STORAGE_DIR");
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) {
        write_fake_env_restore_all(saved);
        return;
    }
    char dir[1024], cfg[1024], out[1024], err[1024], csv[1024];
    snprintf(dir, sizeof(dir), "%s/storage", root);
    snprintf(cfg, sizeof(cfg), "%s/export.ini", root);
    snprintf(out, sizeof(out), "%s/out.txt", root);
    snprintf(err, sizeof(err), "%s/err.txt", root);
    snprintf(csv, sizeof(csv), "%s/out.csv", root);
    char errbuf[8192];
    char csvbuf[32768];
    char absdir[400];
    char cwd[1024];
    if (getcwd(cwd, sizeof(cwd)) != NULL) {
        fmt_path_buf(absdir, sizeof(absdir), "%s/%s", cwd, dir);
    } else {
        fmt_path_buf(absdir, sizeof(absdir), "%s", dir);
    }
    char cmdpath[1200];
    char cmd[4096];
    snprintf(cmd, sizeof(cmd),
             "[general]\nlanguage = en\n\n[storage]\nenabled = true\n"
             "dir = %s\nraw_interval_seconds = 5\n\n[report]\nenabled = false\n"
             "daily_time = 10:00\n\n[alerts]\nenabled = false\n\n"
             "[rules.cpu]\nenabled = false\n[rules.memory]\nenabled = false\n"
             "[rules.swap]\nenabled = false\n[rules.disk]\nenabled = false\n"
             "[rules.io_busy]\nenabled = false\n[rules.await]\nenabled = false\n"
             "[sampling]\ninterval_seconds = 1\nhistory_seconds = 60\n"
             "disk_usage_seconds = 5\nservices_seconds = 2\n\n"
             "[network]\npublic_interfaces = eth0\ninternal_interfaces = tailscale0\n",
             absdir);
    CHECK(write_text_file(cfg, cmd) == 0);
    CHECK(storage_ensure_dirs(dir, errbuf, sizeof(errbuf)) == STORAGE_OK);
    int64_t now = local_epoch(2026, 12, 22, 12, 0, 0);
    char nowstr[32];
    snprintf(nowstr, sizeof(nowstr), "%lld", (long long)now);
    setenv("MTRTOOL_TEST_NOW_EPOCH", nowstr, 1);

    /* Host records inside/outside ranges; one record has NAN swap fields. */
    storage_host_record_t h1 = host_rec_default(now - 300, 12.5, 1000.0, 25.0);
    h1.swap_used_mb = NAN;
    h1.swap_total_mb = NAN;
    h1.swap_util_pct = NAN;
    storage_host_record_t h2 = host_rec_default(now - 100, 34.5, 1100.0, 27.5);
    storage_host_record_t h3 = host_rec_default(now - 4000, 56.5, 1200.0, 30.0);
    storage_host_record_t h4 =
        host_rec_default(now - 100000, 78.5, 1300.0, 32.5);
    storage_host_record_t h5 =
        host_rec_default(now - 700000, 97.25, 1400.0, 35.0);
    CHECK(storage_append_host(dir, &h1) == STORAGE_OK);
    CHECK(storage_append_host(dir, &h2) == STORAGE_OK);
    CHECK(storage_append_host(dir, &h3) == STORAGE_OK);
    CHECK(storage_append_host(dir, &h4) == STORAGE_OK);
    CHECK(storage_append_host(dir, &h5) == STORAGE_OK);

    /* Disk series vda/vdb. */
    storage_disk_record_t dr;
    memset(&dr, 0, sizeof(dr));
    dr.epoch = now - 300;
    dr.read_kbps = 11.5;
    dr.write_kbps = 22.5;
    dr.await_ms = 1.25;
    dr.svctm_ms = 0.5;
    dr.busy_pct = 12.5;
    CHECK(storage_append_disk(dir, "vda", &dr) == STORAGE_OK);
    dr.epoch = now - 100;
    dr.read_kbps = 33.5;
    CHECK(storage_append_disk(dir, "vda", &dr) == STORAGE_OK);
    dr.epoch = now - 200;
    dr.read_kbps = 99.5;
    CHECK(storage_append_disk(dir, "vdb", &dr) == STORAGE_OK);

    /* Mount series with comma/quote in key and mount label; stale record. */
    const char *mk1 = "/";
    const char *mk2 = "/mnt/my,data \"q\"";
    const char *md2 = "My, \"Data\"";
    char mh1[STORAGE_HASH_HEX_SIZE], mh2[STORAGE_HASH_HEX_SIZE];
    storage_hash_hex(mk1, mh1);
    storage_hash_hex(mk2, mh2);
    storage_mount_meta_t mm[2];
    memset(mm, 0, sizeof(mm));
    snprintf(mm[0].hash, sizeof(mm[0].hash), "%s", mh1);
    snprintf(mm[0].key, sizeof(mm[0].key), "%s", mk1);
    snprintf(mm[0].mount, sizeof(mm[0].mount), "/");
    snprintf(mm[0].device, sizeof(mm[0].device), "/dev/vda2");
    snprintf(mm[0].fstype, sizeof(mm[0].fstype), "ext4");
    snprintf(mm[1].hash, sizeof(mm[1].hash), "%s", mh2);
    snprintf(mm[1].key, sizeof(mm[1].key), "%s", mk2);
    snprintf(mm[1].mount, sizeof(mm[1].mount), "%s", md2);
    snprintf(mm[1].device, sizeof(mm[1].device), "/dev/vdb1");
    snprintf(mm[1].fstype, sizeof(mm[1].fstype), "xfs");
    CHECK(storage_meta_upsert_mounts(dir, mm, 2) == STORAGE_OK);
    storage_mount_record_t mr;
    memset(&mr, 0, sizeof(mr));
    mr.epoch = now - 300;
    mr.used_bytes = 1000.0;
    mr.total_bytes = 4000.0;
    mr.avail_bytes = 3000.0;
    mr.use_pct = 25.0;
    CHECK(storage_append_mount(dir, mh1, &mr) == STORAGE_OK);
    mr.epoch = now - 100;
    mr.used_bytes = NAN;
    mr.total_bytes = NAN;
    mr.avail_bytes = NAN;
    mr.use_pct = NAN;
    mr.flags = STORAGE_MOUNT_FLAG_STALE;
    CHECK(storage_append_mount(dir, mh1, &mr) == STORAGE_OK);
    mr.flags = 0;
    mr.epoch = now - 300;
    mr.used_bytes = 2000.0;
    mr.total_bytes = 5000.0;
    mr.avail_bytes = 3000.0;
    mr.use_pct = 40.0;
    CHECK(storage_append_mount(dir, mh2, &mr) == STORAGE_OK);
    mr.epoch = now - 100;
    mr.used_bytes = 2500.0;
    mr.use_pct = 45.0;
    CHECK(storage_append_mount(dir, mh2, &mr) == STORAGE_OK);

    /* Service series with comma/quote in path and display name. */
    const char *sp1 = "system.slice/a,b.service";
    const char *sn1 = "svc,\"one\"";
    const char *sp2 = "system.slice/other.service";
    char sh1[STORAGE_HASH_HEX_SIZE], sh2[STORAGE_HASH_HEX_SIZE];
    storage_hash_hex(sp1, sh1);
    storage_hash_hex(sp2, sh2);
    storage_service_meta_t sm[2];
    memset(sm, 0, sizeof(sm));
    snprintf(sm[0].hash, sizeof(sm[0].hash), "%s", sh1);
    snprintf(sm[0].path, sizeof(sm[0].path), "%s", sp1);
    snprintf(sm[0].name, sizeof(sm[0].name), "%s", sn1);
    snprintf(sm[1].hash, sizeof(sm[1].hash), "%s", sh2);
    snprintf(sm[1].path, sizeof(sm[1].path), "%s", sp2);
    snprintf(sm[1].name, sizeof(sm[1].name), "other.service");
    CHECK(storage_meta_upsert_services(dir, sm, 2) == STORAGE_OK);
    storage_service_record_t sr;
    memset(&sr, 0, sizeof(sr));
    sr.epoch = now - 300;
    sr.tasks = 3;
    sr.cpu_pct = 5.5;
    sr.memory_bytes = 1048576.0;
    sr.input_bps = 100.0;
    sr.output_bps = 200.0;
    CHECK(storage_append_service(dir, sh1, &sr) == STORAGE_OK);
    sr.epoch = now - 100;
    sr.tasks = 4;
    sr.cpu_pct = 6.5;
    sr.memory_bytes = 2097152.0;
    CHECK(storage_append_service(dir, sh1, &sr) == STORAGE_OK);
    sr.epoch = now - 200;
    sr.tasks = 1;
    sr.cpu_pct = 1.0;
    sr.memory_bytes = 512.0;
    sr.input_bps = 10.0;
    sr.output_bps = 20.0;
    CHECK(storage_append_service(dir, sh2, &sr) == STORAGE_OK);

    int code;
    /* Host 1h CSV: header + 2 rows, "--" for unavailable fields, local time. */
    snprintf(cmdpath, sizeof(cmdpath), "%s", csv);
    const char *e1[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--range",
                        "1h", "--type", "host", "--out", cmdpath, NULL};
    code = run_export_cli(e1, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 0);
    CHECK(read_text_file_test(csv, csvbuf, sizeof(csvbuf)) > 0);
    const char *host_header =
        "epoch,time,cpu_pct,mem_used_mb,mem_total_mb,mem_util_pct,"
        "swap_used_mb,swap_total_mb,swap_util_pct,net_public_tx_mbps,"
        "net_internal_tx_mbps,disk_read_kbps,disk_write_kbps,"
        "io_await_ms,io_svctm_ms,io_busy_pct,load1,load5,load15\n";
    CHECK(strncmp(csvbuf, host_header, strlen(host_header)) == 0);
    CHECK(count_file_lines(csv) == 3);
    CHECK(strstr(csvbuf, "2026-12-22 11:55:00") != NULL);
    CHECK(strstr(csvbuf, "2026-12-22 11:58:20") != NULL);
    CHECK(strstr(csvbuf, "12.5") != NULL && strstr(csvbuf, "34.5") != NULL);
    CHECK(strstr(csvbuf, ",--,--,--,5,") != NULL);

    /* Preset 24h includes -- and 7d; old record outside 7d excluded. */
    const char *e24[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--range",
                         "24h", "--type", "host", "--out", csv, NULL};
    CHECK(run_export_cli(e24, out, err, errbuf, sizeof(errbuf)) == 0);
    CHECK(count_file_lines(csv) == 4);
    const char *e7[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--range",
                        "7d", "--type", "host", "--out", csv, NULL};
    CHECK(run_export_cli(e7, out, err, errbuf, sizeof(errbuf)) == 0);
    CHECK(count_file_lines(csv) == 5);
    CHECK(strstr(csvbuf, "97.25") == NULL); /* old record outside 7d */

    /* Custom epoch and ISO bounds. */
    char from_s[32], to_s[32];
    snprintf(from_s, sizeof(from_s), "%lld", (long long)(now - 500));
    snprintf(to_s, sizeof(to_s), "%lld", (long long)(now - 150));
    const char *e_custom[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg,
                              "--from", from_s, "--to", to_s, "--type", "host",
                              "--out", csv, NULL};
    CHECK(run_export_cli(e_custom, out, err, errbuf, sizeof(errbuf)) == 0);
    CHECK(count_file_lines(csv) == 2);
    char iso_from[32], iso_to[32];
    util_format_local_datetime(now - 500, iso_from, sizeof(iso_from));
    util_format_local_datetime(now - 150, iso_to, sizeof(iso_to));
    const char *e_iso[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--from",
                           iso_from, "--to", iso_to, "--type", "host", "--out",
                           csv, NULL};
    CHECK(run_export_cli(e_iso, out, err, errbuf, sizeof(errbuf)) == 0);
    CHECK(count_file_lines(csv) == 2);

    /* Disk all and --name filtering. */
    const char *ed_all[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--range",
                            "1h", "--type", "disk", "--out", csv, NULL};
    CHECK(run_export_cli(ed_all, out, err, errbuf, sizeof(errbuf)) == 0);
    CHECK(read_text_file_test(csv, csvbuf, sizeof(csvbuf)) > 0);
    const char *disk_header =
        "epoch,time,disk,read_kbps,write_kbps,await_ms,svctm_ms,busy_pct\n";
    CHECK(strncmp(csvbuf, disk_header, strlen(disk_header)) == 0);
    CHECK(count_file_lines(csv) == 4);
    CHECK(strstr(csvbuf, ",vda,11.5,") != NULL);
    CHECK(strstr(csvbuf, ",vdb,99.5,") != NULL);
    const char *ed_one[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--range",
                            "1h", "--type", "disk", "--name", "vda", "--out",
                            csv, NULL};
    CHECK(run_export_cli(ed_one, out, err, errbuf, sizeof(errbuf)) == 0);
    CHECK(count_file_lines(csv) == 3);
    CHECK(read_text_file_test(csv, csvbuf, sizeof(csvbuf)) > 0);
    CHECK(strstr(csvbuf, ",vdb,") == NULL);

    /* Mount CSV escaping, stale marker and --name by key/hash. */
    const char *em_all[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--range",
                            "1h", "--type", "mount", "--out", csv, NULL};
    CHECK(run_export_cli(em_all, out, err, errbuf, sizeof(errbuf)) == 0);
    CHECK(read_text_file_test(csv, csvbuf, sizeof(csvbuf)) > 0);
    const char *mount_header =
        "epoch,time,hash,key,mount,used_bytes,total_bytes,avail_bytes,use_pct,"
        "stale\n";
    CHECK(strncmp(csvbuf, mount_header, strlen(mount_header)) == 0);
    CHECK(count_file_lines(csv) == 5);
    CHECK(strstr(csvbuf, "\"/mnt/my,data \"\"q\"\"\"") != NULL);
    CHECK(strstr(csvbuf, "\"My, \"\"Data\"\"\"") != NULL);
    CHECK(strstr(csvbuf, ",--,--,--,--,1") != NULL);
    const char *em_key[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--range",
                            "1h", "--type", "mount", "--name", mk2, "--out",
                            csv, NULL};
    CHECK(run_export_cli(em_key, out, err, errbuf, sizeof(errbuf)) == 0);
    CHECK(count_file_lines(csv) == 3);
    CHECK(read_text_file_test(csv, csvbuf, sizeof(csvbuf)) > 0);
    CHECK(strstr(csvbuf, "\"/mnt/my,data \"\"q\"\"\"") != NULL);
    CHECK(strstr(csvbuf, "hash,key,mount") != NULL);
    const char *em_hash[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--range",
                             "1h", "--type", "mount", "--name", mh2, "--out",
                             csv, NULL};
    CHECK(run_export_cli(em_hash, out, err, errbuf, sizeof(errbuf)) == 0);
    CHECK(count_file_lines(csv) == 3);
    CHECK(read_text_file_test(csv, csvbuf, sizeof(csvbuf)) > 0);
    CHECK(strstr(csvbuf, "\"/mnt/my,data \"\"q\"\"\"") != NULL);
    CHECK(strstr(csvbuf, "\"My, \"\"Data\"\"\"") != NULL);

    /* Service CSV escaping and --name by cgroup path/hash. */
    const char *es_all[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--range",
                            "1h", "--type", "service", "--out", csv, NULL};
    CHECK(run_export_cli(es_all, out, err, errbuf, sizeof(errbuf)) == 0);
    CHECK(read_text_file_test(csv, csvbuf, sizeof(csvbuf)) > 0);
    const char *svc_header =
        "epoch,time,hash,path,name,tasks,cpu_pct,memory_bytes,input_bps,"
        "output_bps\n";
    CHECK(strncmp(csvbuf, svc_header, strlen(svc_header)) == 0);
    CHECK(count_file_lines(csv) == 4);
    CHECK(strstr(csvbuf,
                 ",\"system.slice/a,b.service\",\"svc,\"\"one\"\"\",3,") !=
          NULL);
    const char *es_path[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--range",
                             "1h", "--type", "service", "--name", sp1, "--out",
                             csv, NULL};
    CHECK(run_export_cli(es_path, out, err, errbuf, sizeof(errbuf)) == 0);
    CHECK(count_file_lines(csv) == 3);
    CHECK(read_text_file_test(csv, csvbuf, sizeof(csvbuf)) > 0);
    CHECK(strstr(csvbuf, "other.service") == NULL);
    const char *es_hash[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--range",
                             "1h", "--type", "service", "--name", sh1, "--out",
                             csv, NULL};
    CHECK(run_export_cli(es_hash, out, err, errbuf, sizeof(errbuf)) == 0);
    CHECK(count_file_lines(csv) == 3);

    /* Corrupt file inside the range is skipped with a localized warning. */
    char corrupt_date[9];
    int64_t cepoch = now - 2 * 86400;
    util_format_local_date(cepoch, corrupt_date);
    char corruptpath[1200];
    snprintf(corruptpath, sizeof(corruptpath), "%s/history/host-%s.bin", dir,
             corrupt_date);
    uint8_t badhdr[STORAGE_HEADER_SIZE];
    storage_header_encode(STORAGE_MAGIC_DISK, STORAGE_HOST_RECORD_SIZE, 0,
                          badhdr);
    CHECK(write_binary_file(corruptpath, badhdr, sizeof(badhdr)) == 0);
    const char *e_corrupt[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg,
                               "--range", "7d", "--type", "host", "--out",
                               csv, NULL};
    code = run_export_cli(e_corrupt, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 0);
    CHECK(strstr(errbuf, "skipped 1 corrupt") != NULL);
    CHECK(count_file_lines(csv) == 5);

    /* No data: localized notice, no output modification, explicit exit 1. */
    char future[32];
    snprintf(future, sizeof(future), "%lld", (long long)(now + 20 * 86400));
    setenv("MTRTOOL_TEST_NOW_EPOCH", future, 1);
    const char *e_nodata[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg,
                              "--range", "1h", "--type", "host", "--out", csv,
                              NULL};
    code = run_export_cli(e_nodata, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 1);
    CHECK(strstr(errbuf, "no data") != NULL);
    /* No data must not touch an existing output file. */
    CHECK(count_file_lines(csv) == 5);
    char newout[1200];
    snprintf(newout, sizeof(newout), "%s/no_data_new.csv", root);
    const char *e_nodata_new[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg,
                                  "--range", "1h", "--type", "host", "--out",
                                  newout, NULL};
    code = run_export_cli(e_nodata_new, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 1);
    CHECK(file_exists_test(newout) == 0);
    setenv("MTRTOOL_TEST_NOW_EPOCH", nowstr, 1);

    /* Unwritable output path: localized error, exit 1. */
    char badout[1200];
    snprintf(badout, sizeof(badout), "%s/no_such_dir/out.csv", root);
    const char *e_badout[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg,
                              "--range", "1h", "--type", "host", "--out",
                              badout, NULL};
    code = run_export_cli(e_badout, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 1);
    CHECK(strstr(errbuf, "cannot open output file") != NULL);
    const char *e_badout_zh[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg,
                                 "--range", "1h", "--type", "host", "--out",
                                 badout, "--lang", "zh", NULL};
    code = run_export_cli(e_badout_zh, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 1);
    CHECK(strstr(errbuf, "无法打开输出文件") != NULL);

    /* Invalid arguments -> exit 2 with localized errors. */
    const char *e_badrange[] = {MTRTOOL_TEST_BIN, "export", "--lang", "en",
                                "--config", cfg, "--range", "2h", "--type",
                                "host", "--out", csv, NULL};
    code = run_export_cli(e_badrange, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 2 && strstr(errbuf, "invalid range") != NULL);
    const char *e_badtype[] = {MTRTOOL_TEST_BIN, "export", "--lang", "en",
                               "--config", cfg, "--range", "1h", "--type",
                               "bogus", "--out", csv, NULL};
    code = run_export_cli(e_badtype, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 2 && strstr(errbuf, "invalid --type") != NULL);
    const char *e_noout[] = {MTRTOOL_TEST_BIN, "export", "--lang", "en", "--config",
                             cfg, "--range", "1h", "--type", "host", NULL};
    code = run_export_cli(e_noout, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 2 && strstr(errbuf, "required") != NULL);
    const char *e_badname[] = {MTRTOOL_TEST_BIN, "export", "--lang", "en",
                               "--config", cfg, "--range", "1h", "--type",
                               "host", "--name", "x", "--out", csv, NULL};
    code = run_export_cli(e_badname, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 2 && strstr(errbuf, "not supported") != NULL);
    const char *e_badtime[] = {MTRTOOL_TEST_BIN, "export", "--lang", "en",
                               "--config", cfg, "--range", "1h", "--from",
                               "abc", "--type", "host", "--out", csv, NULL};
    code = run_export_cli(e_badtime, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 2 && strstr(errbuf, "invalid time value") != NULL);
    const char *e_badbounds[] = {MTRTOOL_TEST_BIN, "export", "--lang", "en",
                                 "--config", cfg, "--from", from_s, "--to",
                                 from_s, "--type", "host", "--out", csv, NULL};
    code = run_export_cli(e_badbounds, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 2 && strstr(errbuf, "earlier") != NULL);
    const char *e_opt_cmd[] = {MTRTOOL_TEST_BIN, "--lang", "en", "watch",
                               "--config", cfg, "--range", "1h", NULL};
    code = run_export_cli(e_opt_cmd, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 2 && strstr(errbuf, "not valid for command") != NULL);

    write_fake_env_restore_all(saved);
    remove_tree(root);
}

/* ---------------- v0.4a config tests ---------------- */

static int load_text_config(const char *root, const char *name,
                            const char *content, config_t *cfg, char *err,
                            size_t errsz) {
    char path[1200];
    snprintf(path, sizeof(path), "%s/%s", root, name);
    if (write_text_file(path, content) != 0) return -99;
    return config_load(path, cfg, err, errsz);
}

static int generate_comma_locale(const char *parent_dir, char *out_dir,
                                 size_t outsz) {
    char abs_parent[400], locdir[600];
    abs_from_cwd(parent_dir, abs_parent, sizeof(abs_parent));
    fmt_path_buf(locdir, sizeof(locdir), "%s/de_DE.UTF-8", abs_parent);
    pid_t pid = fork();
    if (pid == 0) {
        execlp("localedef", "localedef", "-i", "de_DE", "-f", "UTF-8",
               locdir, (char *)NULL);
        _exit(127);
    }
    if (pid < 0) return 0;
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) return 0;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return 0;
    fmt_path_buf(out_dir, outsz, "%s", abs_parent);
    return 1;
}

static void test_history_export_safety_locale(void) {
    saved_env_t saved[FAKE_ENV_COUNT];
    save_fake_env_all(saved);
    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    unsetenv("MTRTOOL_STORAGE_DIR");
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) {
        write_fake_env_restore_all(saved);
        return;
    }
    char dir[1024], absdir[400], cfg[1024], out[1024], err[1024], csv[1024];
    snprintf(dir, sizeof(dir), "%s/storage", root);
    abs_from_cwd(dir, absdir, sizeof(absdir));
    fmt_path_buf(cfg, sizeof(cfg), "%s/export.ini", root);
    snprintf(out, sizeof(out), "%s/out.txt", root);
    snprintf(err, sizeof(err), "%s/err.txt", root);
    snprintf(csv, sizeof(csv), "%s/export.csv", root);
    CHECK(write_role_config(cfg, "en", absdir, 1, 5, "10:00", 0, 0, "", "",
                            0, 0.1, 99.0, 1, 60) == 0);
    char cerr[256];
    CHECK(storage_ensure_dirs(absdir, cerr, sizeof(cerr)) == STORAGE_OK);
    int64_t now = local_epoch(2026, 12, 22, 12, 0, 0);
    char nowstr[32], from_s[32], to_s[32];
    snprintf(nowstr, sizeof(nowstr), "%lld", (long long)now);
    snprintf(from_s, sizeof(from_s), "%lld", (long long)(now - 600));
    snprintf(to_s, sizeof(to_s), "%lld", (long long)(now + 600));
    setenv("MTRTOOL_TEST_NOW_EPOCH", nowstr, 1);
    storage_host_record_t hr = host_rec_default(now - 100, 12.5, 1000.0, 25.0);
    CHECK(storage_append_host(absdir, &hr) == STORAGE_OK);
    char d8[9], hpath[1200];
    util_format_local_date(now - 100, d8);
    fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-%s.bin", absdir, d8);
    long hsize = file_size_test(hpath);
    CHECK(hsize > 0);
    char errbuf[4096];
    int code = -1;

    /* Direct, relative, symlink and hardlink aliases of history files are
     * rejected and the history file remains intact. */
    const char *e_alias[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--from",
                             from_s, "--to", to_s, "--type", "host", "--out",
                             hpath, NULL};
    code = run_export_cli(e_alias, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 1);
    CHECK(strstr(errbuf, "refusing to write CSV over a history storage") !=
          NULL);
    CHECK(file_size_test(hpath) == hsize);
    CHECK(storage_validate_file(hpath, STORAGE_MAGIC_HOST,
                                STORAGE_HOST_RECORD_SIZE, NULL, NULL, NULL) ==
          STORAGE_OK);
    char rel_alias[1400];
    fmt_path_buf(rel_alias, sizeof(rel_alias), "%s/history/../history/host-%s.bin",
                 dir, d8);
    const char *e_rel[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--from",
                           from_s, "--to", to_s, "--type", "host", "--out",
                           rel_alias, NULL};
    code = run_export_cli(e_rel, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 1);
    CHECK(strstr(errbuf, "refusing to write CSV over a history storage") !=
          NULL);
    CHECK(file_size_test(hpath) == hsize);
    char symlink_path[1200];
    snprintf(symlink_path, sizeof(symlink_path), "%s/link.csv", root);
    CHECK(symlink(hpath, symlink_path) == 0);
    const char *e_sym[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--from",
                           from_s, "--to", to_s, "--type", "host", "--out",
                           symlink_path, NULL};
    code = run_export_cli(e_sym, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 1);
    CHECK(strstr(errbuf, "refusing to write CSV over a history storage") !=
          NULL);
    CHECK(file_size_test(hpath) == hsize);
    char hard_path[1200];
    snprintf(hard_path, sizeof(hard_path), "%s/hard.csv", root);
    CHECK(link(hpath, hard_path) == 0);
    const char *e_hard[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--from",
                            from_s, "--to", to_s, "--type", "host", "--out",
                            hard_path, NULL};
    code = run_export_cli(e_hard, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 1);
    CHECK(strstr(errbuf, "refusing to write CSV over a history storage") !=
          NULL);
    CHECK(file_size_test(hpath) == hsize);
    CHECK(unlink(hard_path) == 0);

    /* Output targets pointing at any storage-internal control/data file
       (lock/report.lock/state/receipt/events/meta/reports) are rejected via
       direct, relative, symlink-parent, symlink-target and hard-link aliases. */
    {
        storage_state_t st_alias;
        storage_state_init(&st_alias);
        snprintf(st_alias.last_report_date, sizeof(st_alias.last_report_date),
                 "2026-12-22");
        CHECK(storage_state_save(absdir, &st_alias) == STORAGE_OK);
        storage_lock_t lkA, rlA;
        storage_lock_init(&lkA);
        storage_lock_init(&rlA);
        CHECK(storage_lock_acquire(absdir, &lkA) == STORAGE_OK);
        storage_lock_release(&lkA);
        CHECK(storage_report_lock_acquire(absdir, 0, &rlA) == STORAGE_OK);
        storage_lock_release(&rlA);
        char receipt_alias[1300];
        fmt_path_buf(receipt_alias, sizeof(receipt_alias),
                     "%s/report.receipt", absdir);
        CHECK(write_text_file(receipt_alias, "RECEIPT-KEEP") == 0);
        CHECK(storage_event_append(absdir, now - 10, "daemon_start", "info",
                                   "keep-event", NULL) == STORAGE_OK);
        char ev_alias[1300];
        fmt_path_buf(ev_alias, sizeof(ev_alias),
                     "%s/events/events-20261222.log", absdir);
        char rep_alias[1300];
        fmt_path_buf(rep_alias, sizeof(rep_alias),
                     "%s/reports/report-20261222-1200.txt", absdir);
        CHECK(write_text_file(rep_alias, "REPORT-KEEP") == 0);
        char lock_alias[1300], rlock_alias[1300], state_alias[1300],
            meta_alias[1300];
        storage_mount_meta_t mmA;
        memset(&mmA, 0, sizeof(mmA));
        snprintf(mmA.hash, sizeof(mmA.hash), "abcdefabcdefabcd");
        snprintf(mmA.key, sizeof(mmA.key), "/alias-meta");
        snprintf(mmA.mount, sizeof(mmA.mount), "/alias-meta");
        snprintf(mmA.device, sizeof(mmA.device), "/dev/alias");
        snprintf(mmA.fstype, sizeof(mmA.fstype), "ext4");
        CHECK(storage_meta_upsert_mounts(absdir, &mmA, 1) == STORAGE_OK);
        fmt_path_buf(lock_alias, sizeof(lock_alias), "%s/lock", absdir);
        fmt_path_buf(rlock_alias, sizeof(rlock_alias), "%s/report.lock",
                     absdir);
        fmt_path_buf(state_alias, sizeof(state_alias), "%s/state", absdir);
        fmt_path_buf(meta_alias, sizeof(meta_alias), "%s/meta/mounts.tsv",
                     absdir);
        const char *internal[8] = {lock_alias, rlock_alias, state_alias,
                                   receipt_alias, ev_alias, meta_alias,
                                   rep_alias, NULL};
        for (int i = 0; internal[i]; i++) {
            char before[4096];
            long bsz = file_size_test(internal[i]);
            CHECK(read_text_file_test(internal[i], before, sizeof(before)) >=
                  0);
            const char *eargv[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg,
                                   "--from", from_s, "--to", to_s, "--type",
                                   "host", "--out", internal[i], NULL};
            code = run_export_cli(eargv, out, err, errbuf, sizeof(errbuf));
            CHECK(code == 1);
            CHECK(strstr(errbuf, "history storage") != NULL);
            CHECK(file_size_test(internal[i]) == bsz);
            char after[4096];
            if (read_text_file_test(internal[i], after, sizeof(after)) > 0) {
                CHECK(strcmp(before, after) == 0);
            }
        }
        /* Relative and symlinked-parent aliases. */
        char rel_state[1400], storlink[1200], via_link[1400];
        fmt_path_buf(rel_state, sizeof(rel_state), "%s/../storage/state", dir);
        const char *eargv_rel[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg,
                                   "--from", from_s, "--to", to_s, "--type",
                                   "host", "--out", rel_state, NULL};
        code = run_export_cli(eargv_rel, out, err, errbuf, sizeof(errbuf));
        CHECK(code == 1 &&
              strstr(errbuf, "history storage") != NULL);
        fmt_path_buf(storlink, sizeof(storlink), "%s/storlink", root);
        char abs_storlink[400];
        abs_from_cwd(absdir, abs_storlink, sizeof(abs_storlink));
        CHECK(symlink(abs_storlink, storlink) == 0);
        fmt_path_buf(via_link, sizeof(via_link), "%s/lock", storlink);
        const char *eargv_link[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg,
                                    "--from", from_s, "--to", to_s, "--type",
                                    "host", "--out", via_link, NULL};
        code = run_export_cli(eargv_link, out, err, errbuf, sizeof(errbuf));
        CHECK(code == 1 &&
              strstr(errbuf, "history storage") != NULL);
        /* Symlink and hard-link aliases outside storage. */
        char sym_lock[1200], hard_state[1200];
        fmt_path_buf(sym_lock, sizeof(sym_lock), "%s/sym_lock.csv", root);
        fmt_path_buf(hard_state, sizeof(hard_state), "%s/hard_state.csv", root);
        CHECK(symlink(lock_alias, sym_lock) == 0);
        CHECK(link(state_alias, hard_state) == 0);
        const char *eargv_sym[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg,
                                   "--from", from_s, "--to", to_s, "--type",
                                   "host", "--out", sym_lock, NULL};
        code = run_export_cli(eargv_sym, out, err, errbuf, sizeof(errbuf));
        CHECK(code == 1 &&
              strstr(errbuf, "history storage") != NULL);
        const char *eargv_hard[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg,
                                    "--from", from_s, "--to", to_s, "--type",
                                    "host", "--out", hard_state, NULL};
        code = run_export_cli(eargv_hard, out, err, errbuf, sizeof(errbuf));
        CHECK(code == 1 &&
              strstr(errbuf, "history storage") != NULL);
        char stbuf[256];
        CHECK(read_text_file_test(state_alias, stbuf, sizeof(stbuf)) > 0);
        CHECK(strstr(stbuf, "last_report_date=2026-12-22") != NULL);
        CHECK(unlink(hard_state) == 0);
        CHECK(unlink(sym_lock) == 0);
    }

    /* Atomic temp+rename: a failure preserves an existing target, and a
       successful export replaces it atomically. */
    char rodir[1200], target[1300];
    snprintf(rodir, sizeof(rodir), "%s/rodir", root);
    CHECK(mkdir(rodir, 0755) == 0);
    snprintf(target, sizeof(target), "%s/existing.csv", rodir);
    CHECK(write_text_file(target, "SENTINEL") == 0);
    CHECK(chmod(rodir, 0555) == 0);
    const char *e_ro[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--from",
                          from_s, "--to", to_s, "--type", "host", "--out",
                          target, NULL};
    code = run_export_cli(e_ro, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 1);
    CHECK(strstr(errbuf, "cannot open output file") != NULL);
    char tbuf[256];
    CHECK(read_text_file_test(target, tbuf, sizeof(tbuf)) > 0);
    CHECK(strcmp(tbuf, "SENTINEL") == 0);
    CHECK(chmod(rodir, 0755) == 0);
    CHECK(write_text_file(csv, "OLD") == 0);
    const char *e_ok[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--from",
                          from_s, "--to", to_s, "--type", "host", "--out", csv,
                          NULL};
    code = run_export_cli(e_ok, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 0);
    char csvbuf[8192];
    CHECK(read_text_file_test(csv, csvbuf, sizeof(csvbuf)) > 0);
    CHECK(strncmp(csvbuf, "epoch,time,cpu_pct", 18) == 0);
    CHECK(strstr(csvbuf, "12.5") != NULL);
    CHECK(strstr(csvbuf, "OLD") == NULL);

    /* Output file stays private 0600 (does not widen existing/permissions
       or bypass umask). */
    struct stat est;
    CHECK(stat(csv, &est) == 0);
    CHECK((est.st_mode & 0777) == 0600);
    CHECK(chmod(csv, 0644) == 0);
    mode_t old_umask = umask(077);
    code = run_export_cli(e_ok, out, err, errbuf, sizeof(errbuf));
    umask(old_umask);
    CHECK(code == 0);
    CHECK(stat(csv, &est) == 0);
    CHECK((est.st_mode & 0777) == 0600);

    /* Full service path >1024 (up to 4095) is accepted by CLI export. */
    char longpath[2200];
    size_t lp = 0;
    lp += (size_t)snprintf(longpath + lp, sizeof(longpath) - lp,
                           "system.slice/");
    for (int i = 0; i < 8; i++) {
        memset(longpath + lp, 'a' + (i % 20), 200);
        lp += 200;
        longpath[lp++] = '/';
    }
    snprintf(longpath + lp, sizeof(longpath) - lp, "svc-long.service");
    CHECK(strlen(longpath) > 1024 && strlen(longpath) < STORAGE_SERVICE_PATH_MAX);
    char longhash[STORAGE_HASH_HEX_SIZE];
    storage_hash_hex(longpath, longhash);
    storage_service_meta_t lsm;
    memset(&lsm, 0, sizeof(lsm));
    snprintf(lsm.hash, sizeof(lsm.hash), "%s", longhash);
    snprintf(lsm.path, sizeof(lsm.path), "%s", longpath);
    snprintf(lsm.name, sizeof(lsm.name), "svc-long.service");
    CHECK(storage_meta_upsert_services(absdir, &lsm, 1) == STORAGE_OK);
    storage_service_record_t lrec;
    memset(&lrec, 0, sizeof(lrec));
    lrec.epoch = now - 100;
    lrec.tasks = 1;
    lrec.cpu_pct = 1.0;
    lrec.memory_bytes = 1024.0;
    lrec.input_bps = 1.0;
    lrec.output_bps = 2.0;
    CHECK(storage_append_service(absdir, longhash, &lrec) == STORAGE_OK);
    char longcsv[1200];
    snprintf(longcsv, sizeof(longcsv), "%s/long.csv", root);
    const char *e_long[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg, "--from",
                            from_s, "--to", to_s, "--type", "service",
                            "--name", longpath, "--out", longcsv, NULL};
    code = run_export_cli(e_long, out, err, errbuf, sizeof(errbuf));
    CHECK(code == 0);
    CHECK(read_text_file_test(longcsv, csvbuf, sizeof(csvbuf)) > 0);
    CHECK(strstr(csvbuf, longpath) != NULL);
    CHECK(count_file_lines(longcsv) >= 2);

    /* A history file that is itself a symlink to an external binary is still
       protected: both the directory entry and dereferenced target are
       rejected without replacing the symlink or touching the target. */
    {
        char symstor[1024], abssym[400], symcfg[1200], symext[1200];
        snprintf(symstor, sizeof(symstor), "%s/symstor", root);
        abs_from_cwd(symstor, abssym, sizeof(abssym));
        fmt_path_buf(symcfg, sizeof(symcfg), "%s/symstore.ini", root);
        CHECK(write_role_config(symcfg, "en", abssym, 1, 5, "10:00", 0, 0,
                                "", "", 0, 0.1, 99.0, 1, 60) == 0);
        CHECK(storage_ensure_dirs(abssym, cerr, sizeof(cerr)) == STORAGE_OK);
        storage_host_record_t sh = host_rec_default(now - 100, 1.0, 1000.0,
                                                    25.0);
        CHECK(storage_append_host(abssym, &sh) == STORAGE_OK);
        char shpath[1200];
        fmt_path_buf(shpath, sizeof(shpath), "%s/history/host-%s.bin",
                     abssym, d8);
        snprintf(symext, sizeof(symext), "%s/ext_hist.bin", root);
        CHECK(write_text_file(symext, "EXTERNAL-BIN") == 0);
        CHECK(unlink(shpath) == 0);
        char symextabs[400];
        abs_from_cwd(symext, symextabs, sizeof(symextabs));
        CHECK(symlink(symextabs, shpath) == 0);
        const char *e_symentry[] = {MTRTOOL_TEST_BIN, "export", "--config", symcfg,
                                    "--from", from_s, "--to", to_s, "--type",
                                    "host", "--out", shpath, NULL};
        code = run_export_cli(e_symentry, out, err, errbuf, sizeof(errbuf));
        CHECK(code == 1);
        CHECK(strstr(errbuf, "history storage") != NULL);
        struct stat sst;
        CHECK(lstat(shpath, &sst) == 0 && S_ISLNK(sst.st_mode));
        char sbuf[128];
        CHECK(read_text_file_test(symext, sbuf, sizeof(sbuf)) > 0);
        CHECK(strcmp(sbuf, "EXTERNAL-BIN") == 0);
        const char *e_symtarget[] = {MTRTOOL_TEST_BIN, "export", "--config",
                                     symcfg, "--from", from_s, "--to", to_s,
                                     "--type", "host", "--out", symext, NULL};
        code = run_export_cli(e_symtarget, out, err, errbuf, sizeof(errbuf));
        CHECK(code == 1);
        CHECK(strstr(errbuf, "history storage") != NULL);
        CHECK(read_text_file_test(symext, sbuf, sizeof(sbuf)) > 0);
        CHECK(strcmp(sbuf, "EXTERNAL-BIN") == 0);
        CHECK(lstat(shpath, &sst) == 0 && S_ISLNK(sst.st_mode));
    }

    /* Output parent directory is held by dirfd: swapping its path to a
       symlink into storage after alias check must not replace internal files. */
    {
        char outparent[1300], outparent_old[1400], final_out[1500];
        char barrier[1300], ready[1400], go[1500];
        char state_path[1300], stbefore[2048], stafter[2048];
        fmt_path_buf(state_path, sizeof(state_path), "%s/state", absdir);
        CHECK(write_text_file(state_path,
                              "last_report_date=2026-12-22\n") == 0);
        CHECK(read_text_file_test(state_path, stbefore,
                                  sizeof(stbefore)) > 0);
        fmt_path_buf(outparent, sizeof(outparent), "%s/out_parent_race",
                     root);
        CHECK(mkdir(outparent, 0755) == 0);
        fmt_path_buf(outparent_old, sizeof(outparent_old),
                     "%s/out_parent_old", root);
        fmt_path_buf(final_out, sizeof(final_out), "%s/state", outparent);
        fmt_path_buf(barrier, sizeof(barrier), "%s/export_parent_barrier",
                     root);
        CHECK(mkdir(barrier, 0755) == 0);
        fmt_path_buf(ready, sizeof(ready), "%s/ready", barrier);
        fmt_path_buf(go, sizeof(go), "%s/go", barrier);
        saved_env_t sb = save_env_var("MTRTOOL_TEST_EXPORT_PARENT_BARRIER");
        setenv("MTRTOOL_TEST_EXPORT_PARENT_BARRIER", barrier, 1);
        const char *eargv_race[] = {
            MTRTOOL_TEST_BIN, "export", "--config", cfg, "--from", from_s,
            "--to", to_s, "--type", "host", "--out", final_out, NULL};
        pid_t ep = spawn_capture_argv(eargv_race, out, err);
        CHECK(ep > 0);
        double rwait = test_mono_s();
        while (ep > 0 && access(ready, F_OK) != 0 &&
               (test_mono_s() - rwait) < 3.0) {
            usleep(5000);
        }
        CHECK(access(ready, F_OK) == 0);
        CHECK(rename(outparent, outparent_old) == 0);
        CHECK(symlink(absdir, outparent) == 0);
        CHECK(write_text_file(go, "go") == 0);
        if (ep > 0) {
            int ecode = -1, esig = 0;
            CHECK(wait_child_exit(ep, 5000, &ecode, &esig));
            CHECK(ecode == 0 && esig == 0);
        }
        CHECK(read_text_file_test(state_path, stafter, sizeof(stafter)) > 0);
        CHECK(strcmp(stbefore, stafter) == 0);
        char observed[1400], csvhead[4096];
        fmt_path_buf(observed, sizeof(observed), "%s/state", outparent_old);
        CHECK(read_text_file_test(observed, csvhead, sizeof(csvhead)) > 0);
        CHECK(strncmp(csvhead, "epoch,time,cpu_pct", 18) == 0);
        restore_env_var("MTRTOOL_TEST_EXPORT_PARENT_BARRIER", &sb);
    }

    /* Alias checking compares held directory/entry identities via fd/fstatat:
       moving the held output parent directory onto the storage path between
       open and check must still be rejected before any temp/rename write. */
    {
        char e6Stor[1024], e6Abs[400], e6Moved[1024], e6Cfg[1200];
        char e6Parent[1200], e6Out[1400], e6Barrier[1200], e6Ready[1300];
        char e6Go[1300], e6State[1300], e6Err[4096];
        snprintf(e6Stor, sizeof(e6Stor), "%s/export_identity_storage", root);
        abs_from_cwd(e6Stor, e6Abs, sizeof(e6Abs));
        snprintf(e6Moved, sizeof(e6Moved), "%s/export_identity_storage_moved",
                 root);
        fmt_path_buf(e6Cfg, sizeof(e6Cfg), "%s/export_identity.ini", root);
        CHECK(storage_ensure_dirs(e6Abs, cerr, sizeof(cerr)) == STORAGE_OK);
        storage_host_record_t e6hr =
            host_rec_default(now - 100, 12.5, 1000.0, 25.0);
        CHECK(storage_append_host(e6Abs, &e6hr) == STORAGE_OK);
        storage_state_t e6st;
        storage_state_init(&e6st);
        snprintf(e6st.last_report_date, sizeof(e6st.last_report_date),
                 "2026-12-22");
        CHECK(storage_state_save(e6Abs, &e6st) == STORAGE_OK);
        CHECK(write_role_config(e6Cfg, "en", e6Abs, 1, 5, "10:00", 0, 0, "",
                                "", 0, 0.1, 99.0, 1, 60) == 0);
        fmt_path_buf(e6Parent, sizeof(e6Parent), "%s/export_identity_parent",
                     root);
        CHECK(mkdir(e6Parent, 0755) == 0);
        fmt_path_buf(e6Out, sizeof(e6Out), "%s/state", e6Parent);
        fmt_path_buf(e6Barrier, sizeof(e6Barrier), "%s/e6_barrier", root);
        CHECK(mkdir(e6Barrier, 0755) == 0);
        fmt_path_buf(e6Ready, sizeof(e6Ready), "%s/ready", e6Barrier);
        fmt_path_buf(e6Go, sizeof(e6Go), "%s/go", e6Barrier);
        fmt_path_buf(e6State, sizeof(e6State), "%s/state", e6Abs);
        saved_env_t se6 = save_env_var("MTRTOOL_TEST_EXPORT_BEFORE_ALIAS_BARRIER");
        setenv("MTRTOOL_TEST_EXPORT_BEFORE_ALIAS_BARRIER", e6Barrier, 1);
        const char *eargv_e6[] = {
            MTRTOOL_TEST_BIN, "export", "--config", e6Cfg, "--from", from_s,
            "--to", to_s, "--type", "host", "--out", e6Out, NULL};
        pid_t e6pid = spawn_capture_argv(eargv_e6, out, err);
        CHECK(e6pid > 0);
        double e6wait = test_mono_s();
        while (e6pid > 0 && access(e6Ready, F_OK) != 0 &&
               (test_mono_s() - e6wait) < 3.0) {
            usleep(5000);
        }
        CHECK(access(e6Ready, F_OK) == 0);
        CHECK(rename(e6Abs, e6Moved) == 0);
        CHECK(rename(e6Parent, e6Abs) == 0);
        CHECK(write_text_file(e6Go, "go") == 0);
        if (e6pid > 0) {
            int e6code = -1, e6sig = 0;
            CHECK(wait_child_exit(e6pid, 5000, &e6code, &e6sig));
            CHECK(e6code == 1 && e6sig == 0);
        }
        CHECK(read_text_file_test(err, e6Err, sizeof(e6Err)) > 0);
        CHECK(strstr(e6Err, "history storage") != NULL);
        /* No destination file was created in the moved parent dir. */
        CHECK(file_exists_test(e6State) == 0);
        char e6OrigState[1300];
        fmt_path_buf(e6OrigState, sizeof(e6OrigState), "%s/state", e6Moved);
        CHECK(file_exists_test(e6OrigState) == 1);
        restore_env_var("MTRTOOL_TEST_EXPORT_BEFORE_ALIAS_BARRIER", &se6);
    }

    /* Comma-decimal locale: machine-readable JSONL/CSV keep '.' decimals. */
    char locale_src[1024], locpath[600];
    snprintf(locale_src, sizeof(locale_src), "%s/locales", root);
    CHECK(mkdir(locale_src, 0755) == 0);
    int have_locale = generate_comma_locale(locale_src, locpath,
                                            sizeof(locpath));
    if (have_locale) {
        saved_env_t slc = save_env_var("LC_ALL");
        saved_env_t snum = save_env_var("LC_NUMERIC");
        saved_env_t sloc = save_env_var("LOCPATH");
        setenv("LOCPATH", locpath, 1);
        setenv("LC_ALL", "de_DE.UTF-8", 1);
        setenv("LC_NUMERIC", "de_DE.UTF-8", 1);
        char lcsv[1200];
        snprintf(lcsv, sizeof(lcsv), "%s/locale.csv", root);
        const char *e_loc[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg,
                               "--from", from_s, "--to", to_s, "--type",
                               "host", "--out", lcsv, NULL};
        code = run_export_cli(e_loc, out, err, errbuf, sizeof(errbuf));
        CHECK(code == 0);
        CHECK(read_text_file_test(lcsv, csvbuf, sizeof(csvbuf)) > 0);
        CHECK(strstr(csvbuf, "12.5") != NULL);
        CHECK(strstr(csvbuf, "12,5") == NULL);
        /* JSONL formatting with comma numeric locale active in-process. */
        if (setlocale(LC_NUMERIC, "de_DE.UTF-8") != NULL) {
            char sanity[32];
            snprintf(sanity, sizeof(sanity), "%.1f", 1.5);
            if (strchr(sanity, ',') != NULL) {
                char cbuf[64];
                util_format_double_c(cbuf, sizeof(cbuf), "%.1f", 1.5);
                CHECK(strcmp(cbuf, "1.5") == 0);
                storage_event_extra_t lex;
                memset(&lex, 0, sizeof(lex));
                lex.has_value = 1;
                lex.value = 1.5;
                lex.has_duration = 1;
                lex.duration_seconds = 2.25;
                lex.has_gap_seconds = 1;
                lex.gap_seconds = 3.5;
                int64_t evt = now;
                CHECK(storage_event_append(absdir, evt, "sampling_gap",
                                           "warn", "locale", &lex) ==
                      STORAGE_OK);
                char evp[1200], evb[4096];
                fmt_path_buf(evp, sizeof(evp),
                             "%s/events/events-20261222.log", absdir);
                CHECK(read_text_file_test(evp, evb, sizeof(evb)) > 0);
                CHECK(strstr(evb, "\"value\":1.5") != NULL);
                CHECK(strstr(evb, "\"value\":1,5") == NULL);
                CHECK(strstr(evb, "\"duration_seconds\":2.250") != NULL);
                CHECK(strstr(evb, "\"gap_seconds\":3.500") != NULL);
                char *copy = strdup(evb);
                CHECK(copy != NULL);
                if (copy) {
                    char *savep = NULL;
                    for (char *line = strtok_r(copy, "\n", &savep);
                         line != NULL;
                         line = strtok_r(NULL, "\n", &savep)) {
                        CHECK(json_is_valid(line));
                    }
                    free(copy);
                }
            }
            setlocale(LC_NUMERIC, "C");
        }
        restore_env_var("LC_ALL", &slc);
        restore_env_var("LC_NUMERIC", &snum);
        restore_env_var("LOCPATH", &sloc);
    } else {
        /* No localedef data available: still assert C-locale formatting. */
        char cbuf[64];
        util_format_double_c(cbuf, sizeof(cbuf), "%.1f", 1.5);
        CHECK(strcmp(cbuf, "1.5") == 0);
    }

    write_fake_env_restore_all(saved);
    remove_tree(root);
}

static void test_config_v04(void) {
    i18n_set_lang(I18N_LANG_EN);
    saved_env_t saved[FAKE_ENV_COUNT];
    save_fake_env_all(saved);
    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    unsetenv("MTRTOOL_STORAGE_DIR");
    unsetenv("MTRTOOL_TEST_NOW_EPOCH");
    config_set_warnings_enabled(0);
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) {
        write_fake_env_restore_all(saved);
        return;
    }
    config_t cfg;
    char err[512];
    const char *valid =
        "[storage]\n"
        "enabled = false\n"
        "dir = /var/tmp/mtrtool-test-dir\n"
        "raw_interval_seconds = 2\n"
        "raw_retention_days = 3\n"
        "event_retention_days = 4\n"
        "report_retention_days = 5\n\n"
        "[report]\n"
        "enabled = false\n"
        "daily_time = 23:59\n\n"
        "[ui]\n"
        "default_range = 7d\n";
    CHECK(load_text_config(root, "valid.ini", valid, &cfg, err, sizeof(err)) ==
          0);
    CHECK(cfg.storage_enabled == 0);
    CHECK(strcmp(cfg.storage_dir, "/var/tmp/mtrtool-test-dir") == 0);
    CHECK(cfg.raw_interval_seconds == 2);
    CHECK(cfg.raw_retention_days == 3);
    CHECK(cfg.event_retention_days == 4);
    CHECK(cfg.report_retention_days == 5);
    CHECK(cfg.report_enabled == 0);
    CHECK(strcmp(cfg.report_daily_time, "23:59") == 0);
    CHECK(cfg.ui_default_range == CONFIG_RANGE_7D);
    config_free(&cfg);

    /* Boundary values accepted. */
    const char *minmax =
        "[storage]\n"
        "raw_interval_seconds = 1\n"
        "raw_retention_days = 1\n"
        "event_retention_days = 1\n"
        "report_retention_days = 1\n"
        "[report]\n"
        "daily_time = 00:00\n"
        "[ui]\n"
        "default_range = 1h\n";
    CHECK(load_text_config(root, "min.ini", minmax, &cfg, err, sizeof(err)) ==
          0);
    CHECK(cfg.raw_interval_seconds == 1 && cfg.raw_retention_days == 1);
    CHECK(strcmp(cfg.report_daily_time, "00:00") == 0);
    CHECK(cfg.ui_default_range == CONFIG_RANGE_1H);
    config_free(&cfg);
    const char *maxmax =
        "[storage]\n"
        "raw_interval_seconds = 300\n"
        "raw_retention_days = 3650\n"
        "event_retention_days = 3650\n"
        "report_retention_days = 3650\n"
        "[report]\n"
        "daily_time = 23:59\n"
        "[ui]\n"
        "default_range = 24h\n";
    CHECK(load_text_config(root, "max.ini", maxmax, &cfg, err, sizeof(err)) ==
          0);
    CHECK(cfg.raw_interval_seconds == 300 &&
          cfg.raw_retention_days == 3650 &&
          cfg.event_retention_days == 3650 &&
          cfg.report_retention_days == 3650);
    CHECK(cfg.ui_default_range == CONFIG_RANGE_24H);
    config_free(&cfg);

    /* Range / format validation errors carry line numbers. */
    struct {
        const char *name;
        const char *content;
        const char *needle;
        int line;
    } bad[] = {
        {"bad_dir1.ini", "[storage]\ndir = relative/path\n", "storage.dir", 2},
        {"bad_dir2.ini", "[storage]\ndir =\n", "storage.dir", 2},
        {"bad_int0.ini", "[storage]\nraw_interval_seconds = 0\n",
         "raw_interval_seconds", 2},
        {"bad_int301.ini", "[storage]\nraw_interval_seconds = 301\n",
         "raw_interval_seconds", 2},
        {"bad_raw0.ini", "[storage]\nraw_retention_days = 0\n",
         "raw_retention_days", 2},
        {"bad_raw3651.ini", "[storage]\nraw_retention_days = 3651\n",
         "raw_retention_days", 2},
        {"bad_ev0.ini", "[storage]\nevent_retention_days = 0\n",
         "event_retention_days", 2},
        {"bad_ev3651.ini", "[storage]\nevent_retention_days = 3651\n",
         "event_retention_days", 2},
        {"bad_rep0.ini", "[storage]\nreport_retention_days = 0\n",
         "report_retention_days", 2},
        {"bad_rep3651.ini", "[storage]\nreport_retention_days = 3651\n",
         "report_retention_days", 2},
        {"bad_time2400.ini", "[report]\ndaily_time = 24:00\n", "daily_time", 2},
        {"bad_time9.ini", "[report]\ndaily_time = 9:00\n", "daily_time", 2},
        {"bad_time60.ini", "[report]\ndaily_time = 10:60\n", "daily_time", 2},
        {"bad_timex.ini", "[report]\ndaily_time = 10:00x\n", "daily_time", 2},
        {"bad_range.ini", "[ui]\ndefault_range = 2h\n", "default_range", 2}
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        err[0] = '\0';
        int rc = load_text_config(root, bad[i].name, bad[i].content, &cfg, err,
                                  sizeof(err));
        CHECK(rc == -1);
        CHECK(error_has_line(err, bad[i].line));
        CHECK(strstr(err, bad[i].needle) != NULL);
        config_free(&cfg);
    }
    /* New validation details are localized (zh) while keeping path:line. */
    i18n_set_lang(I18N_LANG_ZH);
    err[0] = '\0';
    CHECK(load_text_config(root, "zh_bad_dir.ini",
                           "[storage]\ndir = relative/path\n", &cfg, err,
                           sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));
    CHECK(strstr(err, "storage.dir") != NULL);
    CHECK(strstr(err, "\xE7\xBB\x9D\xE5\xAF\xB9\xE8\xB7\xAF\xE5\xBE\x84") !=
          NULL); /* 绝对路径 */
    config_free(&cfg);
    err[0] = '\0';
    CHECK(load_text_config(root, "zh_bad_time.ini",
                           "[report]\ndaily_time = 24:00\n", &cfg, err,
                           sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));
    CHECK(strstr(err, "daily_time") != NULL);
    CHECK(strstr(err, "HH:MM") != NULL);
    config_free(&cfg);
    err[0] = '\0';
    CHECK(load_text_config(root, "zh_bad_int.ini",
                           "[storage]\nraw_interval_seconds = 0\n", &cfg, err,
                           sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));
    CHECK(strstr(err, "\xE4\xB9\x8B\xE9\x97\xB4\xE7\x9A\x84\xE6\x95\xB4"
                      "\xE6\x95\xB0") != NULL); /* 之间的整数 */
    config_free(&cfg);
    err[0] = '\0';
    CHECK(load_text_config(root, "zh_bad_storage_bool.ini",
                           "[storage]\nenabled = maybe\n", &cfg, err,
                           sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));
    CHECK(strstr(err, "storage") != NULL);
    CHECK(strstr(err, "enabled") != NULL);
    CHECK(strstr(err, "maybe") != NULL);
    CHECK(strstr(err, "\xE5\xBF\x85\xE9\xA1\xBB\xE4\xB8\xBA") != NULL);
    CHECK(strstr(err, "true") != NULL && strstr(err, "false") != NULL);
    config_free(&cfg);
    err[0] = '\0';
    CHECK(load_text_config(root, "zh_bad_report_bool.ini",
                           "[report]\nenabled = nope\n", &cfg, err,
                           sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));
    CHECK(strstr(err, "enabled") != NULL && strstr(err, "nope") != NULL);
    CHECK(strstr(err, "\xE5\xBF\x85\xE9\xA1\xBB\xE4\xB8\xBA") != NULL);
    config_free(&cfg);
    i18n_set_lang(I18N_LANG_EN);
    err[0] = '\0';
    CHECK(load_text_config(root, "en_bad_storage_bool.ini",
                           "[storage]\nenabled = maybe\n", &cfg, err,
                           sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));
    CHECK(strstr(err, "must be true or false") != NULL);
    config_free(&cfg);
    err[0] = '\0';
    CHECK(load_text_config(root, "en_bad_report_bool.ini",
                           "[report]\nenabled = nope\n", &cfg, err,
                           sizeof(err)) == -1);
    CHECK(error_has_line(err, 2));
    CHECK(strstr(err, "must be true or false") != NULL);
    config_free(&cfg);

    /* Helper functions. */
    int hh = -1, mm = -1;
    CHECK(config_parse_hhmm("00:00", &hh, &mm) == 0 && hh == 0 && mm == 0);
    CHECK(config_parse_hhmm("23:59", &hh, &mm) == 0 && hh == 23 && mm == 59);
    CHECK(config_parse_hhmm("10:00", &hh, &mm) == 0 && hh == 10 && mm == 0);
    CHECK(config_parse_hhmm("24:00", &hh, &mm) == -1);
    CHECK(config_parse_hhmm("10:60", &hh, &mm) == -1);
    CHECK(config_parse_hhmm("9:00", &hh, &mm) == -1);
    CHECK(config_parse_hhmm("10:00:00", &hh, &mm) == -1);
    CHECK(config_parse_hhmm(NULL, &hh, &mm) == -1);
    CHECK(strcmp(config_range_name(CONFIG_RANGE_1H), "1h") == 0);
    CHECK(strcmp(config_range_name(CONFIG_RANGE_24H), "24h") == 0);
    CHECK(strcmp(config_range_name(CONFIG_RANGE_7D), "7d") == 0);
    CHECK(config_range_name(CONFIG_RANGE_COUNT) == NULL);
    config_range_t r = CONFIG_RANGE_1H;
    CHECK(config_range_from_string("24h", &r) == 0 && r == CONFIG_RANGE_24H);
    CHECK(config_range_from_string("7d", &r) == 0 && r == CONFIG_RANGE_7D);
    CHECK(config_range_from_string("1h", &r) == 0 && r == CONFIG_RANGE_1H);
    CHECK(config_range_from_string("30m", &r) == -1);
    CHECK(config_range_seconds(CONFIG_RANGE_1H) == 3600);
    CHECK(config_range_seconds(CONFIG_RANGE_24H) == 86400);
    CHECK(config_range_seconds(CONFIG_RANGE_7D) == 604800);

    /* MTRTOOL_STORAGE_DIR override and validation. */
    setenv("MTRTOOL_STORAGE_DIR", "/var/tmp/env-dir", 1);
    CHECK(load_text_config(root, "envok.ini", valid, &cfg, err, sizeof(err)) ==
          0);
    CHECK(strcmp(cfg.storage_dir, "/var/tmp/env-dir") == 0);
    config_free(&cfg);
    setenv("MTRTOOL_STORAGE_DIR", "", 1);
    CHECK(load_text_config(root, "envempty.ini", valid, &cfg, err,
                           sizeof(err)) == 0);
    CHECK(strcmp(cfg.storage_dir, "/var/tmp/mtrtool-test-dir") == 0);
    config_free(&cfg);
    setenv("MTRTOOL_STORAGE_DIR", "relative-dir", 1);
    err[0] = '\0';
    CHECK(load_text_config(root, "envbad.ini", valid, &cfg, err,
                           sizeof(err)) == -1);
    CHECK(strstr(err, "MTRTOOL_STORAGE_DIR") != NULL);
    CHECK(strstr(err, "absolute") != NULL);
    config_free(&cfg);
    char longenv[700];
    longenv[0] = '/';
    memset(longenv + 1, 'a', sizeof(longenv) - 2);
    longenv[sizeof(longenv) - 1] = '\0';
    setenv("MTRTOOL_STORAGE_DIR", longenv, 1);
    err[0] = '\0';
    CHECK(config_load(fixture_path("full.ini"), &cfg, err, sizeof(err)) == -1);
    CHECK(strstr(err, "MTRTOOL_STORAGE_DIR") != NULL);
    CHECK(strstr(err, "too long") != NULL);
    config_free(&cfg);
    unsetenv("MTRTOOL_STORAGE_DIR");
    config_set_defaults(&cfg);
    CHECK(strcmp(cfg.storage_dir, "/var/lib/mtrtool") == 0);
    setenv("MTRTOOL_STORAGE_DIR", "/var/tmp/apply-env", 1);
    CHECK(config_apply_env_overrides(&cfg, err, sizeof(err)) == 0);
    CHECK(strcmp(cfg.storage_dir, "/var/tmp/apply-env") == 0);
    setenv("MTRTOOL_STORAGE_DIR", "rel", 1);
    CHECK(config_apply_env_overrides(&cfg, err, sizeof(err)) == -1);
    CHECK(strcmp(cfg.storage_dir, "/var/tmp/apply-env") == 0);
    unsetenv("MTRTOOL_STORAGE_DIR");
    config_free(&cfg);

    /* Default-config fallback path honors MTRTOOL_STORAGE_DIR. */
    saved_env_t saved_home = save_env_var("HOME");
    char home[1024], out[1200], errp[1200], csv[1200];
    snprintf(home, sizeof(home), "%s/home", root);
    CHECK(mkdir(home, 0755) == 0);
    snprintf(out, sizeof(out), "%s/out.txt", root);
    snprintf(errp, sizeof(errp), "%s/err.txt", root);
    snprintf(csv, sizeof(csv), "%s/fallback.csv", root);
    setenv("HOME", home, 1);
    char sdir[1024];
    snprintf(sdir, sizeof(sdir), "%s/fallback_storage", root);
    char cwd[1024];
    CHECK(getcwd(cwd, sizeof(cwd)) != NULL);
    char abs_sdir[400];
    fmt_path_buf(abs_sdir, sizeof(abs_sdir), "%s/%s", cwd, sdir);
    CHECK(storage_ensure_dirs(abs_sdir, err, sizeof(err)) == STORAGE_OK);
    int64_t now = local_epoch(2026, 12, 22, 12, 0, 0);
    storage_host_record_t rec =
        host_rec_default(now - 60, 42.25, 1000.0, 25.0);
    CHECK(storage_append_host(abs_sdir, &rec) == STORAGE_OK);
    char nowstr[32];
    snprintf(nowstr, sizeof(nowstr), "%lld", (long long)now);
    setenv("MTRTOOL_TEST_NOW_EPOCH", nowstr, 1);
    setenv("MTRTOOL_STORAGE_DIR", abs_sdir, 1);
    const char *fb_argv[] = {MTRTOOL_TEST_BIN, "export", "--range", "1h",
                             "--type", "host", "--out", csv, NULL};
    int code = -1, sig = 0;
    CHECK(run_mtrtool_capture_helper(fb_argv, 5000, out, errp, &code, &sig));
    CHECK(code == 0 && sig == 0);
    char csvbuf[4096];
    CHECK(read_text_file_test(csv, csvbuf, sizeof(csvbuf)) > 0);
    CHECK(strstr(csvbuf, "42.25") != NULL);
    CHECK(count_file_lines(csv) == 2);
    setenv("MTRTOOL_STORAGE_DIR", "relative-env", 1);
    const char *fb_bad[] = {MTRTOOL_TEST_BIN, "report", "--lang", "en", NULL};
    CHECK(run_mtrtool_capture_helper(fb_bad, 5000, out, errp, &code, &sig));
    CHECK(code == 1 && sig == 0);
    char errbuf2[4096];
    CHECK(read_text_file_test(errp, errbuf2, sizeof(errbuf2)) > 0);
    CHECK(strstr(errbuf2, "failed to load config") != NULL);
    CHECK(strstr(errbuf2, "MTRTOOL_STORAGE_DIR") != NULL);
    /* CLI --lang zh/en localizes the new validation details with path:line. */
    char badcli[1200], badtime[1200];
    fmt_path_buf(badcli, sizeof(badcli), "%s/badcli.ini", root);
    fmt_path_buf(badtime, sizeof(badtime), "%s/badtime.ini", root);
    CHECK(write_text_file(badcli, "[storage]\ndir = relative/path\n") == 0);
    CHECK(write_text_file(badtime, "[report]\ndaily_time = 24:00\n") == 0);
    const char *cli_zh[] = {MTRTOOL_TEST_BIN, "export", "--config", badcli,
                            "--lang", "zh", "--range", "1h", "--type",
                            "host", "--out", csv, NULL};
    CHECK(run_mtrtool_capture_helper(cli_zh, 5000, out, errp, &code, &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(errp, errbuf2, sizeof(errbuf2)) > 0);
    CHECK(strstr(errbuf2, "配置加载失败") != NULL);
    CHECK(strstr(errbuf2, "storage.dir") != NULL);
    CHECK(strstr(errbuf2, ":2:") != NULL);
    CHECK(strstr(errbuf2, "\xE7\xBB\x9D\xE5\xAF\xB9\xE8\xB7\xAF\xE5\xBE\x84") !=
          NULL);
    const char *cli_en[] = {MTRTOOL_TEST_BIN, "export", "--config", badcli,
                            "--lang", "en", "--range", "1h", "--type",
                            "host", "--out", csv, NULL};
    CHECK(run_mtrtool_capture_helper(cli_en, 5000, out, errp, &code, &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(errp, errbuf2, sizeof(errbuf2)) > 0);
    CHECK(strstr(errbuf2, "failed to load config") != NULL);
    CHECK(strstr(errbuf2, "storage.dir") != NULL);
    CHECK(strstr(errbuf2, "absolute path") != NULL);
    CHECK(strstr(errbuf2, ":2:") != NULL);
    const char *cli_time_zh[] = {MTRTOOL_TEST_BIN, "export", "--config", badtime,
                                 "--lang", "zh", "--range", "1h", "--type",
                                 "host", "--out", csv, NULL};
    CHECK(run_mtrtool_capture_helper(cli_time_zh, 5000, out, errp, &code,
                                     &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(errp, errbuf2, sizeof(errbuf2)) > 0);
    CHECK(strstr(errbuf2, "daily_time") != NULL);
    CHECK(strstr(errbuf2, "HH:MM") != NULL);
    CHECK(strstr(errbuf2, "24:00") != NULL);
    CHECK(strstr(errbuf2, ":2:") != NULL);
    restore_env_var("HOME", &saved_home);
    write_fake_env_restore_all(saved);
    remove_tree(root);
}

/* ---------------- v0.4a report generation tests ---------------- */

static void fmt_path_buf(char *out, size_t outsz, const char *fmt, ...) {
    if (!out || outsz == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out, outsz, fmt, ap);
    va_end(ap);
}

static void abs_from_cwd(const char *path, char *out, size_t outsz) {
    if (!path || !out || outsz == 0) return;
    if (path[0] == '/') {
        fmt_path_buf(out, outsz, "%s", path);
        return;
    }
    char cwd[1024];
    if (getcwd(cwd, sizeof(cwd)) != NULL) {
        fmt_path_buf(out, outsz, "%s/%s", cwd, path);
    } else {
        fmt_path_buf(out, outsz, "%s", path);
    }
}

static void seed_host_day(const char *storage_dir, int64_t now,
                          int raw_interval) {
    int n = 86400 / raw_interval + 1;
    for (int i = 0; i < n; i++) {
        int64_t e = now - (int64_t)(n - 1 - i) * raw_interval;
        storage_host_record_t r = host_rec_default(e, 20.0, 1000.0, 25.0);
        CHECK(storage_append_host(storage_dir, &r) == STORAGE_OK);
    }
}

static int count_dir_entries(const char *dirpath) {
    DIR *d = opendir(dirpath);
    if (!d) return -1;
    int n = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 ||
            strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        n++;
    }
    closedir(d);
    return n;
}

static int noop_event_line_cb(const char *line, void *user) {
    (void)line;
    (void)user;
    return 0;
}

static void test_report_generation(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dir[1024], absdir[400];
    snprintf(dir, sizeof(dir), "%s/storage", root);
    abs_from_cwd(dir, absdir, sizeof(absdir));
    char err[512];
    CHECK(storage_ensure_dirs(absdir, err, sizeof(err)) == STORAGE_OK);
    config_t cfg;
    config_set_defaults(&cfg);
    snprintf(cfg.storage_dir, sizeof(cfg.storage_dir), "%s", absdir);
    cfg.raw_interval_seconds = 300;
    cfg.disk_usage_seconds = 300;
    snprintf(cfg.language, sizeof(cfg.language), "en");
    int64_t now = local_epoch(2026, 12, 22, 10, 0, 0);
    int64_t start = now - 86400;
    for (int i = 0; i < 289; i++) {
        int64_t e = start + (int64_t)i * 300;
        storage_host_record_t r =
            host_rec_default(e, i == 0 ? 90.0 : 20.0,
                             i == 10 ? 2000.0 : 1000.0,
                             i == 10 ? 80.0 : 40.0);
        r.net_public_tx_mbps = i == 20 ? 50.0 : 5.0;
        r.disk_read_kbps = i == 30 ? 100.0 : 10.0;
        r.disk_write_kbps = i == 40 ? 200.0 : 20.0;
        r.io_await_ms = i == 50 ? 25.5 : 1.5;
        r.io_busy_pct = i == 60 ? 95.0 : 10.0;
        r.load1 = i == 288 ? 2.5 : 1.0;
        r.load5 = 0.5;
        r.load15 = 0.25;
        CHECK(storage_append_host(absdir, &r) == STORAGE_OK);
    }
    /* Record before the 24h window must be ignored. */
    storage_host_record_t before =
        host_rec_default(start - 5, 99.0, 9999.0, 99.0);
    CHECK(storage_append_host(absdir, &before) == STORAGE_OK);

    const double gb = 1024.0 * 1024.0 * 1024.0;
    const char *mk1 = "/";
    const char *mk2 = "/mnt/data2";
    char mh1[STORAGE_HASH_HEX_SIZE], mh2[STORAGE_HASH_HEX_SIZE];
    storage_hash_hex(mk1, mh1);
    storage_hash_hex(mk2, mh2);
    storage_mount_meta_t mm[2];
    memset(mm, 0, sizeof(mm));
    snprintf(mm[0].hash, sizeof(mm[0].hash), "%s", mh1);
    snprintf(mm[0].key, sizeof(mm[0].key), "%s", mk1);
    snprintf(mm[0].mount, sizeof(mm[0].mount), "%s", mk1);
    snprintf(mm[0].device, sizeof(mm[0].device), "/dev/vda2");
    snprintf(mm[0].fstype, sizeof(mm[0].fstype), "ext4");
    snprintf(mm[1].hash, sizeof(mm[1].hash), "%s", mh2);
    snprintf(mm[1].key, sizeof(mm[1].key), "%s", mk2);
    snprintf(mm[1].mount, sizeof(mm[1].mount), "%s", mk2);
    snprintf(mm[1].device, sizeof(mm[1].device), "/dev/vdb1");
    snprintf(mm[1].fstype, sizeof(mm[1].fstype), "xfs");
    CHECK(storage_meta_upsert_mounts(absdir, mm, 2) == STORAGE_OK);
    storage_mount_record_t mr;
    memset(&mr, 0, sizeof(mr));
    /* Full-cadence coverage for /. (disk_usage_seconds=300) across both the
       previous and current 24 h windows. */
    mr.total_bytes = 100.0 * gb;
    mr.avail_bytes = 40.0 * gb;
    mr.use_pct = 60.0;
    mr.flags = 0;
    for (int i = 0; i < 288; i++) {
        mr.epoch = start - 86400 + (int64_t)i * 300;
        mr.used_bytes = 60.0 * gb;
        CHECK(storage_append_mount(absdir, mh1, &mr) == STORAGE_OK);
    }
    mr.avail_bytes = 45.0 * gb;
    mr.use_pct = 55.0;
    for (int i = 0; i < 288; i++) {
        mr.epoch = start + (int64_t)i * 300;
        mr.used_bytes = 55.0 * gb;
        CHECK(storage_append_mount(absdir, mh1, &mr) == STORAGE_OK);
    }
    mr.epoch = start - 86400;
    mr.used_bytes = 60.0 * gb;
    mr.total_bytes = 100.0 * gb;
    mr.avail_bytes = 40.0 * gb;
    mr.use_pct = 60.0;
    CHECK(storage_append_mount(absdir, mh1, &mr) == STORAGE_OK);
    mr.epoch = start - 100;
    CHECK(storage_append_mount(absdir, mh1, &mr) == STORAGE_OK);
    mr.epoch = start + 10;
    mr.used_bytes = 55.0 * gb;
    mr.avail_bytes = 45.0 * gb;
    mr.use_pct = 55.0;
    CHECK(storage_append_mount(absdir, mh1, &mr) == STORAGE_OK);
    mr.epoch = start + 20000;
    mr.used_bytes = 70.0 * gb;
    mr.avail_bytes = 30.0 * gb;
    mr.use_pct = 70.0;
    CHECK(storage_append_mount(absdir, mh1, &mr) == STORAGE_OK);
    mr.epoch = now - 10;
    mr.used_bytes = 50.0 * gb;
    mr.avail_bytes = 50.0 * gb;
    mr.use_pct = 50.0;
    CHECK(storage_append_mount(absdir, mh1, &mr) == STORAGE_OK);
    mr.epoch = start + 100;
    mr.used_bytes = 30.0 * gb;
    mr.total_bytes = 100.0 * gb;
    mr.avail_bytes = 70.0 * gb;
    mr.use_pct = 30.0;
    CHECK(storage_append_mount(absdir, mh2, &mr) == STORAGE_OK);
    mr.epoch = now - 100;
    mr.used_bytes = NAN;
    mr.total_bytes = NAN;
    mr.avail_bytes = NAN;
    mr.use_pct = NAN;
    mr.flags = STORAGE_MOUNT_FLAG_STALE;
    CHECK(storage_append_mount(absdir, mh2, &mr) == STORAGE_OK);

    /* Third mount: only one sample in the previous 24h window -> comparison
       must be reported as unavailable, not computed from one sample. */
    const char *mk3 = "/mnt/one";
    char mh3[STORAGE_HASH_HEX_SIZE];
    storage_hash_hex(mk3, mh3);
    storage_mount_meta_t mm3;
    memset(&mm3, 0, sizeof(mm3));
    snprintf(mm3.hash, sizeof(mm3.hash), "%s", mh3);
    snprintf(mm3.key, sizeof(mm3.key), "%s", mk3);
    snprintf(mm3.mount, sizeof(mm3.mount), "%s", mk3);
    snprintf(mm3.device, sizeof(mm3.device), "/dev/vdc1");
    snprintf(mm3.fstype, sizeof(mm3.fstype), "ext4");
    CHECK(storage_meta_upsert_mounts(absdir, &mm3, 1) == STORAGE_OK);
    mr.epoch = start - 1000; /* single prev sample, insufficient coverage */
    mr.used_bytes = 20.0 * gb;
    mr.total_bytes = 100.0 * gb;
    mr.avail_bytes = 80.0 * gb;
    mr.use_pct = 20.0;
    mr.flags = 0;
    CHECK(storage_append_mount(absdir, mh3, &mr) == STORAGE_OK);
    mr.epoch = start + 10;
    mr.used_bytes = 30.0 * gb;
    mr.avail_bytes = 70.0 * gb;
    mr.use_pct = 30.0;
    CHECK(storage_append_mount(absdir, mh3, &mr) == STORAGE_OK);
    mr.epoch = now - 10;
    mr.used_bytes = 35.0 * gb;
    mr.avail_bytes = 65.0 * gb;
    mr.use_pct = 35.0;
    CHECK(storage_append_mount(absdir, mh3, &mr) == STORAGE_OK);

    /* Six services; top 5 by memory peak must be svc-a..svc-e. */
    const double mb = 1024.0 * 1024.0;
    const double mem_mb[6] = {500.0, 400.0, 300.0, 200.0, 100.0, 50.0};
    const char *svc_letters[6] = {"a", "b", "c", "d", "e", "f"};
    for (int i = 0; i < 6; i++) {
        char path[128], name[64], hash[STORAGE_HASH_HEX_SIZE];
        snprintf(path, sizeof(path), "system.slice/svc-%s.service",
                 svc_letters[i]);
        snprintf(name, sizeof(name), "svc-%s.service", svc_letters[i]);
        storage_hash_hex(path, hash);
        storage_service_meta_t sm;
        memset(&sm, 0, sizeof(sm));
        snprintf(sm.hash, sizeof(sm.hash), "%s", hash);
        snprintf(sm.path, sizeof(sm.path), "%s", path);
        snprintf(sm.name, sizeof(sm.name), "%s", name);
        CHECK(storage_meta_upsert_services(absdir, &sm, 1) == STORAGE_OK);
        storage_service_record_t sr;
        memset(&sr, 0, sizeof(sr));
        sr.epoch = start + 10;
        sr.tasks = 2;
        sr.cpu_pct = i == 0 ? 1.5 : 0.5;
        sr.memory_bytes = mem_mb[i] * mb;
        sr.input_bps = 100.0;
        sr.output_bps = 200.0;
        CHECK(storage_append_service(absdir, hash, &sr) == STORAGE_OK);
        sr.epoch = start + 100;
        sr.cpu_pct = i == 0 ? 2.5 : 1.0;
        sr.memory_bytes = mem_mb[i] * mb * 0.5;
        CHECK(storage_append_service(absdir, hash, &sr) == STORAGE_OK);
    }

    /* Events inside and outside the window. */
    const char *evtypes[] = {"alert_triggered", "alert_triggered",
                             "alert_escalated", "alert_recovered",
                             "alert_send_failed"};
    for (size_t i = 0; i < sizeof(evtypes) / sizeof(evtypes[0]); i++) {
        CHECK(storage_event_append(absdir, now - 1000 + (int64_t)i, evtypes[i],
                                   "info", "x", NULL) == STORAGE_OK);
    }
    storage_event_extra_t gx;
    memset(&gx, 0, sizeof(gx));
    gx.has_gap_seconds = 1;
    gx.gap_seconds = 12.0;
    CHECK(storage_event_append(absdir, now - 500, "sampling_gap", "warn",
                               "gap", &gx) == STORAGE_OK);
    CHECK(storage_event_append(absdir, now - 400, "sampling_gap", "warn",
                               "gap", &gx) == STORAGE_OK);
    CHECK(storage_event_append(absdir, start - 10, "alert_triggered", "warn",
                               "old", NULL) == STORAGE_OK);

    char *text = NULL;
    report_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    int rc = report_generate(&cfg, I18N_LANG_EN, now, 86400, &text, &meta);
    CHECK(rc == STORAGE_OK);
    CHECK(text != NULL);
    CHECK(meta.has_data == 1 && meta.data_less_than_window == 0);
    CHECK(meta.host_records == 289 && meta.expected_records == 289);
    CHECK(meta.first_epoch == start && meta.last_epoch == now);
    CHECK(meta.mount_count == 3 && meta.service_count == 6);
    CHECK(meta.alert_triggered == 2 && meta.alert_escalated == 1 &&
          meta.alert_recovered == 1 && meta.alert_send_failed == 1);
    CHECK(meta.sampling_gaps == 2);
    CHECK(fabs(meta.avg_cpu_pct - 20.2422) < 0.01);
    CHECK(near(meta.peak_cpu_pct, 90.0));
    CHECK(fabs(meta.avg_mem_used_mb - 1003.4602) < 0.01);
    CHECK(near(meta.peak_mem_used_mb, 2000.0));
    if (text) {
        CHECK(strstr(text, "mtrtool Daily Health Report") != NULL);
        CHECK(strstr(text, "Host: ") != NULL);
        CHECK(strstr(text, "Window: ") != NULL);
        CHECK(strstr(text, "CPU: avg 20.24% / peak 90.00%") != NULL);
        CHECK(strstr(text,
                     "Memory: avg 1003.5 MB (40.14%) / peak 2000.0 MB "
                     "(80.00%)") != NULL);
        CHECK(strstr(text, "Swap: avg 100.0 MB (10.00%) / peak 100.0 MB "
                           "(10.00%)") != NULL);
        CHECK(strstr(text, "Load: 1m 2.50 (peak 2.50) | 5m 0.50 (peak 0.50) "
                           "| 15m 0.25 (peak 0.25)") != NULL);
        CHECK(strstr(text, "/: current 50.0% (50.0 GB/100.0 GB), 24h peak "
                           "70.0%, vs previous day +10.0 pp") != NULL);
        CHECK(strstr(text, "/mnt/data2: current --") != NULL);
        CHECK(strstr(text, "[stale]") != NULL);
        CHECK(strstr(text, "24h peak 30.0%, vs previous day no comparison") !=
              NULL);
        char *m3line = strstr(text, "/mnt/one:");
        CHECK(m3line != NULL);
        if (m3line) {
            char *nl = strchr(m3line, '\n');
            size_t len = nl ? (size_t)(nl - m3line) : strlen(m3line);
            char linebuf[512];
            if (len >= sizeof(linebuf)) len = sizeof(linebuf) - 1;
            memcpy(linebuf, m3line, len);
            linebuf[len] = '\0';
            CHECK(strstr(linebuf, "current 35.0%") != NULL);
            CHECK(strstr(linebuf, "24h peak 35.0%") != NULL);
            CHECK(strstr(linebuf, "no comparison") != NULL);
        }
        CHECK(strstr(text, "read: avg 10.3 KB/s / peak 100.0 KB/s") != NULL);
        CHECK(strstr(text, "write: avg 20.6 KB/s / peak 200.0 KB/s") != NULL);
        CHECK(strstr(text, "await peak 25.50 ms | busy peak 95.0%") != NULL);
        CHECK(strstr(text, "public TX: avg 5.16 Mbps / peak 50.00 Mbps") !=
              NULL);
        CHECK(strstr(text, "internal TX: avg 1.00 Mbps / peak 1.00 Mbps") !=
              NULL);
        CHECK(strstr(text,
                     "  1. svc-a.service: mem peak 500.0 MB, CPU peak 2.50%") !=
              NULL);
        CHECK(strstr(text,
                     "  2. svc-b.service: mem peak 400.0 MB, CPU peak 1.00%") !=
              NULL);
        CHECK(strstr(text,
                     "  3. svc-c.service: mem peak 300.0 MB, CPU peak 1.00%") !=
              NULL);
        CHECK(strstr(text,
                     "  4. svc-d.service: mem peak 200.0 MB, CPU peak 1.00%") !=
              NULL);
        CHECK(strstr(text,
                     "  5. svc-e.service: mem peak 100.0 MB, CPU peak 1.00%") !=
              NULL);
        CHECK(strstr(text, "svc-f.service") == NULL);
        size_t posa = (size_t)(strstr(text, "svc-a.service") - text);
        size_t posb = (size_t)(strstr(text, "svc-b.service") - text);
        size_t pose = (size_t)(strstr(text, "svc-e.service") - text);
        CHECK(posa < posb && posb < pose);
        CHECK(strstr(text, "  triggered 2 / escalated 1 / recovered 1 / send "
                           "failed 1") != NULL);
        CHECK(strstr(text, "  records 289 / expected 289 (coverage 100.0%), "
                           "sampling gaps 2") != NULL);
        free(text);
        text = NULL;
    }

    /* Chinese report content. */
    rc = report_generate(&cfg, I18N_LANG_ZH, now, 86400, &text, &meta);
    CHECK(rc == STORAGE_OK && text != NULL);
    if (text) {
        CHECK(strstr(text, "mtrtool 每日体检报告") != NULL);
        CHECK(strstr(text, "主机: ") != NULL);
        CHECK(strstr(text, "CPU: 平均 20.24% / 峰值 90.00%") != NULL);
        CHECK(strstr(text, "内存: 平均 1003.5 MB (40.14%) / 峰值 2000.0 MB "
                           "(80.00%)") != NULL);
        CHECK(strstr(text, "当前 50.0% (50.0 GB/100.0 GB)") != NULL);
        CHECK(strstr(text, "24h 峰值 70.0%") != NULL);
        CHECK(strstr(text, "较前一日 +10.0 个百分点") != NULL);
        CHECK(strstr(text, "[陈旧]") != NULL);
        CHECK(strstr(text, "无对比") != NULL);
        CHECK(strstr(text, "告警摘要") != NULL);
        CHECK(strstr(text, "触发 2 / 升级 1 / 恢复 1 / 发送失败 1") != NULL);
        CHECK(strstr(text, "采样完整性") != NULL);
        CHECK(strstr(text, "记录 289 / 期望 289（覆盖率 100.0%），采样中断 "
                           "2 次") != NULL);
        free(text);
        text = NULL;
    }

    /* Partial window (<24h): note + actual window and expected count. */
    char dir2[1024], absdir2[400];
    snprintf(dir2, sizeof(dir2), "%s/storage_partial", root);
    abs_from_cwd(dir2, absdir2, sizeof(absdir2));
    CHECK(storage_ensure_dirs(absdir2, err, sizeof(err)) == STORAGE_OK);
    config_t cfg2;
    config_set_defaults(&cfg2);
    snprintf(cfg2.storage_dir, sizeof(cfg2.storage_dir), "%s", absdir2);
    cfg2.raw_interval_seconds = 300;
    cfg2.disk_usage_seconds = 300;
    int64_t now2 = local_epoch(2026, 12, 22, 10, 0, 0);
    for (int i = 0; i < 13; i++) {
        storage_host_record_t r =
            host_rec_default(now2 - 3600 + (int64_t)i * 300, 20.0, 1000.0,
                             25.0);
        CHECK(storage_append_host(absdir2, &r) == STORAGE_OK);
    }
    /* Partial current window must never show a day-over-day comparison even
       if both current and previous windows contain many samples. */
    const char *pmk = "/p";
    char pmh[STORAGE_HASH_HEX_SIZE];
    storage_hash_hex(pmk, pmh);
    storage_mount_meta_t pmm;
    memset(&pmm, 0, sizeof(pmm));
    snprintf(pmm.hash, sizeof(pmm.hash), "%s", pmh);
    snprintf(pmm.key, sizeof(pmm.key), "%s", pmk);
    snprintf(pmm.mount, sizeof(pmm.mount), "%s", pmk);
    snprintf(pmm.device, sizeof(pmm.device), "/dev/vda2");
    snprintf(pmm.fstype, sizeof(pmm.fstype), "ext4");
    CHECK(storage_meta_upsert_mounts(absdir2, &pmm, 1) == STORAGE_OK);
    storage_mount_record_t pmr;
    memset(&pmr, 0, sizeof(pmr));
    int64_t effective_start2 = now2 - 3600;
    int64_t prev_start2 = effective_start2 - 86400;
    pmr.epoch = prev_start2;
    pmr.used_bytes = 10.0 * (1024.0 * 1024.0 * 1024.0);
    pmr.total_bytes = 100.0 * (1024.0 * 1024.0 * 1024.0);
    pmr.avail_bytes = 90.0 * (1024.0 * 1024.0 * 1024.0);
    pmr.use_pct = 10.0;
    CHECK(storage_append_mount(absdir2, pmh, &pmr) == STORAGE_OK);
    pmr.epoch = effective_start2 - 100;
    CHECK(storage_append_mount(absdir2, pmh, &pmr) == STORAGE_OK);
    pmr.epoch = effective_start2 + 10;
    pmr.use_pct = 20.0;
    CHECK(storage_append_mount(absdir2, pmh, &pmr) == STORAGE_OK);
    pmr.epoch = now2 - 10;
    pmr.use_pct = 25.0;
    CHECK(storage_append_mount(absdir2, pmh, &pmr) == STORAGE_OK);
    rc = report_generate(&cfg2, I18N_LANG_EN, now2, 86400, &text, &meta);
    CHECK(rc == STORAGE_OK && text != NULL);
    CHECK(meta.has_data == 1 && meta.data_less_than_window == 1);
    CHECK(meta.window_start == now2 - 3600);
    CHECK(meta.host_records == 13 && meta.expected_records == 13);
    if (text) {
        CHECK(strstr(text, "less than 24 h") != NULL);
        CHECK(strstr(text, "coverage 100.0%") != NULL);
        char *pline = strstr(text, "/p: current 25.0%");
        CHECK(pline != NULL);
        if (pline) {
            char *nl = strchr(pline, '\n');
            size_t len = nl ? (size_t)(nl - pline) : strlen(pline);
            char lb[512];
            if (len >= sizeof(lb)) len = sizeof(lb) - 1;
            memcpy(lb, pline, len);
            lb[len] = '\0';
            CHECK(strstr(lb, "no comparison") != NULL);
        }
        free(text);
        text = NULL;
    }

    /* Empty storage: text still built with "--"/no data; no crash. */
    char dir3[1024], absdir3[400];
    snprintf(dir3, sizeof(dir3), "%s/storage_empty", root);
    abs_from_cwd(dir3, absdir3, sizeof(absdir3));
    CHECK(storage_ensure_dirs(absdir3, err, sizeof(err)) == STORAGE_OK);
    config_t cfg3;
    config_set_defaults(&cfg3);
    snprintf(cfg3.storage_dir, sizeof(cfg3.storage_dir), "%s", absdir3);
    rc = report_generate(&cfg3, I18N_LANG_EN, now2, 86400, &text, &meta);
    CHECK(rc == STORAGE_OK && text != NULL);
    CHECK(meta.has_data == 0 && meta.host_records == 0 &&
          meta.expected_records == 0);
    if (text) {
        CHECK(strstr(text, "mtrtool Daily Health Report") != NULL);
        CHECK(strstr(text, "CPU: avg -- / peak --") != NULL);
        CHECK(strstr(text, "no data") != NULL);
        CHECK(strstr(text, "records 0 / expected 0 (coverage --), sampling "
                           "gaps 0") != NULL);
        free(text);
        text = NULL;
    }
    /* Mount comparison internal coverage: a full window with a large middle
       gap in either current or previous window must be "no comparison". */
    {
        char dirg[1024], absg[400];
        snprintf(dirg, sizeof(dirg), "%s/storage_gapcov", root);
        abs_from_cwd(dirg, absg, sizeof(absg));
        CHECK(storage_ensure_dirs(absg, err, sizeof(err)) == STORAGE_OK);
        config_t cfgg;
        config_set_defaults(&cfgg);
        snprintf(cfgg.storage_dir, sizeof(cfgg.storage_dir), "%s", absg);
        cfgg.raw_interval_seconds = 300;
        cfgg.disk_usage_seconds = 300;
        snprintf(cfgg.language, sizeof(cfgg.language), "en");
        int64_t nowg = local_epoch(2026, 12, 22, 10, 0, 0);
        int64_t startg = nowg - 86400;
        for (int i = 0; i < 289; i++) {
            storage_host_record_t r = host_rec_default(
                startg + (int64_t)i * 300, 20.0, 1000.0, 25.0);
            CHECK(storage_append_host(absg, &r) == STORAGE_OK);
        }
        const double gb = 1024.0 * 1024.0 * 1024.0;
        const char *mkeys[3] = {"/full", "/gapcur", "/gapprev"};
        for (int s = 0; s < 3; s++) {
            char mh[STORAGE_HASH_HEX_SIZE];
            storage_hash_hex(mkeys[s], mh);
            storage_mount_meta_t mmg;
            memset(&mmg, 0, sizeof(mmg));
            snprintf(mmg.hash, sizeof(mmg.hash), "%s", mh);
            snprintf(mmg.key, sizeof(mmg.key), "%s", mkeys[s]);
            snprintf(mmg.mount, sizeof(mmg.mount), "%s", mkeys[s]);
            snprintf(mmg.device, sizeof(mmg.device), "/dev/vdg1");
            snprintf(mmg.fstype, sizeof(mmg.fstype), "ext4");
            CHECK(storage_meta_upsert_mounts(absg, &mmg, 1) == STORAGE_OK);
            storage_mount_record_t rm;
            memset(&rm, 0, sizeof(rm));
            rm.total_bytes = 100.0 * gb;
            for (int i = 0; i < 288; i++) {
                if (s == 2 && i >= 60 && i <= 180) continue;
                rm.epoch = startg - 86400 + (int64_t)i * 300;
                rm.used_bytes = 10.0 * gb;
                rm.avail_bytes = 90.0 * gb;
                rm.use_pct = 10.0;
                CHECK(storage_append_mount(absg, mh, &rm) == STORAGE_OK);
            }
            for (int i = 0; i < 288; i++) {
                if (s == 1 && i >= 60 && i <= 180) continue;
                rm.epoch = startg + (int64_t)i * 300;
                rm.used_bytes = 20.0 * gb;
                rm.avail_bytes = 80.0 * gb;
                rm.use_pct = 20.0;
                CHECK(storage_append_mount(absg, mh, &rm) == STORAGE_OK);
            }
        }
        rc = report_generate(&cfgg, I18N_LANG_EN, nowg, 86400, &text, &meta);
        CHECK(rc == STORAGE_OK && text != NULL);
        if (text) {
            CHECK(text_line_has(text, "/full:", "+10.0 pp"));
            CHECK(text_line_has(text, "/gapcur:", "no comparison"));
            CHECK(text_line_has(text, "/gapcur:", "24h peak 20.0%"));
            CHECK(text_line_has(text, "/gapprev:", "no comparison"));
            CHECK(text_line_has(text, "/gapprev:", "24h peak 20.0%"));
            free(text);
            text = NULL;
        }
    }
    /* Effective persisted mount cadence = max(raw_interval, disk cadence):
       raw=300 with disk probe=5 persists one row per 300s raw tick, so
       comparison must use 300s coverage (not fail due to 5s expectation). */
    {
        char dirc[1024], absc[400];
        snprintf(dirc, sizeof(dirc), "%s/storage_cadence", root);
        abs_from_cwd(dirc, absc, sizeof(absc));
        CHECK(storage_ensure_dirs(absc, err, sizeof(err)) == STORAGE_OK);
        config_t cfgc;
        config_set_defaults(&cfgc);
        snprintf(cfgc.storage_dir, sizeof(cfgc.storage_dir), "%s", absc);
        cfgc.raw_interval_seconds = 300;
        cfgc.disk_usage_seconds = 5;
        snprintf(cfgc.language, sizeof(cfgc.language), "en");
        int64_t nowc = local_epoch(2026, 12, 22, 10, 0, 0);
        int64_t startc = nowc - 86400;
        for (int i = 0; i < 289; i++) {
            storage_host_record_t r = host_rec_default(
                startc + (int64_t)i * 300, 20.0, 1000.0, 25.0);
            CHECK(storage_append_host(absc, &r) == STORAGE_OK);
        }
        const double gb2 = 1024.0 * 1024.0 * 1024.0;
        const char *mhkey = "/cadence";
        char cmh[STORAGE_HASH_HEX_SIZE];
        storage_hash_hex(mhkey, cmh);
        storage_mount_meta_t cmm;
        memset(&cmm, 0, sizeof(cmm));
        snprintf(cmm.hash, sizeof(cmm.hash), "%s", cmh);
        snprintf(cmm.key, sizeof(cmm.key), "%s", mhkey);
        snprintf(cmm.mount, sizeof(cmm.mount), "%s", mhkey);
        snprintf(cmm.device, sizeof(cmm.device), "/dev/vdc1");
        snprintf(cmm.fstype, sizeof(cmm.fstype), "ext4");
        CHECK(storage_meta_upsert_mounts(absc, &cmm, 1) == STORAGE_OK);
        storage_mount_record_t cmr;
        memset(&cmr, 0, sizeof(cmr));
        cmr.total_bytes = 100.0 * gb2;
        for (int i = 0; i < 288; i++) {
            cmr.epoch = startc - 86400 + (int64_t)i * 300;
            cmr.used_bytes = 10.0 * gb2;
            cmr.avail_bytes = 90.0 * gb2;
            cmr.use_pct = 10.0;
            CHECK(storage_append_mount(absc, cmh, &cmr) == STORAGE_OK);
            cmr.epoch = startc + (int64_t)i * 300;
            cmr.used_bytes = 20.0 * gb2;
            cmr.avail_bytes = 80.0 * gb2;
            cmr.use_pct = 20.0;
            CHECK(storage_append_mount(absc, cmh, &cmr) == STORAGE_OK);
        }
        rc = report_generate(&cfgc, I18N_LANG_EN, nowc, 86400, &text, &meta);
        CHECK(rc == STORAGE_OK && text != NULL);
        if (text) {
            CHECK(text_line_has(text, "/cadence:", "+10.0 pp"));
            free(text);
            text = NULL;
        }
    }
    /* Host coverage uses effective sampling interval max(raw, interval):
       sampling=30s with raw=5s persists one record per 30s fast sample. */
    {
        char dirh[1024], absh[400];
        snprintf(dirh, sizeof(dirh), "%s/storage_hostcadence", root);
        abs_from_cwd(dirh, absh, sizeof(absh));
        CHECK(storage_ensure_dirs(absh, err, sizeof(err)) == STORAGE_OK);
        config_t cfgh;
        config_set_defaults(&cfgh);
        snprintf(cfgh.storage_dir, sizeof(cfgh.storage_dir), "%s", absh);
        cfgh.raw_interval_seconds = 5;
        cfgh.interval_seconds = 30;
        cfgh.disk_usage_seconds = 30;
        snprintf(cfgh.language, sizeof(cfgh.language), "en");
        int64_t nowh = local_epoch(2026, 12, 22, 10, 0, 0);
        int64_t starth = nowh - 86400;
        for (int i = 0; i <= 2880; i++) {
            storage_host_record_t r = host_rec_default(
                starth + (int64_t)i * 30, 20.0, 1000.0, 25.0);
            CHECK(storage_append_host(absh, &r) == STORAGE_OK);
        }
        rc = report_generate(&cfgh, I18N_LANG_EN, nowh, 86400, &text, &meta);
        CHECK(rc == STORAGE_OK && text != NULL);
        CHECK(meta.host_records == 2881 && meta.expected_records == 2881);
        CHECK(meta.data_less_than_window == 0);
        if (text) {
            CHECK(strstr(text, "records 2881 / expected 2881") != NULL);
            CHECK(strstr(text, "coverage 100.0%") != NULL);
            free(text);
            text = NULL;
        }
    }
    config_t cfg4;
    config_set_defaults(&cfg4);
    snprintf(cfg4.storage_dir, sizeof(cfg4.storage_dir), "%s/no_such_dir",
             absdir3);
    rc = report_generate(&cfg4, I18N_LANG_EN, now2, 86400, &text, &meta);
    CHECK(rc == STORAGE_OK && text != NULL && meta.has_data == 0);
    free(text);

    /* High service count: report keeps only a bounded top-5 and streams meta
       lookup; 4096 services must stay memory/time bounded. */
    {
        char dirs[1024], abss[400], smetapath[1400];
        snprintf(dirs, sizeof(dirs), "%s/storage_many_services", root);
        abs_from_cwd(dirs, abss, sizeof(abss));
        CHECK(storage_ensure_dirs(abss, err, sizeof(err)) == STORAGE_OK);
        config_t cfgs;
        config_set_defaults(&cfgs);
        snprintf(cfgs.storage_dir, sizeof(cfgs.storage_dir), "%s", abss);
        cfgs.raw_interval_seconds = 300;
        cfgs.disk_usage_seconds = 300;
        cfgs.interval_seconds = 1;
        snprintf(cfgs.language, sizeof(cfgs.language), "en");
        int64_t nows = local_epoch(2026, 12, 22, 10, 0, 0);
        storage_host_record_t hr = host_rec_default(nows - 100, 20.0, 1000.0,
                                                    25.0);
        CHECK(storage_append_host(abss, &hr) == STORAGE_OK);
        fmt_path_buf(smetapath, sizeof(smetapath), "%s/meta/services.tsv",
                     abss);
        FILE *smf = fopen(smetapath, "wb");
        CHECK(smf != NULL);
        if (smf) (void)fchmod(fileno(smf), 0600);
        const int nreport_svc = 4096;
        for (int i = 0; i < nreport_svc; i++) {
            char path[128], name[64], hash[STORAGE_HASH_HEX_SIZE];
            snprintf(path, sizeof(path), "system.slice/report-svc-%05d.service",
                     i);
            snprintf(name, sizeof(name), "report-svc-%05d.service", i);
            storage_hash_hex(path, hash);
            fprintf(smf, "%s\t%s\t%s\n", hash, path, name);
            storage_service_record_t sr;
            memset(&sr, 0, sizeof(sr));
            sr.epoch = nows - 100;
            sr.tasks = 1;
            sr.cpu_pct = 1.0 + (double)(i % 5);
            sr.memory_bytes = (double)(i + 1) * 1024.0;
            sr.input_bps = 10.0;
            sr.output_bps = 20.0;
            CHECK(storage_append_service(abss, hash, &sr) == STORAGE_OK);
        }
        fclose(smf);
        long rss0 = current_rss_kb();
        double t0 = test_mono_s();
        rc = report_generate(&cfgs, I18N_LANG_EN, nows, 86400, &text, &meta);
        double elapsed = test_mono_s() - t0;
        long rss1 = current_rss_kb();
        CHECK(rc == STORAGE_OK && text != NULL);
        if (text) {
            CHECK(meta.service_count == (size_t)nreport_svc);
            CHECK(strstr(text, "report-svc-04095.service") != NULL);
            free(text);
            text = NULL;
        }
        CHECK(elapsed < 5.0);
        /* ASAN quarantine retains freed per-service scan buffers; 32 MiB is
           still well below the old per-service 4 KiB path-array materialization
           plus repeated full meta-row loads. */
        if (rss0 > 0 && rss1 > 0) CHECK(rss1 - rss0 < 32768);
    }
    remove_tree(root);
}

/* ---------------- v0.4a report scheduler / attempts / CLI ---------------- */

static int async_poll_until_done(const config_t *cfg, i18n_lang_t lang,
                                 int64_t now_epoch, report_async_t *ctx,
                                 report_attempt_result_t *res,
                                 int timeout_ms) {
    double start = test_mono_s();
    for (;;) {
        if (!ctx->in_flight) return 1;
        if (report_async_poll(cfg, lang, now_epoch, ctx, res)) return 1;
        if ((test_mono_s() - start) * 1000.0 >= (double)timeout_ms) return 0;
        usleep(5000);
    }
}

static void test_report_attempt_and_cli(void) {
    saved_env_t saved[FAKE_ENV_COUNT];
    save_fake_env_all(saved);
    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    unsetenv("MTRTOOL_STORAGE_DIR");
    unsetenv("MTRTOOL_TEST_NOW_EPOCH");
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) {
        write_fake_env_restore_all(saved);
        return;
    }
    int code = -1, sig = 0;
    /* Scheduler pure logic. */
    storage_state_t st;
    storage_state_init(&st);
    char today[16];
    int retry = -1;
    int64_t t1000 = local_epoch(2026, 12, 22, 10, 0, 0);
    CHECK(t1000 > 0);
    CHECK(report_should_attempt(&st, t1000 - 1, 10, 0, 300, 3, today,
                                &retry) == 0);
    CHECK(report_should_attempt(&st, t1000, 10, 0, 300, 3, today, &retry) ==
          1);
    CHECK(retry == 0 && strcmp(today, "2026-12-22") == 0);
    snprintf(st.last_report_date, sizeof(st.last_report_date), "2026-12-22");
    CHECK(report_should_attempt(&st, t1000 + 100, 10, 0, 300, 3, today,
                                &retry) == 0);
    st.last_report_date[0] = '\0';
    snprintf(st.pending_report_date, sizeof(st.pending_report_date),
             "2026-12-22");
    st.report_fail_count = 1;
    st.report_last_attempt_epoch = t1000;
    CHECK(report_should_attempt(&st, t1000 + 299, 10, 0, 300, 3, today,
                                &retry) == 0);
    CHECK(report_should_attempt(&st, t1000 + 300, 10, 0, 300, 3, today,
                                &retry) == 1);
    CHECK(retry == 1);
    st.report_fail_count = 3;
    CHECK(report_should_attempt(&st, t1000 + 2000, 10, 0, 300, 3, today,
                                &retry) == 0);
    /* Catch-up: previous day sent, daemon starts after daily_time. */
    storage_state_init(&st);
    snprintf(st.last_report_date, sizeof(st.last_report_date), "2026-12-21");
    int64_t tnext = local_epoch(2026, 12, 23, 10, 0, 0);
    CHECK(report_should_attempt(&st, tnext - 1, 10, 0, 300, 3, today,
                                &retry) == 0);
    CHECK(report_should_attempt(&st, tnext, 10, 0, 300, 3, today, &retry) ==
          1);
    CHECK(retry == 0 && strcmp(today, "2026-12-23") == 0);
    /* Stale pending date from an earlier day doesn't block a fresh report. */
    storage_state_init(&st);
    snprintf(st.pending_report_date, sizeof(st.pending_report_date),
             "2026-12-21");
    st.report_fail_count = 3;
    CHECK(report_should_attempt(&st, t1000, 10, 0, 300, 3, today, &retry) ==
          1);
    CHECK(retry == 0);
    /* Sent-date watermark is non-decreasing: a clock rollback to an earlier
       date must not trigger another report, and later dates still can. */
    storage_state_init(&st);
    snprintf(st.last_report_date, sizeof(st.last_report_date), "2026-12-23");
    CHECK(report_should_attempt(&st, local_epoch(2026, 12, 22, 10, 5, 0), 10,
                                0, 300, 3, today, &retry) == 0);
    CHECK(report_should_attempt(&st, local_epoch(2026, 12, 23, 10, 0, 0), 10,
                                0, 300, 3, today, &retry) == 0);
    CHECK(report_should_attempt(&st, local_epoch(2026, 12, 24, 10, 0, 0), 10,
                                0, 300, 3, today, &retry) == 1);
    CHECK(report_should_attempt(NULL, t1000, 10, 0, 300, 3, today, &retry) ==
          0);

    /* Fake curl setup. */
    char script[1200], log[1200], cfgpath[1200], out[1200], err[1200];
    snprintf(script, sizeof(script), "%s/fake_curl.sh", root);
    snprintf(log, sizeof(log), "%s/curl.log", root);
    snprintf(cfgpath, sizeof(cfgpath), "%s/report.ini", root);
    snprintf(out, sizeof(out), "%s/out.txt", root);
    snprintf(err, sizeof(err), "%s/err.txt", root);
    write_fake_curl_script(script);
    configure_fake_curl_env(script, log);
    const char *webhook = "https://example.invalid/hook?token=repsecret";
    const char *secret = "repsecretval";
    setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    unsetenv("FAKE_CURL_EXIT");
    unsetenv("FAKE_CURL_SLEEP");
    unsetenv("FAKE_CURL_PIDLOG");

    int64_t nowA = local_epoch(2026, 12, 22, 10, 5, 0);
    char dirA[1024], absA[400];
    snprintf(dirA, sizeof(dirA), "%s/storageA", root);
    abs_from_cwd(dirA, absA, sizeof(absA));
    char cerr[256];
    CHECK(storage_ensure_dirs(absA, cerr, sizeof(cerr)) == STORAGE_OK);
    seed_host_day(absA, nowA, 300);
    CHECK(write_role_config(cfgpath, "en", absA, 1, 300, "10:00", 1, 0,
                            webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
    config_t cfg;
    char cferr[512];
    CHECK(config_load(cfgpath, &cfg, cferr, sizeof(cferr)) == 0);

    /* Success attempt: archive + send + state + event + signed payload. */
    CHECK(write_text_file(log, "") == 0);
    storage_state_init(&st);
    report_attempt_result_t res;
    int arc = report_attempt(&cfg, I18N_LANG_EN, nowA, &st, 0, &res);
    CHECK(arc == STORAGE_OK);
    CHECK(res.attempted == 1 && res.sent == 1 && res.archived == 1 &&
          res.no_data == 0);
    CHECK(strstr(res.archive_path, "reports/report-20261222-1005.txt") != NULL);
    CHECK(file_exists_test(res.archive_path) == 1);
    struct stat ast;
    CHECK(stat(res.archive_path, &ast) == 0 && (ast.st_mode & 0777) == 0600);
    char archbuf[8192];
    CHECK(read_text_file_test(res.archive_path, archbuf, sizeof(archbuf)) > 0);
    CHECK(strstr(archbuf, "mtrtool Daily Health Report") != NULL);
    CHECK(strcmp(st.last_report_date, "2026-12-22") == 0);
    CHECK(st.pending_report_date[0] == '\0');
    CHECK(st.report_fail_count == 0);
    storage_state_t ondisk;
    CHECK(storage_state_load(absA, &ondisk) == STORAGE_OK);
    CHECK(strcmp(ondisk.last_report_date, "2026-12-22") == 0);
    char evpath[1200], evbuf[16384];
    fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                 absA);
    CHECK(read_text_file_test(evpath, evbuf, sizeof(evbuf)) > 0);
    CHECK(strstr(evbuf, "\"type\":\"report_sent\"") != NULL);
    CHECK(report_should_attempt(&st, nowA + 10, 10, 0, 300, 3, today, &retry) ==
          0);
    char logbuf[65536], body[16384];
    char outbuf[65536], errbuf[16384];
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(strstr(logbuf, "[--max-time] [2]") != NULL);
    CHECK(strstr(logbuf, "[https://example.invalid/hook?token=repsecret]") ==
          NULL);
    CHECK(strstr(logbuf,
                 "url = \"https://example.invalid/hook?token=repsecret\"") != NULL);
    CHECK(extract_body_from_log(logbuf, body, sizeof(body)) == 1);
    CHECK(json_is_valid(body));
    CHECK(strstr(body, "mtrtool Daily Health Report") != NULL);
    CHECK(strstr(body, "\"msg_type\":\"text\"") != NULL);
    char ts[64], sigstr[128], expect[128];
    CHECK(json_extract_string_field(body, "timestamp", ts, sizeof(ts)) == 1);
    CHECK(json_extract_string_field(body, "sign", sigstr, sizeof(sigstr)) ==
          1);
    CHECK(feishu_sign(ts, secret, expect, sizeof(expect)) == MTRTOOL_OK);
    CHECK(strcmp(sigstr, expect) == 0);
    config_free(&cfg);

    /* HTTP 500 with a success-shaped Feishu JSON body is not delivered: the
       daily report entry point requires HTTP 2xx too. */
    {
        char dirH[1024], absH[400];
        snprintf(dirH, sizeof(dirH), "%s/storageHttp500", root);
        abs_from_cwd(dirH, absH, sizeof(absH));
        CHECK(storage_ensure_dirs(absH, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absH, nowA, 300);
        CHECK(write_role_config(cfgpath, "en", absH, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        CHECK(config_load(cfgpath, &cfg, cferr, sizeof(cferr)) == 0);
        setenv("FAKE_CURL_STATUS", "500", 1);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        storage_state_init(&st);
        report_attempt_result_t hres;
        int hrc = report_attempt(&cfg, I18N_LANG_EN, nowA, &st, 0, &hres);
        CHECK(hrc == STORAGE_OK);
        CHECK(hres.sent == 0);
        CHECK(strstr(hres.error, "HTTP status 500") != NULL);
        CHECK(strcmp(st.pending_report_date, "2026-12-22") == 0);
        CHECK(st.report_fail_count == 1);
        unsetenv("FAKE_CURL_STATUS");
        config_free(&cfg);
    }

    /* Failure: archive still written, state persists retry info, events
     * record report_failed with redacted reason. */
    int64_t nowB = local_epoch(2026, 12, 22, 10, 5, 0);
    char dirB[1024], absB[400];
    snprintf(dirB, sizeof(dirB), "%s/storageB", root);
    abs_from_cwd(dirB, absB, sizeof(absB));
    CHECK(storage_ensure_dirs(absB, cerr, sizeof(cerr)) == STORAGE_OK);
    seed_host_day(absB, nowB, 300);
    CHECK(write_role_config(cfgpath, "en", absB, 1, 300, "10:00", 1, 0,
                            webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
    CHECK(config_load(cfgpath, &cfg, cferr, sizeof(cferr)) == 0);
    setenv("FAKE_CURL_EXIT", "1", 1);
    setenv("FAKE_CURL_BODY",
           "{\"code\":1,\"msg\":\"bad repsecretval "
           "https://example.invalid/hook?token=repsecret\"}",
           1);
    CHECK(write_text_file(log, "") == 0);
    storage_state_init(&st);
    arc = report_attempt(&cfg, I18N_LANG_EN, nowB, &st, 0, &res);
    CHECK(arc == STORAGE_OK);
    CHECK(res.sent == 0 && res.archived == 1 && res.no_data == 0);
    CHECK(strstr(res.error, "curl exit code 1") != NULL);
    CHECK(strstr(res.error, "repsecretval") == NULL);
    CHECK(strstr(res.error, "hook?token") == NULL);
    CHECK(strcmp(st.pending_report_date, "2026-12-22") == 0);
    CHECK(st.report_fail_count == 1);
    CHECK(st.report_last_attempt_epoch == nowB);
    CHECK(file_exists_test(res.archive_path) == 1);
    fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                 absB);
    CHECK(read_text_file_test(evpath, evbuf, sizeof(evbuf)) > 0);
    CHECK(strstr(evbuf, "\"type\":\"report_failed\"") != NULL);
    CHECK(strstr(evbuf, "repsecretval") == NULL);
    CHECK(strstr(evbuf, "hook?token") == NULL);
    CHECK(strstr(evbuf, "(redacted)") != NULL ||
          strstr(evbuf, "[redacted]") != NULL ||
          strstr(evbuf, "\u5df2\u8131\u654f") != NULL ||
          strstr(evbuf, "\\u5df2\\u8131\\u654f") != NULL);
    CHECK(report_should_attempt(&st, nowB + 299, 10, 0, 300, 3, today, &retry) ==
          0);
    CHECK(report_should_attempt(&st, nowB + 300, 10, 0, 300, 3, today, &retry) ==
          1);
    CHECK(retry == 1);
    /* Second and third failed attempts update count/archive; stop at 3. */
    arc = report_attempt(&cfg, I18N_LANG_EN, nowB + 300, &st, 0, &res);
    CHECK(arc == STORAGE_OK && res.sent == 0 && st.report_fail_count == 2);
    CHECK(strstr(res.archive_path, "report-20261222-1010.txt") != NULL);
    arc = report_attempt(&cfg, I18N_LANG_EN, nowB + 600, &st, 0, &res);
    CHECK(arc == STORAGE_OK && res.sent == 0 && st.report_fail_count == 3);
    CHECK(report_should_attempt(&st, nowB + 1200, 10, 0, 300, 3, today,
                                &retry) == 0);
    config_free(&cfg);

    /* Failure then success on retry. */
    char dirC[1024], absC[400];
    snprintf(dirC, sizeof(dirC), "%s/storageC", root);
    abs_from_cwd(dirC, absC, sizeof(absC));
    CHECK(storage_ensure_dirs(absC, cerr, sizeof(cerr)) == STORAGE_OK);
    seed_host_day(absC, nowB, 300);
    CHECK(write_role_config(cfgpath, "en", absC, 1, 300, "10:00", 1, 0,
                            webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
    CHECK(config_load(cfgpath, &cfg, cferr, sizeof(cferr)) == 0);
    storage_state_init(&st);
    CHECK(write_text_file(log, "") == 0);
    arc = report_attempt(&cfg, I18N_LANG_EN, nowB, &st, 0, &res);
    CHECK(arc == STORAGE_OK && res.sent == 0 && st.report_fail_count == 1);
    setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    unsetenv("FAKE_CURL_EXIT");
    CHECK(write_text_file(log, "") == 0);
    arc = report_attempt(&cfg, I18N_LANG_EN, nowB + 300, &st, 0, &res);
    CHECK(arc == STORAGE_OK && res.sent == 1);
    CHECK(strcmp(st.last_report_date, "2026-12-22") == 0);
    CHECK(st.pending_report_date[0] == '\0' && st.report_fail_count == 0);
    CHECK(file_exists_test(res.archive_path) == 1);
    fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                 absC);
    CHECK(read_text_file_test(evpath, evbuf, sizeof(evbuf)) > 0);
    CHECK(strstr(evbuf, "\"type\":\"report_failed\"") != NULL);
    CHECK(strstr(evbuf, "\"type\":\"report_sent\"") != NULL);
    config_free(&cfg);

    /* Delivered but state save failure: explicit error, memory watermark
       prevents duplicate send in-process, events report both delivery and
       storage error. */
    char dirI[1024], absI[400], cfgI[1200], stateI[1200];
    snprintf(dirI, sizeof(dirI), "%s/storageI", root);
    abs_from_cwd(dirI, absI, sizeof(absI));
    fmt_path_buf(cfgI, sizeof(cfgI), "%s/reportI.ini", root);
    CHECK(storage_ensure_dirs(absI, cerr, sizeof(cerr)) == STORAGE_OK);
    seed_host_day(absI, nowB, 300);
    fmt_path_buf(stateI, sizeof(stateI), "%s/state", absI);
    CHECK(mkdir(stateI, 0755) == 0); /* make state file save fail (EISDIR) */
    CHECK(write_role_config(cfgI, "en", absI, 1, 300, "10:00", 1, 0, webhook,
                            secret, 0, 0.1, 99.0, 1, 60) == 0);
    CHECK(config_load(cfgI, &cfg, cferr, sizeof(cferr)) == 0);
    setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    unsetenv("FAKE_CURL_EXIT");
    CHECK(write_text_file(log, "") == 0);
    storage_state_init(&st);
    arc = report_attempt(&cfg, I18N_LANG_EN, nowB, &st, 0, &res);
    CHECK(arc == STORAGE_OK);
    CHECK(res.sent == 1 && res.state_save_failed == 1);
    CHECK(strstr(res.error, "I/O error") != NULL);
    CHECK(strcmp(st.last_report_date, "2026-12-22") == 0);
    CHECK(report_should_attempt(&st, nowB + 10, 10, 0, 300, 3, today, &retry) ==
          0);
    CHECK(file_exists_test(res.archive_path) == 1);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    int callsI = count_substr_test(logbuf, "[Content-Type: application/json]");
    CHECK(callsI == 1);
    fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                 absI);
    CHECK(read_text_file_test(evpath, evbuf, sizeof(evbuf)) > 0);
    CHECK(strstr(evbuf, "\"type\":\"report_sent\"") != NULL);
    CHECK(strstr(evbuf, "\"type\":\"storage_error\"") != NULL);
    config_free(&cfg);

    /* CLI --send with state save failure exits 1 with localized error and
       still sends the webhook only once. */
    char nowBstr[32];
    snprintf(nowBstr, sizeof(nowBstr), "%lld", (long long)nowB);
    char dirJ[1024], absJ[400], cfgJ[1200], stateJ[1200];
    snprintf(dirJ, sizeof(dirJ), "%s/storageJ", root);
    abs_from_cwd(dirJ, absJ, sizeof(absJ));
    fmt_path_buf(cfgJ, sizeof(cfgJ), "%s/reportJ.ini", root);
    CHECK(storage_ensure_dirs(absJ, cerr, sizeof(cerr)) == STORAGE_OK);
    seed_host_day(absJ, nowB, 300);
    fmt_path_buf(stateJ, sizeof(stateJ), "%s/state", absJ);
    CHECK(mkdir(stateJ, 0755) == 0);
    CHECK(write_role_config(cfgJ, "en", absJ, 1, 300, "10:00", 1, 0, webhook,
                            secret, 0, 0.1, 99.0, 1, 60) == 0);
    CHECK(write_text_file(log, "") == 0);
    setenv("MTRTOOL_TEST_NOW_EPOCH", nowBstr, 1);
    const char *cli_state_fail[] = {MTRTOOL_TEST_BIN, "report", "--config", cfgJ,
                                    "--send", NULL};
    CHECK(run_mtrtool_capture_helper(cli_state_fail, 5000, out, err, &code,
                                     &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "report was delivered, but saving state failed") !=
          NULL);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(count_substr_test(logbuf, "[Content-Type: application/json]") == 1);
    char arcJ[1200];
    fmt_path_buf(arcJ, sizeof(arcJ), "%s/reports/report-20261222-1005.txt",
                 absJ);
    CHECK(file_exists_test(arcJ) == 1);
    char receiptJ[1200];
    fmt_path_buf(receiptJ, sizeof(receiptJ), "%s/report.receipt", absJ);
    CHECK(file_exists_test(receiptJ) == 1);
    /* Receipt/event reconciliation prevents a second send while state is
       still unwritable, then backfills state once repaired. */
    CHECK(run_mtrtool_capture_helper(cli_state_fail, 5000, out, err, &code,
                                     &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "already sent") != NULL);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(count_substr_test(logbuf, "[Content-Type: application/json]") == 1);
    CHECK(rmdir(stateJ) == 0);
    CHECK(run_mtrtool_capture_helper(cli_state_fail, 5000, out, err, &code,
                                     &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "already sent") != NULL);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(count_substr_test(logbuf, "[Content-Type: application/json]") == 1);
    storage_state_t stJ;
    CHECK(storage_state_load(absJ, &stJ) == STORAGE_OK);
    CHECK(strcmp(stJ.last_report_date, "2026-12-22") == 0);
    unsetenv("MTRTOOL_TEST_NOW_EPOCH");

    /* Event-only delivery reconciliation (no receipt file): report_sent
       event proves delivery, backfills state, and blocks manual send. */
    char dirL[1024], absL[400], cfgL[1200];
    snprintf(dirL, sizeof(dirL), "%s/storageL", root);
    abs_from_cwd(dirL, absL, sizeof(absL));
    fmt_path_buf(cfgL, sizeof(cfgL), "%s/reportL.ini", root);
    CHECK(storage_ensure_dirs(absL, cerr, sizeof(cerr)) == STORAGE_OK);
    seed_host_day(absL, nowB, 300);
    CHECK(write_role_config(cfgL, "en", absL, 1, 300, "10:00", 1, 0, webhook,
                            secret, 0, 0.1, 99.0, 1, 60) == 0);
    CHECK(storage_event_append(absL, nowB - 5, "report_sent", "info",
                               "prior sent", NULL) == STORAGE_OK);
    CHECK(write_text_file(log, "") == 0);
    setenv("MTRTOOL_TEST_NOW_EPOCH", nowBstr, 1);
    const char *cli_event_only[] = {MTRTOOL_TEST_BIN, "report", "--config", cfgL,
                                    "--send", NULL};
    CHECK(run_mtrtool_capture_helper(cli_event_only, 5000, out, err, &code,
                                     &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "already sent") != NULL);
    CHECK(file_size_test(log) == 0);
    storage_state_t stL;
    CHECK(storage_state_load(absL, &stL) == STORAGE_OK);
    CHECK(strcmp(stL.last_report_date, "2026-12-22") == 0);
    unsetenv("MTRTOOL_TEST_NOW_EPOCH");

    /* Archive entry that is a symlink is replaced atomically without
       following/truncating its external target. */
    {
        char dirM[1024], absM[400], cfgM[1200], extarc[1200], arclink[1300];
        snprintf(dirM, sizeof(dirM), "%s/storageM", root);
        abs_from_cwd(dirM, absM, sizeof(absM));
        fmt_path_buf(cfgM, sizeof(cfgM), "%s/reportM.ini", root);
        CHECK(storage_ensure_dirs(absM, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absM, nowB, 300);
        fmt_path_buf(arclink, sizeof(arclink),
                     "%s/reports/report-20261222-1005.txt", absM);
        snprintf(extarc, sizeof(extarc), "%s/ext_archive.txt", root);
        CHECK(write_text_file(extarc, "EXTERNAL-ARCHIVE") == 0);
        CHECK(symlink(extarc, arclink) == 0);
        CHECK(write_role_config(cfgM, "en", absM, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        CHECK(config_load(cfgM, &cfg, cferr, sizeof(cferr)) == 0);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        CHECK(write_text_file(log, "") == 0);
        storage_state_init(&st);
        arc = report_attempt(&cfg, I18N_LANG_EN, nowB, &st, 0, &res);
        CHECK(arc == STORAGE_OK && res.sent == 1 && res.archived == 1);
        struct stat ast;
        CHECK(lstat(arclink, &ast) == 0 && S_ISREG(ast.st_mode));
        char abuf[8192];
        CHECK(read_text_file_test(arclink, abuf, sizeof(abuf)) > 0);
        CHECK(strstr(abuf, "Daily Health Report") != NULL);
        CHECK(read_text_file_test(extarc, abuf, sizeof(abuf)) > 0);
        CHECK(strcmp(abuf, "EXTERNAL-ARCHIVE") == 0);
        config_free(&cfg);
    }

    /* Cancellation first finalizes a completed-but-unpolled send: it must
       record delivery/state rather than mark it failed/canceled. */
    {
        char dirN[1024], absN[400], cfgN[1200], async_script[1200],
            logN[1200];
        snprintf(dirN, sizeof(dirN), "%s/storageN", root);
        abs_from_cwd(dirN, absN, sizeof(absN));
        fmt_path_buf(cfgN, sizeof(cfgN), "%s/reportN.ini", root);
        snprintf(async_script, sizeof(async_script), "%s/async_finish.sh",
                 root);
        snprintf(logN, sizeof(logN), "%s/async_finish.log", root);
        char sbuf[2048];
        snprintf(sbuf, sizeof(sbuf),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "sleep 0.25\nprintf '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n",
                 logN);
        CHECK(write_text_file(async_script, sbuf) == 0);
        CHECK(chmod(async_script, 0755) == 0);
        CHECK(storage_ensure_dirs(absN, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absN, nowB, 300);
        CHECK(write_role_config(cfgN, "en", absN, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        CHECK(config_load(cfgN, &cfg, cferr, sizeof(cferr)) == 0);
        CHECK(write_text_file(logN, "") == 0);
        setenv("MTRTOOL_CURL_PATH", async_script, 1);
        report_async_t actx;
        report_async_init(&actx);
        report_attempt_result_t ares;
        int brc = report_async_begin(&cfg, I18N_LANG_EN, nowB, 10, 0, 300, 3,
                                     0, &actx, &ares);
        CHECK(brc == STORAGE_OK);
        for (int i = 0; i < 300 && actx.phase != 2; i++) {
            (void)report_async_poll(&cfg, I18N_LANG_EN, nowB, &actx, &ares);
            usleep(10000);
        }
        CHECK(actx.phase == 2);
        CHECK(wait_file_contains(logN, "CALL", 2000));
        usleep(500000); /* curl has exited with success; not polled yet */
        report_async_cancel_at(&cfg, I18N_LANG_EN, nowB, &actx);
        storage_state_t stN;
        CHECK(storage_state_load(absN, &stN) == STORAGE_OK);
        CHECK(strcmp(stN.last_report_date, "2026-12-22") == 0);
        char rcpN[1200];
        fmt_path_buf(rcpN, sizeof(rcpN), "%s/report.receipt", absN);
        CHECK(file_exists_test(rcpN) == 1);
        char evN[1200], evNb[8192];
        fmt_path_buf(evN, sizeof(evN), "%s/events/events-20261222.log", absN);
        CHECK(read_text_file_test(evN, evNb, sizeof(evNb)) > 0);
        CHECK(strstr(evNb, "\"type\":\"report_sent\"") != NULL);
        CHECK(strstr(evNb, "\"type\":\"report_failed\"") == NULL);
        char logbufN[4096];
        CHECK(read_text_file_test(logN, logbufN, sizeof(logbufN)) > 0);
        CHECK(count_substr_test(logbufN, "CALL") == 1);
        /* restore normal fake curl script for later blocks */
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        config_free(&cfg);
    }

    /* CLI --send waits for the shared report lock instead of violating
       serialization. */
    char dirK[1024], absK[400], cfgK[1200];
    snprintf(dirK, sizeof(dirK), "%s/storageK", root);
    abs_from_cwd(dirK, absK, sizeof(absK));
    fmt_path_buf(cfgK, sizeof(cfgK), "%s/reportK.ini", root);
    CHECK(storage_ensure_dirs(absK, cerr, sizeof(cerr)) == STORAGE_OK);
    seed_host_day(absK, nowB, 300);
    CHECK(write_role_config(cfgK, "en", absK, 1, 300, "10:00", 1, 0, webhook,
                            secret, 0, 0.1, 99.0, 1, 60) == 0);
    CHECK(write_text_file(log, "") == 0);
    storage_lock_t rlock;
    CHECK(storage_report_lock_acquire(absK, 0, &rlock) == STORAGE_OK);
    setenv("MTRTOOL_TEST_NOW_EPOCH", nowBstr, 1);
    const char *cli_wait[] = {MTRTOOL_TEST_BIN, "report", "--config", cfgK,
                              "--send", NULL};
    pid_t wait_pid = spawn_capture_argv(cli_wait, out, err);
    CHECK(wait_pid > 0);
    usleep(300000);
    storage_lock_release(&rlock);
    CHECK(wait_child_exit(wait_pid, 6000, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(out, outbuf, sizeof(outbuf)) > 0);
    CHECK(strstr(outbuf, "report sent and archived at") != NULL);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(count_substr_test(logbuf, "[Content-Type: application/json]") == 1);
    unsetenv("MTRTOOL_TEST_NOW_EPOCH");

    /* No-data attempt: skipped + event; date is NOT marked as sent. */
    char dirD[1024], absD[400];
    snprintf(dirD, sizeof(dirD), "%s/storageD", root);
    abs_from_cwd(dirD, absD, sizeof(absD));
    CHECK(storage_ensure_dirs(absD, cerr, sizeof(cerr)) == STORAGE_OK);
    CHECK(write_role_config(cfgpath, "en", absD, 1, 300, "10:00", 1, 0,
                            webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
    CHECK(config_load(cfgpath, &cfg, cferr, sizeof(cferr)) == 0);
    CHECK(write_text_file(log, "") == 0);
    storage_state_init(&st);
    arc = report_attempt(&cfg, I18N_LANG_EN, nowA, &st, 0, &res);
    CHECK(arc == STORAGE_OK);
    CHECK(res.no_data == 1 && res.sent == 0 && res.archived == 0);
    CHECK(res.archive_path[0] == '\0');
    CHECK(st.last_report_date[0] == '\0');
    CHECK(strcmp(st.pending_report_date, "") == 0);
    char reportsD[1200];
    fmt_path_buf(reportsD, sizeof(reportsD), "%s/reports", absD);
    CHECK(count_dir_entries(reportsD) == 0);
    fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                 absD);
    CHECK(read_text_file_test(evpath, evbuf, sizeof(evbuf)) > 0);
    CHECK(strstr(evbuf, "\"type\":\"report_skipped\"") != NULL);
    CHECK(file_size_test(log) == 0);
    CHECK(report_should_attempt(&st, nowA + 10, 10, 0, 300, 3, today, &retry) ==
          1);
    config_free(&cfg);

    /* CLI: report prints only; --send archives/sends/updates state/events. */
    int64_t nowE = local_epoch(2026, 12, 22, 10, 5, 0);
    char dirE[1024], absE[400], cfgE[1200];
    snprintf(dirE, sizeof(dirE), "%s/storageE", root);
    abs_from_cwd(dirE, absE, sizeof(absE));
    fmt_path_buf(cfgE, sizeof(cfgE), "%s/reportE.ini", root);
    CHECK(storage_ensure_dirs(absE, cerr, sizeof(cerr)) == STORAGE_OK);
    seed_host_day(absE, nowE, 300);
    CHECK(write_role_config(cfgE, "zh", absE, 1, 300, "10:00", 1, 0, webhook,
                            secret, 0, 0.1, 99.0, 1, 60) == 0);
    char nowEstr[32];
    snprintf(nowEstr, sizeof(nowEstr), "%lld", (long long)nowE);
    setenv("MTRTOOL_TEST_NOW_EPOCH", nowEstr, 1);
    setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    unsetenv("FAKE_CURL_EXIT");
    const char *cli_print[] = {MTRTOOL_TEST_BIN, "report", "--config", cfgE, NULL};
    CHECK(run_mtrtool_capture_helper(cli_print, 5000, out, err, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(out, outbuf, sizeof(outbuf)) > 0);
    CHECK(strstr(outbuf, "mtrtool 每日体检报告") != NULL);
    CHECK(strstr(outbuf, "采样完整性") != NULL);
    char repdirE[1200], evdirE[1200], stateE[1200];
    fmt_path_buf(repdirE, sizeof(repdirE), "%s/reports", absE);
    fmt_path_buf(evdirE, sizeof(evdirE), "%s/events", absE);
    fmt_path_buf(stateE, sizeof(stateE), "%s/state", absE);
    CHECK(count_dir_entries(repdirE) == 0);
    CHECK(count_dir_entries(evdirE) == 0);
    CHECK(file_exists_test(stateE) == 0);

    CHECK(write_text_file(log, "") == 0);
    const char *cli_send[] = {MTRTOOL_TEST_BIN, "report", "--config", cfgE,
                              "--send", NULL};
    CHECK(run_mtrtool_capture_helper(cli_send, 5000, out, err, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(out, outbuf, sizeof(outbuf)) > 0);
    CHECK(strstr(outbuf, "报告已发送并归档到") != NULL);
    CHECK(strstr(outbuf, "report-20261222-1005.txt") != NULL);
    CHECK(file_exists_test(stateE) == 1);
    CHECK(storage_state_load(absE, &ondisk) == STORAGE_OK);
    CHECK(strcmp(ondisk.last_report_date, "2026-12-22") == 0);
    fmt_path_buf(evpath, sizeof(evpath), "%s/events-20261222.log", evdirE);
    CHECK(read_text_file_test(evpath, evbuf, sizeof(evbuf)) > 0);
    CHECK(strstr(evbuf, "\"type\":\"report_sent\"") != NULL);
    CHECK(strstr(evbuf, "每日体检报告已发送") != NULL);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(extract_body_from_log(logbuf, body, sizeof(body)) == 1);
    CHECK(json_is_valid(body));
    CHECK(strstr(body, "每日体检报告") != NULL);

    /* Manual --send on the same day is rejected (watermark check still
       applies to manual sends; only the daily_time schedule is bypassed). */
    CHECK(write_text_file(log, "") == 0);
    const char *cli_send_en[] = {MTRTOOL_TEST_BIN, "report", "--config", cfgE,
                                 "--send", "--lang", "en", NULL};
    CHECK(run_mtrtool_capture_helper(cli_send_en, 5000, out, err, &code, &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "already sent") != NULL);
    CHECK(file_size_test(log) == 0);
    /* Next local date is eligible again; --lang en overrides report/event
       text. */
    int64_t nowE2 = nowE + 86400;
    seed_host_day(absE, nowE2, 300);
    char nowE2str[32];
    snprintf(nowE2str, sizeof(nowE2str), "%lld", (long long)nowE2);
    setenv("MTRTOOL_TEST_NOW_EPOCH", nowE2str, 1);
    CHECK(run_mtrtool_capture_helper(cli_send_en, 5000, out, err, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(read_text_file_test(out, outbuf, sizeof(outbuf)) > 0);
    CHECK(strstr(outbuf, "report sent and archived at") != NULL);
    fmt_path_buf(evpath, sizeof(evpath), "%s/events-20261223.log", evdirE);
    CHECK(read_text_file_test(evpath, evbuf, sizeof(evbuf)) > 0);
    CHECK(strstr(evbuf, "daily health report sent") != NULL);
    setenv("MTRTOOL_TEST_NOW_EPOCH", nowEstr, 1);

    /* Missing webhook: archive written, report_failed event, exit 1. */
    char dirF[1024], absF[400], cfgF[1200];
    snprintf(dirF, sizeof(dirF), "%s/storageF", root);
    abs_from_cwd(dirF, absF, sizeof(absF));
    fmt_path_buf(cfgF, sizeof(cfgF), "%s/reportF.ini", root);
    CHECK(storage_ensure_dirs(absF, cerr, sizeof(cerr)) == STORAGE_OK);
    seed_host_day(absF, nowE, 300);
    CHECK(write_role_config(cfgF, "en", absF, 1, 300, "10:00", 1, 0, "", "", 0,
                            0.1, 99.0, 1, 60) == 0);
    CHECK(write_text_file(log, "") == 0);
    const char *cli_noweb[] = {MTRTOOL_TEST_BIN, "report", "--config", cfgF,
                               "--send", NULL};
    CHECK(run_mtrtool_capture_helper(cli_noweb, 5000, out, err, &code, &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "webhook is not configured") != NULL);
    char arcF[1200];
    fmt_path_buf(arcF, sizeof(arcF),
                 "%s/reports/report-20261222-1005.txt", absF);
    CHECK(file_exists_test(arcF) == 1);
    fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                 absF);
    CHECK(read_text_file_test(evpath, evbuf, sizeof(evbuf)) > 0);
    CHECK(strstr(evbuf, "\"type\":\"report_failed\"") != NULL);
    CHECK(storage_state_load(absF, &ondisk) == STORAGE_OK);
    CHECK(strcmp(ondisk.pending_report_date, "2026-12-22") == 0);
    CHECK(ondisk.report_fail_count == 1);
    CHECK(file_size_test(log) == 0);

    /* CLI no data: localized error (exit 1), skipped event, no archive. */
    char dirG[1024], absG[400], cfgG[1200];
    snprintf(dirG, sizeof(dirG), "%s/storageG", root);
    abs_from_cwd(dirG, absG, sizeof(absG));
    fmt_path_buf(cfgG, sizeof(cfgG), "%s/reportG.ini", root);
    CHECK(storage_ensure_dirs(absG, cerr, sizeof(cerr)) == STORAGE_OK);
    CHECK(write_role_config(cfgG, "en", absG, 1, 300, "10:00", 1, 0, webhook,
                            secret, 0, 0.1, 99.0, 1, 60) == 0);
    CHECK(write_text_file(log, "") == 0);
    const char *cli_nodata[] = {MTRTOOL_TEST_BIN, "report", "--config", cfgG, NULL};
    CHECK(run_mtrtool_capture_helper(cli_nodata, 5000, out, err, &code, &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "no history records") != NULL);
    const char *cli_nodata_send[] = {MTRTOOL_TEST_BIN, "report", "--config", cfgG,
                                     "--send", NULL};
    CHECK(run_mtrtool_capture_helper(cli_nodata_send, 5000, out, err, &code,
                                     &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "no history records") != NULL);
    fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                 absG);
    CHECK(read_text_file_test(evpath, evbuf, sizeof(evbuf)) > 0);
    CHECK(strstr(evbuf, "\"type\":\"report_skipped\"") != NULL);
    CHECK(file_size_test(log) == 0);
    char repdirG[1200];
    fmt_path_buf(repdirG, sizeof(repdirG), "%s/reports", absG);
    CHECK(count_dir_entries(repdirG) == 0);
    CHECK(storage_state_load(absG, &ondisk) == STORAGE_OK);
    CHECK(ondisk.last_report_date[0] == '\0');
    /* Later data the same day is still eligible (no-data skip did not mark
       the date as sent): a manual send succeeds and updates the watermark. */
    seed_host_day(absG, nowE, 300);
    CHECK(write_text_file(log, "") == 0);
    setenv("MTRTOOL_TEST_NOW_EPOCH", nowEstr, 1);
    setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    unsetenv("FAKE_CURL_EXIT");
    const char *cli_after_data[] = {MTRTOOL_TEST_BIN, "report", "--config", cfgG,
                                    "--send", NULL};
    CHECK(run_mtrtool_capture_helper(cli_after_data, 5000, out, err, &code,
                                     &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(storage_state_load(absG, &ondisk) == STORAGE_OK);
    CHECK(strcmp(ondisk.last_report_date, "2026-12-22") == 0);
    CHECK(count_dir_entries(repdirG) == 1);
    CHECK(read_text_file_test(log, logbuf, sizeof(logbuf)) > 0);
    CHECK(count_substr_test(logbuf, "[Content-Type: application/json]") == 1);

    /* CLI storage disabled: localized error, no directory created. */
    char dirH[1024], absH[400], cfgH[1200];
    snprintf(dirH, sizeof(dirH), "%s/storageH", root);
    abs_from_cwd(dirH, absH, sizeof(absH));
    fmt_path_buf(cfgH, sizeof(cfgH), "%s/reportH.ini", root);
    CHECK(write_role_config(cfgH, "en", absH, 0, 300, "10:00", 1, 0, webhook,
                            secret, 0, 0.1, 99.0, 1, 60) == 0);
    const char *cli_disabled[] = {MTRTOOL_TEST_BIN, "report", "--config", cfgH,
                                  "--send", NULL};
    CHECK(run_mtrtool_capture_helper(cli_disabled, 5000, out, err, &code,
                                     &sig));
    CHECK(code == 1 && sig == 0);
    CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
    CHECK(strstr(errbuf, "storage is disabled") != NULL);
    CHECK(file_exists_test(absH) == 0);

    /* ---- Round 3: cross-midnight delivery uses explicit report_date and
       must not suppress the next day's report. ---- */
    {
        char dirX[1024], absX[400], cfgX[1200];
        snprintf(dirX, sizeof(dirX), "%s/storageX", root);
        abs_from_cwd(dirX, absX, sizeof(absX));
        fmt_path_buf(cfgX, sizeof(cfgX), "%s/reportX.ini", root);
        CHECK(storage_ensure_dirs(absX, cerr, sizeof(cerr)) == STORAGE_OK);
        int64_t day1 = local_epoch(2026, 12, 22, 23, 59, 55);
        int64_t day2 = local_epoch(2026, 12, 23, 0, 0, 5);
        int64_t day2_due = local_epoch(2026, 12, 23, 10, 5, 0);
        seed_host_day(absX, day1, 300);
        CHECK(write_role_config(cfgX, "en", absX, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfgXv;
        CHECK(config_load(cfgX, &cfgXv, cferr, sizeof(cferr)) == 0);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        CHECK(write_text_file(log, "") == 0);
        report_async_t acx;
        report_async_init(&acx);
        report_attempt_result_t arx;
        int xrc = report_async_begin(&cfgXv, I18N_LANG_EN, day1, 10, 0, 300,
                                     3, 0, &acx, &arx);
        CHECK(xrc == STORAGE_OK && arx.in_flight);
        /* Poll preparation until report send starts; then let the curl finish
           but poll only with the next-day completion timestamp. */
        double tprep = test_mono_s();
        while (acx.phase != 2 &&
               (test_mono_s() - tprep) < 5.0) {
            (void)report_async_poll(&cfgXv, I18N_LANG_EN, day1, &acx, &arx);
            usleep(5000);
        }
        CHECK(acx.phase == 2);
        usleep(150000);
        int xdone = 0;
        double tcomp = test_mono_s();
        while (!xdone && (test_mono_s() - tcomp) < 5.0) {
            xdone = report_async_poll(&cfgXv, I18N_LANG_EN, day2, &acx,
                                      &arx);
            if (!xdone) usleep(5000);
        }
        CHECK(xdone == 1);
        CHECK(arx.sent == 1 && arx.state_save_failed == 0);
        storage_state_t xst;
        CHECK(storage_state_load(absX, &xst) == STORAGE_OK);
        CHECK(strcmp(xst.last_report_date, "2026-12-22") == 0);
        char xev[1300], xevbuf[8192];
        fmt_path_buf(xev, sizeof(xev), "%s/events/events-20261223.log", absX);
        CHECK(read_text_file_test(xev, xevbuf, sizeof(xevbuf)) > 0);
        CHECK(strstr(xevbuf, "\"type\":\"report_sent\"") != NULL);
        CHECK(strstr(xevbuf, "\"report_date\":\"2026-12-22\"") != NULL);
        char xrec[1300], xrecbuf[2048];
        fmt_path_buf(xrec, sizeof(xrec), "%s/report.receipt", absX);
        CHECK(read_text_file_test(xrec, xrecbuf, sizeof(xrecbuf)) > 0);
        CHECK(strstr(xrecbuf, "date=2026-12-22") != NULL);
        CHECK(strstr(xrecbuf, "archive=") != NULL);
        CHECK(strstr(xrecbuf, "reports/report-20261222-") != NULL);
        char tsneedle[64];
        snprintf(tsneedle, sizeof(tsneedle), "\"ts\":%lld",
                 (long long)day2);
        CHECK(strstr(xevbuf, tsneedle) != NULL);
        /* Reconciliation must keep the watermark at day1 (event ts is day2)
           so day2 10:05 is eligible to send. */
        CHECK(report_reconcile_startup(&cfgXv, I18N_LANG_EN, day2_due) ==
              STORAGE_OK);
        CHECK(storage_state_load(absX, &xst) == STORAGE_OK);
        CHECK(strcmp(xst.last_report_date, "2026-12-22") == 0);
        char todayX[16];
        int retryX = 0;
        CHECK(report_should_attempt(&xst, day2_due, 10, 0, 300, 3, todayX,
                                    &retryX) == 1);
        CHECK(strcmp(todayX, "2026-12-23") == 0);
        report_async_cancel(&cfgXv, I18N_LANG_EN, &acx);
        config_free(&cfgXv);
    }

    /* ---- Round 3: report_async_begin must not synchronously scan a huge
       event log or fsync; preparation/reconciliation is asynchronous. ---- */
    {
        char dirL[1024], absL[400], cfgL[1200], evL[1300];
        snprintf(dirL, sizeof(dirL), "%s/storageL2", root);
        abs_from_cwd(dirL, absL, sizeof(absL));
        fmt_path_buf(cfgL, sizeof(cfgL), "%s/reportL2.ini", root);
        CHECK(storage_ensure_dirs(absL, cerr, sizeof(cerr)) == STORAGE_OK);
        int64_t nowL = local_epoch(2026, 12, 22, 10, 5, 0);
        seed_host_day(absL, nowL, 300);
        fmt_path_buf(evL, sizeof(evL), "%s/events/events-20261222.log",
                     absL);
        FILE *hf = fopen(evL, "wb");
        CHECK(hf != NULL);
        if (hf) {
            (void)fchmod(fileno(hf), 0600);
            char line[160];
            int ln = snprintf(line, sizeof(line),
                              "{\"ts\":%lld,\"time\":\"2026-12-22T10:00:00+00:00\","
                              "\"type\":\"daemon_start\",\"level\":\"info\","
                              "\"message\":\"noise\"}\n",
                              (long long)(nowL - 100));
            char chunk[4096];
            size_t off = 0;
            while (off + (size_t)ln < sizeof(chunk)) {
                memcpy(chunk + off, line, (size_t)ln);
                off += (size_t)ln;
            }
            for (int i = 0; i < 12000; i++) {
                CHECK(fwrite(chunk, 1, off, hf) == off);
            }
            fclose(hf);
        }
        CHECK(write_role_config(cfgL, "en", absL, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfgLv;
        CHECK(config_load(cfgL, &cfgLv, cferr, sizeof(cferr)) == 0);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        CHECK(write_text_file(log, "") == 0);
        report_async_t acl;
        report_async_init(&acl);
        report_attempt_result_t arl;
        double tl0 = test_mono_s();
        int lrc = report_async_begin(&cfgLv, I18N_LANG_EN, nowL, 10, 0, 300,
                                     3, 0, &acl, &arl);
        double tlbegin = test_mono_s() - tl0;
        CHECK(lrc == STORAGE_OK && arl.in_flight);
        CHECK(tlbegin < 0.25);
        double tl1 = test_mono_s();
        report_async_cancel(&cfgLv, I18N_LANG_EN, &acl);
        CHECK(test_mono_s() - tl1 < 1.0);
        CHECK(file_size_test(log) == 0);
        config_free(&cfgLv);
    }

    /* ---- Round 3: state unwritable with durable receipt must not hold
       report.lock or block future daily reports; repair runs independently. */
    {
        char dirS[1024], absS[400], cfgS[1200], stateS[1300];
        snprintf(dirS, sizeof(dirS), "%s/storageS", root);
        abs_from_cwd(dirS, absS, sizeof(absS));
        fmt_path_buf(cfgS, sizeof(cfgS), "%s/reportS.ini", root);
        CHECK(storage_ensure_dirs(absS, cerr, sizeof(cerr)) == STORAGE_OK);
        int64_t d1 = local_epoch(2026, 12, 22, 10, 5, 0);
        int64_t d2 = local_epoch(2026, 12, 23, 10, 5, 0);
        seed_host_day(absS, d1, 300);
        seed_host_day(absS, d2, 300);
        fmt_path_buf(stateS, sizeof(stateS), "%s/state", absS);
        CHECK(mkdir(stateS, 0755) == 0);
        CHECK(write_role_config(cfgS, "en", absS, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfgSv;
        CHECK(config_load(cfgS, &cfgSv, cferr, sizeof(cferr)) == 0);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        CHECK(write_text_file(log, "") == 0);
        report_async_t acs;
        report_async_init(&acs);
        report_attempt_result_t ars;
        CHECK(report_async_begin(&cfgSv, I18N_LANG_EN, d1, 10, 0, 300, 3, 0,
                                 &acs, &ars) == STORAGE_OK);
        CHECK(async_poll_until_done(&cfgSv, I18N_LANG_EN, d1, &acs, &ars,
                                    6000));
        CHECK(ars.sent == 1 && ars.state_save_failed == 1);
        CHECK(acs.state_dirty == 1);
        storage_lock_t rlk;
        CHECK(storage_report_lock_acquire(absS, 0, &rlk) == STORAGE_OK);
        storage_lock_release(&rlk);
        CHECK(report_async_begin(&cfgSv, I18N_LANG_EN, d2, 10, 0, 300, 3, 0,
                                 &acs, &ars) == STORAGE_OK);
        CHECK(ars.in_flight == 1);
        CHECK(async_poll_until_done(&cfgSv, I18N_LANG_EN, d2, &acs, &ars,
                                    6000));
        CHECK(ars.sent == 1 && ars.state_save_failed == 1);
        CHECK(write_text_file(log, "") == 0 ||
              file_exists_test(log));
        char sreceipt[1300];
        fmt_path_buf(sreceipt, sizeof(sreceipt), "%s/report.receipt", absS);
        CHECK(read_text_file_test(sreceipt, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "2026-12-23") != NULL);
        CHECK(rmdir(stateS) == 0);
        double repair_start = test_mono_s();
        for (;;) {
            double elapsed_s = test_mono_s() - repair_start;
            int64_t mnow = d2 + 30 + (int64_t)elapsed_s;
            report_async_maintenance(&cfgSv, I18N_LANG_EN, mnow, &acs);
            if (file_exists_test(stateS) && !acs.state_dirty) break;
            if (elapsed_s * 1000.0 >= 6000.0) break;
            usleep(50000);
        }
        CHECK(file_exists_test(stateS) == 1);
        CHECK(acs.state_dirty == 0);
        storage_state_t sst;
        CHECK(storage_state_load(absS, &sst) == STORAGE_OK);
        CHECK(strcmp(sst.last_report_date, "2026-12-23") == 0);
        storage_lock_t rlk2;
        CHECK(storage_report_lock_acquire(absS, 0, &rlk2) == STORAGE_OK);
        storage_lock_release(&rlk2);
        report_async_cancel(&cfgSv, I18N_LANG_EN, &acs);
        config_free(&cfgSv);
    }

    /* ---- Round 9 date-keyed state: failed send + unwritable legacy state
       still commits a durable per-date failed record (backoff/count) and
       completes without blocking; a fresh context/restart enforces the
       per-date 300 s backoff and 3-attempt cap from the date record. ---- */
    {
        char dirT[1024], absT[400], cfgT[1200], stateT[1300], recT[1300];
        snprintf(dirT, sizeof(dirT), "%s/storageT", root);
        abs_from_cwd(dirT, absT, sizeof(absT));
        fmt_path_buf(cfgT, sizeof(cfgT), "%s/reportT.ini", root);
        CHECK(storage_ensure_dirs(absT, cerr, sizeof(cerr)) == STORAGE_OK);
        int64_t tnow = local_epoch(2026, 12, 22, 10, 5, 0);
        seed_host_day(absT, tnow, 300);
        fmt_path_buf(stateT, sizeof(stateT), "%s/state", absT);
        CHECK(mkdir(stateT, 0755) == 0);
        fmt_path_buf(recT, sizeof(recT), "%s/report-state/2026-12-22", absT);
        CHECK(write_role_config(cfgT, "en", absT, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfgTv;
        CHECK(config_load(cfgT, &cfgTv, cferr, sizeof(cferr)) == 0);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_EXIT", "1", 1);
        setenv("FAKE_CURL_BODY", "{\"code\":1,\"msg\":\"fail\"}", 1);
        CHECK(write_text_file(log, "") == 0);
        report_async_t act;
        report_async_init(&act);
        report_attempt_result_t art;
        CHECK(report_async_begin(&cfgTv, I18N_LANG_EN, tnow, 10, 0, 300, 3,
                                 0, &act, &art) == STORAGE_OK);
        CHECK(async_poll_until_done(&cfgTv, I18N_LANG_EN, tnow, &act, &art,
                                    6000));
        CHECK(art.sent == 0 && art.state_save_failed == 1);
        CHECK(act.state.report_fail_count == 1);
        CHECK(strcmp(act.state.pending_report_date, "2026-12-22") == 0);
        CHECK(act.state.report_last_attempt_epoch >= tnow);
        char rbufT[1024];
        CHECK(read_text_file_test(recT, rbufT, sizeof(rbufT)) > 0);
        CHECK(strstr(rbufT, "status=failed") != NULL);
        CHECK(strstr(rbufT, "attempt=1") != NULL);
        CHECK(act.in_flight == 0);
        storage_lock_t rlkT;
        storage_lock_init(&rlkT);
        CHECK(storage_report_lock_acquire(absT, 0, &rlkT) == STORAGE_OK);
        storage_lock_release(&rlkT);
        /* Immediate retry inside 300s backoff must be suppressed in memory. */
        int trc = report_async_begin(&cfgTv, I18N_LANG_EN, tnow + 10, 10, 0,
                                     300, 3, 0, &act, &art);
        CHECK(trc == 0 && art.attempted == 0);
        CHECK(act.state.report_fail_count == 1);
        for (int attempt = 2; attempt <= 3; attempt++) {
            int64_t at = tnow + (int64_t)(attempt - 1) * 300;
            CHECK(report_async_begin(&cfgTv, I18N_LANG_EN, at, 10, 0, 300,
                                     3, 0, &act, &art) == STORAGE_OK);
            CHECK(async_poll_until_done(&cfgTv, I18N_LANG_EN, at, &act,
                                        &art, 6000));
            CHECK(art.sent == 0 && art.state_save_failed == 1);
            CHECK(act.state.report_fail_count == attempt);
            CHECK(read_text_file_test(recT, rbufT, sizeof(rbufT)) > 0);
            char aneedle[32];
            snprintf(aneedle, sizeof(aneedle), "attempt=%d", attempt);
            CHECK(strstr(rbufT, aneedle) != NULL);
        }
        CHECK(act.state.report_fail_count == 3);
        /* Fourth attempt is blocked by max_attempts. */
        CHECK(report_async_begin(&cfgTv, I18N_LANG_EN, tnow + 900, 10, 0,
                                 300, 3, 0, &act, &art) == 0);
        CHECK(art.attempted == 0);
        char tlogbuf[65536];
        CHECK(read_text_file_test(log, tlogbuf, sizeof(tlogbuf)) > 0);
        CHECK(count_substr_test(tlogbuf, "[Content-Type: application/json]") ==
              3);
        /* Fresh context (simulated restart; legacy state unavailable) still
           enforces cap from the per-date record. */
        report_async_t act2;
        report_async_init(&act2);
        CHECK(report_async_begin(&cfgTv, I18N_LANG_EN, tnow + 900, 10, 0,
                                 300, 3, 0, &act2, &art) == STORAGE_OK);
        CHECK(async_poll_until_done(&cfgTv, I18N_LANG_EN, tnow + 900, &act2,
                                    &art, 6000));
        CHECK(art.attempted == 0 && art.sent == 0);
        CHECK(read_text_file_test(log, tlogbuf, sizeof(tlogbuf)) > 0);
        CHECK(count_substr_test(tlogbuf, "[Content-Type: application/json]") ==
              3);
        report_async_cancel(&cfgTv, I18N_LANG_EN, &act2);
        report_async_cancel(&cfgTv, I18N_LANG_EN, &act);
        config_free(&cfgTv);
    }

    /* ---- Round 4 P2-3/P2-4: incomplete report_sent lines never advance the
       watermark, and an unreadable old log must not hide newer delivery
       evidence (or let an incomplete scan assert "not sent"). ---- */
    {
        char dirQ[1024], absQ[400], cfgQ[1200];
        snprintf(dirQ, sizeof(dirQ), "%s/storageQ", root);
        abs_from_cwd(dirQ, absQ, sizeof(absQ));
        fmt_path_buf(cfgQ, sizeof(cfgQ), "%s/reportQ.ini", root);
        CHECK(storage_ensure_dirs(absQ, cerr, sizeof(cerr)) == STORAGE_OK);
        int64_t day2_q = local_epoch(2026, 12, 23, 10, 5, 0);
        seed_host_day(absQ, day2_q, 300);
        CHECK(write_role_config(cfgQ, "en", absQ, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfgQv;
        CHECK(config_load(cfgQ, &cfgQv, cferr, sizeof(cferr)) == 0);
        char qev[1300], qpart[512];
        fmt_path_buf(qev, sizeof(qev), "%s/events/events-20261223.log", absQ);
        int64_t qts = local_epoch(2026, 12, 23, 0, 0, 5);
        snprintf(qpart, sizeof(qpart),
                 "{\"ts\":%lld,\"time\":\"2026-12-23T00:00:05+08:00\","
                 "\"type\":\"report_sent\"",
                 (long long)qts);
        CHECK(write_text_file(qev, qpart) == 0);
        CHECK(report_reconcile_startup(&cfgQv, I18N_LANG_EN, day2_q) ==
              STORAGE_OK);
        storage_state_t qst;
        CHECK(storage_state_load(absQ, &qst) == STORAGE_OK);
        CHECK(qst.last_report_date[0] == '\0');
        char qtoday[16];
        int qretry = 0;
        CHECK(report_should_attempt(&qst, day2_q, 10, 0, 300, 3, qtoday,
                                    &qretry) == 1);
        /* A complete-looking line missing required event fields is also not
           accepted as delivery proof. */
        char qshort[512];
        snprintf(qshort, sizeof(qshort),
                 "{\"ts\":%lld,\"time\":\"2026-12-23T00:00:05+08:00\","
                 "\"type\":\"report_sent\"}\n",
                 (long long)qts);
        CHECK(write_text_file(qev, qshort) == 0);
        CHECK(report_reconcile_startup(&cfgQv, I18N_LANG_EN, day2_q) ==
              STORAGE_OK);
        CHECK(storage_state_load(absQ, &qst) == STORAGE_OK);
        CHECK(qst.last_report_date[0] == '\0');
        /* Malformed top-level JSON, wrong field types and invalid calendar
           dates must all be rejected as delivery proof. */
        {
            char badev[1536];
            const char *baddates[] = {"2026-02-30", "2025-02-29", "2026-13-01",
                                      "2026-04-31", "2026-00-10", "2026-01-00"};
            for (size_t bi = 0; bi < sizeof(baddates) / sizeof(baddates[0]);
                 bi++) {
                snprintf(badev, sizeof(badev),
                         "{\"ts\":%lld,\"time\":\"2026-12-23T00:00:05+08:00\","
                         "\"type\":\"report_sent\",\"level\":\"info\","
                         "\"message\":\"x\",\"report_date\":\"%s\"}\n",
                         (long long)qts, baddates[bi]);
                CHECK(write_text_file(qev, badev) == 0);
                CHECK(report_reconcile_startup(&cfgQv, I18N_LANG_EN, day2_q) ==
                      STORAGE_OK);
                CHECK(storage_state_load(absQ, &qst) == STORAGE_OK);
                CHECK(qst.last_report_date[0] == '\0');
            }
            const char *badlines[] = {
                "{\"ts\":1,\"time\":\"t\",\"type\":\"report_sent\","
                "\"level\":\"info\",\"message\":\"x\"} trailing\n",
                "[{\"ts\":1,\"time\":\"t\",\"type\":\"report_sent\","
                "\"level\":\"info\",\"message\":\"x\"}]\n",
                "{\"ts\":1,\"time\":\"t\",\"type\":1,\"level\":\"info\","
                "\"message\":\"x\"}\n",
                "{\"ts\":\"1\",\"time\":\"t\",\"type\":\"report_sent\","
                "\"level\":\"info\",\"message\":\"x\"}\n",
                "{\"ts\":1.5,\"time\":\"t\",\"type\":\"report_sent\","
                "\"level\":\"info\",\"message\":\"x\"}\n",
                "{\"ts\":1,\"time\":\"t\",\"type\":\"report_sent\","
                "\"level\":\"info\"}\n",
                "{\"ts\":1,\"time\":\"t\",\"type\":\"report_sent\","
                "\"level\":\"info\",\"message\":\"x\",\"report_date\":20261222}\n",
                "{\"ts\":1,\"time\":\"t\",\"type\":\"report_sent\","
                "\"type\":\"report_sent\",\"level\":\"info\",\"message\":\"x\"}\n",
                "{\"ts\":1,\"time\":\"t\",\"type\":\"report_sent\","
                "\"level\":\"info\",\"message\":\"x\",}\n",
                "{\"ts\":1,\"time\":\"t\",\"type\":\"report_sent\","
                "\"level\":\"info\",\"message\":\"\\q\"}\n",
            };
            for (size_t bi = 0; bi < sizeof(badlines) / sizeof(badlines[0]);
                 bi++) {
                CHECK(write_text_file(qev, badlines[bi]) == 0);
                CHECK(report_reconcile_startup(&cfgQv, I18N_LANG_EN, day2_q) ==
                      STORAGE_OK);
                CHECK(storage_state_load(absQ, &qst) == STORAGE_OK);
                CHECK(qst.last_report_date[0] == '\0');
            }
            /* A valid leap-day date is accepted. */
            int64_t leap_ts = local_epoch(2024, 2, 29, 10, 0, 0);
            int64_t leap_due = local_epoch(2024, 3, 1, 10, 5, 0);
            char leapev[1400], leapline[512];
            fmt_path_buf(leapev, sizeof(leapev),
                         "%s/events/events-20240229.log", absQ);
            snprintf(leapline, sizeof(leapline),
                     "{\"ts\":%lld,\"time\":\"2024-02-29T10:00:00+08:00\","
                     "\"type\":\"report_sent\",\"level\":\"info\","
                     "\"message\":\"leap\",\"report_date\":\"2024-02-29\"}\n",
                     (long long)leap_ts);
            CHECK(write_text_file(leapev, leapline) == 0);
            CHECK(report_reconcile_startup(&cfgQv, I18N_LANG_EN, leap_due) ==
                  STORAGE_OK);
            CHECK(storage_state_load(absQ, &qst) == STORAGE_OK);
            CHECK(strcmp(qst.last_report_date, "2024-02-29") == 0);
            CHECK(write_text_file(qev, "") == 0);
        }
        config_free(&cfgQv);

        /* Old log unreadable + newer log carries report_sent. */
        char dirR[1024], absR[400], cfgR[1200], oldR[1300], newR[1300];
        snprintf(dirR, sizeof(dirR), "%s/storageR4", root);
        abs_from_cwd(dirR, absR, sizeof(absR));
        fmt_path_buf(cfgR, sizeof(cfgR), "%s/reportR4.ini", root);
        CHECK(storage_ensure_dirs(absR, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absR, day2_q, 300);
        CHECK(write_role_config(cfgR, "en", absR, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfgRv;
        CHECK(config_load(cfgR, &cfgRv, cferr, sizeof(cferr)) == 0);
        fmt_path_buf(oldR, sizeof(oldR), "%s/events/events-20261222.log",
                     absR);
        fmt_path_buf(newR, sizeof(newR), "%s/events/events-20261223.log",
                     absR);
        CHECK(write_text_file(oldR, "{\"ts\":1}\n") == 0);
        CHECK(chmod(oldR, 0000) == 0);
        storage_event_extra_t rex;
        memset(&rex, 0, sizeof(rex));
        rex.has_report_date = 1;
        rex.report_date = "2026-12-23";
        CHECK(storage_event_append(absR, day2_q - 60, "report_sent", "info",
                                   "daily health report sent", &rex) ==
              STORAGE_OK);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        CHECK(write_text_file(log, "") == 0);
        storage_state_t rstate;
        report_attempt_result_t rres4;
        storage_state_init(&rstate);
        CHECK(report_attempt(&cfgRv, I18N_LANG_EN, day2_q, &rstate, 0,
                             &rres4) == STORAGE_OK);
        CHECK(rres4.already_sent == 1 && rres4.sent == 0);
        CHECK(file_size_test(log) == 0);
        CHECK(storage_state_load(absR, &rstate) == STORAGE_OK);
        CHECK(strcmp(rstate.last_report_date, "2026-12-23") == 0);
        char r4evbuf[8192];
        CHECK(read_text_file_test(newR, r4evbuf, sizeof(r4evbuf)) > 0);
        CHECK(strstr(r4evbuf, "\"type\":\"storage_error\"") != NULL);
        CHECK(strstr(r4evbuf, "event log scan incomplete") != NULL);
        CHECK(chmod(oldR, 0600) == 0);

        /* Incomplete scan with no delivery proof must not send (conservative)
           and records a storage_error event. */
        char dirU[1024], absU[400], cfgU[1200], oldU[1300], newU[1300];
        snprintf(dirU, sizeof(dirU), "%s/storageU4", root);
        abs_from_cwd(dirU, absU, sizeof(absU));
        fmt_path_buf(cfgU, sizeof(cfgU), "%s/reportU4.ini", root);
        CHECK(storage_ensure_dirs(absU, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absU, day2_q, 300);
        CHECK(write_role_config(cfgU, "en", absU, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfgUv;
        CHECK(config_load(cfgU, &cfgUv, cferr, sizeof(cferr)) == 0);
        fmt_path_buf(oldU, sizeof(oldU), "%s/events/events-20261222.log",
                     absU);
        fmt_path_buf(newU, sizeof(newU), "%s/events/events-20261223.log",
                     absU);
        CHECK(write_text_file(oldU, "{\"ts\":1}\n") == 0);
        CHECK(chmod(oldU, 0000) == 0);
        CHECK(write_text_file(log, "") == 0);
        storage_state_init(&rstate);
        memset(&rres4, 0, sizeof(rres4));
        CHECK(report_attempt(&cfgUv, I18N_LANG_EN, day2_q, &rstate, 0,
                             &rres4) == STORAGE_OK);
        CHECK(rres4.sent == 0);
        CHECK(strstr(rres4.error, "scan incomplete") != NULL);
        CHECK(file_size_test(log) == 0);
        CHECK(write_text_file(log, "") == 0);
        CHECK(read_text_file_test(newU, r4evbuf, sizeof(r4evbuf)) > 0);
        CHECK(strstr(r4evbuf, "\"type\":\"storage_error\"") != NULL);
        CHECK(chmod(oldU, 0600) == 0);
        config_free(&cfgUv);
        config_free(&cfgRv);
    }

    /* ---- Round 4 P2-9: a failed send must not be reported as "delivered"
       when state persistence also fails; delivery result and state-save
       failure are reported separately (direct API + CLI). ---- */
    {
        char dirF4[1024], absF4[400], cfgF4[1200], stateF4[1300];
        snprintf(dirF4, sizeof(dirF4), "%s/storageF4", root);
        abs_from_cwd(dirF4, absF4, sizeof(absF4));
        fmt_path_buf(cfgF4, sizeof(cfgF4), "%s/reportF4.ini", root);
        CHECK(storage_ensure_dirs(absF4, cerr, sizeof(cerr)) == STORAGE_OK);
        int64_t nowF4 = local_epoch(2026, 12, 22, 10, 5, 0);
        seed_host_day(absF4, nowF4, 300);
        fmt_path_buf(stateF4, sizeof(stateF4), "%s/state", absF4);
        CHECK(mkdir(stateF4, 0755) == 0);
        CHECK(write_role_config(cfgF4, "en", absF4, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfgF4v;
        CHECK(config_load(cfgF4, &cfgF4v, cferr, sizeof(cferr)) == 0);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_EXIT", "1", 1);
        setenv("FAKE_CURL_BODY", "{\"code\":1,\"msg\":\"fail\"}", 1);
        CHECK(write_text_file(log, "") == 0);
        storage_state_t stF4;
        report_attempt_result_t resF4;
        storage_state_init(&stF4);
        memset(&resF4, 0, sizeof(resF4));
        int rcF4 = report_attempt(&cfgF4v, I18N_LANG_EN, nowF4, &stF4, 0,
                                  &resF4);
        CHECK(rcF4 == STORAGE_OK);
        CHECK(resF4.sent == 0 && resF4.state_save_failed == 1);
        CHECK(strstr(resF4.error, "curl exit code 1") != NULL);
        CHECK(strstr(resF4.error, "delivered") == NULL);
        CHECK(resF4.state_error[0] != '\0');
        /* CLI: exit 1 with failed + state save wording, never delivered. */
        /* Pending failed-attempt record preserves the 300 s backoff
           (round 8 P1); advance past it to exercise the CLI error wording. */
        char nowF4str[32];
        snprintf(nowF4str, sizeof(nowF4str), "%lld",
                 (long long)(nowF4 + 300));
        setenv("MTRTOOL_TEST_NOW_EPOCH", nowF4str, 1);
        CHECK(write_text_file(log, "") == 0);
        const char *cli_f4[] = {MTRTOOL_TEST_BIN, "report", "--config", cfgF4,
                                "--send", NULL};
        CHECK(run_mtrtool_capture_helper(cli_f4, 5000, out, err, &code,
                                         &sig));
        CHECK(code == 1 && sig == 0);
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "report send failed") != NULL);
        CHECK(strstr(errbuf, "state save also failed") != NULL);
        CHECK(strstr(errbuf, "delivered") == NULL);
        unsetenv("MTRTOOL_TEST_NOW_EPOCH");
        config_free(&cfgF4v);
    }

    /* ---- Round 4 P2-8: shutdown finalization uses current wall time for
       the delivery event timestamp while keeping the scheduled report_date. */
    {
        char dirA4[1024], absA4[400], cfgA4[1200];
        snprintf(dirA4, sizeof(dirA4), "%s/storageA4", root);
        abs_from_cwd(dirA4, absA4, sizeof(absA4));
        fmt_path_buf(cfgA4, sizeof(cfgA4), "%s/reportA4.ini", root);
        CHECK(storage_ensure_dirs(absA4, cerr, sizeof(cerr)) == STORAGE_OK);
        int64_t d1 = local_epoch(2026, 12, 22, 23, 59, 55);
        int64_t d2 = local_epoch(2026, 12, 23, 0, 0, 5);
        seed_host_day(absA4, d1, 300);
        CHECK(write_role_config(cfgA4, "en", absA4, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfgA4v;
        CHECK(config_load(cfgA4, &cfgA4v, cferr, sizeof(cferr)) == 0);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        CHECK(write_text_file(log, "") == 0);
        report_async_t ac4;
        report_async_init(&ac4);
        report_attempt_result_t ar4;
        CHECK(report_async_begin(&cfgA4v, I18N_LANG_EN, d1, 10, 0, 300, 3,
                                 0, &ac4, &ar4) == STORAGE_OK);
        double tp4 = test_mono_s();
        while (ac4.phase != 2 && (test_mono_s() - tp4) < 5.0) {
            (void)report_async_poll(&cfgA4v, I18N_LANG_EN, d1, &ac4, &ar4);
            usleep(5000);
        }
        CHECK(ac4.phase == 2);
        CHECK(wait_file_contains(log, "Content-Type: application/json", 2000));
        usleep(150000); /* curl finished successfully but not polled */
        report_async_cancel_at(&cfgA4v, I18N_LANG_EN, d2, &ac4);
        storage_state_t stA4;
        CHECK(storage_state_load(absA4, &stA4) == STORAGE_OK);
        CHECK(strcmp(stA4.last_report_date, "2026-12-22") == 0);
        char evA4[1300], evA4buf[8192];
        fmt_path_buf(evA4, sizeof(evA4), "%s/events/events-20261223.log",
                     absA4);
        CHECK(read_text_file_test(evA4, evA4buf, sizeof(evA4buf)) > 0);
        CHECK(strstr(evA4buf, "\"type\":\"report_sent\"") != NULL);
        CHECK(strstr(evA4buf, "\"report_date\":\"2026-12-22\"") != NULL);
        char tsneedle4[64];
        snprintf(tsneedle4, sizeof(tsneedle4), "\"ts\":%lld",
                 (long long)d2);
        CHECK(strstr(evA4buf, tsneedle4) != NULL);
        char evA4old[1300], evA4oldbuf[4096];
        fmt_path_buf(evA4old, sizeof(evA4old), "%s/events/events-20261222.log",
                     absA4);
        CHECK(!file_exists_test(evA4old) ||
              read_text_file_test(evA4old, evA4oldbuf,
                                  sizeof(evA4oldbuf)) <= 0 ||
              strstr(evA4oldbuf, "\"type\":\"report_sent\"") == NULL);
        report_async_cancel(&cfgA4v, I18N_LANG_EN, &ac4);
        config_free(&cfgA4v);
    }

    /* ---- Round 6 P1-1: if finalizer worker launch keeps failing, cancel
       must synchronously persist receipt/state proof before releasing; a
       fresh same-day attempt then suppresses resend. ---- */
    {
        char wdDir[1024], wdAbs[400], wdCfg[1200], wdScript[1200],
            wdLog[1200], wdRcp[1300];
        snprintf(wdDir, sizeof(wdDir), "%s/storageWD", root);
        abs_from_cwd(wdDir, wdAbs, sizeof(wdAbs));
        fmt_path_buf(wdCfg, sizeof(wdCfg), "%s/reportWD.ini", root);
        fmt_path_buf(wdScript, sizeof(wdScript), "%s/curl_wd.sh", root);
        fmt_path_buf(wdLog, sizeof(wdLog), "%s/curl_wd.log", root);
        CHECK(storage_ensure_dirs(wdAbs, cerr, sizeof(cerr)) == STORAGE_OK);
        int64_t wdNow = local_epoch(2026, 12, 22, 12, 0, 0);
        seed_host_day(wdAbs, wdNow, 300);
        CHECK(write_role_config(wdCfg, "en", wdAbs, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t wdCfgV;
        CHECK(config_load(wdCfg, &wdCfgV, cferr, sizeof(cferr)) == 0);
        char wsbuf[2048];
        snprintf(wsbuf, sizeof(wsbuf),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "printf '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n",
                 wdLog);
        CHECK(write_text_file(wdScript, wsbuf) == 0);
        CHECK(chmod(wdScript, 0755) == 0);
        CHECK(write_text_file(wdLog, "") == 0);
        saved_env_t sWDcurl = save_env_var("MTRTOOL_CURL_PATH");
        saved_env_t sWDfail =
            save_env_var("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT");
        setenv("MTRTOOL_CURL_PATH", wdScript, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        report_async_t ctxWD;
        report_async_init(&ctxWD);
        report_attempt_result_t resWD;
        CHECK(report_async_begin(&wdCfgV, I18N_LANG_EN, wdNow, 10, 0, 300,
                                 3, 0, &ctxWD, &resWD) == STORAGE_OK);
        double wdt = test_mono_s();
        while (ctxWD.phase != 2 && (test_mono_s() - wdt) < 5.0) {
            (void)report_async_poll(&wdCfgV, I18N_LANG_EN, wdNow, &ctxWD,
                                    &resWD);
            usleep(5000);
        }
        CHECK(ctxWD.phase == 2);
        CHECK(wait_file_contains(wdLog, "CALL", 2000));
        usleep(150000);
        setenv("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT", "100", 1);
        CHECK(report_async_cancel_at(&wdCfgV, I18N_LANG_EN, wdNow, &ctxWD) ==
              STORAGE_OK);
        unsetenv("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT");
        fmt_path_buf(wdRcp, sizeof(wdRcp), "%s/report.receipt", wdAbs);
        CHECK(file_exists_test(wdRcp) == 1);
        storage_state_t wdSt;
        CHECK(storage_state_load(wdAbs, &wdSt) == STORAGE_OK);
        CHECK(strcmp(wdSt.last_report_date, "2026-12-22") == 0);
        /* Fresh context same day: disk receipt/state proof suppresses resend. */
        CHECK(write_text_file(wdLog, "") == 0);
        report_async_init(&ctxWD);
        memset(&resWD, 0, sizeof(resWD));
        CHECK(report_async_begin(&wdCfgV, I18N_LANG_EN, wdNow, 10, 0, 300,
                                 3, 0, &ctxWD, &resWD) == STORAGE_OK);
        CHECK(async_poll_until_done(&wdCfgV, I18N_LANG_EN, wdNow, &ctxWD,
                                    &resWD, 5000));
        CHECK(resWD.already_sent == 1 && resWD.sent == 0);
        CHECK(file_size_test(wdLog) == 0);
        report_async_cancel(&wdCfgV, I18N_LANG_EN, &ctxWD);
        restore_env_var("MTRTOOL_CURL_PATH", &sWDcurl);
        restore_env_var("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT", &sWDfail);
        config_free(&wdCfgV);
    }

    /* ---- Round 5 P1-1: no-data skip event persistence also runs in the
       async finalize worker; an occupied event lock cannot block poll/cancel. */
    {
        char dirN5[1024], absN5[400], cfgN5[1200], evN5[1300];
        snprintf(dirN5, sizeof(dirN5), "%s/storageN5", root);
        abs_from_cwd(dirN5, absN5, sizeof(absN5));
        fmt_path_buf(cfgN5, sizeof(cfgN5), "%s/reportN5.ini", root);
        CHECK(storage_ensure_dirs(absN5, cerr, sizeof(cerr)) == STORAGE_OK);
        int64_t nowN5 = local_epoch(2026, 12, 22, 10, 5, 0);
        CHECK(write_role_config(cfgN5, "en", absN5, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfgN5v;
        CHECK(config_load(cfgN5, &cfgN5v, cferr, sizeof(cferr)) == 0);
        fmt_path_buf(evN5, sizeof(evN5), "%s/events/events-20261222.log",
                     absN5);
        CHECK(write_text_file(evN5, "{\"seed\":1}\n") == 0);
        char barrierN5[1200], readyN5[1300];
        fmt_path_buf(barrierN5, sizeof(barrierN5), "%s/nodata_barrier", root);
        CHECK(mkdir(barrierN5, 0755) == 0);
        fmt_path_buf(readyN5, sizeof(readyN5), "%s/ready", barrierN5);
        saved_env_t sbN5 = save_env_var("MTRTOOL_TEST_FINALIZE_BARRIER");
        setenv("MTRTOOL_TEST_FINALIZE_BARRIER", barrierN5, 1);
        int evfd = open(evN5, O_RDWR | O_CLOEXEC);
        CHECK(evfd >= 0);
        if (evfd >= 0) CHECK(flock(evfd, LOCK_EX) == 0);
        report_async_t ctxN5;
        report_async_init(&ctxN5);
        report_attempt_result_t resN5;
        CHECK(report_async_begin(&cfgN5v, I18N_LANG_EN, nowN5, 10, 0, 300,
                                 3, 0, &ctxN5, &resN5) == STORAGE_OK);
        double tN5 = test_mono_s();
        int ready_seen = 0;
        while ((test_mono_s() - tN5) < 5.0) {
            double p0 = test_mono_s();
            int done = report_async_poll(&cfgN5v, I18N_LANG_EN, nowN5,
                                         &ctxN5, &resN5);
            double pdt = test_mono_s() - p0;
            CHECK(pdt < 0.2);
            if (done) break;
            if (access(readyN5, F_OK) == 0) {
                ready_seen = 1;
                break;
            }
            usleep(5000);
        }
        CHECK(ready_seen == 1);
        CHECK(ctxN5.in_flight == 1);
        /* Event lock still held: skipped-event finalize is blocked in worker,
           poll returns quickly, and cancel kills/reaps promptly. */
        double tcan = test_mono_s();
        report_async_cancel_at(&cfgN5v, I18N_LANG_EN, nowN5, &ctxN5);
        CHECK(test_mono_s() - tcan < 1.0);
        if (evfd >= 0) {
            CHECK(flock(evfd, LOCK_UN) == 0);
            close(evfd);
        }
        restore_env_var("MTRTOOL_TEST_FINALIZE_BARRIER", &sbN5);
        /* With a free event log, the same no-data path completes as skipped
         * without touching state. */
        report_async_init(&ctxN5);
        memset(&resN5, 0, sizeof(resN5));
        CHECK(report_async_begin(&cfgN5v, I18N_LANG_EN, nowN5, 10, 0, 300,
                                 3, 0, &ctxN5, &resN5) == STORAGE_OK);
        CHECK(async_poll_until_done(&cfgN5v, I18N_LANG_EN, nowN5, &ctxN5,
                                    &resN5, 6000));
        CHECK(resN5.no_data == 1 && resN5.sent == 0);
        storage_state_t stN5;
        CHECK(storage_state_load(absN5, &stN5) == STORAGE_OK);
        CHECK(stN5.last_report_date[0] == '\0');
        char evN5buf[4096];
        CHECK(read_text_file_test(evN5, evN5buf, sizeof(evN5buf)) > 0);
        CHECK(strstr(evN5buf, "\"type\":\"report_skipped\"") != NULL);
        report_async_cancel(&cfgN5v, I18N_LANG_EN, &ctxN5);
        config_free(&cfgN5v);
    }

    /* ---- Round 6 P1-3: not-due scheduling is a pure local cache check: no
       report.lock open/PID write, state load, or storage I/O. ---- */
    {
        char ndDir[1024], ndAbs[400], ndCfg[1200], ndState[1300];
        char ndLock[1300], ndBarrier[1200], ndReady[1300];
        snprintf(ndDir, sizeof(ndDir), "%s/storageND", root);
        abs_from_cwd(ndDir, ndAbs, sizeof(ndAbs));
        fmt_path_buf(ndCfg, sizeof(ndCfg), "%s/reportND.ini", root);
        CHECK(storage_ensure_dirs(ndAbs, cerr, sizeof(cerr)) == STORAGE_OK);
        int64_t ndNow = local_epoch(2026, 12, 22, 9, 0, 0);
        seed_host_day(ndAbs, ndNow, 300);
        fmt_path_buf(ndState, sizeof(ndState), "%s/state", ndAbs);
        CHECK(write_text_file(ndState,
                              "last_report_date=2026-12-21\n"
                              "pending_report_date=\n"
                              "report_fail_count=0\n"
                              "report_last_attempt_epoch=0\n") == 0);
        CHECK(write_role_config(ndCfg, "en", ndAbs, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t ndCfgV;
        CHECK(config_load(ndCfg, &ndCfgV, cferr, sizeof(cferr)) == 0);
        fmt_path_buf(ndBarrier, sizeof(ndBarrier), "%s/nd_barrier", root);
        CHECK(mkdir(ndBarrier, 0755) == 0);
        fmt_path_buf(ndReady, sizeof(ndReady), "%s/started", ndBarrier);
        saved_env_t sNDdelay = save_env_var("MTRTOOL_TEST_STATE_LOAD_DELAY_MS");
        saved_env_t sNDbar = save_env_var("MTRTOOL_TEST_STATE_LOAD_BARRIER");
        setenv("MTRTOOL_TEST_STATE_LOAD_DELAY_MS", "1500", 1);
        setenv("MTRTOOL_TEST_STATE_LOAD_BARRIER", ndBarrier, 1);
        report_async_t ctxND;
        report_async_init(&ctxND);
        report_attempt_result_t resND;
        double ndT0 = test_mono_s();
        int ndRc = report_async_begin(&ndCfgV, I18N_LANG_EN, ndNow, 10, 0,
                                      300, 3, 0, &ctxND, &resND);
        double ndElapsed = test_mono_s() - ndT0;
        CHECK(ndRc == 0 && resND.attempted == 0);
        CHECK(ndElapsed < 0.15);
        CHECK(access(ndReady, F_OK) != 0);
        CHECK(ctxND.in_flight == 0 && ctxND.phase == 0);
        fmt_path_buf(ndLock, sizeof(ndLock), "%s/report.lock", ndAbs);
        CHECK(file_exists_test(ndLock) == 0);
        unsetenv("MTRTOOL_TEST_STATE_LOAD_DELAY_MS");
        unsetenv("MTRTOOL_TEST_STATE_LOAD_BARRIER");
        restore_env_var("MTRTOOL_TEST_STATE_LOAD_DELAY_MS", &sNDdelay);
        restore_env_var("MTRTOOL_TEST_STATE_LOAD_BARRIER", &sNDbar);
        config_free(&ndCfgV);
    }

    /* ---- Round 6 P2-5/P2-7: embedded-NUL report_sent is rejected and an
       invalid state watermark is treated as unsent, then recovered from valid
       event proof. ---- */
    {
        char bdDir[1024], bdAbs[400], bdCfg[1200], bdState[1300], bdEv[1300];
        snprintf(bdDir, sizeof(bdDir), "%s/storageR6BD", root);
        abs_from_cwd(bdDir, bdAbs, sizeof(bdAbs));
        fmt_path_buf(bdCfg, sizeof(bdCfg), "%s/reportR6BD.ini", root);
        CHECK(storage_ensure_dirs(bdAbs, cerr, sizeof(cerr)) == STORAGE_OK);
        int64_t bdNow = local_epoch(2026, 12, 22, 10, 5, 0);
        seed_host_day(bdAbs, bdNow, 300);
        CHECK(write_role_config(bdCfg, "en", bdAbs, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t bdCfgV;
        CHECK(config_load(bdCfg, &bdCfgV, cferr, sizeof(cferr)) == 0);
        fmt_path_buf(bdState, sizeof(bdState), "%s/state", bdAbs);
        CHECK(write_text_file(bdState,
                              "last_report_date=2026-02-30\n"
                              "pending_report_date=2025-02-29\n"
                              "report_fail_count=2\n"
                              "report_last_attempt_epoch=12345\n") == 0);
        storage_state_t bdSt;
        CHECK(storage_state_load(bdAbs, &bdSt) == STORAGE_OK);
        CHECK(bdSt.last_report_date[0] == '\0');
        CHECK(bdSt.pending_report_date[0] == '\0');
        CHECK(bdSt.report_fail_count == 2);
        CHECK(bdSt.report_last_attempt_epoch == 12345);
        fmt_path_buf(bdEv, sizeof(bdEv), "%s/events/events-20261222.log",
                     bdAbs);
        char bdBlob[1024];
        int bdN = snprintf(
            bdBlob, sizeof(bdBlob),
            "{\"ts\":%lld,\"time\":\"2026-12-22T10:00:00+08:00\","
            "\"type\":\"report_sent\",\"level\":\"info\",\"message\":\"ok\","
            "\"report_date\":\"2026-12-22\"}",
            (long long)bdNow);
        CHECK(bdN > 0 && (size_t)bdN + 10 < sizeof(bdBlob));
        bdBlob[bdN++] = '\0';
        memcpy(bdBlob + bdN, "garbage\n", 8);
        bdN += 8;
        CHECK(write_binary_file(bdEv, bdBlob, (size_t)bdN) == 0);
        CHECK(report_reconcile_startup(&bdCfgV, I18N_LANG_EN, bdNow) ==
              STORAGE_OK);
        CHECK(storage_state_load(bdAbs, &bdSt) == STORAGE_OK);
        CHECK(bdSt.last_report_date[0] == '\0');
        char bdToday[16];
        int bdRetry = 0;
        CHECK(report_should_attempt(&bdSt, bdNow, 10, 0, 300, 3, bdToday,
                                    &bdRetry) == 1);
        /* Valid proof recovers the watermark despite the corrupt state. */
        char bdGood[1024];
        int bdGN = snprintf(
            bdGood, sizeof(bdGood),
            "{\"ts\":%lld,\"time\":\"2026-12-22T10:00:00+08:00\","
            "\"type\":\"report_sent\",\"level\":\"info\",\"message\":\"ok\","
            "\"report_date\":\"2026-12-22\"}\n",
            (long long)bdNow);
        CHECK(bdGN > 0 && (size_t)bdGN < sizeof(bdGood));
        CHECK(write_binary_file(bdEv, bdGood, (size_t)bdGN) == 0);
        CHECK(report_reconcile_startup(&bdCfgV, I18N_LANG_EN, bdNow) ==
              STORAGE_OK);
        CHECK(storage_state_load(bdAbs, &bdSt) == STORAGE_OK);
        CHECK(strcmp(bdSt.last_report_date, "2026-12-22") == 0);
        /* Valid leap-day state date remains accepted. */
        CHECK(write_text_file(bdState,
                              "last_report_date=2024-02-29\n"
                              "pending_report_date=\n"
                              "report_fail_count=0\n"
                              "report_last_attempt_epoch=0\n") == 0);
        CHECK(storage_state_load(bdAbs, &bdSt) == STORAGE_OK);
        CHECK(strcmp(bdSt.last_report_date, "2024-02-29") == 0);
        config_free(&bdCfgV);
    }

    write_fake_env_restore_all(saved);
    remove_tree(root);
}

/* ---------------- v0.4a daemon integration tests ---------------- */

static void test_collectors_sample_wall_epoch(void) {
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.interval_seconds = 1;
    cfg.disk_usage_seconds = 1;
    cfg.services_seconds = 1;
    collectors_paths_t paths;
    set_missing_paths(&paths);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) return;
    collectors_ctx_set_paths(ctx, &paths);
    int64_t base = local_epoch(2026, 12, 22, 23, 59, 59);
    collectors_ctx_set_wall_clock(ctx, 1, base, 1000.0);
    metrics_snapshot_t snap;
    metrics_snapshot_init(&snap);
    char err[128];
    /* Sample published at 1000.8 (real wall 23:59:59.800) must carry epoch
       23:59:59 (base), never rolled to the next day by a later write. */
    CHECK(test_collect_at(ctx, 1000.8, &snap, err, sizeof(err)) == 0);
    CHECK(snap.fast_wall_epoch == base);
    CHECK(snap.services_wall_epoch == base);
    CHECK(snap.fast_timestamp > 1000.7 && snap.fast_timestamp < 1000.9);
    /* Next sample at 1001.8 maps to 00:00:00 (base+1). */
    CHECK(test_collect_at(ctx, 1001.8, &snap, err, sizeof(err)) == 0);
    CHECK(snap.fast_wall_epoch == base + 1);
    CHECK(snap.services_wall_epoch == base + 1);
    collectors_ctx_destroy(ctx);
}

typedef struct {
    int64_t epochs[64];
    size_t count;
} epoch_list_t;

static int collect_epoch_cb(const storage_host_record_t *rec, void *user) {
    epoch_list_t *l = (epoch_list_t *)user;
    if (l->count < 64) l->epochs[l->count] = rec->epoch;
    l->count++;
    return 0;
}

static int collect_disk_epoch_cb(const storage_disk_record_t *rec,
                                 void *user) {
    epoch_list_t *l = (epoch_list_t *)user;
    if (l->count < 64) l->epochs[l->count] = rec->epoch;
    l->count++;
    return 0;
}

typedef struct {
    size_t count;
    double load1, load5, load15;
} load_check_t;

static int load_check_cb(const storage_host_record_t *rec, void *user) {
    load_check_t *l = (load_check_t *)user;
    l->load1 = rec->load1;
    l->load5 = rec->load5;
    l->load15 = rec->load15;
    l->count++;
    return 0;
}

static int wait_file_exists_test(const char *path, int timeout_ms) {
    double start = test_mono_s();
    for (;;) {
        if (file_exists_test(path)) return 1;
        if ((test_mono_s() - start) * 1000.0 >= (double)timeout_ms) return 0;
        usleep(20000);
    }
}

static int wait_file_size_ge(const char *path, long min_size, int timeout_ms) {
    double start = test_mono_s();
    for (;;) {
        if (file_size_test(path) >= min_size) return 1;
        if ((test_mono_s() - start) * 1000.0 >= (double)timeout_ms) return 0;
        usleep(20000);
    }
}

static int wait_file_lines_ge(const char *path, int min_lines,
                              int timeout_ms) {
    double start = test_mono_s();
    for (;;) {
        if (count_file_lines(path) >= min_lines) return 1;
        if ((test_mono_s() - start) * 1000.0 >= (double)timeout_ms) return 0;
        usleep(20000);
    }
}

static int count_substr_test(const char *hay, const char *needle) {
    if (!hay || !needle || needle[0] == '\0') return 0;
    int n = 0;
    const char *p = hay;
    size_t nl = strlen(needle);
    while ((p = strstr(p, needle)) != NULL) {
        n++;
        p += nl;
    }
    return n;
}

static int daemon_read_event_file(const char *path, char *buf, size_t bufsz) {
    if (read_text_file_test(path, buf, bufsz) <= 0) return 0;
    /* Validate every JSONL line. */
    char *copy = strdup(buf);
    if (!copy) return 0;
    int valid = 1;
    char *savep = NULL;
    for (char *line = strtok_r(copy, "\n", &savep); line != NULL;
         line = strtok_r(NULL, "\n", &savep)) {
        if (!json_is_valid(line)) {
            valid = 0;
            break;
        }
        char field[512];
        if (!json_extract_string_field(line, "time", field, sizeof(field)) ||
            !json_extract_string_field(line, "type", field, sizeof(field)) ||
            !json_extract_string_field(line, "level", field, sizeof(field)) ||
            !json_extract_string_field(line, "message", field,
                                       sizeof(field))) {
            valid = 0;
            break;
        }
        if (strstr(line, "\"ts\":") == NULL ||
            strstr(line, "\"time\":\"") == NULL) {
            valid = 0;
            break;
        }
    }
    free(copy);
    return valid;
}

static void check_no_live_pids_logged(const char *pidlog) {
    char pidbuf[2048];
    if (read_text_file_test(pidlog, pidbuf, sizeof(pidbuf)) <= 0) return;
    char *savep = NULL;
    for (char *tok = strtok_r(pidbuf, "\n", &savep); tok != NULL;
         tok = strtok_r(NULL, "\n", &savep)) {
        pid_t cpid = (pid_t)strtol(tok, NULL, 10);
        if (cpid <= 0) continue;
        for (int i = 0; i < 200 && pid_is_alive(cpid); i++) usleep(5000);
        CHECK(pid_is_alive(cpid) == 0);
    }
}

typedef struct {
    size_t count;
    double l1[16];
    double l5[16];
    double l15[16];
} load_list_t;

static int collect_load_list_cb(const storage_host_record_t *rec,
                                void *user) {
    load_list_t *l = (load_list_t *)user;
    if (l->count < 16) {
        l->l1[l->count] = rec->load1;
        l->l5[l->count] = rec->load5;
        l->l15[l->count] = rec->load15;
    }
    l->count++;
    return 0;
}

static pid_t find_first_child_pid(pid_t parent) {
    char path[128], buf[4096];
    snprintf(path, sizeof(path), "/proc/%ld/task/%ld/children",
             (long)parent, (long)parent);
    if (read_text_file_test(path, buf, sizeof(buf)) <= 0) return 0;
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    if (end == buf || v <= 0) return 0;
    return (pid_t)v;
}

static int wait_child_gone(pid_t pid, int timeout_ms) {
    double start = test_mono_s();
    for (;;) {
        if (pid <= 0) return 1;
        char path[128];
        snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
        struct stat st;
        if (lstat(path, &st) != 0) return 1;
        if ((test_mono_s() - start) * 1000.0 >= (double)timeout_ms) return 0;
        usleep(20000);
    }
}

static void test_daemon_integration(void) {
    saved_env_t saved[FAKE_ENV_COUNT];
    save_fake_env_all(saved);
    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    unsetenv("MTRTOOL_STORAGE_DIR");
    unsetenv("MTRTOOL_TEST_NOW_EPOCH");
    config_set_warnings_enabled(0);
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) {
        write_fake_env_restore_all(saved);
        return;
    }
    CHECK(daemon_is_sampling_gap(10.0, 12.5, 1, NULL) == 0);
    double g = 0.0;
    CHECK(daemon_is_sampling_gap(10.0, 12.6, 1, &g) == 1 && g > 2.5);
    CHECK(daemon_is_sampling_gap(0.0, 12.4, 5, NULL) == 0);
    CHECK(daemon_is_sampling_gap(0.0, 12.6, 5, &g) == 1);
    double delta = 0.0;
    CHECK(daemon_clock_jump_delta(1000, 10.0, 1001, 11.0, &delta) == 0);
    CHECK(daemon_clock_jump_delta(1000, 10.0, 1011, 11.0, &delta) == 1);
    CHECK(fabs(delta - 10.0) < 1e-9);
    CHECK(daemon_clock_jump_delta(1000, 10.0, 990, 11.0, &delta) == 1);
    CHECK(delta < 0);

    char script[1200], log[1200], pidlog[1200], out[1200], err[1200];
    char cfg[1200], errbuf[16384], outbuf[65536], cferr[256];
    snprintf(script, sizeof(script), "%s/fake_curl.sh", root);
    snprintf(log, sizeof(log), "%s/curl.log", root);
    snprintf(pidlog, sizeof(pidlog), "%s/curl.pids", root);
    snprintf(out, sizeof(out), "%s/out.txt", root);
    snprintf(err, sizeof(err), "%s/err.txt", root);
    snprintf(cfg, sizeof(cfg), "%s/daemon.ini", root);
    write_fake_curl_script(script);
    configure_fake_curl_env(script, log);
    const char *webhook = "https://example.invalid/hook?token=daemonsecret";
    const char *secret = "daemonsecretval";
    int code = -1, sig = 0;

    /* Isolated collector fixtures so daemon tests never depend on the host
       root mount, physical disks, or systemd cgroup layout (P2-23). */
    {
        char cgroot[1024], abscg[400];
        snprintf(cgroot, sizeof(cgroot), "%s/cgroup_fixture", root);
        CHECK(mkdir(cgroot, 0755) == 0);
        write_cgroup_files(cgroot, "system.slice/fixture.service", "1\n",
                           "1048576\n", "usage_usec 100000\n",
                           "8:0 rbytes=10 wbytes=20\n");
        abs_from_cwd(cgroot, abscg, sizeof(abscg));
        setenv("MTRTOOL_CGROUP_ROOT", abscg, 1);
        setenv("MTRTOOL_PROC_MOUNTS", "tests/fixtures/mounts.txt", 1);
        setenv("MTRTOOL_MOUNT_PROBE_HELPER",
               "tests/fixtures/mount_probe_ok.sh", 1);
        setenv("MTRTOOL_PROC_DISKSTATS", "tests/fixtures/diskstats_a.txt", 1);
        setenv("MTRTOOL_SYS_BLOCK_ROOT", "tests/fixtures/sys_block", 1);
    }

    /* ---- 1. Main daemon run: storage + alerts + events + 5s records ---- */
    {
        char dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/main_storage", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        setenv("FAKE_CURL_PIDLOG", pidlog, 1);
        CHECK(!file_exists_test(absdir));
        CHECK(write_role_config(cfg, "en", absdir, 1, 5, "10:00", 0, 1,
                                webhook, secret, 1, 0.10, 99.0, 1, 60) == 0);
        CHECK(write_text_file(log, "") == 0);
        CHECK(write_text_file(pidlog, "") == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        CHECK(wait_file_contains(
            err, "alert sent: rule=Memory event=FIRING level=WARN", 9000));
        char hpath[1200];
        fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-20261222.bin",
                     absdir);
        /* First write at t0, second at t0+5s: 2 records = 20+2*144 bytes. */
        CHECK(wait_file_size_ge(hpath,
                                (long)(STORAGE_HEADER_SIZE +
                                       2 * STORAGE_HOST_RECORD_SIZE),
                                12000));
        CHECK(pid_is_alive(pid) == 1);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "mtrtool daemon started") != NULL);
        CHECK(strstr(errbuf, "host=") != NULL);
        CHECK(strstr(errbuf, "rules=1") != NULL);
        CHECK(strstr(errbuf, "storage=") != NULL);
        CHECK(strstr(errbuf, "daemon stopped") != NULL);
        CHECK(strstr(errbuf, "daemonsecret") == NULL);
        CHECK(strstr(errbuf, "example.invalid/hook") == NULL);

        /* Host file: 5s spacing, values decoded, permissions 0600. */
        struct stat hst;
        CHECK(stat(hpath, &hst) == 0 && (hst.st_mode & 0777) == 0600);
        epoch_list_t el;
        memset(&el, 0, sizeof(el));
        storage_read_stats_t rst;
        storage_read_stats_reset(&rst);
        CHECK(storage_read_host_range(absdir, base - 10, base + 600,
                                      collect_epoch_cb, &el, &rst) ==
              STORAGE_OK);
        CHECK(el.count >= 2);
        if (el.count >= 2) {
            CHECK(el.epochs[0] == base);
            CHECK(el.epochs[1] - el.epochs[0] >= 4 &&
                  el.epochs[1] - el.epochs[0] <= 6);
        }
        /* Decode all record kinds from real daemon files. */
        char diskpath[1200];
        list_collect_t lc;
        memset(&lc, 0, sizeof(lc));
        CHECK(storage_list_series(absdir, STORAGE_KIND_DISK, collect_name_cb,
                                  &lc) == STORAGE_OK);
        CHECK(lc.name_count == 1 && strcmp(lc.names[0], "vda") == 0);
        if (lc.name_count >= 1) {
            fmt_path_buf(diskpath, sizeof(diskpath),
                         "%s/history/disk-%s-20261222.bin", absdir,
                         lc.names[0]);
            CHECK(storage_validate_file(diskpath, STORAGE_MAGIC_DISK,
                                        STORAGE_DISK_RECORD_SIZE, NULL, NULL,
                                        NULL) == STORAGE_OK);
        }
        memset(&lc, 0, sizeof(lc));
        CHECK(storage_list_series(absdir, STORAGE_KIND_MOUNT, collect_name_cb,
                                  &lc) == STORAGE_OK);
        CHECK(lc.name_count >= 1);
        memset(&lc, 0, sizeof(lc));
        CHECK(storage_list_series(absdir, STORAGE_KIND_SERVICE, collect_name_cb,
                                  &lc) == STORAGE_OK);
        char fixture_svc_hash[STORAGE_HASH_HEX_SIZE];
        storage_hash_hex("system.slice/fixture.service", fixture_svc_hash);
        CHECK(lc.name_count == 1 &&
              strcmp(lc.names[0], fixture_svc_hash) == 0);
        char metapath[1200];
        fmt_path_buf(metapath, sizeof(metapath), "%s/meta/mounts.tsv",
                     absdir);
        CHECK(count_file_lines(metapath) >= 1);
        CHECK(read_text_file_test(metapath, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "\t/\t") != NULL);
        fmt_path_buf(metapath, sizeof(metapath), "%s/meta/services.tsv",
                     absdir);
        CHECK(count_file_lines(metapath) >= 1);
        CHECK(read_text_file_test(metapath, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "\tsystem.slice/fixture.service\t"
                             "fixture.service") != NULL);
        /* Meta lookup works for the root mount. */
        char mh[STORAGE_HASH_HEX_SIZE];
        storage_hash_hex("/", mh);
        storage_mount_meta_t mo;
        CHECK(storage_meta_lookup_mount(absdir, mh, &mo) == 1);
        CHECK(strcmp(mo.key, "/") == 0);

        /* Events: valid JSONL with daemon_start/cleanup/alert_triggered/
         * alert_sent/daemon_stop. */
        char evpath[1200];
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(daemon_read_event_file(evpath, errbuf, sizeof(errbuf)) == 1);
        CHECK(strstr(errbuf, "\"type\":\"daemon_start\"") != NULL);
        CHECK(strstr(errbuf, "\"type\":\"cleanup\"") != NULL);
        CHECK(strstr(errbuf, "\"type\":\"alert_triggered\"") != NULL);
        CHECK(strstr(errbuf, "\"type\":\"alert_sent\"") != NULL);
        CHECK(strstr(errbuf, "\"type\":\"daemon_stop\"") != NULL);
        CHECK(strstr(errbuf, "\"rule\":\"memory\"") != NULL);
        CHECK(strstr(errbuf, "\"alert_level\":\"warn\"") != NULL);
        CHECK(strstr(errbuf, "\"value\":") != NULL);
        CHECK(strstr(errbuf, "\"threshold\":") != NULL);
        CHECK(strstr(errbuf, "\"duration_seconds\":") != NULL);
        CHECK(strstr(errbuf, "2026-12-22T12:00:") != NULL);

        /* Alert payload valid/signed; no residual curl child. */
        CHECK(read_text_file_test(log, errbuf, sizeof(errbuf)) > 0);
        char body[16384], ts[64], sigstr[128], expect[128];
        CHECK(strstr(errbuf, "[--max-time] [2]") != NULL);
        CHECK(strstr(errbuf,
                     "[https://example.invalid/hook?token=daemonsecret]") ==
              NULL);
        CHECK(strstr(errbuf,
                     "url = \"https://example.invalid/hook?token=daemonsecret\"") != NULL);
        CHECK(extract_body_from_log(errbuf, body, sizeof(body)) == 1);
        CHECK(json_is_valid(body));
        CHECK(strstr(body, "\"msg_type\":\"text\"") != NULL);
        CHECK(strstr(body, "Rule: Memory") != NULL);
        CHECK(strstr(body, "Level: WARN") != NULL);
        CHECK(strstr(body, "Note: FIRING") != NULL);
        CHECK(json_extract_string_field(body, "timestamp", ts, sizeof(ts)) ==
              1);
        CHECK(json_extract_string_field(body, "sign", sigstr,
                                        sizeof(sigstr)) == 1);
        CHECK(feishu_sign(ts, secret, expect, sizeof(expect)) == MTRTOOL_OK);
        CHECK(strcmp(sigstr, expect) == 0);
        check_no_live_pids_logged(pidlog);

        /* Restart appends to the same date files without overwriting. */
        long oldsize = file_size_test(hpath);
        CHECK(oldsize >=
              (long)(STORAGE_HEADER_SIZE + 2 * STORAGE_HOST_RECORD_SIZE));
        int64_t base2 = base + 3600; /* same local date, 13:00:00 */
        char base2str[32];
        snprintf(base2str, sizeof(base2str), "%lld", (long long)base2);
        setenv("MTRTOOL_TEST_NOW_EPOCH", base2str, 1);
        CHECK(write_text_file(log, "") == 0);
        CHECK(write_text_file(pidlog, "") == 0);
        pid_t pid2 = spawn_capture_argv(argv, out, err);
        CHECK(pid2 > 0);
        CHECK(wait_file_size_ge(hpath, oldsize + STORAGE_HOST_RECORD_SIZE,
                                5000));
        CHECK(kill(pid2, SIGTERM) == 0);
        CHECK(wait_child_exit(pid2, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        epoch_list_t el2;
        memset(&el2, 0, sizeof(el2));
        storage_read_stats_reset(&rst);
        CHECK(storage_read_host_range(absdir, base - 10, base2 + 10,
                                      collect_epoch_cb, &el2, &rst) ==
              STORAGE_OK);
        CHECK(el2.count > el.count);
        CHECK(el2.epochs[el.count] == base2);
        /* Both daemon_start events appended to the same events log. */
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(count_substr_test(errbuf, "\"type\":\"daemon_start\"") == 2);
        CHECK(daemon_read_event_file(evpath, errbuf, sizeof(errbuf)) == 1);
    }

    /* ---- 2. watch alias + SIGINT graceful exit + daemon_stop ---- */
    {
        char dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/watch_storage", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 14, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        unsetenv("FAKE_CURL_PIDLOG");
        CHECK(write_role_config(cfg, "en", absdir, 1, 5, "00:00", 0, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *wargv[] = {MTRTOOL_TEST_BIN, "watch", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(wargv, out, err);
        CHECK(pid > 0);
        char hpath[1200], evpath[1200];
        fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-20261222.bin",
                     absdir);
        CHECK(wait_file_exists_test(hpath, 4000));
        usleep(200000);
        CHECK(kill(pid, SIGINT) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "daemon started") != NULL);
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(daemon_read_event_file(evpath, errbuf, sizeof(errbuf)) == 1);
        CHECK(strstr(errbuf, "\"type\":\"daemon_start\"") != NULL);
        CHECK(strstr(errbuf, "\"type\":\"daemon_stop\"") != NULL);
    }

    /* ---- 3. Sampling gap detection via SIGSTOP/SIGCONT ---- */
    {
        char dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/gap_storage", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 15, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 0, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        char hpath[1200], evpath[1200];
        fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-20261222.bin",
                     absdir);
        CHECK(wait_file_exists_test(hpath, 4000));
        usleep(300000);
        CHECK(kill(pid, SIGSTOP) == 0);
        usleep(3500000);
        CHECK(kill(pid, SIGCONT) == 0);
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        CHECK(wait_file_contains(evpath, "\"type\":\"sampling_gap\"", 6000));
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(daemon_read_event_file(evpath, errbuf, sizeof(errbuf)) == 1);
        char *gp = strstr(errbuf, "\"gap_seconds\":");
        CHECK(gp != NULL);
        if (gp) {
            double gap = strtod(gp + strlen("\"gap_seconds\":"), NULL);
            CHECK(gap > 2.5 && gap < 10.0);
        }
        CHECK(strstr(errbuf, "\"level\":\"warn\"") != NULL);
    }

    /* ---- 4. Single-instance lock conflict and lock release ---- */
    {
        char dir[1024], absdir[400], out2[1200], err2[1200];
        snprintf(dir, sizeof(dir), "%s/lock_storage", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        snprintf(out2, sizeof(out2), "%s/out2.txt", root);
        snprintf(err2, sizeof(err2), "%s/err2.txt", root);
        int64_t base = local_epoch(2026, 12, 22, 16, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        CHECK(write_role_config(cfg, "en", absdir, 1, 5, "10:00", 0, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        CHECK(wait_file_contains(err, "daemon started", 3000));
        const char *argv2[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        CHECK(run_mtrtool_capture_helper(argv2, 5000, out2, err2, &code,
                                         &sig));
        CHECK(code == 1 && sig == 0);
        CHECK(read_text_file_test(err2, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "another instance already holds the storage "
                             "lock") != NULL);
        CHECK(pid_is_alive(pid) == 1);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        /* Lock released: a new daemon starts and exits cleanly. */
        pid_t pid3 = spawn_capture_argv(argv, out, err);
        CHECK(pid3 > 0);
        CHECK(wait_file_contains(err, "daemon started", 3000));
        CHECK(kill(pid3, SIGTERM) == 0);
        CHECK(wait_child_exit(pid3, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
    }

    /* ---- 5. Storage directory failures are localized and exit 1 ---- */
    {
        char dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/ro_storage", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        CHECK(mkdir(dir, 0755) == 0);
        CHECK(chmod(dir, 0500) == 0);
        CHECK(write_role_config(cfg, "en", absdir, 1, 5, "10:00", 0, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        CHECK(run_mtrtool_capture_helper(argv, 5000, out, err, &code, &sig));
        CHECK(code == 1 && sig == 0);
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "storage directory is unavailable") != NULL);
        CHECK(strstr(errbuf, "daemon started") == NULL);
        CHECK(chmod(dir, 0755) == 0);
        /* Path exists as a regular file. */
        char filepath[1200], absfile[400];
        snprintf(filepath, sizeof(filepath), "%s/not_a_dir", root);
        CHECK(write_text_file(filepath, "x") == 0);
        abs_from_cwd(filepath, absfile, sizeof(absfile));
        CHECK(write_role_config(cfg, "zh", absfile, 1, 5, "10:00", 0, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        CHECK(run_mtrtool_capture_helper(argv, 5000, out, err, &code, &sig));
        CHECK(code == 1 && sig == 0);
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "存储目录不可用") != NULL);
    }

    /* ---- 6. storage.enabled=false: still alerts, warns for report ---- */
    {
        char dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/never_created", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 17, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        setenv("FAKE_CURL_PIDLOG", pidlog, 1);
        CHECK(write_text_file(log, "") == 0);
        CHECK(write_text_file(pidlog, "") == 0);
        CHECK(write_role_config(cfg, "en", absdir, 0, 1, "00:00", 1, 1,
                                webhook, secret, 1, 0.10, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        CHECK(wait_file_contains(err, "alert sent: rule=Memory event=FIRING "
                                      "level=WARN",
                                 9000));
        CHECK(wait_file_contains(
            err, "storage is disabled; skipping the daily health report",
            4000));
        CHECK(pid_is_alive(pid) == 1);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "storage=disabled") != NULL);
        CHECK(!file_exists_test(absdir));
        check_no_live_pids_logged(pidlog);
    }

    /* ---- 7. Daily report catch-up + same-day once ---- */
    {
        char dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/report_catchup", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t now = local_epoch(2026, 12, 22, 10, 5, 0);
        char nowstr[32];
        snprintf(nowstr, sizeof(nowstr), "%lld", (long long)now);
        setenv("MTRTOOL_TEST_NOW_EPOCH", nowstr, 1);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_PIDLOG");
        char cerr[256];
        CHECK(storage_ensure_dirs(absdir, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absdir, now, 300);
        CHECK(write_text_file(log, "") == 0);
        CHECK(write_role_config(cfg, "en", absdir, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        char evpath[1200], repdir[1200], statepath[1200];
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        fmt_path_buf(repdir, sizeof(repdir), "%s/reports", absdir);
        fmt_path_buf(statepath, sizeof(statepath), "%s/state", absdir);
        CHECK(wait_file_contains(evpath, "\"type\":\"report_sent\"", 8000));
        CHECK(count_dir_entries(repdir) == 1);
        check_no_live_pids_logged(pidlog);
        usleep(300000);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "daily report sent and archived") != NULL);
        storage_state_t st;
        CHECK(storage_state_load(absdir, &st) == STORAGE_OK);
        CHECK(strcmp(st.last_report_date, "2026-12-22") == 0);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(count_substr_test(errbuf, "\"type\":\"report_sent\"") == 1);
        CHECK(daemon_read_event_file(evpath, errbuf, sizeof(errbuf)) == 1);
        /* Archive text is the report and payload was signed/received. */
        char repfile[1200], repbuf[16384], body[16384], ts[64], sigstr[128],
            expect[128];
        int found_rep = 0;
        DIR *rd = opendir(repdir);
        CHECK(rd != NULL);
        if (rd) {
            struct dirent *ent;
            while ((ent = readdir(rd)) != NULL) {
                if (strncmp(ent->d_name, "report-20261222-", 16) != 0) continue;
                fmt_path_buf(repfile, sizeof(repfile), "%s/%s", repdir,
                             ent->d_name);
                found_rep = 1;
            }
            closedir(rd);
        }
        CHECK(found_rep == 1);
        if (found_rep) {
            CHECK(read_text_file_test(repfile, repbuf, sizeof(repbuf)) > 0);
            CHECK(strstr(repbuf, "mtrtool Daily Health Report") != NULL);
        }
        CHECK(read_text_file_test(log, errbuf, sizeof(errbuf)) > 0);
        CHECK(extract_body_from_log(errbuf, body, sizeof(body)) == 1);
        CHECK(json_is_valid(body));
        CHECK(strstr(body, "mtrtool Daily Health Report") != NULL);
        CHECK(json_extract_string_field(body, "timestamp", ts, sizeof(ts)) ==
              1);
        CHECK(json_extract_string_field(body, "sign", sigstr,
                                        sizeof(sigstr)) == 1);
        CHECK(feishu_sign(ts, secret, expect, sizeof(expect)) == MTRTOOL_OK);
        CHECK(strcmp(sigstr, expect) == 0);
        char rcp[1200];
        fmt_path_buf(rcp, sizeof(rcp), "%s/report.receipt", absdir);
        CHECK(file_exists_test(rcp) == 1);

        /* Daemon sent first: a manual --send on the same local date is
           rejected and sends no second webhook. */
        char cliout[1200], clierr[1200], clierrbuf[4096];
        snprintf(cliout, sizeof(cliout), "%s/manual_out.txt", root);
        snprintf(clierr, sizeof(clierr), "%s/manual_err.txt", root);
        CHECK(write_text_file(log, "") == 0);
        const char *manual_after_daemon[] = {MTRTOOL_TEST_BIN, "report",
                                             "--config", cfg, "--send", NULL};
        CHECK(run_mtrtool_capture_helper(manual_after_daemon, 5000, cliout,
                                         clierr, &code, &sig));
        CHECK(code == 1 && sig == 0);
        CHECK(read_text_file_test(clierr, clierrbuf, sizeof(clierrbuf)) > 0);
        CHECK(strstr(clierrbuf, "already sent") != NULL);
        CHECK(file_size_test(log) == 0);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(count_substr_test(errbuf, "\"type\":\"report_sent\"") == 1);

        /* Second start same day: report not sent again. */
        CHECK(write_text_file(log, "") == 0);
        pid_t pid2 = spawn_capture_argv(argv, out, err);
        CHECK(pid2 > 0);
        CHECK(wait_file_contains(err, "daemon started", 3000));
        usleep(1200000);
        CHECK(kill(pid2, SIGTERM) == 0);
        CHECK(wait_child_exit(pid2, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(count_substr_test(errbuf, "\"type\":\"report_sent\"") == 1);
        CHECK(count_dir_entries(repdir) == 1);
    }

    /* ---- 8. daily_time crossing triggers while running ---- */
    {
        char dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/report_cross", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 23, 9, 59, 57);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        char cerr[256];
        CHECK(storage_ensure_dirs(absdir, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absdir, base, 300);
        CHECK(write_text_file(log, "") == 0);
        CHECK(write_role_config(cfg, "en", absdir, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        char evpath[1200], archive[1200];
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261223.log",
                     absdir);
        fmt_path_buf(archive, sizeof(archive),
                     "%s/reports/report-20261223-1000.txt", absdir);
        CHECK(wait_file_contains(evpath, "\"type\":\"report_sent\"", 10000));
        CHECK(file_exists_test(archive) == 1);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        storage_state_t st;
        CHECK(storage_state_load(absdir, &st) == STORAGE_OK);
        CHECK(strcmp(st.last_report_date, "2026-12-23") == 0);
    }

    /* ---- 9. report.enabled=false skips report ---- */
    {
        char dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/report_off", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t now = local_epoch(2026, 12, 22, 10, 5, 0);
        char nowstr[20];
        snprintf(nowstr, sizeof(nowstr), "%lld", (long long)now);
        setenv("MTRTOOL_TEST_NOW_EPOCH", nowstr, 1);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        char cerr[256];
        CHECK(storage_ensure_dirs(absdir, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absdir, now, 300);
        CHECK(write_text_file(log, "") == 0);
        CHECK(write_role_config(cfg, "en", absdir, 1, 300, "00:00", 0, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        CHECK(wait_file_contains(err, "daemon started", 3000));
        usleep(1200000);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        char repdir[1200], evpath[1200];
        fmt_path_buf(repdir, sizeof(repdir), "%s/reports", absdir);
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        CHECK(count_dir_entries(repdir) == 0);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "\"type\":\"report_sent\"") == NULL);
        CHECK(strstr(errbuf, "\"type\":\"report_failed\"") == NULL);
        CHECK(strstr(errbuf, "\"type\":\"report_skipped\"") == NULL);
        CHECK(file_size_test(log) == 0);
    }

    /* ---- 10. Daily report send failure: archive + persisted retry state,
     * no immediate retry spam ---- */
    {
        char dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/report_fail", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t now = local_epoch(2026, 12, 22, 10, 5, 0);
        char nowstr[20];
        snprintf(nowstr, sizeof(nowstr), "%lld", (long long)now);
        setenv("MTRTOOL_TEST_NOW_EPOCH", nowstr, 1);
        setenv("FAKE_CURL_EXIT", "1", 1);
        setenv("FAKE_CURL_BODY",
               "{\"code\":1,\"msg\":\"bad daemonsecretval "
               "https://example.invalid/hook?token=daemonsecret\"}",
               1);
        char cerr[256];
        CHECK(storage_ensure_dirs(absdir, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absdir, now, 300);
        CHECK(write_text_file(log, "") == 0);
        CHECK(write_role_config(cfg, "en", absdir, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        char evpath[1200], repdir[1200];
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        fmt_path_buf(repdir, sizeof(repdir), "%s/reports", absdir);
        CHECK(wait_file_contains(evpath, "\"type\":\"report_failed\"", 8000));
        usleep(1200000);
        CHECK(count_dir_entries(repdir) == 1);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(count_substr_test(errbuf, "\"type\":\"report_failed\"") == 1);
        CHECK(daemon_read_event_file(evpath, errbuf, sizeof(errbuf)) == 1);
        CHECK(strstr(errbuf, "daemonsecretval") == NULL);
        CHECK(strstr(errbuf, "hook?token") == NULL);
        CHECK(read_text_file_test(err, outbuf, sizeof(outbuf)) > 0);
        CHECK(strstr(outbuf, "daily report send failed") != NULL);
        CHECK(strstr(outbuf, "daemonsecretval") == NULL);
        CHECK(strstr(outbuf, "example.invalid/hook") == NULL);
        storage_state_t st;
        CHECK(storage_state_load(absdir, &st) == STORAGE_OK);
        CHECK(strcmp(st.pending_report_date, "2026-12-22") == 0);
        CHECK(st.report_fail_count == 1);
        CHECK(st.report_last_attempt_epoch == now);
    }

    /* ---- 11. alerts.enabled=false gates rule evaluation/sending/events ---- */
    {
        char dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/alerts_off", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 18, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_PIDLOG");
        CHECK(write_text_file(log, "") == 0);
        /* memory rule enabled, but [alerts] enabled = false */
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 0, 0,
                                webhook, secret, 1, 0.10, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        char hpath[1200], evpath[1200];
        fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-20261222.bin",
                     absdir);
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        CHECK(wait_file_exists_test(hpath, 4000));
        usleep(2500000);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(file_size_test(log) == 0); /* no fake curl invocation */
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(daemon_read_event_file(evpath, errbuf, sizeof(errbuf)) == 1);
        CHECK(strstr(errbuf, "\"type\":\"alert_triggered\"") == NULL);
        CHECK(strstr(errbuf, "\"type\":\"alert_sent\"") == NULL);
        CHECK(strstr(errbuf, "\"type\":\"alert_send_failed\"") == NULL);
        CHECK(strstr(errbuf, "\"type\":\"alert_escalated\"") == NULL);
        CHECK(strstr(errbuf, "\"type\":\"alert_recovered\"") == NULL);
        CHECK(read_text_file_test(err, outbuf, sizeof(outbuf)) > 0);
        CHECK(strstr(outbuf, "alert sent") == NULL);
        CHECK(strstr(outbuf, "alert send failed") == NULL);
        CHECK(strstr(outbuf, "rules=0") != NULL);
    }

    /* ---- 12. Async report send keeps daemon loop responsive; SIGTERM
     * cancels/reaps an in-flight slow curl. ---- */
    {
        char dir[1024], absdir[400], slow_script[1200], slow_log[1200],
            slow_pid[1200];
        snprintf(dir, sizeof(dir), "%s/report_async", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        snprintf(slow_script, sizeof(slow_script), "%s/slow_curl.sh", root);
        snprintf(slow_log, sizeof(slow_log), "%s/slow.log", root);
        snprintf(slow_pid, sizeof(slow_pid), "%s/slow.pid", root);
        char sbuf[4096];
        snprintf(sbuf, sizeof(sbuf),
                 "#!/bin/sh\n"
                 "cat >/dev/null\n"
                 "printf 'CALL\\n' >> '%s'\n"
                 "printf '%%s\\n' \"$$\" >> '%s'\n"
                 "sleep 1.8\n"
                 "printf '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n",
                 slow_log, slow_pid);
        CHECK(write_text_file(slow_script, sbuf) == 0);
        CHECK(chmod(slow_script, 0755) == 0);
        setenv("MTRTOOL_CURL_PATH", slow_script, 1);
        int64_t now = local_epoch(2026, 12, 22, 10, 5, 0);
        char nowstr[32];
        snprintf(nowstr, sizeof(nowstr), "%lld", (long long)now);
        setenv("MTRTOOL_TEST_NOW_EPOCH", nowstr, 1);
        char cerr[256];
        CHECK(storage_ensure_dirs(absdir, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absdir, now, 300);
        CHECK(write_text_file(slow_log, "") == 0);
        CHECK(write_text_file(slow_pid, "") == 0);
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        char hpath[1200], evpath[1200];
        fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-20261222.bin",
                     absdir);
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        /* While the 1.8 s curl is in flight, sampling/history must continue. */
        CHECK(wait_file_size_ge(hpath,
                                (long)(STORAGE_HEADER_SIZE +
                                       2 * STORAGE_HOST_RECORD_SIZE),
                                1500));
        char evtmp[4096];
        int early_sent =
            read_text_file_test(evpath, evtmp, sizeof(evtmp)) > 0 &&
            strstr(evtmp, "\"type\":\"report_sent\"") != NULL;
        /* The slow curl should not have completed yet; history advanced. */
        CHECK(early_sent == 0);
        CHECK(wait_file_contains(evpath, "\"type\":\"report_sent\"", 6000));
        CHECK(wait_file_contains(err, "daily report sent and archived",
                                 3000));
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        char slbuf[4096];
        CHECK(read_text_file_test(slow_log, slbuf, sizeof(slbuf)) > 0);
        CHECK(count_substr_test(slbuf, "CALL") == 1);
        host_collect_t hc;
        memset(&hc, 0, sizeof(hc));
        storage_read_stats_t hst;
        storage_read_stats_reset(&hst);
        CHECK(storage_read_host_range(absdir, now - 10, now + 120,
                                      collect_host_cb, &hc, &hst) ==
              STORAGE_OK);
        CHECK(hc.count >= 3);
        CHECK(read_text_file_test(err, outbuf, sizeof(outbuf)) > 0);
        CHECK(strstr(outbuf, "daily report sent and archived") != NULL);

        /* SIGTERM during a slow report send cancels/reaps curl and exits 0. */
        char dir2[1024], absdir2[400], cancel_script[1200], cancel_pid[1200];
        snprintf(dir2, sizeof(dir2), "%s/report_cancel", root);
        abs_from_cwd(dir2, absdir2, sizeof(absdir2));
        snprintf(cancel_script, sizeof(cancel_script),
                 "%s/cancel_curl.sh", root);
        snprintf(cancel_pid, sizeof(cancel_pid), "%s/cancel.pid", root);
        snprintf(sbuf, sizeof(sbuf),
                 "#!/bin/sh\n"
                 "cat >/dev/null\n"
                 "printf '%%s\\n' \"$$\" >> '%s'\n"
                 "sleep 5\n"
                 "printf '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n",
                 cancel_pid);
        CHECK(write_text_file(cancel_script, sbuf) == 0);
        CHECK(chmod(cancel_script, 0755) == 0);
        setenv("MTRTOOL_CURL_PATH", cancel_script, 1);
        CHECK(storage_ensure_dirs(absdir2, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absdir2, now, 300);
        CHECK(write_text_file(cancel_pid, "") == 0);
        CHECK(write_role_config(cfg, "en", absdir2, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        pid_t pid2 = spawn_capture_argv(argv, out, err);
        CHECK(pid2 > 0);
        CHECK(wait_file_size_ge(cancel_pid, 2, 3000));
        pid_t curl_pid = 0;
        {
            char pbuf[64];
            CHECK(read_text_file_test(cancel_pid, pbuf, sizeof(pbuf)) > 0);
            curl_pid = (pid_t)strtol(pbuf, NULL, 10);
        }
        CHECK(curl_pid > 0);
        CHECK(kill(pid2, SIGTERM) == 0);
        CHECK(wait_child_exit(pid2, 3000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        for (int i = 0; i < 200 && curl_pid > 0 && pid_is_alive(curl_pid);
             i++) {
            usleep(5000);
        }
        CHECK(curl_pid > 0 && pid_is_alive(curl_pid) == 0);
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir2);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "\"type\":\"daemon_stop\"") != NULL);
        /* Round 9: an in-flight send canceled before a response is unknown,
           never a retryable failed/removed intent. */
        CHECK(strstr(errbuf, "\"type\":\"report_failed\"") == NULL);
        CHECK(daemon_read_event_file(evpath, errbuf, sizeof(errbuf)) == 1);
        char recCancel[1300], recCancelBuf[1024];
        fmt_path_buf(recCancel, sizeof(recCancel),
                     "%s/report-state/2026-12-22", absdir2);
        CHECK(read_text_file_test(recCancel, recCancelBuf,
                                  sizeof(recCancelBuf)) > 0);
        CHECK(strstr(recCancelBuf, "status=unknown") != NULL);
        storage_state_t stCancel;
        CHECK(storage_state_load(absdir2, &stCancel) == STORAGE_OK);
        CHECK(stCancel.last_report_date[0] == '\0');

        /* Restore normal fast fake-curl env for following blocks. */
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
    }

    /* ---- 13. Fresh state on every due check: manual send while daemon runs
     * suppresses the daemon's same-day automatic report. ---- */
    {
        char dir[1024], absdir[400], out2[1200], err2[1200];
        snprintf(dir, sizeof(dir), "%s/report_fresh", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        snprintf(out2, sizeof(out2), "%s/out2.txt", root);
        snprintf(err2, sizeof(err2), "%s/err2.txt", root);
        int64_t send_now = local_epoch(2026, 12, 22, 10, 5, 0);
        int64_t base = local_epoch(2026, 12, 22, 9, 59, 58);
        char sendstr[32], basestr[32];
        snprintf(sendstr, sizeof(sendstr), "%lld", (long long)send_now);
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        char cerr[256];
        CHECK(storage_ensure_dirs(absdir, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absdir, send_now, 300);
        CHECK(write_text_file(log, "") == 0);
        CHECK(write_role_config(cfg, "en", absdir, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        CHECK(wait_file_contains(err, "daemon started", 3000));
        setenv("MTRTOOL_TEST_NOW_EPOCH", sendstr, 1);
        const char *cli_send[] = {MTRTOOL_TEST_BIN, "report", "--config", cfg,
                                  "--send", NULL};
        CHECK(run_mtrtool_capture_helper(cli_send, 5000, out2, err2, &code,
                                         &sig));
        CHECK(code == 0 && sig == 0);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        usleep(3500000); /* daemon crosses 10:00 and rechecks fresh state */
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        char logb[65536];
        CHECK(read_text_file_test(log, logb, sizeof(logb)) > 0);
        CHECK(count_substr_test(logb, "[Content-Type: application/json]") == 1);
        char evpath[1200];
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(count_substr_test(errbuf, "\"type\":\"report_sent\"") == 1);
        CHECK(read_text_file_test(err, outbuf, sizeof(outbuf)) > 0);
        CHECK(strstr(outbuf, "daily report sent") == NULL);
        storage_state_t st;
        CHECK(storage_state_load(absdir, &st) == STORAGE_OK);
        CHECK(strcmp(st.last_report_date, "2026-12-22") == 0);
    }

    /* ---- 14. State persistence failure after delivery: explicit error,
     * retry state save without resending webhook, restart does not resend. */
    {
        char dir[1024], absdir[400], stateI[1200];
        snprintf(dir, sizeof(dir), "%s/report_statefail", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t now = local_epoch(2026, 12, 22, 10, 5, 0);
        char nowstr[32];
        snprintf(nowstr, sizeof(nowstr), "%lld", (long long)now);
        setenv("MTRTOOL_TEST_NOW_EPOCH", nowstr, 1);
        char cerr[256];
        CHECK(storage_ensure_dirs(absdir, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absdir, now, 300);
        fmt_path_buf(stateI, sizeof(stateI), "%s/state", absdir);
        CHECK(mkdir(stateI, 0755) == 0); /* force state save failure */
        CHECK(write_text_file(log, "") == 0);
        CHECK(write_role_config(cfg, "en", absdir, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        char evpath[1200];
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        CHECK(wait_file_contains(evpath, "\"type\":\"report_sent\"", 8000));
        CHECK(wait_file_contains(err, "state save failed", 3000));
        char logb[65536];
        CHECK(read_text_file_test(log, logb, sizeof(logb)) > 0);
        CHECK(count_substr_test(logb, "[Content-Type: application/json]") == 1);
        usleep(1200000);
        CHECK(read_text_file_test(log, logb, sizeof(logb)) > 0);
        CHECK(count_substr_test(logb, "[Content-Type: application/json]") == 1);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "\"type\":\"storage_error\"") != NULL);
        /* Repair the state path: daemon retries save without resending. */
        CHECK(rmdir(stateI) == 0);
        char statefile[1200];
        fmt_path_buf(statefile, sizeof(statefile), "%s/state", absdir);
        CHECK(wait_file_exists_test(statefile, 4000));
        storage_state_t st;
        for (int i = 0; i < 100; i++) {
            storage_state_load(absdir, &st);
            if (strcmp(st.last_report_date, "2026-12-22") == 0) break;
            usleep(20000);
        }
        CHECK(strcmp(st.last_report_date, "2026-12-22") == 0);
        usleep(500000);
        CHECK(read_text_file_test(log, logb, sizeof(logb)) > 0);
        CHECK(count_substr_test(logb, "[Content-Type: application/json]") == 1);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        /* Restart same day: persisted state now suppresses repeat send. */
        CHECK(write_text_file(log, "") == 0);
        pid_t pid2 = spawn_capture_argv(argv, out, err);
        CHECK(pid2 > 0);
        CHECK(wait_file_contains(err, "daemon started", 3000));
        usleep(1500000);
        CHECK(kill(pid2, SIGTERM) == 0);
        CHECK(wait_child_exit(pid2, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(file_size_test(log) == 0);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(count_substr_test(errbuf, "\"type\":\"report_sent\"") == 1);
    }

    /* ---- 15. History samples use real collection timestamps; no duplicate
     * stale records when raw_interval < sampling interval; midnight rollover
     * follows the sample timestamp. ---- */
    {
        char dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/align_history", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 23, 59, 57);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        CHECK(write_role_config_ex(cfg, "en", absdir, 1, 1, 3, "10:00", 0, 0,
                                   webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        char h1[1200], h2[1200];
        fmt_path_buf(h1, sizeof(h1), "%s/history/host-20261222.bin", absdir);
        fmt_path_buf(h2, sizeof(h2), "%s/history/host-20261223.bin", absdir);
        CHECK(wait_file_size_ge(h1,
                                (long)(STORAGE_HEADER_SIZE +
                                       STORAGE_HOST_RECORD_SIZE),
                                4000));
        CHECK(wait_file_size_ge(h2,
                                (long)(STORAGE_HEADER_SIZE +
                                       STORAGE_HOST_RECORD_SIZE),
                                6000));
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(file_size_test(h1) ==
              (long)(STORAGE_HEADER_SIZE + STORAGE_HOST_RECORD_SIZE));
        CHECK(file_size_test(h2) ==
              (long)(STORAGE_HEADER_SIZE + STORAGE_HOST_RECORD_SIZE));
        epoch_list_t el;
        memset(&el, 0, sizeof(el));
        storage_read_stats_t hst;
        storage_read_stats_reset(&hst);
        CHECK(storage_read_host_range(absdir, base - 10, base + 10,
                                      collect_epoch_cb, &el, &hst) ==
              STORAGE_OK);
        CHECK(el.count == 2);
        if (el.count == 2) {
            CHECK(el.epochs[0] == base);
            CHECK(el.epochs[1] >= base + 3 && el.epochs[1] <= base + 4);
            char d1[9], d2[9];
            util_format_local_date(el.epochs[0], d1);
            util_format_local_date(el.epochs[1], d2);
            CHECK(strcmp(d1, "20261222") == 0);
            CHECK(strcmp(d2, "20261223") == 0);
        }
    }

    /* ---- 16. Failed history writes do not advance the gap baseline; a later
     * successful write records sampling_gap since the last healthy write. */
    {
        char dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/gap_writefail", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 0, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        char hpath[1200], evpath[1200];
        fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-20261222.bin",
                     absdir);
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        CHECK(wait_file_size_ge(hpath,
                                (long)(STORAGE_HEADER_SIZE +
                                       STORAGE_HOST_RECORD_SIZE),
                                4000));
        CHECK(chmod(hpath, 0400) == 0); /* make host record append fail */
        usleep(3500000);
        CHECK(chmod(hpath, 0600) == 0);
        CHECK(wait_file_contains(evpath, "\"type\":\"sampling_gap\"", 6000));
        CHECK(wait_file_size_ge(hpath,
                                (long)(STORAGE_HEADER_SIZE +
                                       2 * STORAGE_HOST_RECORD_SIZE),
                                4000));
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(daemon_read_event_file(evpath, errbuf, sizeof(errbuf)) == 1);
        char *gp = strstr(errbuf, "\"gap_seconds\":");
        CHECK(gp != NULL);
        if (gp) {
            double gap = strtod(gp + strlen("\"gap_seconds\":"), NULL);
            CHECK(gap > 2.5 && gap < 12.0);
        }
        CHECK(strstr(errbuf, "\"type\":\"storage_error\"") != NULL);
        CHECK(count_host_records(absdir, base - 10, base + 20) >= 2);
    }

    /* ---- 17. >512 services and >255-byte cgroup paths persist, appear in
     * meta, and are locatable by export --name. ---- */
    {
        saved_env_t saved_cg = save_env_var("MTRTOOL_CGROUP_ROOT");
        char dir[1024], absdir[400], many[1200], absmany[400];
        snprintf(dir, sizeof(dir), "%s/svc_persist", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        snprintf(many, sizeof(many), "%s/many_cgroups", root);
        CHECK(mkdir(many, 0755) == 0);
        char rel[128];
        for (int i = 0; i < 520; i++) {
            snprintf(rel, sizeof(rel), "system.slice/svc%03d.service", i);
            write_cgroup_files(many, rel, "1\n", "2048\n",
                               "usage_usec 100000\n",
                               "8:0 rbytes=10 wbytes=20\n");
        }
        char deep[512];
        char longpart[155];
        memset(longpart, 'a', 150);
        longpart[150] = '\0';
        char longname[170];
        memset(longname, 'b', 150);
        memcpy(longname + 150, ".service", 9);
        snprintf(deep, sizeof(deep), "system.slice/%s/%s", longpart, longname);
        CHECK(strlen(deep) > 255);
        write_cgroup_files(many, deep, "2\n", "4096\n",
                           "usage_usec 100000\n",
                           "8:0 rbytes=10 wbytes=20\n");
        abs_from_cwd(many, absmany, sizeof(absmany));
        setenv("MTRTOOL_CGROUP_ROOT", absmany, 1);
        int64_t now = local_epoch(2026, 12, 22, 12, 0, 0);
        char nowstr[32];
        snprintf(nowstr, sizeof(nowstr), "%lld", (long long)now);
        setenv("MTRTOOL_TEST_NOW_EPOCH", nowstr, 1);
        char cerr[256];
        CHECK(storage_ensure_dirs(absdir, cerr, sizeof(cerr)) == STORAGE_OK);
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 0, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        char metapath[1200];
        fmt_path_buf(metapath, sizeof(metapath), "%s/meta/services.tsv",
                     absdir);
        CHECK(wait_file_lines_ge(metapath, 521, 10000));
        /* Unchanged repeated service ticks must not rewrite the meta file. */
        struct stat meta_st1, meta_st2;
        CHECK(stat(metapath, &meta_st1) == 0);
        usleep(1300000);
        CHECK(stat(metapath, &meta_st2) == 0);
        CHECK(meta_st1.st_ino == meta_st2.st_ino);
        CHECK(meta_st1.st_mtime == meta_st2.st_mtime);
        CHECK(meta_st1.st_size == meta_st2.st_size);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        list_collect_t lc;
        memset(&lc, 0, sizeof(lc));
        CHECK(storage_list_series(absdir, STORAGE_KIND_SERVICE,
                                  collect_name_cb, &lc) == STORAGE_OK);
        CHECK(lc.name_count == 521);
        char *metabuf = malloc(131072);
        CHECK(metabuf != NULL);
        if (metabuf) {
            CHECK(read_text_file_test(metapath, metabuf, 131072) > 0);
            for (int i = 0; i < 520; i++) {
                char p[128], h[STORAGE_HASH_HEX_SIZE];
                snprintf(p, sizeof(p), "system.slice/svc%03d.service", i);
                storage_hash_hex(p, h);
                if (strstr(metabuf, h) == NULL) {
                    CHECK(strstr(metabuf, h) != NULL);
                    break;
                }
            }
            char deephash[STORAGE_HASH_HEX_SIZE];
            storage_hash_hex(deep, deephash);
            CHECK(strstr(metabuf, deephash) != NULL);
            CHECK(strstr(metabuf, deep) != NULL);
            char svcpath[1400];
            fmt_path_buf(svcpath, sizeof(svcpath),
                         "%s/history/svc-%s-20261222.bin", absdir, deephash);
            CHECK(storage_validate_file(svcpath, STORAGE_MAGIC_SERVICE,
                                        STORAGE_SERVICE_RECORD_SIZE, NULL, NULL,
                                        NULL) == STORAGE_OK);
            free(metabuf);
        }
        char csv1[1200], csv2[1200], cliout[1200], clierr[1200];
        snprintf(csv1, sizeof(csv1), "%s/deep.csv", root);
        snprintf(csv2, sizeof(csv2), "%s/svc519.csv", root);
        snprintf(cliout, sizeof(cliout), "%s/cliout.txt", root);
        snprintf(clierr, sizeof(clierr), "%s/clierr.txt", root);
        const char *e_deep[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg,
                                "--range", "1h", "--type", "service",
                                "--name", deep, "--out", csv1, NULL};
        CHECK(run_mtrtool_capture_helper(e_deep, 5000, cliout, clierr, &code,
                                         &sig));
        CHECK(code == 0 && sig == 0);
        char csvbuf[8192];
        CHECK(read_text_file_test(csv1, csvbuf, sizeof(csvbuf)) > 0);
        CHECK(strstr(csvbuf, deep) != NULL);
        CHECK(count_file_lines(csv1) >= 2);
        const char *target = "system.slice/svc519.service";
        const char *e_519[] = {MTRTOOL_TEST_BIN, "export", "--config", cfg,
                               "--range", "1h", "--type", "service",
                               "--name", target, "--out", csv2, NULL};
        CHECK(run_mtrtool_capture_helper(e_519, 5000, cliout, clierr, &code,
                                         &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(read_text_file_test(csv2, csvbuf, sizeof(csvbuf)) > 0);
        CHECK(strstr(csvbuf, target) != NULL);
        CHECK(count_file_lines(csv2) >= 2);
        restore_env_var("MTRTOOL_CGROUP_ROOT", &saved_cg);
    }

    /* ---- 18. No-data report skip does not mark the date sent; restart with
     * later data catches up and sends once. ---- */
    {
        char dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/report_nodata", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t now = local_epoch(2026, 12, 22, 10, 5, 0);
        char nowstr[32];
        snprintf(nowstr, sizeof(nowstr), "%lld", (long long)now);
        setenv("MTRTOOL_TEST_NOW_EPOCH", nowstr, 1);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        char cerr[256], histdir[1200], corrupt_host[1200];
        CHECK(storage_ensure_dirs(absdir, cerr, sizeof(cerr)) == STORAGE_OK);
        fmt_path_buf(histdir, sizeof(histdir), "%s/history", absdir);
        fmt_path_buf(corrupt_host, sizeof(corrupt_host),
                     "%s/history/host-20261222.bin", absdir);
        uint8_t badhdr[STORAGE_HEADER_SIZE];
        storage_header_encode(STORAGE_MAGIC_DISK, STORAGE_HOST_RECORD_SIZE, 0,
                              badhdr);
        CHECK(write_binary_file(corrupt_host, badhdr, sizeof(badhdr)) == 0);
        CHECK(write_text_file(log, "") == 0);
        CHECK(write_role_config(cfg, "en", absdir, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        char evpath[1200];
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        CHECK(wait_file_contains(evpath, "\"type\":\"report_skipped\"", 6000));
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        storage_state_t st;
        CHECK(storage_state_load(absdir, &st) == STORAGE_OK);
        CHECK(st.last_report_date[0] == '\0');
        CHECK(file_size_test(log) == 0);
        CHECK(unlink(corrupt_host) == 0);
        seed_host_day(absdir, now, 300);
        (void)histdir;
        pid_t pid2 = spawn_capture_argv(argv, out, err);
        CHECK(pid2 > 0);
        CHECK(wait_file_contains(evpath, "\"type\":\"report_sent\"", 8000));
        CHECK(kill(pid2, SIGTERM) == 0);
        CHECK(wait_child_exit(pid2, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(storage_state_load(absdir, &st) == STORAGE_OK);
        CHECK(strcmp(st.last_report_date, "2026-12-22") == 0);
        char logb[65536];
        CHECK(read_text_file_test(log, logb, sizeof(logb)) > 0);
        CHECK(count_substr_test(logb, "[Content-Type: application/json]") == 1);
    }

    /* ---- 19. Delivered receipt + state write failure: restart while state is
     * still unwritable must not resend; fixing state backfills the watermark
     * during startup reconciliation. ---- */
    {
        char dir[1024], absdir[400], stateD[1200], evpath[1200],
            statefile[1200];
        snprintf(dir, sizeof(dir), "%s/report_receipt_restart", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t now = local_epoch(2026, 12, 22, 10, 5, 0);
        char nowstr[32];
        snprintf(nowstr, sizeof(nowstr), "%lld", (long long)now);
        setenv("MTRTOOL_TEST_NOW_EPOCH", nowstr, 1);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        char cerr[256];
        CHECK(storage_ensure_dirs(absdir, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absdir, now, 300);
        fmt_path_buf(stateD, sizeof(stateD), "%s/state", absdir);
        CHECK(mkdir(stateD, 0755) == 0);
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        CHECK(write_text_file(log, "") == 0);
        CHECK(write_role_config(cfg, "en", absdir, 1, 300, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        CHECK(wait_file_contains(evpath, "\"type\":\"report_sent\"", 8000));
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        char logb[65536];
        CHECK(read_text_file_test(log, logb, sizeof(logb)) > 0);
        CHECK(count_substr_test(logb, "[Content-Type: application/json]") == 1);
        /* Restart with state still a directory: receipt suppresses resend. */
        CHECK(write_text_file(log, "") == 0);
        pid_t pid2 = spawn_capture_argv(argv, out, err);
        CHECK(pid2 > 0);
        CHECK(wait_file_contains(err, "daemon started", 3000));
        usleep(1500000);
        CHECK(kill(pid2, SIGTERM) == 0);
        CHECK(wait_child_exit(pid2, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(file_size_test(log) == 0);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(count_substr_test(errbuf, "\"type\":\"report_sent\"") == 1);
        /* Repair state: startup reconciliation backfills from receipt. */
        CHECK(rmdir(stateD) == 0);
        fmt_path_buf(statefile, sizeof(statefile), "%s/state", absdir);
        CHECK(write_text_file(log, "") == 0);
        pid_t pid3 = spawn_capture_argv(argv, out, err);
        CHECK(pid3 > 0);
        CHECK(wait_file_contains(err, "daemon started", 3000));
        CHECK(wait_file_exists_test(statefile, 3000));
        storage_state_t st19;
        CHECK(storage_state_load(absdir, &st19) == STORAGE_OK);
        CHECK(strcmp(st19.last_report_date, "2026-12-22") == 0);
        usleep(400000);
        CHECK(kill(pid3, SIGTERM) == 0);
        CHECK(wait_child_exit(pid3, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(file_size_test(log) == 0);
        CHECK(read_text_file_test(evpath, errbuf, sizeof(errbuf)) > 0);
        CHECK(count_substr_test(errbuf, "\"type\":\"report_sent\"") == 1);
    }

    /* ---- 20. Report preparation runs off the sampling loop: a slow prepared
     * report keeps history ticking and SIGTERM during preparation exits
     * promptly without consuming the attempt or calling curl. ---- */
    {
        char dir[1024], absdir[400], hpath[1200], evpath[1200], cerr[256];
        snprintf(dir, sizeof(dir), "%s/report_prep_async", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t now = local_epoch(2026, 12, 22, 10, 5, 0);
        char nowstr[32];
        snprintf(nowstr, sizeof(nowstr), "%lld", (long long)now);
        setenv("MTRTOOL_TEST_NOW_EPOCH", nowstr, 1);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        CHECK(storage_ensure_dirs(absdir, cerr, sizeof(cerr)) == STORAGE_OK);
        seed_host_day(absdir, now, 300);
        fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-20261222.bin",
                     absdir);
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        CHECK(write_text_file(log, "") == 0);
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        long hbase = file_size_test(hpath);
        CHECK(hbase > (long)STORAGE_HEADER_SIZE);
        setenv("MTRTOOL_TEST_REPORT_PREP_DELAY_MS", "4000", 1);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        /* History keeps writing while the child prepares the report. */
        CHECK(wait_file_size_ge(hpath, hbase + 2 * STORAGE_HOST_RECORD_SIZE,
                                2400));
        char evtmp[4096];
        int prep_sent =
            read_text_file_test(evpath, evtmp, sizeof(evtmp)) > 0 &&
            strstr(evtmp, "\"type\":\"report_sent\"") != NULL;
        CHECK(prep_sent == 0);
        CHECK(file_size_test(log) == 0);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 2500, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(file_size_test(log) == 0);
        unsetenv("MTRTOOL_TEST_REPORT_PREP_DELAY_MS");
        /* Restart without delay: report is eligible and sends once. */
        CHECK(write_text_file(log, "") == 0);
        pid_t pid2 = spawn_capture_argv(argv, out, err);
        CHECK(pid2 > 0);
        CHECK(wait_file_contains(evpath, "\"type\":\"report_sent\"", 8000));
        CHECK(kill(pid2, SIGTERM) == 0);
        CHECK(wait_child_exit(pid2, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        char logb[65536];
        CHECK(read_text_file_test(log, logb, sizeof(logb)) > 0);
        CHECK(count_substr_test(logb, "[Content-Type: application/json]") == 1);
        storage_state_t st20;
        CHECK(storage_state_load(absdir, &st20) == STORAGE_OK);
        CHECK(strcmp(st20.last_report_date, "2026-12-22") == 0);
    }

    /* ---- 21. Sample wall epochs keep a 23:59:59 sample in the old date file
     * and roll over only with the actual sample timestamp. ---- */
    {
        char dir[1024], absdir[400], h22[1200], h23[1200];
        snprintf(dir, sizeof(dir), "%s/align_boundary", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 23, 59, 59);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        CHECK(write_role_config_ex(cfg, "en", absdir, 1, 1, 2, "10:00", 0, 0,
                                   webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        fmt_path_buf(h22, sizeof(h22), "%s/history/host-20261222.bin",
                     absdir);
        fmt_path_buf(h23, sizeof(h23), "%s/history/host-20261223.bin",
                     absdir);
        CHECK(wait_file_size_ge(h22,
                                (long)(STORAGE_HEADER_SIZE +
                                       STORAGE_HOST_RECORD_SIZE),
                                4000));
        CHECK(wait_file_size_ge(h23,
                                (long)(STORAGE_HEADER_SIZE +
                                       STORAGE_HOST_RECORD_SIZE),
                                5000));
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(file_size_test(h22) ==
              (long)(STORAGE_HEADER_SIZE + STORAGE_HOST_RECORD_SIZE));
        CHECK(file_size_test(h23) ==
              (long)(STORAGE_HEADER_SIZE + STORAGE_HOST_RECORD_SIZE));
        epoch_list_t el;
        memset(&el, 0, sizeof(el));
        storage_read_stats_t hst;
        storage_read_stats_reset(&hst);
        CHECK(storage_read_host_range(absdir, base - 5, base + 5,
                                      collect_epoch_cb, &el, &hst) ==
              STORAGE_OK);
        CHECK(el.count == 2);
        if (el.count == 2) {
            CHECK(el.epochs[0] == base);
            CHECK(el.epochs[1] >= base + 2 && el.epochs[1] <= base + 3);
            char d1[9], d2[9];
            util_format_local_date(el.epochs[0], d1);
            util_format_local_date(el.epochs[1], d2);
            CHECK(strcmp(d1, "20261222") == 0);
            CHECK(strcmp(d2, "20261223") == 0);
        }
    }

    /* ---- 22. Host append failure must not cause duplicate disk rows for the
     * same fast snapshot when raw ticks are faster than sampling. ---- */
    {
        char dir[1024], absdir[400], hpath[1200], dpath[1200];
        snprintf(dir, sizeof(dir), "%s/dedupe_hostfail", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        char cerr[256];
        CHECK(storage_ensure_dirs(absdir, cerr, sizeof(cerr)) == STORAGE_OK);
        fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-20261222.bin",
                     absdir);
        uint8_t hhdr[STORAGE_HEADER_SIZE];
        storage_header_encode(STORAGE_MAGIC_HOST, STORAGE_HOST_RECORD_SIZE, 0,
                              hhdr);
        CHECK(write_binary_file(hpath, hhdr, sizeof(hhdr)) == 0);
        CHECK(chmod(hpath, 0400) == 0);
        CHECK(write_role_config_ex(cfg, "en", absdir, 1, 1, 2, "10:00", 0, 0,
                                   webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        usleep(3800000);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(chmod(hpath, 0600) == 0);
        CHECK(file_size_test(hpath) == (long)STORAGE_HEADER_SIZE);
        fmt_path_buf(dpath, sizeof(dpath),
                     "%s/history/disk-vda-20261222.bin", absdir);
        CHECK(file_exists_test(dpath) == 1);
        epoch_list_t dl;
        memset(&dl, 0, sizeof(dl));
        storage_read_stats_t dst;
        storage_read_stats_reset(&dst);
        CHECK(storage_read_disk_range(absdir, "vda", base - 5, base + 10,
                                      collect_disk_epoch_cb, &dl, &dst) ==
              STORAGE_OK);
        CHECK(dl.count >= 1 && dl.count <= 3);
        for (size_t i = 0; i < dl.count && i < 64; i++) {
            for (size_t j = 0; j < i; j++) {
                if (dl.epochs[i] == dl.epochs[j]) {
                    CHECK(dl.epochs[i] != dl.epochs[j]);
                }
            }
        }
    }

    /* ---- 23. Comma-decimal locale: daemon loadavg parsing stays finite and
     * config/history work under LC_ALL/LC_NUMERIC=de_DE.UTF-8. ---- */
    {
        char locsrc[1024], locpath[600];
        snprintf(locsrc, sizeof(locsrc), "%s/locales", root);
        CHECK(mkdir(locsrc, 0755) == 0);
        int have_loc = generate_comma_locale(locsrc, locpath,
                                            sizeof(locpath));
        saved_env_t slc = save_env_var("LC_ALL");
        saved_env_t snum = save_env_var("LC_NUMERIC");
        saved_env_t sloc = save_env_var("LOCPATH");
        if (have_loc) {
            setenv("LOCPATH", locpath, 1);
            setenv("LC_ALL", "de_DE.UTF-8", 1);
            setenv("LC_NUMERIC", "de_DE.UTF-8", 1);
        }
        char dir[1024], absdir[400], hpath[1200];
        snprintf(dir, sizeof(dir), "%s/locale_daemon", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 0, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-20261222.bin",
                     absdir);
        CHECK(wait_file_size_ge(hpath,
                                (long)(STORAGE_HEADER_SIZE +
                                       STORAGE_HOST_RECORD_SIZE),
                                4000));
        CHECK(!file_exists_test(hpath) ||
              file_size_test(hpath) >= (long)STORAGE_HEADER_SIZE);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        load_check_t lc;
        memset(&lc, 0, sizeof(lc));
        storage_read_stats_t lst;
        storage_read_stats_reset(&lst);
        CHECK(storage_read_host_range(absdir, base - 10, base + 10,
                                      load_check_cb, &lc, &lst) ==
              STORAGE_OK);
        CHECK(lc.count >= 1);
        if (have_loc) {
            CHECK(isfinite(lc.load1) && isfinite(lc.load5) &&
                  isfinite(lc.load15));
        } else {
            CHECK(isfinite(lc.load1) && isfinite(lc.load5) &&
                  isfinite(lc.load15));
        }
        restore_env_var("LC_ALL", &slc);
        restore_env_var("LC_NUMERIC", &snum);
        restore_env_var("LOCPATH", &sloc);
    }

    /* ---- 24. Alert curl started during report preparation: report waits and
       acquires Feishu after alert completes; no BUSY failure/retry consumed. */
    {
        char dir[1024], absdir[400], evpath[1300], evbuf[65536];
        snprintf(dir, sizeof(dir), "%s/alert_during_prep", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 10, 5, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        char cerr2[256];
        CHECK(storage_ensure_dirs(absdir, cerr2, sizeof(cerr2)) == STORAGE_OK);
        seed_host_day(absdir, base, 300);
        char slowcurl[1200];
        fmt_path_buf(slowcurl, sizeof(slowcurl), "%s/slow_success_curl.sh",
                     root);
        write_exec_script(slowcurl,
            "#!/bin/sh\n"
            "log=\"${FAKE_CURL_LOG:-}\"\n"
            "if [ -n \"$log\" ]; then\n"
            "  { printf 'ARGS:'; for a in \"$@\"; do printf ' [%s]' \"$a\"; done;\n"
            "    printf '\\nBODY:'; cat; printf '\\nEND\\n'; } >> \"$log\";\n"
            "else cat >/dev/null; fi\n"
            "sleep 0.8\n"
            "printf '%s' '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n"
            "exit 0\n");
        CHECK(file_exists_test(slowcurl) == 1);
        setenv("MTRTOOL_CURL_PATH", slowcurl, 1);
        setenv("FAKE_CURL_LOG", log, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        setenv("MTRTOOL_TEST_REPORT_PREP_DELAY_MS", "1400", 1);
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 1, 1,
                                webhook, secret, 1, 0.10, 99.0, 1, 60) == 0);
        CHECK(write_text_file(log, "") == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        CHECK(wait_file_contains(evpath, "\"type\":\"report_sent\"", 12000));
        CHECK(read_text_file_test(evpath, evbuf, sizeof(evbuf)) > 0);
        CHECK(strstr(evbuf, "\"type\":\"alert_sent\"") != NULL);
        CHECK(strstr(evbuf, "\"type\":\"report_failed\"") == NULL);
        CHECK(wait_file_contains(err, "daily report sent and archived",
                                 2000));
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "daily report sent and archived") != NULL);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        char lgbuf[131072];
        CHECK(read_text_file_test(log, lgbuf, sizeof(lgbuf)) > 0);
        CHECK(count_substr_test(lgbuf, "[Content-Type: application/json]") ==
              2);
        storage_state_t st24;
        CHECK(storage_state_load(absdir, &st24) == STORAGE_OK);
        CHECK(strcmp(st24.last_report_date, "2026-12-22") == 0);
        CHECK(st24.pending_report_date[0] == '\0');
        CHECK(st24.report_fail_count == 0);
        unsetenv("MTRTOOL_TEST_REPORT_PREP_DELAY_MS");
        unsetenv("FAKE_CURL_SLEEP");
    }

    /* ---- 25. More than 16 disks: all 20 physical disks are persisted even
       though the TUI snapshot detail list stays capped at 16. ---- */
    {
        saved_env_t sdisk = save_env_var("MTRTOOL_PROC_DISKSTATS");
        saved_env_t ssys = save_env_var("MTRTOOL_SYS_BLOCK_ROOT");
        char dfile[1300], absdfile[600], dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/disks_many_storage", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        fmt_path_buf(dfile, sizeof(dfile), "%s/diskstats_many.txt", root);
        abs_from_cwd(dfile, absdfile, sizeof(absdfile));
        FILE *dfp = fopen(absdfile, "wb");
        CHECK(dfp != NULL);
        if (dfp) {
            for (int i = 0; i < 20; i++) {
                fprintf(dfp,
                        " 8 %d sd%c 100 0 1000 100 10 0 100 10 0 100 0 0 0 0 0 0 0\n",
                        i + 1, (char)('a' + i));
            }
            fclose(dfp);
        }
        setenv("MTRTOOL_PROC_DISKSTATS", absdfile, 1);
        setenv("MTRTOOL_SYS_BLOCK_ROOT",
               "tests/fixtures/no_such_sys_block_root", 1);
        int64_t base = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 0, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        usleep(2200000);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        char dpath[1300];
        for (int i = 0; i < 20; i++) {
            char name[32];
            snprintf(name, sizeof(name), "sd%c", (char)('a' + i));
            fmt_path_buf(dpath, sizeof(dpath),
                         "%s/history/disk-%s-20261222.bin", absdir, name);
            CHECK(file_exists_test(dpath) == 1);
            CHECK(storage_validate_file(dpath, STORAGE_MAGIC_DISK,
                                        STORAGE_DISK_RECORD_SIZE, NULL, NULL,
                                        NULL) == STORAGE_OK);
        }
        restore_env_var("MTRTOOL_PROC_DISKSTATS", &sdisk);
        restore_env_var("MTRTOOL_SYS_BLOCK_ROOT", &ssys);
    }

    /* ---- 26. Service identity/meta cache churn: a known colliding active
       survivor stays findable across generations, meta stays unique, and the
       live meta/ts tables stay bounded (test-only cache stats hook). ---- */
    {
        saved_env_t scg = save_env_var("MTRTOOL_CGROUP_ROOT");
        saved_env_t sstats = save_env_var("MTRTOOL_TEST_DAEMON_CACHE_STATS");
        saved_env_t slookup = save_env_var("MTRTOOL_TEST_DAEMON_CACHE_LOOKUP");
        char cgroot[1024], abscg[600], metapath[1300], statpath[1300];
        snprintf(cgroot, sizeof(cgroot), "%s/cgroup_churn", root);
        CHECK(mkdir(cgroot, 0755) == 0);
        abs_from_cwd(cgroot, abscg, sizeof(abscg));
        setenv("MTRTOOL_CGROUP_ROOT", abscg, 1);
        fmt_path_buf(statpath, sizeof(statpath), "%s/churn_cache_stats.txt",
                     root);
        CHECK(write_text_file(statpath, "") == 0);
        setenv("MTRTOOL_TEST_DAEMON_CACHE_STATS", statpath, 1);
        char dir[1024], absdir[400];
        snprintf(dir, sizeof(dir), "%s/churn_storage", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        const int nsvc = 20;
        const char *keep_rel = "system.slice/churn-keep.service";
        char keep_hash[STORAGE_HASH_HEX_SIZE];
        storage_hash_hex(keep_rel, keep_hash);
        setenv("MTRTOOL_TEST_DAEMON_CACHE_LOOKUP", keep_hash, 1);
        size_t keep_slot = (size_t)(storage_hash_fnv1a64(keep_hash) & 63u);
        char collide_rel[128];
        collide_rel[0] = '\0';
        for (int i = 0; i < 100000; i++) {
            char cand[128], chash[STORAGE_HASH_HEX_SIZE];
            snprintf(cand, sizeof(cand),
                     "system.slice/churn-collide-%05d.service", i);
            storage_hash_hex(cand, chash);
            if ((size_t)(storage_hash_fnv1a64(chash) & 63u) == keep_slot) {
                snprintf(collide_rel, sizeof(collide_rel), "%s", cand);
                break;
            }
        }
        CHECK(collide_rel[0] != '\0');
        write_cgroup_files(cgroot, keep_rel, "1\n", "1048576\n",
                           "usage_usec 100000\n", "8:0 rbytes=10 wbytes=20\n");
        write_cgroup_files(cgroot, collide_rel, "1\n", "1048576\n",
                           "usage_usec 100000\n", "8:0 rbytes=10 wbytes=20\n");
        for (int i = 0; i < nsvc - 2; i++) {
            char rel[128];
            snprintf(rel, sizeof(rel), "system.slice/churn-g0-s%02d.service",
                     i);
            write_cgroup_files(cgroot, rel, "1\n", "1048576\n",
                               "usage_usec 100000\n",
                               "8:0 rbytes=10 wbytes=20\n");
        }
        CHECK(write_role_config_ex(cfg, "en", absdir, 1, 1, 1, "10:00", 0, 0,
                                   webhook, secret, 0, 0.1, 99.0, 1, 60) ==
              0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        fmt_path_buf(metapath, sizeof(metapath), "%s/meta/services.tsv",
                     absdir);
        CHECK(wait_file_lines_ge(metapath, nsvc, 6000));
        CHECK(wait_file_lines_ge(statpath, 1, 6000));
        char before_buf[131072];
        CHECK(read_text_file_test(metapath, before_buf, sizeof(before_buf)) >
              0);
        CHECK(count_substr_test(before_buf, "churn-g0-s00.service") == 2);
        CHECK(count_substr_test(before_buf, "churn-keep.service") == 2);
        int prev_lines = count_file_lines(statpath);
        for (int gen = 1; gen <= 3; gen++) {
            remove_tree(cgroot);
            CHECK(mkdir(cgroot, 0755) == 0);
            write_cgroup_files(cgroot, keep_rel, "1\n", "1048576\n",
                               "usage_usec 100000\n",
                               "8:0 rbytes=10 wbytes=20\n");
            for (int i = 0; i < nsvc - 1; i++) {
                char rel[128];
                snprintf(rel, sizeof(rel),
                         "system.slice/churn-g%d-s%02d.service", gen, i);
                write_cgroup_files(cgroot, rel, "1\n", "1048576\n",
                                   "usage_usec 100000\n",
                                   "8:0 rbytes=10 wbytes=20\n");
            }
            char needle[128], mbuf[262144], sbuf2[65536];
            snprintf(needle, sizeof(needle), "churn-g%d-s00.service", gen);
            double cstart = test_mono_s();
            int seen = 0;
            size_t mc = 0, mcap = 0, tc = 0, tcap = 0;
            int lm = 0, lt = 0;
            for (;;) {
                memset(sbuf2, 0, sizeof(sbuf2));
                int lines = 0;
                char lastline[512];
                lastline[0] = '\0';
                if (read_text_file_test(statpath, sbuf2, sizeof(sbuf2)) > 0) {
                    char *save = NULL;
                    for (char *ln = strtok_r(sbuf2, "\n", &save); ln;
                         ln = strtok_r(NULL, "\n", &save)) {
                        lines++;
                        snprintf(lastline, sizeof(lastline), "%s", ln);
                    }
                }
                if (lines > prev_lines) {
                    mc = mcap = tc = tcap = 0;
                    lm = lt = 0;
                    if (sscanf(lastline,
                               "meta_count=%zu meta_cap=%zu ts_count=%zu "
                               "ts_cap=%zu lookup_meta=%d lookup_ts=%d",
                               &mc, &mcap, &tc, &tcap, &lm, &lt) == 6) {
                        int meta_ready = 0;
                        if (read_text_file_test(metapath, mbuf,
                                                sizeof(mbuf)) > 0 &&
                            count_substr_test(mbuf, needle) == 2 &&
                            count_substr_test(mbuf,
                                              "churn-keep.service") == 2) {
                            meta_ready = 1;
                        }
                        if (meta_ready && mc == (size_t)nsvc &&
                            tc == (size_t)nsvc && mcap <= 128 && tcap <= 128 &&
                            lm == 1 && lt == 1) {
                            prev_lines = lines;
                            seen = 1;
                            break;
                        }
                    }
                }
                if ((test_mono_s() - cstart) * 1000.0 >= 6000.0) break;
                usleep(50000);
            }
            CHECK(seen == 1);
            CHECK(mc == (size_t)nsvc && tc == (size_t)nsvc);
            CHECK(mcap <= 128 && tcap <= 128);
            CHECK(lm == 1 && lt == 1);
            CHECK(read_text_file_test(metapath, mbuf, sizeof(mbuf)) > 0);
            CHECK(count_substr_test(mbuf, needle) == 2);
            CHECK(count_substr_test(mbuf, "churn-keep.service") == 2);
        }
        CHECK(pid_is_alive(pid) == 1);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        restore_env_var("MTRTOOL_CGROUP_ROOT", &scg);
        restore_env_var("MTRTOOL_TEST_DAEMON_CACHE_STATS", &sstats);
        restore_env_var("MTRTOOL_TEST_DAEMON_CACHE_LOOKUP", &slookup);
    }

    /* ---- 26b. Round 9 date-keyed state: failed send with unwritable legacy
       state completes with a durable per-date failed record (backoff/count),
       reports failure + state warning, exits cleanly, and a fresh restart
       inside 300 s recovers state from the record without retrying; after
       backoff the next attempt succeeds and writes delivered record. ---- */
    {
        char dir[1024], absdir[400], stateD[1300], evpath[1300];
        char recpath[1300], rbuf[1024], logbuf26[65536];
        snprintf(dir, sizeof(dir), "%s/report_fail_state", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 10, 5, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        char cerr26[256];
        CHECK(storage_ensure_dirs(absdir, cerr26, sizeof(cerr26)) ==
              STORAGE_OK);
        seed_host_day(absdir, base, 300);
        fmt_path_buf(stateD, sizeof(stateD), "%s/state", absdir);
        CHECK(mkdir(stateD, 0755) == 0);
        fmt_path_buf(recpath, sizeof(recpath), "%s/report-state/2026-12-22",
                     absdir);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_EXIT", "1", 1);
        setenv("FAKE_CURL_BODY", "{\"code\":1,\"msg\":\"fail\"}", 1);
        CHECK(write_text_file(log, "") == 0);
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        CHECK(wait_file_contains(err, "daily report send failed", 8000));
        CHECK(wait_file_contains(err, "state save also failed", 4000));
        CHECK(pid_is_alive(pid) == 1);
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "delivered") == NULL);
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        CHECK(wait_file_contains(evpath, "\"type\":\"report_failed\"", 4000));
        CHECK(read_text_file_test(recpath, rbuf, sizeof(rbuf)) > 0);
        CHECK(strstr(rbuf, "status=failed") != NULL);
        CHECK(strstr(rbuf, "attempt=1") != NULL);
        storage_lock_t slk26;
        storage_lock_init(&slk26);
        CHECK(storage_report_lock_acquire(absdir, 0, &slk26) == STORAGE_OK);
        storage_lock_release(&slk26);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        /* Restore legacy state; restart inside backoff makes no curl call and
           recovers failure/backoff fields from the date record. */
        CHECK(rmdir(stateD) == 0);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        CHECK(write_text_file(log, "") == 0);
        int64_t t2 = base + 10;
        char t2str[32];
        snprintf(t2str, sizeof(t2str), "%lld", (long long)t2);
        setenv("MTRTOOL_TEST_NOW_EPOCH", t2str, 1);
        pid_t pid26b = spawn_capture_argv(argv, out, err);
        CHECK(pid26b > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        usleep(1200000);
        CHECK(pid_is_alive(pid26b) == 1);
        CHECK(file_size_test(log) == 0);
        storage_state_t st26;
        CHECK(storage_state_load(absdir, &st26) == STORAGE_OK);
        CHECK(strcmp(st26.pending_report_date, "2026-12-22") == 0);
        CHECK(st26.report_fail_count == 1);
        CHECK(st26.report_last_attempt_epoch >= base &&
              st26.report_last_attempt_epoch <= base + 5);
        CHECK(kill(pid26b, SIGTERM) == 0);
        CHECK(wait_child_exit(pid26b, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        /* After backoff elapsed, attempt 2 succeeds and updates delivered
           record + watermark. */
        int64_t t3 = base + 300;
        char t3str[32];
        snprintf(t3str, sizeof(t3str), "%lld", (long long)t3);
        setenv("MTRTOOL_TEST_NOW_EPOCH", t3str, 1);
        CHECK(write_text_file(log, "") == 0);
        pid_t pid26c = spawn_capture_argv(argv, out, err);
        CHECK(pid26c > 0);
        CHECK(wait_file_contains(err, "daily report sent and archived", 8000));
        CHECK(read_text_file_test(log, logbuf26, sizeof(logbuf26)) > 0);
        CHECK(count_substr_test(logbuf26,
                                "[Content-Type: application/json]") == 1);
        CHECK(storage_state_load(absdir, &st26) == STORAGE_OK);
        CHECK(strcmp(st26.last_report_date, "2026-12-22") == 0);
        CHECK(read_text_file_test(recpath, rbuf, sizeof(rbuf)) > 0);
        CHECK(strstr(rbuf, "status=delivered") != NULL);
        CHECK(strstr(rbuf, "attempt=2") != NULL);
        CHECK(kill(pid26c, SIGTERM) == 0);
        CHECK(wait_child_exit(pid26c, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        /* Restore env for following tests. */
        unsetenv("MTRTOOL_TEST_NOW_EPOCH");
    }

    /* ---- 27. Load average is captured in the fast snapshot and reused on a
       retry/misaligned raw tick; a later loadavg file change must not leak
       into the older persisted sample. ---- */
    {
        saved_env_t sload = save_env_var("MTRTOOL_PROC_LOADAVG");
        char lfile[1300], abslfile[600], dir[1024], absdir[400], hpath[1300];
        fmt_path_buf(lfile, sizeof(lfile), "%s/loadavg_retry.txt", root);
        abs_from_cwd(lfile, abslfile, sizeof(abslfile));
        CHECK(write_text_file(lfile, "1.00 2.00 3.00\n") == 0);
        setenv("MTRTOOL_PROC_LOADAVG", abslfile, 1);
        snprintf(dir, sizeof(dir), "%s/loadavg_retry_storage", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        char cerr3[256];
        CHECK(storage_ensure_dirs(absdir, cerr3, sizeof(cerr3)) == STORAGE_OK);
        fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-20261222.bin",
                     absdir);
        uint8_t hhdr[STORAGE_HEADER_SIZE];
        storage_header_encode(STORAGE_MAGIC_HOST, STORAGE_HOST_RECORD_SIZE, 0,
                              hhdr);
        CHECK(write_binary_file(hpath, hhdr, sizeof(hhdr)) == 0);
        CHECK(chmod(hpath, 0400) == 0);
        int64_t base = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        CHECK(write_role_config_ex(cfg, "en", absdir, 1, 1, 2, "10:00", 0, 0,
                                   webhook, secret, 0, 0.1, 99.0, 1, 60) ==
              0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        usleep(300000);
        CHECK(write_text_file(lfile, "9.00 8.00 7.00\n") == 0);
        CHECK(chmod(hpath, 0600) == 0);
        CHECK(wait_file_size_ge(
            hpath,
            (long)(STORAGE_HEADER_SIZE + 2 * STORAGE_HOST_RECORD_SIZE),
            6000));
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        load_list_t ll;
        memset(&ll, 0, sizeof(ll));
        storage_read_stats_t lst2;
        storage_read_stats_reset(&lst2);
        CHECK(storage_read_host_range(absdir, base - 10, base + 10,
                                      collect_load_list_cb, &ll, &lst2) ==
              STORAGE_OK);
        CHECK(ll.count >= 2);
        if (ll.count >= 2) {
            CHECK(near(ll.l1[0], 1.0) && near(ll.l5[0], 2.0) &&
                  near(ll.l15[0], 3.0));
            CHECK(near(ll.l1[1], 9.0) && near(ll.l5[1], 8.0));
        }
        restore_env_var("MTRTOOL_PROC_LOADAVG", &sload);
    }

    /* ---- 28. SIGKILL of daemon during report prep: child must not inherit
       daemon/report locks, must die with parent, and a new daemon can start. */
    {
        saved_env_t sdelay = save_env_var("MTRTOOL_TEST_REPORT_PREP_DELAY_MS");
        char dir[1024], absdir[400], evpath[1300];
        snprintf(dir, sizeof(dir), "%s/orphan_prep", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 10, 5, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        char cerr4[256];
        CHECK(storage_ensure_dirs(absdir, cerr4, sizeof(cerr4)) == STORAGE_OK);
        seed_host_day(absdir, base, 300);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        setenv("MTRTOOL_TEST_REPORT_PREP_DELAY_MS", "5000", 1);
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        CHECK(write_text_file(log, "") == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        pid_t prep_pid = 0;
        double find_start = test_mono_s();
        while ((test_mono_s() - find_start) * 1000.0 < 2500.0) {
            prep_pid = find_first_child_pid(pid);
            if (prep_pid > 0) break;
            usleep(20000);
        }
        CHECK(prep_pid > 0);
        CHECK(kill(pid, SIGKILL) == 0);
        CHECK(wait_child_exit(pid, 3000, &code, &sig));
        CHECK(sig == SIGKILL);
        if (prep_pid > 0) {
            CHECK(wait_child_gone(prep_pid, 2500));
        }
        storage_lock_t ilk;
        storage_lock_init(&ilk);
        CHECK(storage_lock_acquire(absdir, &ilk) == STORAGE_OK);
        storage_lock_release(&ilk);
        storage_lock_t ilk2;
        storage_lock_init(&ilk2);
        CHECK(storage_report_lock_acquire(absdir, 0, &ilk2) == STORAGE_OK);
        storage_lock_release(&ilk2);
        unsetenv("MTRTOOL_TEST_REPORT_PREP_DELAY_MS");
        CHECK(write_text_file(log, "") == 0);
        pid_t pid2 = spawn_capture_argv(argv, out, err);
        CHECK(pid2 > 0);
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        CHECK(wait_file_contains(evpath, "\"type\":\"report_sent\"", 8000));
        CHECK(kill(pid2, SIGTERM) == 0);
        CHECK(wait_child_exit(pid2, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        char lgbuf[131072];
        CHECK(read_text_file_test(log, lgbuf, sizeof(lgbuf)) > 0);
        CHECK(count_substr_test(lgbuf, "[Content-Type: application/json]") ==
              1);
        restore_env_var("MTRTOOL_TEST_REPORT_PREP_DELAY_MS", &sdelay);
    }

    /* ---- 29. Blocked finalization persistence (with a forced first launch
       failure fallback) must not block sampling/SIGTERM; receipt/state proof
       is already durable before the blocked event append and restart does
       not resend. ---- */
    {
        saved_env_t sbar29 = save_env_var("MTRTOOL_TEST_FINALIZE_BARRIER");
        saved_env_t sfail29 =
            save_env_var("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT");
        char dir[1024], absdir[400], slow_script[1200], slow_log[1200];
        char evpath[1300], hpath[1300], evbuf2[8192];
        char barrier[1200], ready[1300];
        snprintf(dir, sizeof(dir), "%s/finalize_slow", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        fmt_path_buf(slow_script, sizeof(slow_script),
                     "%s/finalize_slow_curl.sh", root);
        fmt_path_buf(slow_log, sizeof(slow_log), "%s/finalize_slow.log",
                     root);
        char sbuf[2048];
        snprintf(sbuf, sizeof(sbuf),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "sleep 0.8\nprintf '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n",
                 slow_log);
        CHECK(write_text_file(slow_script, sbuf) == 0);
        CHECK(chmod(slow_script, 0755) == 0);
        CHECK(write_text_file(slow_log, "") == 0);
        fmt_path_buf(barrier, sizeof(barrier), "%s/finalize_barrier", root);
        CHECK(mkdir(barrier, 0755) == 0);
        fmt_path_buf(ready, sizeof(ready), "%s/ready", barrier);
        setenv("MTRTOOL_TEST_FINALIZE_BARRIER", barrier, 1);
        setenv("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT", "1", 1);
        int64_t base = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        char cerr29[256];
        CHECK(storage_ensure_dirs(absdir, cerr29, sizeof(cerr29)) ==
              STORAGE_OK);
        seed_host_day(absdir, base, 300);
        fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-20261222.bin",
                     absdir);
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        setenv("MTRTOOL_CURL_PATH", slow_script, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        unsetenv("FAKE_CURL_LOG");
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        CHECK(wait_file_contains(slow_log, "CALL", 5000));
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        double ewait = test_mono_s();
        while (!file_exists_test(evpath) &&
               (test_mono_s() - ewait) < 2000.0) {
            usleep(10000);
        }
        CHECK(file_exists_test(evpath));
        int evfd = open(evpath, O_RDWR | O_CLOEXEC);
        CHECK(evfd >= 0);
        if (evfd >= 0) CHECK(flock(evfd, LOCK_EX) == 0);
        /* Confirm finalization reached the post-receipt/state, pre-event
           point (including after the forced first launch failure). */
        CHECK(wait_file_exists_test(ready, 5000));
        char rcp29[1300], state29path[1300];
        fmt_path_buf(rcp29, sizeof(rcp29), "%s/report.receipt", absdir);
        fmt_path_buf(state29path, sizeof(state29path), "%s/state", absdir);
        CHECK(file_exists_test(rcp29) == 1);
        CHECK(file_exists_test(state29path) == 1);
        storage_state_t st29;
        CHECK(storage_state_load(absdir, &st29) == STORAGE_OK);
        CHECK(strcmp(st29.last_report_date, "2026-12-22") == 0);
        long hready = file_size_test(hpath);
        CHECK(read_text_file_test(evpath, evbuf2, sizeof(evbuf2)) > 0);
        CHECK(strstr(evbuf2, "\"type\":\"report_sent\"") == NULL);
        /* While the event lock is still held, another history sample must be
           written (sync blocked persistence would freeze sampling). */
        CHECK(wait_file_size_ge(hpath, hready + STORAGE_HOST_RECORD_SIZE,
                                4000));
        CHECK(pid_is_alive(pid) == 1);
        double tsig0 = test_mono_s();
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 2000, &code, &sig));
        double sigelapsed = test_mono_s() - tsig0;
        CHECK(code == 0 && sig == 0);
        CHECK(sigelapsed < 1.5);
        if (evfd >= 0) {
            CHECK(flock(evfd, LOCK_UN) == 0);
            close(evfd);
        }
        /* Restart: receipt/state proof already persisted before the blocked
           event append, so the same day's report is not resent. */
        unsetenv("MTRTOOL_TEST_FINALIZE_BARRIER");
        unsetenv("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT");
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        CHECK(write_text_file(log, "") == 0);
        pid_t pid_restart = spawn_capture_argv(argv, out, err);
        CHECK(pid_restart > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        usleep(1200000);
        CHECK(pid_is_alive(pid_restart) == 1);
        CHECK(file_size_test(log) == 0);
        CHECK(kill(pid_restart, SIGTERM) == 0);
        CHECK(wait_child_exit(pid_restart, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        restore_env_var("MTRTOOL_TEST_FINALIZE_BARRIER", &sbar29);
        restore_env_var("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT", &sfail29);
    }

    /* ---- 29b. Failed Feishu completion finalization is also off-loop:
       occupied report_failed event log cannot block sampling/SIGTERM. ---- */
    {
        saved_env_t sbar29b = save_env_var("MTRTOOL_TEST_FINALIZE_BARRIER");
        char dir[1024], absdir[400], fail_script[1200], fail_log[1200];
        char evpath[1300], hpath[1300], evbuf3[4096];
        char barrier29b[1300], ready29b[1400];
        fmt_path_buf(barrier29b, sizeof(barrier29b),
                     "%s/finalize_fail_barrier", root);
        CHECK(mkdir(barrier29b, 0755) == 0);
        fmt_path_buf(ready29b, sizeof(ready29b), "%s/ready", barrier29b);
        setenv("MTRTOOL_TEST_FINALIZE_BARRIER", barrier29b, 1);
        snprintf(dir, sizeof(dir), "%s/finalize_slow_fail", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        fmt_path_buf(fail_script, sizeof(fail_script),
                     "%s/finalize_fail_curl.sh", root);
        fmt_path_buf(fail_log, sizeof(fail_log), "%s/finalize_fail.log",
                     root);
        char sbuf[2048];
        snprintf(sbuf, sizeof(sbuf),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "sleep 0.6\nprintf '{\"code\":1,\"msg\":\"fail\"}'\n"
                 "exit 1\n",
                 fail_log);
        CHECK(write_text_file(fail_script, sbuf) == 0);
        CHECK(chmod(fail_script, 0755) == 0);
        CHECK(write_text_file(fail_log, "") == 0);
        int64_t base = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        char cerr29b[256];
        CHECK(storage_ensure_dirs(absdir, cerr29b, sizeof(cerr29b)) ==
              STORAGE_OK);
        seed_host_day(absdir, base, 300);
        fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-20261222.bin",
                     absdir);
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        setenv("MTRTOOL_CURL_PATH", fail_script, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        unsetenv("FAKE_CURL_LOG");
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        CHECK(wait_file_contains(fail_log, "CALL", 5000));
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        double ewait = test_mono_s();
        while (!file_exists_test(evpath) &&
               (test_mono_s() - ewait) < 2000.0) {
            usleep(10000);
        }
        CHECK(file_exists_test(evpath));
        int evfd = open(evpath, O_RDWR | O_CLOEXEC);
        CHECK(evfd >= 0);
        if (evfd >= 0) CHECK(flock(evfd, LOCK_EX) == 0);
        CHECK(wait_file_exists_test(ready29b, 5000));
        long hready29b = file_size_test(hpath);
        CHECK(wait_file_size_ge(hpath,
                                hready29b + STORAGE_HOST_RECORD_SIZE, 4000));
        CHECK(pid_is_alive(pid) == 1);
        CHECK(read_text_file_test(evpath, evbuf3, sizeof(evbuf3)) > 0);
        CHECK(strstr(evbuf3, "\"type\":\"report_failed\"") == NULL);
        double tsig0 = test_mono_s();
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 2000, &code, &sig));
        double sigelapsed = test_mono_s() - tsig0;
        CHECK(code == 0 && sig == 0);
        CHECK(sigelapsed < 1.5);
        if (evfd >= 0) {
            CHECK(flock(evfd, LOCK_UN) == 0);
            close(evfd);
        }
        restore_env_var("MTRTOOL_TEST_FINALIZE_BARRIER", &sbar29b);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
    }

    /* ---- 29c. No-webhook send-start failure is persisted off-loop: with
       the event log locked, prep completes, finalization blocks only in its
       worker, history keeps growing and SIGTERM exits quickly. ---- */
    {
        saved_env_t sbar29c = save_env_var("MTRTOOL_TEST_FINALIZE_BARRIER");
        saved_env_t sdelay29c =
            save_env_var("MTRTOOL_TEST_REPORT_PREP_DELAY_MS");
        char dir[1024], absdir[400], evpath[1300], hpath[1300], evbuf4[8192];
        snprintf(dir, sizeof(dir), "%s/finalize_nowebhook", root);
        abs_from_cwd(dir, absdir, sizeof(absdir));
        int64_t base = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        char cerr29c[256];
        CHECK(storage_ensure_dirs(absdir, cerr29c, sizeof(cerr29c)) ==
              STORAGE_OK);
        seed_host_day(absdir, base, 300);
        fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-20261222.bin",
                     absdir);
        char barrier29c[1300], ready29c[1400];
        fmt_path_buf(barrier29c, sizeof(barrier29c),
                     "%s/finalize_nowebhook_barrier", root);
        CHECK(mkdir(barrier29c, 0755) == 0);
        fmt_path_buf(ready29c, sizeof(ready29c), "%s/ready", barrier29c);
        setenv("MTRTOOL_TEST_FINALIZE_BARRIER", barrier29c, 1);
        setenv("MTRTOOL_TEST_REPORT_PREP_DELAY_MS", "600", 1);
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 1, 0, "",
                                "", 0, 0.1, 99.0, 1, 60) == 0);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        fmt_path_buf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
                     absdir);
        double ewait = test_mono_s();
        while (!file_exists_test(evpath) &&
               (test_mono_s() - ewait) < 2000.0) {
            usleep(10000);
        }
        CHECK(file_exists_test(evpath));
        int evfd = open(evpath, O_RDWR | O_CLOEXEC);
        CHECK(evfd >= 0);
        if (evfd >= 0) CHECK(flock(evfd, LOCK_EX) == 0);
        CHECK(wait_file_exists_test(ready29c, 5000));
        long hready29c = file_size_test(hpath);
        CHECK(wait_file_size_ge(hpath,
                                hready29c + STORAGE_HOST_RECORD_SIZE, 4000));
        CHECK(pid_is_alive(pid) == 1);
        CHECK(read_text_file_test(evpath, evbuf4, sizeof(evbuf4)) > 0);
        CHECK(strstr(evbuf4, "\"type\":\"report_failed\"") == NULL);
        double tsig0 = test_mono_s();
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 2000, &code, &sig));
        double sigelapsed = test_mono_s() - tsig0;
        CHECK(code == 0 && sig == 0);
        CHECK(sigelapsed < 1.5);
        if (evfd >= 0) {
            CHECK(flock(evfd, LOCK_UN) == 0);
            close(evfd);
        }
        unsetenv("MTRTOOL_TEST_FINALIZE_BARRIER");
        unsetenv("MTRTOOL_TEST_REPORT_PREP_DELAY_MS");
        restore_env_var("MTRTOOL_TEST_FINALIZE_BARRIER", &sbar29c);
        restore_env_var("MTRTOOL_TEST_REPORT_PREP_DELAY_MS", &sdelay29c);
    }

    /* ---- 30. Storage root ancestors are validated without following any
       symlink component; swapping an ancestor cannot redirect appends/cleanup
       to another tree, and startup through a symlink is rejected. */
    {
        char dir[1024], absdir[400], anchor[1400], anchor_moved[1400];
        char evil[1400], evil_storage[1800], evil_hist[2000], evil_ev[2000];
        snprintf(dir, sizeof(dir), "%s/root_guard", root);
        snprintf(anchor, sizeof(anchor), "%s/ancestor", dir);
        snprintf(anchor_moved, sizeof(anchor_moved), "%s/ancestor_moved", dir);
        snprintf(evil, sizeof(evil), "%s/evil", dir);
        snprintf(evil_storage, sizeof(evil_storage), "%s/storage", evil);
        snprintf(evil_hist, sizeof(evil_hist), "%s/history", evil_storage);
        snprintf(evil_ev, sizeof(evil_ev), "%s/events", evil_storage);
        CHECK(mkdir(dir, 0755) == 0);
        CHECK(mkdir(anchor, 0755) == 0);
        char storage[1800], hpath[2000];
        snprintf(storage, sizeof(storage), "%s/storage", anchor);
        abs_from_cwd(storage, absdir, sizeof(absdir));
        fmt_path_buf(hpath, sizeof(hpath), "%s/history/host-20261222.bin",
                     absdir);
        int64_t base = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        char cerr30[256];
        CHECK(storage_ensure_dirs(absdir, cerr30, sizeof(cerr30)) ==
              STORAGE_OK);
        CHECK(write_role_config(cfg, "en", absdir, 1, 1, "10:00", 0, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        /* Prepare an initially empty evil tree at the symlink destination. */
        CHECK(mkdir(evil, 0755) == 0);
        CHECK(storage_ensure_dirs(evil_storage, cerr30, sizeof(cerr30)) ==
              STORAGE_OK);
        const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid = spawn_capture_argv(argv, out, err);
        CHECK(pid > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        CHECK(wait_file_size_ge(hpath,
                                (long)(STORAGE_HEADER_SIZE +
                                       2 * STORAGE_HOST_RECORD_SIZE),
                                4000));
        CHECK(rename(anchor, anchor_moved) == 0);
        char abs_evil[400];
        abs_from_cwd(evil, abs_evil, sizeof(abs_evil));
        CHECK(symlink(abs_evil, anchor) == 0);
        char moved_hpath[2000];
        snprintf(moved_hpath, sizeof(moved_hpath),
                 "%s/ancestor_moved/storage/history/host-20261222.bin", dir);
        usleep(500000);
        long moved_size = file_size_test(moved_hpath);
        usleep(1000000);
        CHECK(pid_is_alive(pid) == 1);
        CHECK(file_size_test(moved_hpath) == moved_size);
        CHECK(count_dir_entries(evil_hist) == 0);
        CHECK(count_dir_entries(evil_ev) == 0);
        CHECK(kill(pid, SIGTERM) == 0);
        CHECK(wait_child_exit(pid, 3000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        /* Startup with an ancestor symlink component must fail cleanly and
           never touch the symlink target tree. */
        char linkanc[1400], linkstorage[1600], linkcfg[1200];
        char abs_linkstorage[400];
        snprintf(linkanc, sizeof(linkanc), "%s/link_ancestor", dir);
        snprintf(linkstorage, sizeof(linkstorage), "%s/storage", linkanc);
        abs_from_cwd(linkstorage, abs_linkstorage,
                     sizeof(abs_linkstorage));
        fmt_path_buf(linkcfg, sizeof(linkcfg), "%s/link_ancestor.ini", root);
        CHECK(symlink(abs_evil, linkanc) == 0);
        CHECK(write_role_config(linkcfg, "en", abs_linkstorage, 1, 1,
                                "10:00", 0, 0, webhook, secret, 0, 0.1, 99.0,
                                1, 60) == 0);
        char errbuf30[4096];
        const char *argv2[] = {MTRTOOL_TEST_BIN, "daemon", "--config", linkcfg,
                               NULL};
        pid_t pid2 = spawn_capture_argv(argv2, out, err);
        CHECK(pid2 > 0);
        CHECK(wait_child_exit(pid2, 3000, &code, &sig));
        CHECK(code != 0 && sig == 0);
        CHECK(read_text_file_test(err, errbuf30, sizeof(errbuf30)) > 0);
        CHECK(strstr(errbuf30, "storage") != NULL);
        CHECK(count_dir_entries(evil_hist) == 0);
        CHECK(count_dir_entries(evil_ev) == 0);
        /* Runtime replacement by a different real directory (same path, new
           dev/ino) is also rejected by the protected root identity check. */
        char anchor2[1400], moved2[1400], evil2[1400], storage2[1600];
        snprintf(anchor2, sizeof(anchor2), "%s/anc2", dir);
        snprintf(moved2, sizeof(moved2), "%s/anc2_moved", dir);
        snprintf(evil2, sizeof(evil2), "%s/evil2", dir);
        snprintf(storage2, sizeof(storage2), "%s/storage", anchor2);
        CHECK(mkdir(anchor2, 0755) == 0);
        CHECK(mkdir(evil2, 0755) == 0);
        char abs_storage2[400], evil2_storage[1600];
        abs_from_cwd(storage2, abs_storage2, sizeof(abs_storage2));
        CHECK(storage_ensure_dirs(abs_storage2, cerr30, sizeof(cerr30)) ==
              STORAGE_OK);
        char cfg2[1200];
        fmt_path_buf(cfg2, sizeof(cfg2), "%s/anc2.ini", root);
        CHECK(write_role_config(cfg2, "en", abs_storage2, 1, 1, "10:00", 0,
                                0, webhook, secret, 0, 0.1, 99.0, 1, 60) ==
              0);
        char evil2_storage_abs[400];
        snprintf(evil2_storage, sizeof(evil2_storage), "%s/storage", evil2);
        abs_from_cwd(evil2_storage, evil2_storage_abs,
                     sizeof(evil2_storage_abs));
        CHECK(storage_ensure_dirs(evil2_storage_abs, cerr30,
                                  sizeof(cerr30)) == STORAGE_OK);
        char hpath2[2000];
        snprintf(hpath2, sizeof(hpath2), "%s/history/host-20261222.bin",
                 abs_storage2);
        const char *argv3[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg2, NULL};
        pid_t pid3 = spawn_capture_argv(argv3, out, err);
        CHECK(pid3 > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        CHECK(wait_file_size_ge(hpath2,
                                (long)(STORAGE_HEADER_SIZE +
                                       2 * STORAGE_HOST_RECORD_SIZE),
                                4000));
        CHECK(rename(anchor2, moved2) == 0);
        CHECK(rename(evil2, anchor2) == 0);
        usleep(1400000);
        CHECK(pid_is_alive(pid3) == 1);
        char replaced_hist[1800];
        snprintf(replaced_hist, sizeof(replaced_hist), "%s/storage/history",
                 anchor2);
        CHECK(count_dir_entries(replaced_hist) == 0);
        CHECK(kill(pid3, SIGTERM) == 0);
        CHECK(wait_child_exit(pid3, 3000, &code, &sig));
        CHECK(code == 0 && sig == 0);
    }

    /* ---- 32. Round 6 P1-1: slow receipt (>250 ms) during finalization +
       SIGTERM must wait for durable receipt/state proof; same-day restart
       must not resend the report. ---- */
    {
        saved_env_t sdelay32 =
            save_env_var("MTRTOOL_TEST_RECEIPT_DELAY_MS");
        saved_env_t sbar32 = save_env_var("MTRTOOL_TEST_RECEIPT_BARRIER");
        char dir32[1024], abs32[400], bar32[1200], ready32[1300];
        char rcp32[1300], state32[1300], ev32[1300], err32[4096];
        snprintf(dir32, sizeof(dir32), "%s/finalize_slow_receipt", root);
        abs_from_cwd(dir32, abs32, sizeof(abs32));
        int64_t base32 = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr32[32];
        snprintf(basestr32, sizeof(basestr32), "%lld", (long long)base32);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr32, 1);
        char cerr32[256];
        CHECK(storage_ensure_dirs(abs32, cerr32, sizeof(cerr32)) ==
              STORAGE_OK);
        seed_host_day(abs32, base32, 300);
        fmt_path_buf(bar32, sizeof(bar32), "%s/receipt_slow_barrier", root);
        CHECK(mkdir(bar32, 0755) == 0);
        fmt_path_buf(ready32, sizeof(ready32), "%s/started", bar32);
        setenv("MTRTOOL_TEST_RECEIPT_DELAY_MS", "800", 1);
        setenv("MTRTOOL_TEST_RECEIPT_BARRIER", bar32, 1);
        CHECK(write_role_config(cfg, "en", abs32, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        CHECK(write_text_file(log, "") == 0);
        const char *argv32[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid32 = spawn_capture_argv(argv32, out, err);
        CHECK(pid32 > 0);
        CHECK(wait_file_exists_test(ready32, 8000));
        double t32 = test_mono_s();
        CHECK(kill(pid32, SIGTERM) == 0);
        CHECK(wait_child_exit(pid32, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(test_mono_s() - t32 < 3.0);
        fmt_path_buf(rcp32, sizeof(rcp32), "%s/report.receipt", abs32);
        fmt_path_buf(state32, sizeof(state32), "%s/state", abs32);
        CHECK(file_exists_test(rcp32) == 1);
        CHECK(file_exists_test(state32) == 1);
        storage_state_t st32;
        CHECK(storage_state_load(abs32, &st32) == STORAGE_OK);
        CHECK(strcmp(st32.last_report_date, "2026-12-22") == 0);
        fmt_path_buf(ev32, sizeof(ev32), "%s/events/events-20261222.log",
                     abs32);
        double evw32 = test_mono_s();
        while (strstr(errbuf, "\"type\":\"report_sent\"") == NULL &&
               (test_mono_s() - evw32) < 1.0) {
            (void)read_text_file_test(ev32, errbuf, sizeof(errbuf));
            if (strstr(errbuf, "\"type\":\"report_sent\"") != NULL) break;
            usleep(10000);
        }
        /* Restart same day: receipt/state proof suppresses resend. */
        unsetenv("MTRTOOL_TEST_RECEIPT_DELAY_MS");
        unsetenv("MTRTOOL_TEST_RECEIPT_BARRIER");
        CHECK(write_text_file(log, "") == 0);
        CHECK(write_text_file(ev32, "") == 0);
        pid_t pid32b = spawn_capture_argv(argv32, out, err);
        CHECK(pid32b > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        usleep(1200000);
        CHECK(pid_is_alive(pid32b) == 1);
        char log32[65536];
        CHECK(read_text_file_test(log, log32, sizeof(log32)) >= 0);
        CHECK(count_substr_test(log32, "[Content-Type: application/json]") ==
              0);
        CHECK(kill(pid32b, SIGTERM) == 0);
        CHECK(wait_child_exit(pid32b, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        restore_env_var("MTRTOOL_TEST_RECEIPT_DELAY_MS", &sdelay32);
        restore_env_var("MTRTOOL_TEST_RECEIPT_BARRIER", &sbar32);
        (void)err32;
    }

    /* ---- 33. Round 6 P2-6: failure state/backoff is persisted before the
       diagnostic report_failed event; SIGTERM while that event lock is held
       still leaves retry accounting and restart respects the 300 s backoff. ---- */
    {
        saved_env_t sdelay33 = save_env_var("MTRTOOL_TEST_REPORT_PREP_DELAY_MS");
        saved_env_t sbar33 = save_env_var("MTRTOOL_TEST_FINALIZE_BARRIER");
        char dir33[1024], abs33[400], failscript33[1200], faillog33[1200];
        char bar33[1200], ready33[1300], ev33[1300], hpath33[1300];
        char state33[1300], hbuf33[16000];
        snprintf(dir33, sizeof(dir33), "%s/failure_backoff_lock", root);
        abs_from_cwd(dir33, abs33, sizeof(abs33));
        fmt_path_buf(failscript33, sizeof(failscript33),
                     "%s/fail_curl_r6.sh", root);
        fmt_path_buf(faillog33, sizeof(faillog33), "%s/fail_curl_r6.log",
                     root);
        char fsbuf[2048];
        snprintf(fsbuf, sizeof(fsbuf),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "printf '{\"code\":1,\"msg\":\"fail\"}'\nexit 1\n",
                 faillog33);
        CHECK(write_text_file(failscript33, fsbuf) == 0);
        CHECK(chmod(failscript33, 0755) == 0);
        CHECK(write_text_file(faillog33, "") == 0);
        int64_t base33 = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr33[32];
        snprintf(basestr33, sizeof(basestr33), "%lld", (long long)base33);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr33, 1);
        char cerr33[256];
        CHECK(storage_ensure_dirs(abs33, cerr33, sizeof(cerr33)) ==
              STORAGE_OK);
        seed_host_day(abs33, base33, 300);
        fmt_path_buf(hpath33, sizeof(hpath33), "%s/history/host-20261222.bin",
                     abs33);
        fmt_path_buf(bar33, sizeof(bar33), "%s/failure_backoff_barrier",
                     root);
        CHECK(mkdir(bar33, 0755) == 0);
        fmt_path_buf(ready33, sizeof(ready33), "%s/ready", bar33);
        fmt_path_buf(ev33, sizeof(ev33), "%s/events/events-20261222.log",
                     abs33);
        fmt_path_buf(state33, sizeof(state33), "%s/state", abs33);
        setenv("MTRTOOL_TEST_REPORT_PREP_DELAY_MS", "600", 1);
        setenv("MTRTOOL_TEST_FINALIZE_BARRIER", bar33, 1);
        CHECK(write_role_config(cfg, "en", abs33, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        setenv("MTRTOOL_CURL_PATH", failscript33, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        const char *argv33[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid33 = spawn_capture_argv(argv33, out, err);
        CHECK(pid33 > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        double ewait33 = test_mono_s();
        while (!file_exists_test(ev33) && (test_mono_s() - ewait33) < 2000.0) {
            usleep(10000);
        }
        CHECK(file_exists_test(ev33));
        int evfd33 = open(ev33, O_RDWR | O_CLOEXEC);
        CHECK(evfd33 >= 0);
        if (evfd33 >= 0) CHECK(flock(evfd33, LOCK_EX) == 0);
        CHECK(wait_file_exists_test(ready33, 8000));
        storage_state_t st33;
        CHECK(storage_state_load(abs33, &st33) == STORAGE_OK);
        CHECK(strcmp(st33.pending_report_date, "2026-12-22") == 0);
        CHECK(st33.report_fail_count == 1);
        CHECK(st33.report_last_attempt_epoch >= base33);
        CHECK(read_text_file_test(ev33, hbuf33, sizeof(hbuf33)) > 0);
        CHECK(strstr(hbuf33, "\"type\":\"report_failed\"") == NULL);
        long hready33 = file_size_test(hpath33);
        CHECK(wait_file_size_ge(hpath33, hready33 + STORAGE_HOST_RECORD_SIZE,
                                4000));
        CHECK(pid_is_alive(pid33) == 1);
        double tsig33 = test_mono_s();
        CHECK(kill(pid33, SIGTERM) == 0);
        CHECK(wait_child_exit(pid33, 2500, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(test_mono_s() - tsig33 < 1.5);
        if (evfd33 >= 0) {
            CHECK(flock(evfd33, LOCK_UN) == 0);
            close(evfd33);
        }
        /* Restart inside 300 s retry backoff: no new curl attempt. */
        unsetenv("MTRTOOL_TEST_REPORT_PREP_DELAY_MS");
        unsetenv("MTRTOOL_TEST_FINALIZE_BARRIER");
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        CHECK(write_text_file(log, "") == 0);
        pid_t pid33b = spawn_capture_argv(argv33, out, err);
        CHECK(pid33b > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        usleep(1200000);
        CHECK(pid_is_alive(pid33b) == 1);
        CHECK(file_size_test(log) == 0);
        CHECK(storage_state_load(abs33, &st33) == STORAGE_OK);
        CHECK(st33.report_fail_count == 1);
        CHECK(kill(pid33b, SIGTERM) == 0);
        CHECK(wait_child_exit(pid33b, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        restore_env_var("MTRTOOL_TEST_REPORT_PREP_DELAY_MS", &sdelay33);
        restore_env_var("MTRTOOL_TEST_FINALIZE_BARRIER", &sbar33);
    }

    /* ---- 34. Round 6 P2-10: missing/non-executable curl launch failure with
       an occupied event lock must persist failure state, keep sampling, and
       exit promptly on SIGTERM. ---- */
    {
        saved_env_t sdelay34 = save_env_var("MTRTOOL_TEST_REPORT_PREP_DELAY_MS");
        saved_env_t sbar34 = save_env_var("MTRTOOL_TEST_FINALIZE_BARRIER");
        char dir34[1024], abs34[400], badcurl34[1200];
        char bar34[1200], ready34[1300], ev34[1300], hpath34[1300];
        char state34[1300], evbuf34[8192];
        snprintf(dir34, sizeof(dir34), "%s/missing_curl_lock", root);
        abs_from_cwd(dir34, abs34, sizeof(abs34));
        fmt_path_buf(badcurl34, sizeof(badcurl34), "%s/no_such_curl_r6",
                     root);
        (void)unlink(badcurl34);
        int64_t base34 = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr34[32];
        snprintf(basestr34, sizeof(basestr34), "%lld", (long long)base34);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr34, 1);
        char cerr34[256];
        CHECK(storage_ensure_dirs(abs34, cerr34, sizeof(cerr34)) ==
              STORAGE_OK);
        seed_host_day(abs34, base34, 300);
        fmt_path_buf(hpath34, sizeof(hpath34),
                     "%s/history/host-20261222.bin", abs34);
        fmt_path_buf(bar34, sizeof(bar34), "%s/missing_curl_barrier", root);
        CHECK(mkdir(bar34, 0755) == 0);
        fmt_path_buf(ready34, sizeof(ready34), "%s/ready", bar34);
        fmt_path_buf(ev34, sizeof(ev34), "%s/events/events-20261222.log",
                     abs34);
        fmt_path_buf(state34, sizeof(state34), "%s/state", abs34);
        setenv("MTRTOOL_TEST_REPORT_PREP_DELAY_MS", "600", 1);
        setenv("MTRTOOL_TEST_FINALIZE_BARRIER", bar34, 1);
        CHECK(write_role_config(cfg, "en", abs34, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        configure_fake_curl_env(script, log);
        setenv("MTRTOOL_CURL_PATH", badcurl34, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        const char *argv34[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid34 = spawn_capture_argv(argv34, out, err);
        CHECK(pid34 > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        double ewait34 = test_mono_s();
        while (!file_exists_test(ev34) && (test_mono_s() - ewait34) < 2000.0) {
            usleep(10000);
        }
        CHECK(file_exists_test(ev34));
        int evfd34 = open(ev34, O_RDWR | O_CLOEXEC);
        CHECK(evfd34 >= 0);
        if (evfd34 >= 0) CHECK(flock(evfd34, LOCK_EX) == 0);
        CHECK(wait_file_exists_test(ready34, 9000));
        storage_state_t st34;
        CHECK(storage_state_load(abs34, &st34) == STORAGE_OK);
        CHECK(strcmp(st34.pending_report_date, "2026-12-22") == 0);
        CHECK(st34.report_fail_count == 1);
        CHECK(read_text_file_test(ev34, evbuf34, sizeof(evbuf34)) > 0);
        CHECK(strstr(evbuf34, "\"type\":\"report_failed\"") == NULL);
        long hready34 = file_size_test(hpath34);
        CHECK(wait_file_size_ge(hpath34, hready34 + STORAGE_HOST_RECORD_SIZE,
                                4000));
        CHECK(pid_is_alive(pid34) == 1);
        double tsig34 = test_mono_s();
        CHECK(kill(pid34, SIGTERM) == 0);
        CHECK(wait_child_exit(pid34, 2500, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(test_mono_s() - tsig34 < 1.5);
        if (evfd34 >= 0) {
            CHECK(flock(evfd34, LOCK_UN) == 0);
            close(evfd34);
        }
        unsetenv("MTRTOOL_TEST_REPORT_PREP_DELAY_MS");
        unsetenv("MTRTOOL_TEST_FINALIZE_BARRIER");
        configure_fake_curl_env(script, log);
        restore_env_var("MTRTOOL_TEST_REPORT_PREP_DELAY_MS", &sdelay34);
        restore_env_var("MTRTOOL_TEST_FINALIZE_BARRIER", &sbar34);
    }

    /* ---- 35. Round 6 P1-2: alert trigger/sent events during an occupied
       event log are queued asynchronously; sampling and SIGTERM stay
       responsive and dropped events are recorded. ---- */
    {
        char dir35[1024], abs35[400], ev35[1300], hpath35[1300];
        char evbuf35[8192], logbuf35[65536];
        snprintf(dir35, sizeof(dir35), "%s/alert_event_queue_lock", root);
        abs_from_cwd(dir35, abs35, sizeof(abs35));
        int64_t base35 = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr35[32];
        snprintf(basestr35, sizeof(basestr35), "%lld", (long long)base35);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr35, 1);
        char cerr35[256];
        CHECK(storage_ensure_dirs(abs35, cerr35, sizeof(cerr35)) ==
              STORAGE_OK);
        fmt_path_buf(ev35, sizeof(ev35), "%s/events/events-20261222.log",
                     abs35);
        fmt_path_buf(hpath35, sizeof(hpath35),
                     "%s/history/host-20261222.bin", abs35);
        CHECK(write_role_config(cfg, "en", abs35, 1, 1, "10:00", 0, 1,
                                webhook, secret, 1, 0.1, 99.0, 1, 300) == 0);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        CHECK(write_text_file(log, "") == 0);
        const char *argv35[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid35 = spawn_capture_argv(argv35, out, err);
        CHECK(pid35 > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        double ewait35 = test_mono_s();
        while (!file_exists_test(ev35) && (test_mono_s() - ewait35) < 2000.0) {
            usleep(10000);
        }
        CHECK(file_exists_test(ev35));
        int evfd35 = open(ev35, O_RDWR | O_CLOEXEC);
        CHECK(evfd35 >= 0);
        if (evfd35 >= 0) CHECK(flock(evfd35, LOCK_EX) == 0);
        CHECK(wait_file_contains(log, "[Content-Type: application/json]",
                                 9000));
        CHECK(wait_file_exists_test(hpath35, 3000));
        long hready35 = file_size_test(hpath35);
        CHECK(wait_file_size_ge(hpath35, hready35 + STORAGE_HOST_RECORD_SIZE,
                                4000));
        CHECK(pid_is_alive(pid35) == 1);
        CHECK(read_text_file_test(ev35, evbuf35, sizeof(evbuf35)) > 0);
        CHECK(strstr(evbuf35, "\"type\":\"alert_triggered\"") == NULL);
        CHECK(strstr(evbuf35, "\"type\":\"alert_sent\"") == NULL);
        double tsig35 = test_mono_s();
        CHECK(kill(pid35, SIGTERM) == 0);
        CHECK(wait_child_exit(pid35, 2500, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(test_mono_s() - tsig35 < 1.5);
        if (evfd35 >= 0) {
            CHECK(flock(evfd35, LOCK_UN) == 0);
            close(evfd35);
        }
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "dropped") != NULL);
        CHECK(read_text_file_test(log, logbuf35, sizeof(logbuf35)) >= 0);
    }

    /* ---- 36. Round 6 P1-3: due report preparation with slow state load runs
       off the sampling loop; history keeps advancing and SIGTERM remains
       responsive while the report lock/state worker is delayed. ---- */
    {
        saved_env_t sdelay36 = save_env_var("MTRTOOL_TEST_STATE_LOAD_DELAY_MS");
        saved_env_t sbar36 = save_env_var("MTRTOOL_TEST_STATE_LOAD_BARRIER");
        char dir36[1024], abs36[400], state36[1300], bar36[1200];
        char ready36[1300], hpath36[1300];
        snprintf(dir36, sizeof(dir36), "%s/slow_state_due", root);
        abs_from_cwd(dir36, abs36, sizeof(abs36));
        int64_t base36 = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr36[32];
        snprintf(basestr36, sizeof(basestr36), "%lld", (long long)base36);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr36, 1);
        char cerr36[256];
        CHECK(storage_ensure_dirs(abs36, cerr36, sizeof(cerr36)) ==
              STORAGE_OK);
        seed_host_day(abs36, base36, 300);
        fmt_path_buf(state36, sizeof(state36), "%s/state", abs36);
        CHECK(write_text_file(state36,
                              "last_report_date=2026-12-21\n"
                              "pending_report_date=\n"
                              "report_fail_count=0\n"
                              "report_last_attempt_epoch=0\n") == 0);
        fmt_path_buf(hpath36, sizeof(hpath36),
                     "%s/history/host-20261222.bin", abs36);
        fmt_path_buf(bar36, sizeof(bar36), "%s/state_slow_barrier", root);
        CHECK(mkdir(bar36, 0755) == 0);
        fmt_path_buf(ready36, sizeof(ready36), "%s/started", bar36);
        setenv("MTRTOOL_TEST_STATE_LOAD_DELAY_MS", "1200", 1);
        setenv("MTRTOOL_TEST_STATE_LOAD_BARRIER", bar36, 1);
        CHECK(write_role_config(cfg, "en", abs36, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        CHECK(write_text_file(log, "") == 0);
        const char *argv36[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid36 = spawn_capture_argv(argv36, out, err);
        CHECK(pid36 > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        CHECK(wait_file_exists_test(ready36, 4000));
        long hready36 = file_size_test(hpath36);
        CHECK(hready36 > 0);
        CHECK(wait_file_size_ge(hpath36, hready36 + STORAGE_HOST_RECORD_SIZE,
                                4000));
        CHECK(pid_is_alive(pid36) == 1);
        double tsig36 = test_mono_s();
        CHECK(kill(pid36, SIGTERM) == 0);
        CHECK(wait_child_exit(pid36, 2500, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(test_mono_s() - tsig36 < 1.5);
        CHECK(file_size_test(log) == 0);
        storage_state_t st36;
        CHECK(storage_state_load(abs36, &st36) == STORAGE_OK);
        CHECK(st36.last_report_date[0] == '\0' ||
              strcmp(st36.last_report_date, "2026-12-22") != 0);
        storage_lock_t rlk36;
        storage_lock_init(&rlk36);
        CHECK(storage_report_lock_acquire(abs36, 0, &rlk36) == STORAGE_OK);
        storage_lock_release(&rlk36);
        unsetenv("MTRTOOL_TEST_STATE_LOAD_DELAY_MS");
        unsetenv("MTRTOOL_TEST_STATE_LOAD_BARRIER");
        restore_env_var("MTRTOOL_TEST_STATE_LOAD_DELAY_MS", &sdelay36);
        restore_env_var("MTRTOOL_TEST_STATE_LOAD_BARRIER", &sbar36);
    }

    /* ---- 37. Round 6 P1-2: report preparation lock/start failure emits its
       storage_error through the async daemon event queue; with the event log
       occupied, sampling and SIGTERM remain responsive. ---- */
    {
        char dir37[1024], abs37[400], rlock37[1300], ev37[1300];
        char hpath37[1300], evbuf37[8192];
        snprintf(dir37, sizeof(dir37), "%s/report_prep_fail_queue", root);
        abs_from_cwd(dir37, abs37, sizeof(abs37));
        int64_t base37 = local_epoch(2026, 12, 22, 9, 59, 58);
        char basestr37[32];
        snprintf(basestr37, sizeof(basestr37), "%lld", (long long)base37);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr37, 1);
        char cerr37[256];
        CHECK(storage_ensure_dirs(abs37, cerr37, sizeof(cerr37)) ==
              STORAGE_OK);
        seed_host_day(abs37, base37, 300);
        fmt_path_buf(hpath37, sizeof(hpath37),
                     "%s/history/host-20261222.bin", abs37);
        fmt_path_buf(rlock37, sizeof(rlock37), "%s/report.lock", abs37);
        CHECK(mkdir(rlock37, 0755) == 0); /* reliable lock-open failure */
        fmt_path_buf(ev37, sizeof(ev37), "%s/events/events-20261222.log",
                     abs37);
        CHECK(write_role_config(cfg, "en", abs37, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        CHECK(write_text_file(log, "") == 0);
        const char *argv37[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid37 = spawn_capture_argv(argv37, out, err);
        CHECK(pid37 > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        double ewait37 = test_mono_s();
        while (!file_exists_test(ev37) && (test_mono_s() - ewait37) < 2000.0) {
            usleep(10000);
        }
        CHECK(file_exists_test(ev37));
        int evfd37 = open(ev37, O_RDWR | O_CLOEXEC);
        CHECK(evfd37 >= 0);
        if (evfd37 >= 0) CHECK(flock(evfd37, LOCK_EX) == 0);
        /* Injected clock crosses daily_time after the lock is held. */
        CHECK(wait_file_contains(err, "storage error", 7000));
        long hready37 = file_size_test(hpath37);
        CHECK(wait_file_size_ge(hpath37, hready37 + STORAGE_HOST_RECORD_SIZE,
                                4000));
        CHECK(pid_is_alive(pid37) == 1);
        double tsig37 = test_mono_s();
        CHECK(kill(pid37, SIGTERM) == 0);
        CHECK(wait_child_exit(pid37, 2500, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(test_mono_s() - tsig37 < 1.5);
        if (evfd37 >= 0) {
            CHECK(flock(evfd37, LOCK_UN) == 0);
            close(evfd37);
        }
        CHECK(read_text_file_test(ev37, evbuf37, sizeof(evbuf37)) >= 0);
        CHECK(strstr(evbuf37, "\"type\":\"storage_error\"") == NULL);
        storage_state_t st37;
        CHECK(storage_state_load(abs37, &st37) == STORAGE_OK);
        CHECK(st37.last_report_date[0] == '\0');
    }

    /* ---- 38. Round 6 P1-3: before daily_time, slow state/lock handling in
       background reconciliation never blocks sampling or SIGTERM. ---- */
    {
        saved_env_t sdelay38 = save_env_var("MTRTOOL_TEST_STATE_LOAD_DELAY_MS");
        saved_env_t sbar38 = save_env_var("MTRTOOL_TEST_STATE_LOAD_BARRIER");
        char dir38[1024], abs38[400], state38[1300], bar38[1200];
        char ready38[1300], hpath38[1300];
        snprintf(dir38, sizeof(dir38), "%s/slow_state_not_due", root);
        abs_from_cwd(dir38, abs38, sizeof(abs38));
        int64_t base38 = local_epoch(2026, 12, 22, 9, 0, 0);
        char basestr38[32];
        snprintf(basestr38, sizeof(basestr38), "%lld", (long long)base38);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr38, 1);
        char cerr38[256];
        CHECK(storage_ensure_dirs(abs38, cerr38, sizeof(cerr38)) ==
              STORAGE_OK);
        seed_host_day(abs38, base38, 300);
        fmt_path_buf(state38, sizeof(state38), "%s/state", abs38);
        CHECK(write_text_file(state38,
                              "last_report_date=2026-12-21\n"
                              "pending_report_date=\n"
                              "report_fail_count=0\n"
                              "report_last_attempt_epoch=0\n") == 0);
        fmt_path_buf(hpath38, sizeof(hpath38),
                     "%s/history/host-20261222.bin", abs38);
        fmt_path_buf(bar38, sizeof(bar38), "%s/state_nd_barrier", root);
        CHECK(mkdir(bar38, 0755) == 0);
        fmt_path_buf(ready38, sizeof(ready38), "%s/started", bar38);
        setenv("MTRTOOL_TEST_STATE_LOAD_DELAY_MS", "1200", 1);
        setenv("MTRTOOL_TEST_STATE_LOAD_BARRIER", bar38, 1);
        CHECK(write_role_config(cfg, "en", abs38, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        CHECK(write_text_file(log, "") == 0);
        const char *argv38[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid38 = spawn_capture_argv(argv38, out, err);
        CHECK(pid38 > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        CHECK(wait_file_exists_test(ready38, 4000));
        long hready38 = file_size_test(hpath38);
        CHECK(wait_file_size_ge(hpath38, hready38 + STORAGE_HOST_RECORD_SIZE,
                                4000));
        CHECK(pid_is_alive(pid38) == 1);
        double tsig38 = test_mono_s();
        CHECK(kill(pid38, SIGTERM) == 0);
        CHECK(wait_child_exit(pid38, 2500, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(test_mono_s() - tsig38 < 1.5);
        CHECK(file_size_test(log) == 0);
        unsetenv("MTRTOOL_TEST_STATE_LOAD_DELAY_MS");
        unsetenv("MTRTOOL_TEST_STATE_LOAD_BARRIER");
        restore_env_var("MTRTOOL_TEST_STATE_LOAD_DELAY_MS", &sdelay38);
        restore_env_var("MTRTOOL_TEST_STATE_LOAD_BARRIER", &sbar38);
    }

    /* ---- 39. Round 7 P1-1: systemd stop semantics (KillMode=mixed and a
       simulated control-group/process-group SIGTERM) must keep the main-held
       report.lock until receipt/state proof lands; a concurrent manual
       report --send then sees the proof and cannot duplicate the send. ---- */
    {
        char unitbuf[8192];
        CHECK(read_text_file_test("systemd/mtrtool.service", unitbuf,
                                  sizeof(unitbuf)) > 0);
        CHECK(strstr(unitbuf, "KillMode=mixed") != NULL);
        CHECK(strstr(unitbuf, "KillMode=process") == NULL);
        CHECK(strstr(unitbuf, "NoNewPrivileges=yes") != NULL);
        saved_env_t sdelay39 =
            save_env_var("MTRTOOL_TEST_RECEIPT_DELAY_MS");
        saved_env_t sbar39 = save_env_var("MTRTOOL_TEST_RECEIPT_BARRIER");
        char dir39[1024], abs39[400], bar39[1200], ready39[1300];
        char mout39[1200], merr39[1200], rcp39[1300], state39[1300];
        char rec39[1300], ev39[1300], logbuf39[65536], mrbuf39[2048];
        char evbuf39[4096];
        snprintf(dir39, sizeof(dir39), "%s/pgroup_stop", root);
        abs_from_cwd(dir39, abs39, sizeof(abs39));
        int64_t base39 = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr39[32];
        snprintf(basestr39, sizeof(basestr39), "%lld", (long long)base39);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr39, 1);
        char cerr39[256];
        CHECK(storage_ensure_dirs(abs39, cerr39, sizeof(cerr39)) ==
              STORAGE_OK);
        seed_host_day(abs39, base39, 300);
        fmt_path_buf(bar39, sizeof(bar39), "%s/pgroup_barrier", root);
        CHECK(mkdir(bar39, 0755) == 0);
        fmt_path_buf(ready39, sizeof(ready39), "%s/started", bar39);
        fmt_path_buf(mout39, sizeof(mout39), "%s/manual_pgroup.out", root);
        fmt_path_buf(merr39, sizeof(merr39), "%s/manual_pgroup.err", root);
        fmt_path_buf(rcp39, sizeof(rcp39), "%s/report.receipt", abs39);
        fmt_path_buf(state39, sizeof(state39), "%s/state", abs39);
        fmt_path_buf(rec39, sizeof(rec39), "%s/report-state/2026-12-22",
                     abs39);
        fmt_path_buf(ev39, sizeof(ev39), "%s/events/events-20261222.log",
                     abs39);
        setenv("MTRTOOL_TEST_RECEIPT_DELAY_MS", "800", 1);
        setenv("MTRTOOL_TEST_RECEIPT_BARRIER", bar39, 1);
        CHECK(write_role_config(cfg, "en", abs39, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        CHECK(write_text_file(log, "") == 0);
        const char *argv39[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid39 = spawn_capture_argv_pgroup(argv39, out, err);
        CHECK(pid39 > 0);
        CHECK(wait_file_exists_test(ready39, 8000));
        storage_lock_t lk39;
        storage_lock_init(&lk39);
        CHECK(storage_report_lock_acquire(abs39, 0, &lk39) ==
              STORAGE_ERR_LOCKED);
        /* Simulate systemd control-group stop (SIGTERM to main + children). */
        CHECK(kill(-pid39, SIGTERM) == 0);
        usleep(150000);
        CHECK(pid_is_alive(pid39) == 1);
        storage_lock_t lk39b;
        storage_lock_init(&lk39b);
        CHECK(storage_report_lock_acquire(abs39, 0, &lk39b) ==
              STORAGE_ERR_LOCKED);
        const char *manual39[] = {MTRTOOL_TEST_BIN, "report", "--send",
                                  "--config", cfg, NULL};
        pid_t mpid39 = spawn_capture_argv(manual39, mout39, merr39);
        CHECK(mpid39 > 0);
        CHECK(wait_child_exit(pid39, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        int mcode39 = -1, msig39 = 0;
        CHECK(wait_child_exit(mpid39, 6000, &mcode39, &msig39));
        CHECK(mcode39 == 1 && msig39 == 0);
        CHECK(file_exists_test(rcp39) == 1);
        char rec39buf[1024];
        CHECK(read_text_file_test(rec39, rec39buf, sizeof(rec39buf)) > 0);
        CHECK(strstr(rec39buf, "status=delivered") != NULL);
        storage_state_t st39;
        CHECK(storage_state_load(abs39, &st39) == STORAGE_OK);
        CHECK(strcmp(st39.last_report_date, "2026-12-22") == 0);
        CHECK(read_text_file_test(merr39, mrbuf39, sizeof(mrbuf39)) > 0);
        CHECK(strstr(mrbuf39, "already sent") != NULL);
        CHECK(read_text_file_test(log, logbuf39, sizeof(logbuf39)) > 0);
        CHECK(count_substr_test(logbuf39, "[Content-Type: application/json]") ==
              1);
        CHECK(read_text_file_test(ev39, evbuf39, sizeof(evbuf39)) > 0);
        CHECK(count_substr_test(evbuf39, "\"type\":\"report_sent\"") == 1);
        storage_lock_t lk39c;
        storage_lock_init(&lk39c);
        CHECK(storage_report_lock_acquire(abs39, 0, &lk39c) == STORAGE_OK);
        storage_lock_release(&lk39c);
        unsetenv("MTRTOOL_TEST_RECEIPT_DELAY_MS");
        unsetenv("MTRTOOL_TEST_RECEIPT_BARRIER");
        restore_env_var("MTRTOOL_TEST_RECEIPT_DELAY_MS", &sdelay39);
        restore_env_var("MTRTOOL_TEST_RECEIPT_BARRIER", &sbar39);
    }

    /* ---- 40. Round 9 date-keyed delivered record: receipt/watermark conflicts
       plus occupied event log cannot lose delivery proof; SIGTERM abandons the
       diagnostic event append quickly, exits 0, and a same-day restart/recovery
       uses the delivered date record to suppress resend and backfill state. ---- */
    {
        char dir40[1024], abs40[400], state40[1300], rcp40[1300];
        char rec40[1300], rbuf40[1024], ev40[1300], evbuf40[8192];
        char mkcurl40[1200], mklog40[1200];
        snprintf(dir40, sizeof(dir40), "%s/delivered_record_proof", root);
        abs_from_cwd(dir40, abs40, sizeof(abs40));
        int64_t base40 = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr40[32];
        snprintf(basestr40, sizeof(basestr40), "%lld", (long long)base40);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr40, 1);
        char cerr40[256];
        CHECK(storage_ensure_dirs(abs40, cerr40, sizeof(cerr40)) ==
              STORAGE_OK);
        seed_host_day(abs40, base40, 300);
        fmt_path_buf(state40, sizeof(state40), "%s/state", abs40);
        fmt_path_buf(rcp40, sizeof(rcp40), "%s/report.receipt", abs40);
        fmt_path_buf(rec40, sizeof(rec40), "%s/report-state/2026-12-22",
                     abs40);
        fmt_path_buf(ev40, sizeof(ev40), "%s/events/events-20261222.log",
                     abs40);
        fmt_path_buf(mkcurl40, sizeof(mkcurl40), "%s/curl_mkconflict40.sh",
                     root);
        fmt_path_buf(mklog40, sizeof(mklog40), "%s/curl_mkconflict40.log",
                     root);
        char mks40[4096];
        snprintf(mks40, sizeof(mks40),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "mkdir '%s' '%s'\nprintf '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n",
                 mklog40, state40, rcp40);
        CHECK(write_text_file(mkcurl40, mks40) == 0);
        CHECK(chmod(mkcurl40, 0755) == 0);
        CHECK(write_text_file(mklog40, "") == 0);
        CHECK(write_role_config(cfg, "en", abs40, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        configure_fake_curl_env(script, log);
        setenv("MTRTOOL_CURL_PATH", mkcurl40, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        unsetenv("FAKE_CURL_LOG");
        const char *argv40[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid40 = spawn_capture_argv(argv40, out, err);
        CHECK(pid40 > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        int evfd40 = open(ev40, O_RDWR | O_CLOEXEC);
        CHECK(evfd40 >= 0);
        if (evfd40 >= 0) CHECK(flock(evfd40, LOCK_EX) == 0);
        double rwait40 = test_mono_s();
        while ((test_mono_s() - rwait40) < 5000.0) {
            if (read_text_file_test(rec40, rbuf40, sizeof(rbuf40)) > 0 &&
                strstr(rbuf40, "status=delivered") != NULL) {
                break;
            }
            usleep(20000);
        }
        CHECK(read_text_file_test(rec40, rbuf40, sizeof(rbuf40)) > 0);
        CHECK(strstr(rbuf40, "status=delivered") != NULL);
        usleep(300000); /* finalizer now blocked on report_sent event */
        double tsig40 = test_mono_s();
        CHECK(kill(pid40, SIGTERM) == 0);
        CHECK(wait_child_exit(pid40, 3000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK((test_mono_s() - tsig40) < 1.5);
        CHECK(read_text_file_test(ev40, evbuf40, sizeof(evbuf40)) >= 0);
        CHECK(strstr(evbuf40, "\"type\":\"report_sent\"") == NULL);
        if (evfd40 >= 0) {
            CHECK(flock(evfd40, LOCK_UN) == 0);
            close(evfd40);
        }
        CHECK(rmdir(state40) == 0);
        CHECK(rmdir(rcp40) == 0);
        /* Restart same day with clean storage: date record proof suppresses
           resend and backfills legacy state watermark. */
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        CHECK(write_text_file(log, "") == 0);
        pid_t pid40b = spawn_capture_argv(argv40, out, err);
        CHECK(pid40b > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        usleep(1200000);
        CHECK(pid_is_alive(pid40b) == 1);
        CHECK(file_size_test(log) == 0);
        storage_state_t st40;
        CHECK(storage_state_load(abs40, &st40) == STORAGE_OK);
        CHECK(strcmp(st40.last_report_date, "2026-12-22") == 0);
        CHECK(read_text_file_test(rec40, rbuf40, sizeof(rbuf40)) > 0);
        CHECK(strstr(rbuf40, "status=delivered") != NULL);
        CHECK(kill(pid40b, SIGTERM) == 0);
        CHECK(wait_child_exit(pid40b, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        unsetenv("MTRTOOL_TEST_NOW_EPOCH");
    }

    /* ---- 41. Round 9 date-keyed failed record: failure with state-save
       conflict + occupied report_failed event log + SIGTERM exits quickly,
       leaving failed date record/backoff; recovery restart at +10 s makes no
       curl call and backfills state from the record. ---- */
    {
        char dir41[1024], abs41[400], failscript41[1200], faillog41[1200];
        char state41[1300], rec41[1300], rbuf41[1024], ev41[1300];
        char evbuf41[8192];
        snprintf(dir41, sizeof(dir41), "%s/failed_record_proof", root);
        abs_from_cwd(dir41, abs41, sizeof(abs41));
        fmt_path_buf(failscript41, sizeof(failscript41),
                     "%s/curl_mkstatefail41.sh", root);
        fmt_path_buf(faillog41, sizeof(faillog41),
                     "%s/curl_mkstatefail41.log", root);
        int64_t base41 = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr41[32];
        snprintf(basestr41, sizeof(basestr41), "%lld", (long long)base41);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr41, 1);
        char cerr41[256];
        CHECK(storage_ensure_dirs(abs41, cerr41, sizeof(cerr41)) ==
              STORAGE_OK);
        seed_host_day(abs41, base41, 300);
        fmt_path_buf(state41, sizeof(state41), "%s/state", abs41);
        fmt_path_buf(rec41, sizeof(rec41), "%s/report-state/2026-12-22",
                     abs41);
        fmt_path_buf(ev41, sizeof(ev41), "%s/events/events-20261222.log",
                     abs41);
        char fsbuf41[4096];
        snprintf(fsbuf41, sizeof(fsbuf41),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "mkdir '%s'\nprintf '{\"code\":1,\"msg\":\"fail\"}'\nexit 1\n",
                 faillog41, state41);
        CHECK(write_text_file(failscript41, fsbuf41) == 0);
        CHECK(chmod(failscript41, 0755) == 0);
        CHECK(write_text_file(faillog41, "") == 0);
        CHECK(write_role_config(cfg, "en", abs41, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        setenv("MTRTOOL_CURL_PATH", failscript41, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        const char *argv41[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid41 = spawn_capture_argv(argv41, out, err);
        CHECK(pid41 > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        int evfd41 = open(ev41, O_RDWR | O_CLOEXEC);
        CHECK(evfd41 >= 0);
        if (evfd41 >= 0) CHECK(flock(evfd41, LOCK_EX) == 0);
        double rwait41 = test_mono_s();
        while ((test_mono_s() - rwait41) < 5000.0) {
            if (read_text_file_test(rec41, rbuf41, sizeof(rbuf41)) > 0 &&
                strstr(rbuf41, "status=failed") != NULL) {
                break;
            }
            usleep(20000);
        }
        CHECK(read_text_file_test(rec41, rbuf41, sizeof(rbuf41)) > 0);
        CHECK(strstr(rbuf41, "status=failed") != NULL);
        CHECK(strstr(rbuf41, "attempt=1") != NULL);
        usleep(300000);
        double tsig41 = test_mono_s();
        CHECK(kill(pid41, SIGTERM) == 0);
        CHECK(wait_child_exit(pid41, 3000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK((test_mono_s() - tsig41) < 1.5);
        CHECK(read_text_file_test(ev41, evbuf41, sizeof(evbuf41)) >= 0);
        CHECK(strstr(evbuf41, "\"type\":\"report_failed\"") == NULL);
        if (evfd41 >= 0) {
            CHECK(flock(evfd41, LOCK_UN) == 0);
            close(evfd41);
        }
        CHECK(rmdir(state41) == 0);
        /* Restart +10 s inside backoff: recover state fields, zero curl. */
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        CHECK(write_text_file(log, "") == 0);
        int64_t t41 = base41 + 10;
        char t41str[32];
        snprintf(t41str, sizeof(t41str), "%lld", (long long)t41);
        setenv("MTRTOOL_TEST_NOW_EPOCH", t41str, 1);
        pid_t pid41b = spawn_capture_argv(argv41, out, err);
        CHECK(pid41b > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        usleep(1200000);
        CHECK(pid_is_alive(pid41b) == 1);
        CHECK(file_size_test(log) == 0);
        storage_state_t st41;
        CHECK(storage_state_load(abs41, &st41) == STORAGE_OK);
        CHECK(strcmp(st41.pending_report_date, "2026-12-22") == 0);
        CHECK(st41.report_fail_count == 1);
        CHECK(st41.report_last_attempt_epoch >= base41 &&
              st41.report_last_attempt_epoch <= base41 + 5);
        CHECK(read_text_file_test(rec41, rbuf41, sizeof(rbuf41)) > 0);
        CHECK(strstr(rbuf41, "status=failed") != NULL);
        CHECK(strstr(rbuf41, "attempt=1") != NULL);
        CHECK(kill(pid41b, SIGTERM) == 0);
        CHECK(wait_child_exit(pid41b, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        unsetenv("MTRTOOL_TEST_NOW_EPOCH");
    }

    /* ---- 42. Round 7 P1-2: state watermark alone is sufficient durable
       proof when the receipt path is unwritable. ---- */
    {
        saved_env_t sdelay42 =
            save_env_var("MTRTOOL_TEST_RECEIPT_DELAY_MS");
        saved_env_t sbar42 = save_env_var("MTRTOOL_TEST_RECEIPT_BARRIER");
        char dir42[1024], abs42[400], rcp42[1300], state42[1300];
        char rec42[1300], ev42[1300], evbuf42[8192], bar42[1200];
        char ready42[1300];
        snprintf(dir42, sizeof(dir42), "%s/receipt_fail_state_proof", root);
        abs_from_cwd(dir42, abs42, sizeof(abs42));
        int64_t base42 = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr42[32];
        snprintf(basestr42, sizeof(basestr42), "%lld", (long long)base42);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr42, 1);
        char cerr42[256];
        CHECK(storage_ensure_dirs(abs42, cerr42, sizeof(cerr42)) ==
              STORAGE_OK);
        seed_host_day(abs42, base42, 300);
        fmt_path_buf(rcp42, sizeof(rcp42), "%s/report.receipt", abs42);
        fmt_path_buf(state42, sizeof(state42), "%s/state", abs42);
        fmt_path_buf(rec42, sizeof(rec42), "%s/report-state/2026-12-22",
                     abs42);
        fmt_path_buf(ev42, sizeof(ev42), "%s/events/events-20261222.log",
                     abs42);
        fmt_path_buf(bar42, sizeof(bar42), "%s/rcp_fail_barrier", root);
        CHECK(mkdir(bar42, 0755) == 0);
        fmt_path_buf(ready42, sizeof(ready42), "%s/started", bar42);
        setenv("MTRTOOL_TEST_RECEIPT_DELAY_MS", "800", 1);
        setenv("MTRTOOL_TEST_RECEIPT_BARRIER", bar42, 1);
        CHECK(write_role_config(cfg, "en", abs42, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        CHECK(write_text_file(log, "") == 0);
        const char *argv42[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid42 = spawn_capture_argv(argv42, out, err);
        CHECK(pid42 > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        CHECK(wait_file_exists_test(ready42, 8000));
        CHECK(mkdir(rcp42, 0755) == 0);
        CHECK(wait_file_contains(ev42, "\"type\":\"report_sent\"", 8000));
        char rec42buf[1024];
        CHECK(read_text_file_test(rec42, rec42buf, sizeof(rec42buf)) > 0);
        CHECK(strstr(rec42buf, "status=delivered") != NULL);
        storage_state_t st42;
        CHECK(storage_state_load(abs42, &st42) == STORAGE_OK);
        CHECK(strcmp(st42.last_report_date, "2026-12-22") == 0);
        CHECK(pid_is_alive(pid42) == 1);
        CHECK(kill(pid42, SIGTERM) == 0);
        CHECK(wait_child_exit(pid42, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        /* Restart same day: state watermark suppresses resend. */
        CHECK(write_text_file(log, "") == 0);
        pid_t pid42b = spawn_capture_argv(argv42, out, err);
        CHECK(pid42b > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        usleep(1200000);
        CHECK(pid_is_alive(pid42b) == 1);
        CHECK(file_size_test(log) == 0);
        CHECK(kill(pid42b, SIGTERM) == 0);
        CHECK(wait_child_exit(pid42b, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(read_text_file_test(ev42, evbuf42, sizeof(evbuf42)) > 0);
        CHECK(count_substr_test(evbuf42, "\"type\":\"report_sent\"") == 1);
        unsetenv("MTRTOOL_TEST_RECEIPT_DELAY_MS");
        unsetenv("MTRTOOL_TEST_RECEIPT_BARRIER");
        restore_env_var("MTRTOOL_TEST_RECEIPT_DELAY_MS", &sdelay42);
        restore_env_var("MTRTOOL_TEST_RECEIPT_BARRIER", &sbar42);
    }

    /* ---- 43. Round 9 P1: D intent/unknown record survives D+1 preparation,
       failure and clock rollback; D+1 first attempt fails independently
       without deleting D evidence; daemon/manual hints distinguish delivered
       vs not-delivered manual handling. ---- */
    {
        char dir43[1024], abs43[400], slowcur43[1200], slowlog43[1200];
        char recD43[1300], recD143[1300], rbufD43[1024], rbufD143[1024];
        char evD43[1300], evbufD43[8192], mout43[1200], merr43[1200];
        char merr43buf[8192];
        snprintf(dir43, sizeof(dir43), "%s/day_rollover_unknown", root);
        abs_from_cwd(dir43, abs43, sizeof(abs43));
        int64_t baseD = local_epoch(2026, 12, 22, 12, 0, 0);
        int64_t baseD1 = local_epoch(2026, 12, 23, 12, 0, 0);
        char bDstr[32], bD1str[32];
        snprintf(bDstr, sizeof(bDstr), "%lld", (long long)baseD);
        snprintf(bD1str, sizeof(bD1str), "%lld", (long long)baseD1);
        char cerr43[256];
        CHECK(storage_ensure_dirs(abs43, cerr43, sizeof(cerr43)) ==
              STORAGE_OK);
        seed_host_day(abs43, baseD, 300);
        seed_host_day(abs43, baseD1, 300);
        fmt_path_buf(recD43, sizeof(recD43), "%s/report-state/2026-12-22",
                     abs43);
        fmt_path_buf(recD143, sizeof(recD143),
                     "%s/report-state/2026-12-23", abs43);
        fmt_path_buf(evD43, sizeof(evD43),
                     "%s/events/events-20261222.log", abs43);
        fmt_path_buf(slowcur43, sizeof(slowcur43), "%s/slow43.sh", root);
        fmt_path_buf(slowlog43, sizeof(slowlog43), "%s/slow43.log", root);
        char s43[2048];
        snprintf(s43, sizeof(s43),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "sleep 5\nprintf '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n",
                 slowlog43);
        CHECK(write_text_file(slowcur43, s43) == 0);
        CHECK(chmod(slowcur43, 0755) == 0);
        CHECK(write_text_file(slowlog43, "") == 0);
        CHECK(write_role_config(cfg, "en", abs43, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        setenv("MTRTOOL_TEST_NOW_EPOCH", bDstr, 1);
        setenv("MTRTOOL_CURL_PATH", slowcur43, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        unsetenv("FAKE_CURL_LOG");
        const char *argv43[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid43 = spawn_capture_argv(argv43, out, err);
        CHECK(pid43 > 0);
        CHECK(wait_file_contains(slowlog43, "CALL", 4000));
        CHECK(kill(pid43, SIGTERM) == 0);
        CHECK(wait_child_exit(pid43, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(read_text_file_test(recD43, rbufD43, sizeof(rbufD43)) > 0);
        CHECK(strstr(rbufD43, "status=unknown") != NULL);
        CHECK(strstr(rbufD43, "attempt=1") != NULL);
        CHECK(read_text_file_test(evD43, evbufD43, sizeof(evbufD43)) > 0);
        CHECK(strstr(evbufD43, "\"type\":\"report_failed\"") == NULL);
        storage_state_t stD43;
        CHECK(storage_state_load(abs43, &stD43) == STORAGE_OK);
        CHECK(stD43.last_report_date[0] == '\0');
        /* Same-day restart: unknown record never auto-resends, localized hint
           covers both delivered and not-delivered operator decisions. */
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        CHECK(write_text_file(log, "") == 0);
        pid_t pid43b = spawn_capture_argv(argv43, out, err);
        CHECK(pid43b > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        double w43 = test_mono_s();
        while ((test_mono_s() - w43) < 5.0) {
            if (read_text_file_test(err, errbuf, sizeof(errbuf)) > 0 &&
                strstr(errbuf, "delivery is unconfirmed") != NULL) {
                break;
            }
            usleep(50000);
        }
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "delivery is unconfirmed") != NULL);
        CHECK(strstr(errbuf, "report-state/2026-12-22") != NULL);
        CHECK(strstr(errbuf, "do NOT delete") != NULL);
        CHECK(strstr(errbuf, "not delivered") != NULL);
        usleep(700000);
        CHECK(pid_is_alive(pid43b) == 1);
        CHECK(file_size_test(log) == 0);
        fmt_path_buf(mout43, sizeof(mout43), "%s/manual43.out", root);
        fmt_path_buf(merr43, sizeof(merr43), "%s/manual43.err", root);
        setenv("MTRTOOL_TEST_NOW_EPOCH", bDstr, 1);
        const char *manual43[] = {MTRTOOL_TEST_BIN, "report", "--config", cfg,
                                  "--send", "--lang", "en", NULL};
        pid_t mpid43 = spawn_capture_argv(manual43, mout43, merr43);
        CHECK(mpid43 > 0);
        int mcode43 = -1, msig43 = 0;
        CHECK(wait_child_exit(mpid43, 6000, &mcode43, &msig43));
        CHECK(mcode43 == 1 && msig43 == 0);
        CHECK(read_text_file_test(merr43, merr43buf, sizeof(merr43buf)) > 0);
        CHECK(strstr(merr43buf, "unconfirmed") != NULL);
        CHECK(strstr(merr43buf, "report-state/2026-12-22") != NULL);
        CHECK(strstr(merr43buf, "do NOT delete") != NULL);
        CHECK(strstr(merr43buf, "not delivered") != NULL);
        CHECK(strstr(merr43buf, "manually remove") != NULL);
        CHECK(file_size_test(log) == 0);
        CHECK(read_text_file_test(recD43, rbufD43, sizeof(rbufD43)) > 0);
        CHECK(strstr(rbufD43, "status=unknown") != NULL);
        CHECK(kill(pid43b, SIGTERM) == 0);
        CHECK(wait_child_exit(pid43b, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        /* D+1 failure writes only D+1 record and preserves D unknown record. */
        char failcur43[1200], faillog43[1200];
        fmt_path_buf(failcur43, sizeof(failcur43), "%s/fail43.sh", root);
        fmt_path_buf(faillog43, sizeof(faillog43), "%s/fail43.log", root);
        snprintf(s43, sizeof(s43),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "printf '{\"code\":1,\"msg\":\"fail\"}'\nexit 1\n",
                 faillog43);
        CHECK(write_text_file(failcur43, s43) == 0);
        CHECK(chmod(failcur43, 0755) == 0);
        CHECK(write_text_file(faillog43, "") == 0);
        setenv("MTRTOOL_CURL_PATH", failcur43, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_LOG");
        setenv("MTRTOOL_TEST_NOW_EPOCH", bD1str, 1);
        pid_t pid43c = spawn_capture_argv(argv43, out, err);
        CHECK(pid43c > 0);
        CHECK(wait_file_contains(err, "daily report send failed", 8000));
        CHECK(read_text_file_test(recD143, rbufD143, sizeof(rbufD143)) > 0);
        CHECK(strstr(rbufD143, "date=2026-12-23") != NULL);
        CHECK(strstr(rbufD143, "status=failed") != NULL);
        CHECK(strstr(rbufD143, "attempt=1") != NULL);
        CHECK(read_text_file_test(recD43, rbufD43, sizeof(rbufD43)) > 0);
        CHECK(strstr(rbufD43, "date=2026-12-22") != NULL);
        CHECK(strstr(rbufD43, "status=unknown") != NULL);
        CHECK(strstr(rbufD43, "attempt=1") != NULL);
        CHECK(kill(pid43c, SIGTERM) == 0);
        CHECK(wait_child_exit(pid43c, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        /* Clock rollback to D: unknown record blocks D again; D+1 record stays. */
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        CHECK(write_text_file(log, "") == 0);
        setenv("MTRTOOL_TEST_NOW_EPOCH", bDstr, 1);
        pid_t pid43d = spawn_capture_argv(argv43, out, err);
        CHECK(pid43d > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        w43 = test_mono_s();
        while ((test_mono_s() - w43) < 5.0) {
            if (read_text_file_test(err, errbuf, sizeof(errbuf)) > 0 &&
                strstr(errbuf, "delivery is unconfirmed") != NULL) {
                break;
            }
            usleep(50000);
        }
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "delivery is unconfirmed") != NULL);
        usleep(700000);
        CHECK(file_size_test(log) == 0);
        CHECK(read_text_file_test(recD43, rbufD43, sizeof(rbufD43)) > 0);
        CHECK(strstr(rbufD43, "status=unknown") != NULL);
        CHECK(read_text_file_test(recD143, rbufD143, sizeof(rbufD143)) > 0);
        CHECK(strstr(rbufD143, "status=failed") != NULL);
        CHECK(kill(pid43d, SIGTERM) == 0);
        CHECK(wait_child_exit(pid43d, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        unsetenv("MTRTOOL_TEST_NOW_EPOCH");
    }

    /* ---- 44. Round 9 P1/P2: per-date failure count/backoff independence,
       manual backoff under same-day clock rollback, yesterday 3 attempts do
       not cap today's first attempt, and clock rollback to yesterday still
       honors yesterday's cap. ---- */
    {
        char dir44[1024], abs44[400], failcur44[1200], faillog44[1200];
        char recD44[1300], recD144[1300], rbuf44[1024];
        snprintf(dir44, sizeof(dir44), "%s/date_keyed_retries", root);
        abs_from_cwd(dir44, abs44, sizeof(abs44));
        fmt_path_buf(failcur44, sizeof(failcur44), "%s/fail44.sh", root);
        fmt_path_buf(faillog44, sizeof(faillog44), "%s/fail44.log", root);
        char s44[2048];
        snprintf(s44, sizeof(s44),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "printf '{\"code\":1,\"msg\":\"fail\"}'\nexit 1\n",
                 faillog44);
        CHECK(write_text_file(failcur44, s44) == 0);
        CHECK(chmod(failcur44, 0755) == 0);
        CHECK(write_text_file(faillog44, "") == 0);
        char cerr44[256];
        CHECK(storage_ensure_dirs(abs44, cerr44, sizeof(cerr44)) ==
              STORAGE_OK);
        int64_t d0 = local_epoch(2026, 12, 22, 10, 5, 0);
        int64_t d1 = local_epoch(2026, 12, 23, 10, 5, 0);
        seed_host_day(abs44, d0, 300);
        seed_host_day(abs44, d1, 300);
        CHECK(write_role_config(cfg, "en", abs44, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfg44;
        CHECK(config_load(cfg, &cfg44, cferr, sizeof(cferr)) == 0);
        setenv("MTRTOOL_CURL_PATH", failcur44, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        fmt_path_buf(recD44, sizeof(recD44), "%s/report-state/2026-12-22",
                     abs44);
        fmt_path_buf(recD144, sizeof(recD144), "%s/report-state/2026-12-23",
                     abs44);
        storage_state_t st44;
        report_attempt_result_t res44;
        storage_state_init(&st44);
        CHECK(report_attempt(&cfg44, I18N_LANG_EN, d0, &st44, 1, &res44) ==
              STORAGE_OK);
        CHECK(res44.sent == 0 && st44.report_fail_count == 1);
        CHECK(read_text_file_test(recD44, rbuf44, sizeof(rbuf44)) > 0);
        CHECK(strstr(rbuf44, "status=failed") != NULL);
        CHECK(strstr(rbuf44, "attempt=1") != NULL);
        CHECK(file_size_test(faillog44) > 0);
        int calls44 = count_substr_test((read_text_file_test(faillog44, rbuf44,
                                                             sizeof(rbuf44)) > 0)
                                            ? rbuf44
                                            : "",
                                        "CALL");
        CHECK(calls44 == 1);
        /* Within backoff (future +100 and same-day rollback -100) refused. */
        CHECK(report_attempt(&cfg44, I18N_LANG_EN, d0 + 100, &st44, 1,
                             &res44) == STORAGE_OK);
        CHECK(res44.pending_backoff == 1 && res44.attempted == 0);
        CHECK(report_attempt(&cfg44, I18N_LANG_EN, d0 - 100, &st44, 1,
                             &res44) == STORAGE_OK);
        CHECK(res44.pending_backoff == 1 && res44.attempted == 0);
        CHECK(read_text_file_test(faillog44, rbuf44, sizeof(rbuf44)) > 0);
        CHECK(count_substr_test(rbuf44, "CALL") == 1);
        CHECK(report_attempt(&cfg44, I18N_LANG_EN, d0 + 300, &st44, 1,
                             &res44) == STORAGE_OK);
        CHECK(res44.sent == 0 && st44.report_fail_count == 2);
        CHECK(report_attempt(&cfg44, I18N_LANG_EN, d0 + 600, &st44, 1,
                             &res44) == STORAGE_OK);
        CHECK(res44.sent == 0 && st44.report_fail_count == 3);
        CHECK(report_attempt(&cfg44, I18N_LANG_EN, d0 + 900, &st44, 1,
                             &res44) == STORAGE_OK);
        CHECK(res44.pending_backoff == 1 && res44.attempted == 0);
        CHECK(read_text_file_test(faillog44, rbuf44, sizeof(rbuf44)) > 0);
        CHECK(count_substr_test(rbuf44, "CALL") == 3);
        CHECK(read_text_file_test(recD44, rbuf44, sizeof(rbuf44)) > 0);
        CHECK(strstr(rbuf44, "attempt=3") != NULL);
        /* D+1 starts at attempt 1 despite D having 3 attempts; D record stays. */
        CHECK(report_attempt(&cfg44, I18N_LANG_EN, d1, &st44, 1, &res44) ==
              STORAGE_OK);
        CHECK(res44.sent == 0 && res44.attempted == 1);
        CHECK(read_text_file_test(recD144, rbuf44, sizeof(rbuf44)) > 0);
        CHECK(strstr(rbuf44, "date=2026-12-23") != NULL);
        CHECK(strstr(rbuf44, "status=failed") != NULL);
        CHECK(strstr(rbuf44, "attempt=1") != NULL);
        CHECK(read_text_file_test(recD44, rbuf44, sizeof(rbuf44)) > 0);
        CHECK(strstr(rbuf44, "date=2026-12-22") != NULL);
        CHECK(strstr(rbuf44, "attempt=3") != NULL);
        CHECK(report_attempt(&cfg44, I18N_LANG_EN, d1 - 100, &st44, 1,
                             &res44) == STORAGE_OK);
        CHECK(res44.pending_backoff == 1 && res44.attempted == 0);
        CHECK(report_attempt(&cfg44, I18N_LANG_EN, d1 + 300, &st44, 1,
                             &res44) == STORAGE_OK);
        CHECK(res44.sent == 0 && st44.report_fail_count == 2);
        CHECK(report_attempt(&cfg44, I18N_LANG_EN, d1 + 600, &st44, 1,
                             &res44) == STORAGE_OK);
        CHECK(res44.sent == 0 && st44.report_fail_count == 3);
        CHECK(report_attempt(&cfg44, I18N_LANG_EN, d1 + 900, &st44, 1,
                             &res44) == STORAGE_OK);
        CHECK(res44.pending_backoff == 1 && res44.attempted == 0);
        CHECK(read_text_file_test(faillog44, rbuf44, sizeof(rbuf44)) > 0);
        CHECK(count_substr_test(rbuf44, "CALL") == 6);
        config_free(&cfg44);
    }

    /* ---- 45. Round 9 P2: failed record backoff uses failure completion time
       (async slow failed curl), not attempt/prep start time. ---- */
    {
        char dir45[1024], abs45[400], slowfail45[1200], slowflog45[1200];
        char rec45[1300], rbuf45[1024];
        snprintf(dir45, sizeof(dir45), "%s/failure_completion_time", root);
        abs_from_cwd(dir45, abs45, sizeof(abs45));
        fmt_path_buf(slowfail45, sizeof(slowfail45), "%s/slowfail45.sh", root);
        fmt_path_buf(slowflog45, sizeof(slowflog45), "%s/slowfail45.log",
                     root);
        char s45[2048];
        snprintf(s45, sizeof(s45),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "sleep 1.8\nprintf '{\"code\":1,\"msg\":\"fail\"}'\nexit 1\n",
                 slowflog45);
        CHECK(write_text_file(slowfail45, s45) == 0);
        CHECK(chmod(slowfail45, 0755) == 0);
        CHECK(write_text_file(slowflog45, "") == 0);
        char cerr45[256];
        CHECK(storage_ensure_dirs(abs45, cerr45, sizeof(cerr45)) ==
              STORAGE_OK);
        int64_t base45 = local_epoch(2026, 12, 22, 12, 0, 0);
        seed_host_day(abs45, base45, 300);
        CHECK(write_role_config(cfg, "en", abs45, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        char b45str[32];
        snprintf(b45str, sizeof(b45str), "%lld", (long long)base45);
        setenv("MTRTOOL_TEST_NOW_EPOCH", b45str, 1);
        setenv("MTRTOOL_CURL_PATH", slowfail45, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        const char *argv45[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid45 = spawn_capture_argv(argv45, out, err);
        CHECK(pid45 > 0);
        CHECK(wait_file_contains(err, "daily report send failed", 8000));
        CHECK(kill(pid45, SIGTERM) == 0);
        CHECK(wait_child_exit(pid45, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        fmt_path_buf(rec45, sizeof(rec45), "%s/report-state/2026-12-22",
                     abs45);
        CHECK(read_text_file_test(rec45, rbuf45, sizeof(rbuf45)) > 0);
        const char *ps45 = strstr(rbuf45, "started_ts=");
        const char *pu45 = strstr(rbuf45, "updated_ts=");
        CHECK(ps45 != NULL && pu45 != NULL);
        int64_t started45 = ps45 ? strtoll(ps45 + 11, NULL, 10) : 0;
        int64_t updated45 = pu45 ? strtoll(pu45 + 11, NULL, 10) : 0;
        CHECK(updated45 >= started45 + 1);
        storage_state_t st45;
        CHECK(storage_state_load(abs45, &st45) == STORAGE_OK);
        CHECK(st45.report_fail_count == 1);
        CHECK(st45.report_last_attempt_epoch == updated45);
        config_t cfg45;
        CHECK(config_load(cfg, &cfg45, cferr, sizeof(cferr)) == 0);
        report_attempt_result_t res45;
        storage_state_t tmp45;
        storage_state_init(&tmp45);
        /* A time that would be past backoff if started_ts were used, but is
           still within 300 s of failure completion, must be refused. */
        int64_t probe45 = started45 + 300;
        if (probe45 > updated45 + 299) probe45 = updated45 + 299;
        CHECK(probe45 > updated45);
        CHECK(report_attempt(&cfg45, I18N_LANG_EN, probe45, &tmp45, 1,
                             &res45) == STORAGE_OK);
        CHECK(res45.pending_backoff == 1 && res45.attempted == 0);
        CHECK(report_attempt(&cfg45, I18N_LANG_EN, updated45 + 300, &tmp45, 1,
                             &res45) == STORAGE_OK);
        CHECK(res45.attempted == 1 && res45.sent == 0);
        CHECK(read_text_file_test(slowflog45, rbuf45, sizeof(rbuf45)) > 0);
        CHECK(count_substr_test(rbuf45, "CALL") == 2);
        CHECK(read_text_file_test(rec45, rbuf45, sizeof(rbuf45)) > 0);
        CHECK(strstr(rbuf45, "attempt=2") != NULL);
        config_free(&cfg45);
        unsetenv("MTRTOOL_TEST_NOW_EPOCH");
    }

    /* ---- 46. Round 9 P1: cancel during preparation before curl starts
       clears only this attempt's intent (restoring previous failed record if
       any), consumes no attempt, keeps lock safe and allows later same-day
       send. ---- */
    {
        saved_env_t sbar46 = save_env_var("MTRTOOL_TEST_PREP_INTENT_BARRIER");
        char dir46[1024], abs46[400], bar46[1200], ready46[1300];
        char rec46[1300], rbuf46[1024], cur46[1200], log46[1200];
        snprintf(dir46, sizeof(dir46), "%s/prep_cancel_intent", root);
        abs_from_cwd(dir46, abs46, sizeof(abs46));
        fmt_path_buf(bar46, sizeof(bar46), "%s/bar46", root);
        CHECK(mkdir(bar46, 0755) == 0);
        fmt_path_buf(ready46, sizeof(ready46), "%s/ready", bar46);
        fmt_path_buf(cur46, sizeof(cur46), "%s/cur46.sh", root);
        fmt_path_buf(log46, sizeof(log46), "%s/cur46.log", root);
        char cs46[2048];
        snprintf(cs46, sizeof(cs46),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "printf '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n",
                 log46);
        CHECK(write_text_file(cur46, cs46) == 0);
        CHECK(chmod(cur46, 0755) == 0);
        CHECK(write_text_file(log46, "") == 0);
        char cerr46[256];
        CHECK(storage_ensure_dirs(abs46, cerr46, sizeof(cerr46)) ==
              STORAGE_OK);
        int64_t t46 = local_epoch(2026, 12, 22, 12, 0, 0);
        seed_host_day(abs46, t46, 300);
        CHECK(write_role_config(cfg, "en", abs46, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfg46;
        CHECK(config_load(cfg, &cfg46, cferr, sizeof(cferr)) == 0);
        setenv("MTRTOOL_CURL_PATH", cur46, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        setenv("MTRTOOL_TEST_PREP_INTENT_BARRIER", bar46, 1);
        fmt_path_buf(rec46, sizeof(rec46), "%s/report-state/2026-12-22",
                     abs46);
        report_async_t ctx46;
        report_async_init(&ctx46);
        report_attempt_result_t res46;
        CHECK(report_async_begin(&cfg46, I18N_LANG_EN, t46, 10, 0, 300, 3, 0,
                                 &ctx46, &res46) == STORAGE_OK);
        double w46 = test_mono_s();
        while (!file_exists_test(ready46) && (test_mono_s() - w46) < 5000.0) {
            (void)report_async_poll(&cfg46, I18N_LANG_EN, t46, &ctx46, &res46);
            usleep(10000);
        }
        CHECK(file_exists_test(ready46));
        (void)report_async_poll(&cfg46, I18N_LANG_EN, t46, &ctx46, &res46);
        CHECK(read_text_file_test(rec46, rbuf46, sizeof(rbuf46)) > 0);
        CHECK(strstr(rbuf46, "status=intent") != NULL);
        CHECK(strstr(rbuf46, "attempt=1") != NULL);
        CHECK(file_size_test(log46) == 0);
        CHECK(report_async_cancel_at(&cfg46, I18N_LANG_EN, t46, &ctx46) ==
              STORAGE_OK);
        CHECK(ctx46.in_flight == 0);
        CHECK(file_exists_test(rec46) == 0);
        CHECK(file_size_test(log46) == 0);
        storage_lock_t lk46;
        storage_lock_init(&lk46);
        CHECK(storage_report_lock_acquire(abs46, 0, &lk46) == STORAGE_OK);
        storage_lock_release(&lk46);
        unsetenv("MTRTOOL_TEST_PREP_INTENT_BARRIER");
        storage_state_t st46;
        storage_state_init(&st46);
        CHECK(report_attempt(&cfg46, I18N_LANG_EN, t46, &st46, 1, &res46) ==
              STORAGE_OK);
        CHECK(res46.sent == 1);
        CHECK(read_text_file_test(log46, rbuf46, sizeof(rbuf46)) > 0);
        CHECK(count_substr_test(rbuf46, "CALL") == 1);
        CHECK(read_text_file_test(rec46, rbuf46, sizeof(rbuf46)) > 0);
        CHECK(strstr(rbuf46, "status=delivered") != NULL);
        CHECK(strstr(rbuf46, "attempt=1") != NULL);
        config_free(&cfg46);
        restore_env_var("MTRTOOL_TEST_PREP_INTENT_BARRIER", &sbar46);
    }

    /* ---- 46b. Round 9 P1: prep-phase cancel after intent when a previous
       failed attempt exists restores that prior failed record/backoff instead
       of consuming a new attempt or deleting history. ---- */
    {
        saved_env_t sbar46b =
            save_env_var("MTRTOOL_TEST_PREP_INTENT_BARRIER");
        char dir46b[1024], abs46b[400], bar46b[1200], ready46b[1300];
        char rec46b[1300], rbuf46b[1024], failcur46b[1200], faillog46b[1200];
        char cur46b[1200], log46b[1200];
        snprintf(dir46b, sizeof(dir46b), "%s/prep_cancel_restore", root);
        abs_from_cwd(dir46b, abs46b, sizeof(abs46b));
        fmt_path_buf(bar46b, sizeof(bar46b), "%s/bar46b", root);
        CHECK(mkdir(bar46b, 0755) == 0);
        fmt_path_buf(ready46b, sizeof(ready46b), "%s/ready", bar46b);
        fmt_path_buf(failcur46b, sizeof(failcur46b), "%s/fail46b.sh", root);
        fmt_path_buf(faillog46b, sizeof(faillog46b), "%s/fail46b.log", root);
        fmt_path_buf(cur46b, sizeof(cur46b), "%s/cur46b.sh", root);
        fmt_path_buf(log46b, sizeof(log46b), "%s/cur46b.log", root);
        char s46b[4096];
        snprintf(s46b, sizeof(s46b),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "printf '{\"code\":1,\"msg\":\"fail\"}'\nexit 1\n",
                 faillog46b);
        CHECK(write_text_file(failcur46b, s46b) == 0);
        CHECK(chmod(failcur46b, 0755) == 0);
        CHECK(write_text_file(faillog46b, "") == 0);
        snprintf(s46b, sizeof(s46b),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "printf '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n",
                 log46b);
        CHECK(write_text_file(cur46b, s46b) == 0);
        CHECK(chmod(cur46b, 0755) == 0);
        CHECK(write_text_file(log46b, "") == 0);
        char cerr46b[256];
        CHECK(storage_ensure_dirs(abs46b, cerr46b, sizeof(cerr46b)) ==
              STORAGE_OK);
        int64_t t46b = local_epoch(2026, 12, 22, 12, 0, 0);
        seed_host_day(abs46b, t46b, 300);
        CHECK(write_role_config(cfg, "en", abs46b, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfg46b;
        CHECK(config_load(cfg, &cfg46b, cferr, sizeof(cferr)) == 0);
        setenv("MTRTOOL_CURL_PATH", failcur46b, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        fmt_path_buf(rec46b, sizeof(rec46b), "%s/report-state/2026-12-22",
                     abs46b);
        storage_state_t st46b;
        storage_state_init(&st46b);
        report_attempt_result_t res46b;
        CHECK(report_attempt(&cfg46b, I18N_LANG_EN, t46b, &st46b, 1,
                             &res46b) == STORAGE_OK);
        CHECK(res46b.sent == 0);
        CHECK(read_text_file_test(rec46b, rbuf46b, sizeof(rbuf46b)) > 0);
        CHECK(strstr(rbuf46b, "status=failed") != NULL);
        CHECK(strstr(rbuf46b, "attempt=1") != NULL);
        CHECK(read_text_file_test(faillog46b, rbuf46b, sizeof(rbuf46b)) > 0);
        CHECK(count_substr_test(rbuf46b, "CALL") == 1);
        setenv("MTRTOOL_CURL_PATH", cur46b, 1);
        CHECK(write_text_file(log46b, "") == 0);
        setenv("MTRTOOL_TEST_PREP_INTENT_BARRIER", bar46b, 1);
        report_async_t ctx46b;
        report_async_init(&ctx46b);
        CHECK(report_async_begin(&cfg46b, I18N_LANG_EN, t46b + 300, 10, 0,
                                 300, 3, 0, &ctx46b, &res46b) == STORAGE_OK);
        double w46b = test_mono_s();
        while (!file_exists_test(ready46b) &&
               (test_mono_s() - w46b) < 5000.0) {
            (void)report_async_poll(&cfg46b, I18N_LANG_EN, t46b + 300,
                                    &ctx46b, &res46b);
            usleep(10000);
        }
        CHECK(file_exists_test(ready46b));
        (void)report_async_poll(&cfg46b, I18N_LANG_EN, t46b + 300, &ctx46b,
                                &res46b);
        CHECK(read_text_file_test(rec46b, rbuf46b, sizeof(rbuf46b)) > 0);
        CHECK(strstr(rbuf46b, "status=intent") != NULL);
        CHECK(strstr(rbuf46b, "attempt=2") != NULL);
        CHECK(strstr(rbuf46b, "prev_attempt=1") != NULL);
        CHECK(file_size_test(log46b) == 0);
        CHECK(report_async_cancel_at(&cfg46b, I18N_LANG_EN, t46b + 300,
                                     &ctx46b) == STORAGE_OK);
        CHECK(read_text_file_test(rec46b, rbuf46b, sizeof(rbuf46b)) > 0);
        CHECK(strstr(rbuf46b, "status=failed") != NULL);
        CHECK(strstr(rbuf46b, "attempt=1") != NULL);
        CHECK(strstr(rbuf46b, "prev_attempt=0") != NULL);
        CHECK(file_size_test(log46b) == 0);
        storage_lock_t lk46b;
        storage_lock_init(&lk46b);
        CHECK(storage_report_lock_acquire(abs46b, 0, &lk46b) == STORAGE_OK);
        storage_lock_release(&lk46b);
        unsetenv("MTRTOOL_TEST_PREP_INTENT_BARRIER");
        CHECK(report_attempt(&cfg46b, I18N_LANG_EN, t46b + 300, &st46b, 1,
                             &res46b) == STORAGE_OK);
        CHECK(res46b.sent == 1);
        CHECK(read_text_file_test(log46b, rbuf46b, sizeof(rbuf46b)) > 0);
        CHECK(count_substr_test(rbuf46b, "CALL") == 1);
        CHECK(read_text_file_test(rec46b, rbuf46b, sizeof(rbuf46b)) > 0);
        CHECK(strstr(rbuf46b, "status=delivered") != NULL);
        CHECK(strstr(rbuf46b, "attempt=2") != NULL);
        config_free(&cfg46b);
        restore_env_var("MTRTOOL_TEST_PREP_INTENT_BARRIER", &sbar46b);
    }

    /* ---- 47. Round 9 P1: synchronous shutdown fallback completes the same
       date-record transitions: explicit send failure -> failed/backoff,
       ambiguous in-flight cancellation -> unknown (never failed/removed). ---- */
    {
        saved_env_t sfail47 =
            save_env_var("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT");
        char dir47[1024], abs47[400], cur47[1200], log47[1200];
        char rec47[1300], rbuf47[1024];
        snprintf(dir47, sizeof(dir47), "%s/sync_fallback_fail", root);
        abs_from_cwd(dir47, abs47, sizeof(abs47));
        fmt_path_buf(cur47, sizeof(cur47), "%s/cur47.sh", root);
        fmt_path_buf(log47, sizeof(log47), "%s/cur47.log", root);
        char s47[2048];
        snprintf(s47, sizeof(s47),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "printf '{\"code\":1,\"msg\":\"fail\"}'\nexit 1\n",
                 log47);
        CHECK(write_text_file(cur47, s47) == 0);
        CHECK(chmod(cur47, 0755) == 0);
        CHECK(write_text_file(log47, "") == 0);
        char cerr47[256];
        CHECK(storage_ensure_dirs(abs47, cerr47, sizeof(cerr47)) ==
              STORAGE_OK);
        int64_t t47 = local_epoch(2026, 12, 22, 12, 0, 0);
        seed_host_day(abs47, t47, 300);
        CHECK(write_role_config(cfg, "en", abs47, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfg47;
        CHECK(config_load(cfg, &cfg47, cferr, sizeof(cferr)) == 0);
        setenv("MTRTOOL_CURL_PATH", cur47, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        report_async_t ctx47;
        report_async_init(&ctx47);
        report_attempt_result_t res47;
        CHECK(report_async_begin(&cfg47, I18N_LANG_EN, t47, 10, 0, 300, 3, 0,
                                 &ctx47, &res47) == STORAGE_OK);
        double w47 = test_mono_s();
        while (ctx47.phase != 2 && (test_mono_s() - w47) < 5000.0) {
            (void)report_async_poll(&cfg47, I18N_LANG_EN, t47, &ctx47, &res47);
            usleep(5000);
        }
        CHECK(ctx47.phase == 2);
        CHECK(wait_file_contains(log47, "CALL", 2000));
        usleep(180000);
        setenv("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT", "100", 1);
        int64_t t47can = t47 + 50;
        CHECK(report_async_cancel_at(&cfg47, I18N_LANG_EN, t47can, &ctx47) ==
              STORAGE_OK);
        unsetenv("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT");
        fmt_path_buf(rec47, sizeof(rec47), "%s/report-state/2026-12-22",
                     abs47);
        CHECK(read_text_file_test(rec47, rbuf47, sizeof(rbuf47)) > 0);
        CHECK(strstr(rbuf47, "status=failed") != NULL);
        CHECK(strstr(rbuf47, "attempt=1") != NULL);
        char updneedle[64];
        snprintf(updneedle, sizeof(updneedle), "updated_ts=%lld",
                 (long long)t47can);
        CHECK(strstr(rbuf47, updneedle) != NULL);
        storage_state_t st47;
        CHECK(storage_state_load(abs47, &st47) == STORAGE_OK);
        CHECK(strcmp(st47.pending_report_date, "2026-12-22") == 0);
        CHECK(st47.report_fail_count == 1);
        CHECK(st47.report_last_attempt_epoch == t47can);
        storage_lock_t lk47;
        storage_lock_init(&lk47);
        CHECK(storage_report_lock_acquire(abs47, 0, &lk47) == STORAGE_OK);
        storage_lock_release(&lk47);
        CHECK(report_attempt(&cfg47, I18N_LANG_EN, t47can + 10, &st47, 1,
                             &res47) == STORAGE_OK);
        CHECK(res47.pending_backoff == 1 && res47.attempted == 0);
        CHECK(read_text_file_test(log47, rbuf47, sizeof(rbuf47)) > 0);
        CHECK(count_substr_test(rbuf47, "CALL") == 1);
        config_free(&cfg47);
        restore_env_var("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT", &sfail47);
    }

    /* ---- 47b. Round 9 P1: sync shutdown fallback for an ambiguous canceled
       in-flight send writes unknown (never failed/removed) and blocks resend. ---- */
    {
        saved_env_t sfail47b =
            save_env_var("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT");
        char dir47b[1024], abs47b[400], slow47b[1200], log47b[1200];
        char rec47b[1300], rbuf47b[1024];
        snprintf(dir47b, sizeof(dir47b), "%s/sync_fallback_unknown", root);
        abs_from_cwd(dir47b, abs47b, sizeof(abs47b));
        fmt_path_buf(slow47b, sizeof(slow47b), "%s/slow47b.sh", root);
        fmt_path_buf(log47b, sizeof(log47b), "%s/slow47b.log", root);
        char s47b[2048];
        snprintf(s47b, sizeof(s47b),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "sleep 5\nprintf '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n",
                 log47b);
        CHECK(write_text_file(slow47b, s47b) == 0);
        CHECK(chmod(slow47b, 0755) == 0);
        CHECK(write_text_file(log47b, "") == 0);
        char cerr47b[256];
        CHECK(storage_ensure_dirs(abs47b, cerr47b, sizeof(cerr47b)) ==
              STORAGE_OK);
        int64_t t47b = local_epoch(2026, 12, 22, 12, 0, 0);
        seed_host_day(abs47b, t47b, 300);
        CHECK(write_role_config(cfg, "en", abs47b, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfg47b;
        CHECK(config_load(cfg, &cfg47b, cferr, sizeof(cferr)) == 0);
        setenv("MTRTOOL_CURL_PATH", slow47b, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        report_async_t ctx47b;
        report_async_init(&ctx47b);
        report_attempt_result_t res47b;
        CHECK(report_async_begin(&cfg47b, I18N_LANG_EN, t47b, 10, 0, 300, 3,
                                 0, &ctx47b, &res47b) == STORAGE_OK);
        double w47b = test_mono_s();
        while (ctx47b.phase != 2 && (test_mono_s() - w47b) < 5000.0) {
            (void)report_async_poll(&cfg47b, I18N_LANG_EN, t47b, &ctx47b,
                                    &res47b);
            usleep(5000);
        }
        CHECK(ctx47b.phase == 2);
        CHECK(wait_file_contains(log47b, "CALL", 2000));
        setenv("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT", "100", 1);
        CHECK(report_async_cancel_at(&cfg47b, I18N_LANG_EN, t47b + 10,
                                     &ctx47b) == STORAGE_OK);
        unsetenv("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT");
        fmt_path_buf(rec47b, sizeof(rec47b), "%s/report-state/2026-12-22",
                     abs47b);
        CHECK(read_text_file_test(rec47b, rbuf47b, sizeof(rbuf47b)) > 0);
        CHECK(strstr(rbuf47b, "status=unknown") != NULL);
        CHECK(strstr(rbuf47b, "attempt=1") != NULL);
        CHECK(strstr(rbuf47b, "status=failed") == NULL);
        storage_state_t st47b;
        CHECK(storage_state_load(abs47b, &st47b) == STORAGE_OK);
        CHECK(st47b.last_report_date[0] == '\0');
        storage_lock_t lk47b;
        storage_lock_init(&lk47b);
        CHECK(storage_report_lock_acquire(abs47b, 0, &lk47b) == STORAGE_OK);
        storage_lock_release(&lk47b);
        CHECK(report_attempt(&cfg47b, I18N_LANG_EN, t47b + 20, &st47b, 1,
                             &res47b) == STORAGE_OK);
        CHECK(res47b.pending_unconfirmed == 1 && res47b.attempted == 0);
        CHECK(read_text_file_test(log47b, rbuf47b, sizeof(rbuf47b)) > 0);
        CHECK(count_substr_test(rbuf47b, "CALL") == 1);
        config_free(&cfg47b);
        restore_env_var("MTRTOOL_TEST_FINALIZE_LAUNCH_FAIL_COUNT", &sfail47b);
    }

    /* ---- 48. Round 9 P2: strict record parsing rejects duplicate/truncated/
       trailing/NUL corruption conservatively; strict directory fsync failure
       and path conflicts refuse sending before curl. ---- */
    {
        char dir48[1024], abs48[400], cur48[1200], log48[1200];
        char rec48[1300], orig48[1024];
        snprintf(dir48, sizeof(dir48), "%s/strict_state_record", root);
        abs_from_cwd(dir48, abs48, sizeof(abs48));
        fmt_path_buf(cur48, sizeof(cur48), "%s/cur48.sh", root);
        fmt_path_buf(log48, sizeof(log48), "%s/cur48.log", root);
        char s48[2048];
        snprintf(s48, sizeof(s48),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "printf '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n",
                 log48);
        CHECK(write_text_file(cur48, s48) == 0);
        CHECK(chmod(cur48, 0755) == 0);
        CHECK(write_text_file(log48, "") == 0);
        char cerr48[256];
        CHECK(storage_ensure_dirs(abs48, cerr48, sizeof(cerr48)) ==
              STORAGE_OK);
        int64_t t48 = local_epoch(2026, 12, 22, 12, 0, 0);
        seed_host_day(abs48, t48, 300);
        CHECK(write_role_config(cfg, "en", abs48, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        config_t cfg48;
        CHECK(config_load(cfg, &cfg48, cferr, sizeof(cferr)) == 0);
        setenv("MTRTOOL_CURL_PATH", cur48, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        storage_state_t st48;
        storage_state_init(&st48);
        report_attempt_result_t res48;
        CHECK(report_attempt(&cfg48, I18N_LANG_EN, t48, &st48, 1, &res48) ==
              STORAGE_OK);
        CHECK(res48.sent == 1);
        fmt_path_buf(rec48, sizeof(rec48), "%s/report-state/2026-12-22",
                     abs48);
        CHECK(read_text_file_test(rec48, orig48, sizeof(orig48)) > 0);
        long log48sz = file_size_test(log48);
        CHECK(log48sz > 0);
        char *variants[5];
        size_t vlens[5];
        for (int i = 0; i < 5; i++) {
            variants[i] = calloc(1, 2048);
            CHECK(variants[i] != NULL);
        }
        /* duplicate date appended */
        snprintf(variants[0], 2048, "%sdate=2026-12-22\n", orig48);
        vlens[0] = strlen(variants[0]);
        /* duplicate status appended */
        snprintf(variants[1], 2048, "%sstatus=delivered\n", orig48);
        vlens[1] = strlen(variants[1]);
        /* truncated mid-record */
        vlens[2] = strlen(orig48) / 2;
        memcpy(variants[2], orig48, vlens[2]);
        /* trailing garbage */
        snprintf(variants[3], 2048, "%strailing-garbage", orig48);
        vlens[3] = strlen(variants[3]);
        /* embedded NUL replacing a byte inside the record */
        size_t olen = strlen(orig48);
        memcpy(variants[4], orig48, olen);
        variants[4][olen / 2] = '\0';
        vlens[4] = olen;
        for (int i = 0; i < 5; i++) {
            CHECK(write_bytes_file(rec48, variants[i], vlens[i]) == 0);
            storage_state_t ts;
            storage_state_init(&ts);
            memset(&res48, 0, sizeof(res48));
            CHECK(report_attempt(&cfg48, I18N_LANG_EN, t48, &ts, 1, &res48) ==
                  STORAGE_OK);
            CHECK(res48.state_corrupt == 1 && res48.attempted == 0);
            CHECK(file_size_test(log48) == log48sz);
            char chk[2048];
            CHECK(read_text_file_test(rec48, chk, sizeof(chk)) >= 0);
            free(variants[i]);
        }
        /* Daemon/manual-style localized corrupt hint via CLI on truncated. */
        CHECK(write_bytes_file(rec48, orig48, strlen(orig48) / 2) == 0);
        char now48str[32];
        snprintf(now48str, sizeof(now48str), "%lld", (long long)t48);
        setenv("MTRTOOL_TEST_NOW_EPOCH", now48str, 1);
        const char *badcli48[] = {MTRTOOL_TEST_BIN, "report", "--config", cfg,
                                  "--send", "--lang", "en", NULL};
        char mout48[1200], merr48[1200], merr48buf[8192];
        fmt_path_buf(mout48, sizeof(mout48), "%s/mout48", root);
        fmt_path_buf(merr48, sizeof(merr48), "%s/merr48", root);
        pid_t mpid48 = spawn_capture_argv(badcli48, mout48, merr48);
        CHECK(mpid48 > 0);
        int mcode48 = -1, msig48 = 0;
        CHECK(wait_child_exit(mpid48, 6000, &mcode48, &msig48));
        CHECK(mcode48 == 1 && msig48 == 0);
        CHECK(read_text_file_test(merr48, merr48buf, sizeof(merr48buf)) > 0);
        CHECK(strstr(merr48buf, "state record for 2026-12-22 is corrupt") !=
              NULL);
        CHECK(strstr(merr48buf, "do NOT delete") != NULL);
        CHECK(strstr(merr48buf, "not delivered") != NULL);
        CHECK(file_size_test(log48) == log48sz);
        config_free(&cfg48);
        /* Strict directory-fsync failure refuses send before curl. */
        char dir48b[1024], abs48b[400], log48b[1200], cur48b[1200];
        snprintf(dir48b, sizeof(dir48b), "%s/strict_fsync_fail", root);
        abs_from_cwd(dir48b, abs48b, sizeof(abs48b));
        fmt_path_buf(log48b, sizeof(log48b), "%s/log48b", root);
        fmt_path_buf(cur48b, sizeof(cur48b), "%s/cur48b.sh", root);
        snprintf(s48, sizeof(s48),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "printf '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n",
                 log48b);
        CHECK(write_text_file(cur48b, s48) == 0);
        CHECK(chmod(cur48b, 0755) == 0);
        CHECK(write_text_file(log48b, "") == 0);
        char cerr48b[256];
        CHECK(storage_ensure_dirs(abs48b, cerr48b, sizeof(cerr48b)) ==
              STORAGE_OK);
        seed_host_day(abs48b, t48, 300);
        CHECK(write_role_config(cfg, "en", abs48b, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        setenv("MTRTOOL_CURL_PATH", cur48b, 1);
        setenv("MTRTOOL_TEST_RECORD_DIR_FSYNC_ERRNO", "22", 1);
        setenv("MTRTOOL_TEST_NOW_EPOCH", now48str, 1);
        char rerr48b[1200], m48berr[1200];
        char m48bbuf[8192];
        fmt_path_buf(rerr48b, sizeof(rerr48b), "%s/m48bout", root);
        fmt_path_buf(m48berr, sizeof(m48berr), "%s/m48berr", root);
        const char *cli48b[] = {MTRTOOL_TEST_BIN, "report", "--config", cfg,
                                "--send", "--lang", "en", NULL};
        pid_t pid48b = spawn_capture_argv(cli48b, rerr48b, m48berr);
        CHECK(pid48b > 0);
        int c48b = -1, s48b = 0;
        CHECK(wait_child_exit(pid48b, 6000, &c48b, &s48b));
        CHECK(c48b == 1 && s48b == 0);
        CHECK(read_text_file_test(m48berr, m48bbuf, sizeof(m48bbuf)) > 0);
        CHECK(strstr(m48bbuf, "cannot persist report state record") != NULL);
        CHECK(strstr(m48bbuf, "state directory fsync failed") != NULL);
        CHECK(file_size_test(log48b) == 0);
        unsetenv("MTRTOOL_TEST_RECORD_DIR_FSYNC_ERRNO");
        /* Path conflict at report-state refuses send before curl. */
        char dir48c[1024], abs48c[400], log48c[1200], cur48c[1200];
        snprintf(dir48c, sizeof(dir48c), "%s/strict_path_conflict", root);
        abs_from_cwd(dir48c, abs48c, sizeof(abs48c));
        fmt_path_buf(log48c, sizeof(log48c), "%s/log48c", root);
        fmt_path_buf(cur48c, sizeof(cur48c), "%s/cur48c.sh", root);
        snprintf(s48, sizeof(s48),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "printf '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n",
                 log48c);
        CHECK(write_text_file(cur48c, s48) == 0);
        CHECK(chmod(cur48c, 0755) == 0);
        CHECK(write_text_file(log48c, "") == 0);
        char cerr48c[256];
        CHECK(storage_ensure_dirs(abs48c, cerr48c, sizeof(cerr48c)) ==
              STORAGE_OK);
        seed_host_day(abs48c, t48, 300);
        CHECK(write_role_config(cfg, "en", abs48c, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        char conflict48[1300];
        fmt_path_buf(conflict48, sizeof(conflict48), "%s/report-state",
                     abs48c);
        CHECK(write_text_file(conflict48, "not-a-directory") == 0);
        setenv("MTRTOOL_CURL_PATH", cur48c, 1);
        char m48berr2[1200], m48bbuf2[8192];
        fmt_path_buf(m48berr2, sizeof(m48berr2), "%s/m48cerr", root);
        const char *cli48c[] = {MTRTOOL_TEST_BIN, "report", "--config", cfg,
                                "--send", "--lang", "en", NULL};
        pid_t pid48c = spawn_capture_argv(cli48c, rerr48b, m48berr2);
        CHECK(pid48c > 0);
        c48b = -1;
        s48b = 0;
        CHECK(wait_child_exit(pid48c, 6000, &c48b, &s48b));
        CHECK(c48b == 1 && s48b == 0);
        CHECK(read_text_file_test(m48berr2, m48bbuf2, sizeof(m48bbuf2)) > 0);
        CHECK(strstr(m48bbuf2, "corrupt or unreadable") != NULL);
        CHECK(strstr(m48bbuf2, "report-state") != NULL);
        CHECK(file_size_test(log48c) == 0);
        unsetenv("MTRTOOL_TEST_NOW_EPOCH");
    }

    /* ---- 49. Round 8 regression in date-keyed design: delivered record
       write fails at shutdown budget exhaustion; durable pre-send intent
       remains and conservatively blocks resend after recovery/restart. ---- */
    {
        char dir49[1024], abs49[400], cur49[1200], log49[1200];
        char rec49[1300], rbuf49[1024], statedir49[1300];
        snprintf(dir49, sizeof(dir49), "%s/budget_exhaust_intent", root);
        abs_from_cwd(dir49, abs49, sizeof(abs49));
        fmt_path_buf(cur49, sizeof(cur49), "%s/cur49.sh", root);
        fmt_path_buf(log49, sizeof(log49), "%s/cur49.log", root);
        fmt_path_buf(statedir49, sizeof(statedir49), "%s/report-state",
                     abs49);
        char s49[4096];
        snprintf(s49, sizeof(s49),
                 "#!/bin/sh\ncat >/dev/null\nprintf 'CALL\\n' >> '%s'\n"
                 "chmod 0555 '%s'\n"
                 "printf '{\"code\":0,\"msg\":\"success\"}'\nprintf '\\n200'\n",
                 log49, statedir49);
        CHECK(write_text_file(cur49, s49) == 0);
        CHECK(chmod(cur49, 0755) == 0);
        CHECK(write_text_file(log49, "") == 0);
        char cerr49[256];
        CHECK(storage_ensure_dirs(abs49, cerr49, sizeof(cerr49)) ==
              STORAGE_OK);
        int64_t t49 = local_epoch(2026, 12, 22, 12, 0, 0);
        seed_host_day(abs49, t49, 300);
        CHECK(write_role_config(cfg, "en", abs49, 1, 1, "10:00", 1, 0,
                                webhook, secret, 0, 0.1, 99.0, 1, 60) == 0);
        char t49str[32];
        snprintf(t49str, sizeof(t49str), "%lld", (long long)t49);
        setenv("MTRTOOL_TEST_NOW_EPOCH", t49str, 1);
        setenv("MTRTOOL_CURL_PATH", cur49, 1);
        unsetenv("FAKE_CURL_BODY");
        unsetenv("FAKE_CURL_EXIT");
        unsetenv("FAKE_CURL_SLEEP");
        const char *argv49[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg, NULL};
        pid_t pid49 = spawn_capture_argv(argv49, out, err);
        CHECK(pid49 > 0);
        CHECK(wait_file_contains(err, "holding report.lock and retrying",
                                 10000));
        fmt_path_buf(rec49, sizeof(rec49), "%s/report-state/2026-12-22",
                     abs49);
        CHECK(read_text_file_test(rec49, rbuf49, sizeof(rbuf49)) > 0);
        CHECK(strstr(rbuf49, "status=intent") != NULL);
        CHECK(strstr(rbuf49, "attempt=1") != NULL);
        CHECK(kill(pid49, SIGTERM) == 0);
        CHECK(wait_child_exit(pid49, 8000, &code, &sig));
        CHECK(code == 1 && sig == 0);
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "failed to persist report delivery/retry state "
                             "during shutdown") != NULL);
        CHECK(chmod(statedir49, 0755) == 0);
        CHECK(read_text_file_test(rec49, rbuf49, sizeof(rbuf49)) > 0);
        CHECK(strstr(rbuf49, "status=intent") != NULL);
        storage_lock_t lk49;
        storage_lock_init(&lk49);
        CHECK(storage_report_lock_acquire(abs49, 0, &lk49) == STORAGE_OK);
        storage_lock_release(&lk49);
        configure_fake_curl_env(script, log);
        setenv("FAKE_CURL_BODY", "{\"code\":0,\"msg\":\"success\"}", 1);
        unsetenv("FAKE_CURL_EXIT");
        CHECK(write_text_file(log, "") == 0);
        pid_t pid49b = spawn_capture_argv(argv49, out, err);
        CHECK(pid49b > 0);
        CHECK(wait_file_contains(err, "daemon started", 4000));
        double w49 = test_mono_s();
        while ((test_mono_s() - w49) < 5.0) {
            if (read_text_file_test(err, errbuf, sizeof(errbuf)) > 0 &&
                strstr(errbuf, "delivery is unconfirmed") != NULL) {
                break;
            }
            usleep(50000);
        }
        CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
        CHECK(strstr(errbuf, "delivery is unconfirmed") != NULL);
        CHECK(strstr(errbuf, "report-state/2026-12-22") != NULL);
        usleep(700000);
        CHECK(pid_is_alive(pid49b) == 1);
        CHECK(file_size_test(log) == 0);
        CHECK(read_text_file_test(rec49, rbuf49, sizeof(rbuf49)) > 0);
        CHECK(strstr(rbuf49, "status=intent") != NULL);
        CHECK(kill(pid49b, SIGTERM) == 0);
        CHECK(wait_child_exit(pid49b, 5000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        unsetenv("MTRTOOL_TEST_NOW_EPOCH");
    }

    /* ---- 31. Startup event write failure must fail daemon startup with
       exact exit code 1 and a localized error. The current-day event-log path
       is a directory, so the failure does not depend on permissions/root
       CAP_DAC_OVERRIDE. ---- */
    {
        int64_t base = local_epoch(2026, 12, 22, 12, 0, 0);
        char basestr[32];
        snprintf(basestr, sizeof(basestr), "%lld", (long long)base);
        setenv("MTRTOOL_TEST_NOW_EPOCH", basestr, 1);
        const char *langs[2] = {"en", "zh"};
        for (int li = 0; li < 2; li++) {
            char dir[1024], absdir[400], evpath[1400];
            snprintf(dir, sizeof(dir), "%s/startup_event_fail_%s", root,
                     langs[li]);
            abs_from_cwd(dir, absdir, sizeof(absdir));
            char cerr31[256];
            CHECK(storage_ensure_dirs(absdir, cerr31, sizeof(cerr31)) ==
                  STORAGE_OK);
            fmt_path_buf(evpath, sizeof(evpath),
                         "%s/events/events-20261222.log", absdir);
            CHECK(mkdir(evpath, 0755) == 0);
            CHECK(write_role_config(cfg, langs[li], absdir, 1, 1, "10:00", 0,
                                    0, webhook, secret, 0, 0.1, 99.0, 1,
                                    60) == 0);
            const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfg,
                                  NULL};
            pid_t pid = spawn_capture_argv(argv, out, err);
            CHECK(pid > 0);
            CHECK(wait_child_exit(pid, 4000, &code, &sig));
            CHECK(code == 1 && sig == 0);
            CHECK(read_text_file_test(err, errbuf, sizeof(errbuf)) > 0);
            if (strcmp(langs[li], "en") == 0) {
                CHECK(strstr(errbuf, "cannot write startup event log") != NULL);
            } else {
                CHECK(strstr(errbuf, "无法写入启动事件日志") != NULL);
            }
            CHECK(strstr(errbuf, "daemon started") == NULL);
            storage_lock_t slk;
            storage_lock_init(&slk);
            CHECK(storage_lock_acquire(absdir, &slk) == STORAGE_OK);
            storage_lock_release(&slk);
        }
    }

    write_fake_env_restore_all(saved);
    remove_tree(root);
}

/* ---------------- v0.4b logo / ui model tests ---------------- */

static int dir_count_braille_nonblank(const char *s);

static void test_logo_and_ui_model(void) {
    const logo_t *logo = logo_get();
    CHECK(logo != NULL);
    if (logo) {
        CHECK(logo->rows == LOGO_ROWS);
        CHECK(logo->width == LOGO_WIDTH);
        CHECK(LOGO_WIDTH == 69);
        for (int r = 0; r < logo->rows; r++) {
            CHECK((int)utf8_display_width(logo->lines[r]) == LOGO_WIDTH);
            CHECK((int)strlen(logo->mask[r]) == LOGO_WIDTH);
        }
        int main_cells = 0, shadow_cells = 0, space_cells = 0;
        logo_count_cells(logo, &main_cells, &shadow_cells, &space_cells);
        CHECK(main_cells > 100);
        CHECK(shadow_cells > 50);
        CHECK(space_cells > 0);
        CHECK(main_cells + shadow_cells + space_cells ==
              LOGO_ROWS * LOGO_WIDTH);
        char rendered[2048];
        size_t n = logo_render_plain(rendered, sizeof(rendered));
        CHECK(n > 0);
        CHECK(strstr(rendered, "\xE2\x96\x88") != NULL);
        CHECK(strstr(rendered, "\xE2\x95\x9A") != NULL); /* ╚ shadow edge */
        CHECK(strstr(rendered, "\xE2\x95\x97") != NULL); /* ╗ */
        CHECK(count_substr_test(rendered, "\n") == LOGO_ROWS - 1);
        CHECK(logo_render_plain(rendered, 10) == 0);
    }
    /* Help/about shows only the version: no retired tagline or version slogan. */
    i18n_set_lang(I18N_LANG_EN);
    const char *about_en = i18n_get("help.about");
    CHECK(strcmp(about_en, "mtrtool 0.5.3") == 0);
    CHECK(strstr(about_en, "v0.4b") == NULL);
    CHECK(strstr(about_en, "five-page") == NULL);
    CHECK(strstr(about_en, "TUI") == NULL);
    CHECK(strstr(about_en, "Lightweight") == NULL);
    CHECK(strstr(about_en, "lightweight") == NULL);
    i18n_set_lang(I18N_LANG_ZH);
    const char *about_zh = i18n_get("help.about");
    CHECK(strcmp(about_zh, "mtrtool 0.5.3") == 0);
    CHECK(strstr(about_zh, "v0.4b") == NULL);
    CHECK(strstr(about_zh,
                 "\xE4\xBA\x94\xE9\xA1\xB5") == NULL); /* 五页 */
    CHECK(strstr(about_zh,
                 "\xE6\x94\xB9\xE7\x89\x88") == NULL); /* 改版 */
    CHECK(strstr(about_zh,
                 "\xE8\xBD\xBB\xE9\x87\x8F\xE5\x8D\x95\xE6\x9C\xBA") == NULL);

    /* History notices belong to pages whose charts merge stored history. */
    CHECK(page_uses_history_notice(UI_PAGE_SYSTEM) == 1);
    CHECK(page_uses_history_notice(UI_PAGE_NETWORK) == 1);
    CHECK(page_uses_history_notice(UI_PAGE_DISKS) == 0);
    CHECK(page_uses_history_notice(UI_PAGE_DISKIO) == 1);
    CHECK(page_uses_history_notice(UI_PAGE_SERVICES) == 0);
    CHECK(page_uses_history_notice(-1) == 0);
    CHECK(page_uses_history_notice(UI_PAGE_COUNT) == 0);

    /* Pages and bilingual titles */
    CHECK(UI_PAGE_COUNT == 5);
    static const char *const page_keys[UI_PAGE_COUNT] = {
        "page.system", "page.network", "page.disks", "page.diskio",
        "page.services"};
    i18n_set_lang(I18N_LANG_EN);
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        CHECK(strcmp(ui_page_title_key(i), page_keys[i]) == 0);
        const char *en = i18n_get(ui_page_title_key(i));
        CHECK(en && strcmp(en, page_keys[i]) != 0 && en[0] != '\0');
    }
    CHECK(strcmp(i18n_get("page.system"), "System") == 0);
    CHECK(strcmp(i18n_get("page.network"), "Network & GPU") == 0);
    CHECK(strcmp(i18n_get("page.disks"), "Disks") == 0);
    CHECK(strcmp(i18n_get("page.diskio"), "Disk IO") == 0);
    CHECK(strcmp(i18n_get("page.services"), "Services") == 0);
    i18n_set_lang(I18N_LANG_ZH);
    CHECK(strcmp(i18n_get("page.system"), "\xE7\xB3\xBB\xE7\xBB\x9F") == 0);

    /* Ranges and buckets */
    CHECK(ui_range_from_config(CONFIG_RANGE_1H) == 0);
    CHECK(ui_range_from_config(CONFIG_RANGE_24H) == 1);
    CHECK(ui_range_from_config(CONFIG_RANGE_7D) == 2);
    CHECK(ui_range_from_config((config_range_t)99) == 0);
    CHECK(ui_range_cycle(0, 1) == 1);
    CHECK(ui_range_cycle(1, 1) == 2);
    CHECK(ui_range_cycle(2, 1) == 0);
    CHECK(ui_range_cycle(0, -1) == 2);
    CHECK(ui_range_cycle(2, -1) == 1);
    for (int i = 0; i < 3; i++) {
        CHECK(ui_range_seconds(i) == config_range_seconds((config_range_t)i));
        CHECK(ui_range_bucket(i) ==
              history_bucket_seconds_for_range(ui_range_seconds(i)));
    }
    CHECK(strcmp(ui_range_name(0), "1h") == 0);
    CHECK(strcmp(ui_range_name(1), "24h") == 0);
    CHECK(strcmp(ui_range_name(2), "7d") == 0);
    CHECK(strcmp(ui_unit_suffix(UI_UNIT_PCT), "%") == 0);
    CHECK(strcmp(ui_unit_suffix(UI_UNIT_MBPS), "Mbps") == 0);
    CHECK(strcmp(ui_unit_suffix(UI_UNIT_KBPS), "KB/s") == 0);
    CHECK(strcmp(ui_unit_suffix(UI_UNIT_MS), "ms") == 0);

    /* Axis nice-scale, fixed bounds, ticks and unit labels */
    CHECK(near(ui_nice_step(1.0), 1.0));
    CHECK(near(ui_nice_step(2.0), 2.0));
    CHECK(near(ui_nice_step(2.5), 2.5));
    CHECK(near(ui_nice_step(3.0), 5.0));
    CHECK(near(ui_nice_step(7.0), 10.0));
    CHECK(near(ui_nice_step(0.03), 0.05));
    CHECK(near(ui_nice_ceil(37.0), 50.0));
    CHECK(near(ui_nice_ceil(0.0), 0.0));

    char vbuf[32];
    ui_axis_format_value(UI_UNIT_PCT, 25.0, vbuf, sizeof(vbuf));
    CHECK(strcmp(vbuf, "25%") == 0);
    ui_axis_format_value(UI_UNIT_PCT, 0.0, vbuf, sizeof(vbuf));
    CHECK(strcmp(vbuf, "0%") == 0);
    ui_axis_format_value(UI_UNIT_MB, 1024.0, vbuf, sizeof(vbuf));
    CHECK(strcmp(vbuf, "1G") == 0);
    ui_axis_format_value(UI_UNIT_MB, 1536.0, vbuf, sizeof(vbuf));
    CHECK(strcmp(vbuf, "1.5G") == 0);
    ui_axis_format_value(UI_UNIT_MB, 512.0, vbuf, sizeof(vbuf));
    CHECK(strcmp(vbuf, "512M") == 0);
    ui_axis_format_value(UI_UNIT_MBPS, 0.05, vbuf, sizeof(vbuf));
    CHECK(strcmp(vbuf, "0.05M") == 0);
    ui_axis_format_value(UI_UNIT_KBPS, 2048.0, vbuf, sizeof(vbuf));
    CHECK(strcmp(vbuf, "2M") == 0);
    ui_axis_format_value(UI_UNIT_MS, 100.0, vbuf, sizeof(vbuf));
    CHECK(strcmp(vbuf, "100ms") == 0);
    ui_axis_format_value(UI_UNIT_MS, 1.5, vbuf, sizeof(vbuf));
    CHECK(strcmp(vbuf, "1.50ms") == 0);
    ui_axis_format_value(UI_UNIT_C, 60.0, vbuf, sizeof(vbuf));
    CHECK(strstr(vbuf, "\xC2\xB0\x43") != NULL);
    ui_format_summary_value(UI_UNIT_PCT, 12.34, vbuf, sizeof(vbuf));
    CHECK(strcmp(vbuf, "12.3%") == 0);
    ui_format_summary_value(UI_UNIT_MB, 1536.0, vbuf, sizeof(vbuf));
    CHECK(strcmp(vbuf, "1.50G") == 0);

    ui_axis_t axis;
    CHECK(ui_axis_build(1, 100.0, 42.0, NAN, UI_UNIT_PCT, 5, &axis) == 0);
    CHECK(near(axis.min, 0.0) && near(axis.max, 100.0));
    CHECK(axis.tick_count == 5);
    if (axis.tick_count == 5) {
        static const double want[5] = {0.0, 25.0, 50.0, 75.0, 100.0};
        for (int i = 0; i < 5; i++) {
            CHECK(near(axis.ticks[i].value, want[i]));
            CHECK(strstr(axis.ticks[i].label, "%") != NULL);
        }
        CHECK(strcmp(axis.ticks[0].label, "0%") == 0);
        CHECK(strcmp(axis.ticks[4].label, "100%") == 0);
    }
    CHECK(ui_axis_build(1, 100.0, 10.0, NAN, UI_UNIT_PCT, 3, &axis) == 0);
    CHECK(axis.tick_count == 3);
    if (axis.tick_count == 3) {
        CHECK(near(axis.ticks[1].value, 50.0));
        CHECK(near(axis.ticks[2].value, 100.0));
    }
    /* Memory used: fixed 0-total in MB with G/M tick labels */
    CHECK(ui_axis_build(1, 3864.0, 1900.0, NAN, UI_UNIT_MB, 5, &axis) == 0);
    CHECK(near(axis.min, 0.0) && near(axis.max, 3864.0));
    CHECK(axis.tick_count == 5);
    if (axis.tick_count == 5) {
        CHECK(strstr(axis.ticks[0].label, "0") != NULL);
        CHECK(strstr(axis.ticks[1].label, "G") != NULL);
        CHECK(strstr(axis.ticks[4].label, "G") != NULL);
        CHECK(near(axis.ticks[4].value, 3864.0));
    }
    /* Auto bandwidth scale: lower 0, covers peak with headroom */
    CHECK(ui_axis_build(0, NAN, 37.0, NAN, UI_UNIT_MBPS, 5, &axis) == 0);
    CHECK(near(axis.min, 0.0));
    CHECK(axis.max >= 37.0 * 1.1 - 1e-9);
    CHECK(axis.tick_count >= 2 && axis.tick_count <= 5);
    CHECK(near(axis.ticks[0].value, 0.0));
    CHECK(near(axis.ticks[axis.tick_count - 1].value, axis.max));
    CHECK(strstr(axis.ticks[axis.tick_count - 1].label, "M") != NULL);
    /* Auto await scale includes enabled thresholds and ms labels */
    CHECK(ui_axis_build(0, NAN, 2.0, 500.0, UI_UNIT_MS, 5, &axis) == 0);
    CHECK(axis.max >= 500.0);
    CHECK(strstr(axis.ticks[axis.tick_count - 1].label, "ms") != NULL);
    /* Empty/zero data still produces a usable axis */
    CHECK(ui_axis_build(0, NAN, NAN, NAN, UI_UNIT_PCT, 4, &axis) == 0);
    CHECK(axis.max > axis.min);
    CHECK(axis.tick_count >= 2);
    /* Extreme finite values must not overflow float-to-int tick conversion
       or produce an invalid/runaway tick count. */
    {
        static const double extreme_vals[] = {
            1e308, -1e308, 1e300, 1e-300, 9.9e307, 0.0, NAN, INFINITY,
            -INFINITY
        };
        for (size_t i = 0; i < sizeof(extreme_vals) / sizeof(extreme_vals[0]);
             i++) {
            CHECK(ui_axis_build(0, NAN, extreme_vals[i], NAN, UI_UNIT_PLAIN,
                                5, &axis) == 0);
            CHECK(axis.tick_count >= 2 &&
                  axis.tick_count <= UI_MAX_AXIS_TICKS);
            CHECK(isfinite(axis.max) && axis.max > 0.0);
            for (int t = 0; t < axis.tick_count; t++) {
                CHECK(isfinite(axis.ticks[t].value));
                CHECK(axis.ticks[t].label[0] != '\0');
            }
        }
        CHECK(ui_axis_build(0, NAN, 1e308, 1e308, UI_UNIT_MS, 5, &axis) ==
              0);
        CHECK(axis.tick_count >= 2 &&
              axis.tick_count <= UI_MAX_AXIS_TICKS);
        CHECK(ui_axis_build(1, 1e308, 0.0, NAN, UI_UNIT_PLAIN, 5, &axis) ==
              0);
        CHECK(axis.tick_count >= 2 &&
              axis.tick_count <= UI_MAX_AXIS_TICKS);
        ui_time_tick_t extreme_ticks[5];
        int xt = ui_time_ticks_build(2, INT64_MIN, INT64_MAX, 5,
                                     extreme_ticks, 5);
        CHECK(xt == 5);
        for (int i = 0; i < xt; i++) {
            CHECK(extreme_ticks[i].label[0] != '\0');
        }
    }

    /* Time axis labels per range */
    int64_t ep = local_epoch(2026, 12, 22, 12, 34, 0);
    ui_time_axis_label(0, ep, vbuf, sizeof(vbuf));
    CHECK(strlen(vbuf) == 5 && vbuf[2] == ':');
    char lab1h[32], lab24h[32], lab7d[32];
    snprintf(lab1h, sizeof(lab1h), "%s", vbuf);
    ui_time_axis_label(1, ep, lab24h, sizeof(lab24h));
    ui_time_axis_label(2, ep, lab7d, sizeof(lab7d));
    CHECK(strcmp(lab1h, lab24h) == 0);
    CHECK(strlen(lab7d) == 5 && lab7d[2] == '-');
    ui_time_tick_t ticks[5];
    int tc = ui_time_ticks_build(0, ep, ep + 3600, 5, ticks, 5);
    CHECK(tc == 5);
    CHECK(ticks[0].epoch == ep);
    CHECK(ticks[4].epoch == ep + 3600);
    for (int i = 1; i < tc; i++) {
        CHECK(ticks[i].epoch > ticks[i - 1].epoch);
        CHECK(strlen(ticks[i].label) == 5);
    }
    CHECK(ui_time_ticks_build(2, ep, ep + 604800, 3, ticks, 5) == 3);
    CHECK(strlen(ticks[2].label) == 5 && ticks[2].label[2] == '-');
    CHECK(ui_time_ticks_build(0, ep, ep + 3600, 99, ticks, 2) == 2);
    char clk[32];
    ui_format_clock(ep, clk, sizeof(clk));
    CHECK(strlen(clk) == 19 && clk[4] == '-' && clk[10] == ' ' && clk[13] == ':');

    /* Ellipsis truncation (UTF-8/CJK safe) */
    char tr[64];
    ui_truncate_ellipsis("abcdefghij", 5, tr, sizeof(tr));
    CHECK(strcmp(tr, "abcd\xE2\x80\xA6") == 0);
    CHECK((int)utf8_display_width(tr) == 5);
    ui_truncate_ellipsis("abcde", 5, tr, sizeof(tr));
    CHECK(strcmp(tr, "abcde") == 0);
    ui_truncate_ellipsis("abc", 1, tr, sizeof(tr));
    CHECK(strcmp(tr, "\xE2\x80\xA6") == 0);
    ui_truncate_ellipsis("abc", 0, tr, sizeof(tr));
    CHECK(tr[0] == '\0');
    ui_truncate_ellipsis(NULL, 5, tr, sizeof(tr));
    CHECK(tr[0] == '\0');
    const char *cjk = "\xE4\xB8\xAD\xE6\x96\x87\xE6\xB5\x8B\xE8\xAF\x95\xE5\x90\x8D\xE7\xA7\xB0";
    ui_truncate_ellipsis(cjk, 7, tr, sizeof(tr));
    CHECK((int)utf8_display_width(tr) <= 7);
    CHECK(strstr(tr, "\xE2\x80\xA6") != NULL);
    CHECK(is_valid_utf8_test((const unsigned char *)tr));

    /* Donut classification */
    CHECK(ui_donut_classify(50.0, 0, 1) == UI_DONUT_OK);
    CHECK(ui_donut_classify(86.0, 0, 1) == UI_DONUT_WARN);
    CHECK(ui_donut_classify(90.0, 0, 1) == UI_DONUT_WARN);
    CHECK(ui_donut_classify(90.1, 0, 1) == UI_DONUT_CRIT);
    CHECK(ui_donut_classify(100.0, 0, 1) == UI_DONUT_CRIT);
    CHECK(ui_donut_classify(NAN, 0, 1) == UI_DONUT_UNKNOWN);
    CHECK(ui_donut_classify(NAN, 1, 0) == UI_DONUT_STALE);
    CHECK(ui_donut_classify(99.0, 1, 1) == UI_DONUT_STALE);

    /* Donut Braille renderer: 0/50/100 distinct, density increases */
    char d0[512], d50[512], d100[512], dnan[512];
    size_t dsz = braille_canvas_render_size(10, 4);
    CHECK(dsz > 0 && dsz < sizeof(d0));
    CHECK(braille_donut_render(0.0, 10, 4, d0, sizeof(d0)) == 0);
    CHECK(braille_donut_render(0.5, 10, 4, d50, sizeof(d50)) == 0);
    CHECK(braille_donut_render(1.0, 10, 4, d100, sizeof(d100)) == 0);
    CHECK(braille_donut_render(NAN, 10, 4, dnan, sizeof(dnan)) == 0);
    CHECK(strcmp(d0, d50) != 0);
    CHECK(strcmp(d50, d100) != 0);
    CHECK(strcmp(d0, d100) != 0);
    CHECK(dir_count_braille_nonblank(d0) < dir_count_braille_nonblank(d50));
    CHECK(dir_count_braille_nonblank(d50) < dir_count_braille_nonblank(d100));
    CHECK(dir_count_braille_nonblank(dnan) == 0);
    CHECK(strstr(d100, "\xE2\xA0") != NULL); /* Braille UTF-8 lead */
    CHECK(braille_donut_render(0.5, 0, 4, d0, sizeof(d0)) == -1);
    CHECK(braille_donut_render(0.5, 10, 4, d0, 4) == -1);

    /* Scaled chart renderer: fixed bounds, thresholds, breach flags, gaps */
    double ts[4] = {100.0, 110.0, 130.0, 140.0};
    double vals[4] = {50.0, 96.0, NAN, 20.0};
    char chart[2048];
    unsigned char flags[10 * 4];
    size_t csz = braille_chart_render_size(10, 4);
    CHECK(csz > 0 && csz < sizeof(chart));
    CHECK(braille_chart_render_scaled(ts, vals, 4, 100.0, 140.0, 0.0, 0.0,
                                      100.0, 1, 85.0, 1, 95.0, 10, 4, chart,
                                      sizeof(chart), flags) == 0);
    int has_crit = 0, has_warn = 0, has_line = 0;
    for (int i = 0; i < 10 * 4; i++) {
        if (flags[i] & BRAILLE_CELL_BREACH_CRIT) has_crit = 1;
        if (flags[i] & BRAILLE_CELL_BREACH_WARN) has_warn = 1;
        if (flags[i] & (BRAILLE_CELL_WARN_LINE | BRAILLE_CELL_CRIT_LINE)) {
            has_line = 1;
        }
    }
    CHECK(has_crit == 1);
    CHECK(has_line == 1);
    (void)has_warn;
    /* Threshold-only chart still draws reference-line flags */
    CHECK(braille_chart_render_scaled(NULL, NULL, 0, 0.0, 10.0, 0.0, 0.0,
                                      100.0, 1, 75.0, 1, 90.0, 10, 4, chart,
                                      sizeof(chart), flags) == 0);
    int line_only = 0;
    for (int i = 0; i < 10 * 4; i++) {
        if (flags[i] & (BRAILLE_CELL_WARN_LINE | BRAILLE_CELL_CRIT_LINE)) {
            line_only = 1;
        }
        CHECK((flags[i] & BRAILLE_CELL_DATA) == 0);
    }
    CHECK(line_only == 1);
    CHECK(braille_chart_render_scaled(ts, vals, 4, 100.0, 140.0, 0.0, 100.0,
                                      100.0, 0, 0.0, 0, 0.0, 10, 4, chart,
                                      sizeof(chart), flags) == -1);

    /* Service sort key mapping and direction toggles */
    ui_sort_column_t col = UI_SORT_PID;
    int def_desc = 1;
    CHECK(ui_sort_key_to_column('P', &col, &def_desc) == 1);
    CHECK(col == UI_SORT_PID && def_desc == 0);
    CHECK(ui_sort_key_to_column('n', &col, &def_desc) == 1);
    CHECK(col == UI_SORT_NAME && def_desc == 0);
    CHECK(ui_sort_key_to_column('t', &col, &def_desc) == 1);
    CHECK(col == UI_SORT_TASKS && def_desc == 1);
    CHECK(ui_sort_key_to_column('c', &col, &def_desc) == 1);
    CHECK(col == UI_SORT_CPU && def_desc == 1);
    CHECK(ui_sort_key_to_column('m', &col, &def_desc) == 1);
    CHECK(col == UI_SORT_MEMORY && def_desc == 1);
    CHECK(ui_sort_key_to_column('i', &col, &def_desc) == 1);
    CHECK(col == UI_SORT_INPUT && def_desc == 1);
    CHECK(ui_sort_key_to_column('o', &col, &def_desc) == 1);
    CHECK(col == UI_SORT_OUTPUT && def_desc == 1);
    CHECK(ui_sort_key_to_column('p', &col, &def_desc) == 0);
    CHECK(ui_sort_key_to_column('x', &col, &def_desc) == 0);
    CHECK(ui_sort_key_toggle(UI_SORT_CPU, 1, UI_SORT_CPU, 1) == 0);
    CHECK(ui_sort_key_toggle(UI_SORT_CPU, 0, UI_SORT_CPU, 1) == 1);
    CHECK(ui_sort_key_toggle(UI_SORT_CPU, 1, UI_SORT_MEMORY, 1) == 1);
    CHECK(ui_sort_key_toggle(UI_SORT_CPU, 1, UI_SORT_NAME, 0) == 0);
    CHECK(strcmp(ui_sort_arrow(1), " \xE2\x96\xBC") == 0);
    CHECK(strcmp(ui_sort_arrow(0), " \xE2\x96\xB2") == 0);
    CHECK(strcmp(ui_sort_title_key(UI_SORT_PID), "table.pid") == 0);
    CHECK(strcmp(ui_sort_title_key(UI_SORT_NAME), "table.service") == 0);

    /* New i18n keys exist in both languages */
    static const char *const new_keys[] = {
        "page.system", "page.network", "page.disks", "page.diskio",
        "table.pid", "label.gpu.util", "label.gpu.mem", "label.gpu.temp",
        "history.disabled", "history.none", "history.unavailable",
        "history.disk_unavailable",
        "history.insufficient", "history.stale", "msg.refresh_mounts",
        "msg.reset_live", "help.service_sort", "help.key.range",
        "help.key.refresh", "help.key.disk", "help.windows", "help.history",
        "help.legend", "help.gpu.note", "diskio.legend", "services.detail_title"
    };
    for (size_t i = 0; i < sizeof(new_keys) / sizeof(new_keys[0]); i++) {
        for (int li = 0; li < 2; li++) {
            i18n_set_lang(li == 0 ? I18N_LANG_ZH : I18N_LANG_EN);
            const char *s = i18n_get(new_keys[i]);
            CHECK(s && strcmp(s, new_keys[i]) != 0 && s[0] != '\0');
        }
    }
    /* Help text references configuration keys instead of hard-coded 5 s. */
    for (int li = 0; li < 2; li++) {
        i18n_set_lang(li == 0 ? I18N_LANG_ZH : I18N_LANG_EN);
        const char *hk = i18n_get("help.key.refresh");
        const char *hh = i18n_get("help.history");
        CHECK(strstr(hk, "disk_usage_seconds") != NULL);
        CHECK(strstr(hk, "5 s") == NULL && strstr(hk, "5s") == NULL);
        CHECK(strstr(hh, "raw_interval_seconds") != NULL);
        CHECK(strstr(hh, "5 s") == NULL && strstr(hh, "5s") == NULL);
    }
    /* The splash dismiss hint key was removed entirely. */
    i18n_set_lang(I18N_LANG_EN);
    CHECK(strcmp(i18n_get("splash.hint"), "splash.hint") == 0);
    i18n_set_lang(I18N_LANG_ZH);
    CHECK(strcmp(i18n_get("splash.hint"), "splash.hint") == 0);
    i18n_set_lang(I18N_LANG_ZH);
}

/* Helper: count non-blank Braille cells (U+2800 is the blank Braille cell). */
static int dir_count_braille_nonblank(const char *s) {
    int count = 0;
    if (!s) return 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if (p[0] == 0xE2 && p[1] >= 0xA0 && p[1] <= 0xA3) {
            if (!(p[1] == 0xA0 && p[2] == 0x80)) count++;
            p += 3;
        } else {
            p++;
        }
    }
    return count;
}

static void test_collectors_service_pid_and_refresh(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char cgroot[512];
    snprintf(cgroot, sizeof(cgroot), "%.400s/cg", root);
    CHECK(mkdir(cgroot, 0755) == 0);
    write_cgroup_files(cgroot, "system.slice/a.service", "2\n", "1024\n",
                       "usage_usec 100\n", NULL);
    write_cgroup_procs(cgroot, "system.slice/a.service",
                       " 77 \nnot-a-pid\n0\n999999\n\n");
    write_cgroup_files(cgroot, "system.slice/b.service", "1\n", "2048\n",
                       "usage_usec 100\n", NULL);
    write_cgroup_procs(cgroot, "system.slice/b.service", "123456\n42\n7\n");
    write_cgroup_files(cgroot, "system.slice/c.service", "1\n", "4096\n",
                       "usage_usec 100\n", NULL);
    write_cgroup_procs(cgroot, "system.slice/c.service", "abc\n-1\n0\n");
    write_cgroup_files(cgroot, "system.slice/d.service", "1\n", "8192\n",
                       "usage_usec 100\n", NULL);
    write_cgroup_files(cgroot, "system.slice/e.service", "1\n", "8192\n",
                       "usage_usec 100\n", NULL);
    write_cgroup_procs(cgroot, "system.slice/e.service", "");

    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    set_missing_paths(&paths);
    snprintf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", cgroot);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (!ctx) {
        remove_tree(root);
        return;
    }
    collectors_ctx_set_paths(ctx, &paths);
    metrics_snapshot_t snap;
    char err[128];
    CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
    CHECK(snap.service_count == 5);
    const metrics_service_t *a = find_service(&snap, "a.service");
    const metrics_service_t *b = find_service(&snap, "b.service");
    const metrics_service_t *c = find_service(&snap, "c.service");
    const metrics_service_t *d = find_service(&snap, "d.service");
    const metrics_service_t *e = find_service(&snap, "e.service");
    CHECK(a && a->pid == 77);
    CHECK(b && b->pid == 7);
    CHECK(c && c->pid == 0);
    CHECK(d && d->pid == 0);
    CHECK(e && e->pid == 0);
    svc_iter_test_t sit;
    memset(&sit, 0, sizeof(sit));
    CHECK(collectors_ctx_for_each_service(ctx, svc_iter_test_cb, &sit) ==
          MTRTOOL_OK);
    CHECK(sit.count == 5);
    int found_a = 0, found_b = 0;
    for (size_t i = 0; i < snap.service_count; i++) {
        if (strcmp(snap.services[i].name, "a.service") == 0) {
            CHECK(snap.services[i].pid == 77);
            found_a = 1;
        } else if (strcmp(snap.services[i].name, "b.service") == 0) {
            CHECK(snap.services[i].pid == 7);
            found_b = 1;
        }
    }
    CHECK(found_a && found_b);
    /* Iterator exposes PID for persistence iteration as well. */
    {
        char want[128];
        snprintf(want, sizeof(want), "system.slice/b.service");
        memset(&sit, 0, sizeof(sit));
        snprintf(sit.want_path, sizeof(sit.want_path), "%s", want);
        CHECK(collectors_ctx_for_each_service(ctx, svc_iter_test_cb, &sit) ==
              MTRTOOL_OK);
        CHECK(sit.found_want == 1);
        CHECK(sit.found_pid == 7);
    }
    collectors_ctx_destroy(ctx);
    remove_tree(root);

    /* Manual mount-usage refresh ('f'): async probe updates on request even
     * before the 5 s automatic interval elapses. */
    char tmpdir2[512];
    char *root2 = make_test_temp_dir(tmpdir2, sizeof(tmpdir2));
    CHECK(root2 != NULL);
    if (!root2) return;
    char helper[512];
    snprintf(helper, sizeof(helper), "%.400s/probe.sh", root2);
    write_exec_script(helper,
                      "#!/bin/sh\nprintf 'OK 424242 1000000 600000 400000 4096\\n'\n");
    config_t cfg2;
    config_set_defaults(&cfg2);
    cfg2.disk_usage_seconds = 5;
    collectors_paths_t paths2;
    set_missing_paths(&paths2);
    fixture_path_into("mounts.txt", paths2.proc_mounts,
                      sizeof(paths2.proc_mounts));
    snprintf(paths2.mount_probe_helper, sizeof(paths2.mount_probe_helper),
             "%s", helper);
    collectors_ctx_t *ctx2 = test_ctx_create(&cfg2);
    CHECK(ctx2 != NULL);
    if (ctx2) {
        collectors_ctx_set_paths(ctx2, &paths2);
        metrics_snapshot_t snap2;
        CHECK(test_collect_at(ctx2, 100.0, &snap2, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx2, 100.0, &snap2, err, sizeof(err)) ==
              1);
        CHECK(snap2.disk_usage_count == 1);
        if (snap2.disk_usage_count == 1) {
            CHECK(near(snap2.disk_usages[0].use_pct, 50.0));
        }
        /* Change helper reply to 900000/(900000+50000) = 94.7368% */
        write_exec_script(
            helper,
            "#!/bin/sh\nprintf 'OK 424242 1000000 100000 50000 4096\\n'\n");
        collectors_ctx_request_disk_usage_refresh(ctx2);
        CHECK(test_collect_at(ctx2, 101.0, &snap2, err, sizeof(err)) == 0);
        int updated = wait_disk_usage_update(ctx2, 101.0, &snap2, err,
                                             sizeof(err));
        CHECK(updated == 1);
        CHECK(snap2.disk_usage_count == 1);
        if (snap2.disk_usage_count == 1) {
            CHECK(near(snap2.disk_usages[0].use_pct,
                       900000.0 / 950000.0 * 100.0));
            CHECK(near(snap2.disk_usages[0].timestamp, 101.0));
        }
        collectors_ctx_destroy(ctx2);
    }
    remove_tree(root2);
}

static const history_host_bucket_t *find_host_bucket(
    const ui_history_t *h, int64_t bucket_start) {
    if (!h || !h->host) return NULL;
    for (size_t i = 0; i < h->host_count; i++) {
        if (h->host[i].bucket_start == bucket_start) return &h->host[i];
    }
    return NULL;
}

static void test_ui_history_data(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dir[512];
    snprintf(dir, sizeof(dir), "%.400s/storage", root);
    char err[256];
    CHECK(storage_ensure_dirs(dir, err, sizeof(err)) == STORAGE_OK);
    config_t cfg;
    config_set_defaults(&cfg);
    cfg.storage_enabled = 1;
    snprintf(cfg.storage_dir, sizeof(cfg.storage_dir), "%.500s", dir);

    int64_t t0 = ((local_epoch(2026, 12, 22, 12, 0, 0) + 9) / 10) * 10;
    int64_t end = t0 + 3600;
    struct {
        int64_t off;
        double cpu;
        double net_pub;
    } host_recs[] = {
        {0, 5.0, 1.0}, {100, 15.0, 2.0}, {3001, 10.0, 3.0},
        {3005, 30.0, 4.0}, {3009, 20.0, 5.0}, {3501, 50.0, 6.0},
        {3505, 70.0, 7.0}, {3595, 90.0, 8.0}
    };
    for (size_t i = 0; i < sizeof(host_recs) / sizeof(host_recs[0]); i++) {
        storage_host_record_t r =
            host_rec_default(t0 + host_recs[i].off, host_recs[i].cpu,
                             2000.0, host_recs[i].cpu / 100.0);
        r.net_public_tx_mbps = host_recs[i].net_pub;
        r.disk_read_kbps = 100.0 + host_recs[i].off / 100.0;
        CHECK(storage_append_host(dir, &r) == STORAGE_OK);
    }
    storage_disk_record_t d;
    memset(&d, 0, sizeof(d));
    d.epoch = t0 + 3001;
    d.read_kbps = 100.0;
    d.write_kbps = 10.0;
    d.await_ms = 2.0;
    d.svctm_ms = 1.0;
    d.busy_pct = 10.0;
    CHECK(storage_append_disk(dir, "vda", &d) == STORAGE_OK);
    d.epoch = t0 + 3005;
    d.read_kbps = 300.0;
    d.write_kbps = 30.0;
    CHECK(storage_append_disk(dir, "vda", &d) == STORAGE_OK);
    d.epoch = t0 + 3501;
    d.read_kbps = 600.0;
    d.write_kbps = 60.0;
    CHECK(storage_append_disk(dir, "vda", &d) == STORAGE_OK);

    ui_history_t h;
    ui_history_init(&h);
    CHECK(ui_history_load(&h, &cfg, 0, end) == 0);
    CHECK(h.loaded == 1 && h.bucket_seconds == 10);
    CHECK(h.host_count == 361);
    CHECK(ui_history_host_records(&h) == 8);
    CHECK(ui_history_state(&h, end) == UI_HIST_OK);
    CHECK(ui_history_notice_key(&h, end) == NULL);
    const history_host_bucket_t *b = find_host_bucket(&h, t0 + 3000);
    CHECK(b != NULL);
    if (b) {
        CHECK(b->record_count == 3);
        CHECK(near(b->stats[HISTORY_HOST_CPU_PCT].avg, 20.0));
        CHECK(near(b->stats[HISTORY_HOST_CPU_PCT].min, 10.0));
        CHECK(near(b->stats[HISTORY_HOST_CPU_PCT].max, 30.0));
        CHECK(near(b->stats[HISTORY_HOST_NET_PUBLIC_TX_MBPS].avg, 4.0));
    }
    const history_host_bucket_t *empty = find_host_bucket(&h, t0 + 1000);
    CHECK(empty != NULL);
    if (empty) {
        CHECK(empty->record_count == 0);
        CHECK(empty->stats[HISTORY_HOST_CPU_PCT].count == 0);
        CHECK(isnan(empty->stats[HISTORY_HOST_CPU_PCT].avg));
    }
    /* Insufficient history detection: earliest record far after window start */
    CHECK(ui_history_load(&h, &cfg, 0, t0 + 1500) == 0);
    CHECK(ui_history_state(&h, t0 + 1500) == UI_HIST_INSUFFICIENT);
    CHECK(strcmp(ui_history_notice_key(&h, t0 + 1500),
                 "history.insufficient") == 0);
    /* Stale history: full coverage of window start but last record old */
    CHECK(ui_history_load(&h, &cfg, 0, t0 + 3700) == 0);
    CHECK(ui_history_state(&h, t0 + 3700) == UI_HIST_STALE);
    CHECK(strcmp(ui_history_notice_key(&h, t0 + 3700), "history.stale") == 0);
    /* 24h and 7d presets aggregate at 60 s / 300 s buckets */
    CHECK(ui_history_load(&h, &cfg, 1, end) == 0);
    CHECK(h.bucket_seconds == 60);
    CHECK(h.host_count == 1441);
    CHECK(ui_history_host_records(&h) == 8);
    CHECK(ui_history_load(&h, &cfg, 2, end) == 0);
    CHECK(h.bucket_seconds == 300);
    CHECK(h.host_count == 2017);
    CHECK(ui_history_host_records(&h) == 8);
    CHECK(ui_history_state(&h, end) == UI_HIST_INSUFFICIENT);

    /* History + live merging with explicit gap handling */
    CHECK(ui_history_load(&h, &cfg, 0, end) == 0);
    metric_ring_t ring;
    CHECK(metric_ring_init(&ring, 32) == 0);
    metric_ring_push(&ring, 77.0, 50.0); /* outside the live tail window */
    metric_ring_push(&ring, 99.0, 100.0);
    metric_ring_push(&ring, 100.0, 101.0);
    ui_series_t series;
    ui_series_init(&series);
    double wall_now = (double)end + 20.0;
    double win_start = wall_now - 3600.0;
    CHECK(ui_series_build_host(&series, &h, HISTORY_HOST_CPU_PCT, &ring, 101.0,
                               wall_now, win_start, wall_now, 3.0) == 0);
    CHECK(series.count > 5);
    int nondecreasing = 1, nan_gaps = 0, saw_99 = 0, saw_100 = 0;
    for (size_t i = 0; i < series.count; i++) {
        if (i > 0 && series.ts[i] < series.ts[i - 1]) nondecreasing = 0;
        if (!isfinite(series.vals[i])) nan_gaps++;
        if (near(series.vals[i], 99.0)) saw_99 = 1;
        if (near(series.vals[i], 100.0)) saw_100 = 1;
    }
    CHECK(nondecreasing == 1);
    CHECK(nan_gaps > 0);
    CHECK(saw_99 == 1 && saw_100 == 1);
    double mn = 0, mx = 0, av = 0;
    size_t finite_n = 0;
    CHECK(ui_series_stats(&series, win_start, wall_now, &mn, &mx, &av,
                          &finite_n) == 0);
    CHECK(finite_n == 6);
    CHECK(near(mn, 15.0));
    CHECK(near(mx, 100.0));
    CHECK(near(av, (15.0 + 20.0 + 60.0 + 90.0 + 99.0 + 100.0) / 6.0));
    ui_series_clear(&series);
    /* Live-only series (GPU): gaps inserted for >3 s live gaps */
    metric_ring_clear(&ring);
    metric_ring_push(&ring, 10.0, 100.0);
    metric_ring_push(&ring, 20.0, 101.0);
    metric_ring_push(&ring, 30.0, 110.0);
    CHECK(ui_series_build_live(&series, &ring, 110.0, end, end - 60.0, end,
                               3.0) == 0);
    CHECK(series.count == 4); /* includes one NaN gap marker */
    int live_nan = 0, live_finite = 0;
    for (size_t i = 0; i < series.count; i++) {
        if (isfinite(series.vals[i])) live_finite++;
        else live_nan++;
    }
    CHECK(live_finite == 3 && live_nan == 1);

    /* Per-disk history load (single selected disk) */
    CHECK(ui_history_load_disk(&h, &cfg, "vda") == 0);
    CHECK(h.disk.count == 361);
    CHECK(strcmp(h.disk.name, "vda") == 0);
    history_disk_bucket_t *db = NULL;
    for (size_t i = 0; i < h.disk.count; i++) {
        if (h.disk.buckets[i].bucket_start == t0 + 3000) {
            db = &h.disk.buckets[i];
            break;
        }
    }
    CHECK(db != NULL);
    if (db) {
        CHECK(db->record_count == 2);
        CHECK(near(db->stats[HISTORY_DISK_READ_KBPS].avg, 200.0));
    }
    metric_ring_clear(&ring);
    CHECK(ui_series_build_disk(&series, &h, "vda", HISTORY_DISK_READ_KBPS,
                               &ring, 101.0, wall_now, win_start, wall_now,
                               3.0) == 0);
    double dmn = 0, dmx = 0, dav = 0;
    size_t dn = 0;
    CHECK(ui_series_stats(&series, win_start, wall_now, &dmn, &dmx, &dav,
                          &dn) == 0);
    CHECK(dn >= 2);
    CHECK(dmx >= 600.0);
    /* Device with no history yields no fabricated points */
    CHECK(ui_history_load_disk(&h, &cfg, "vdb") == 0);
    ui_series_clear(&series);
    CHECK(ui_series_build_disk(&series, &h, "vdb", HISTORY_DISK_READ_KBPS,
                               NULL, 101.0, wall_now, win_start, wall_now,
                               3.0) == 0);
    CHECK(series.count == 0);
    /* Host history readable but the selected disk file cannot be read: keep
       host state OK, record a separate disk-specific notice, clear on disk
       switch/aggregate and recover on retry. */
    {
        char date[9], badpath[1200], badlink[1200];
        util_format_local_date(end, date);
        fmt_path_buf(badpath, sizeof(badpath),
                     "%s/history/disk-vdbad-%s.bin", dir, date);
        fmt_path_buf(badlink, sizeof(badlink), "%s/external_disk_target",
                     root);
        CHECK(write_text_file(badlink, "x") == 0);
        CHECK(symlink(badlink, badpath) == 0);
        CHECK(ui_history_disk_notice_key(&h) == NULL);
        CHECK(ui_history_load_disk(&h, &cfg, "vdbad") < 0);
        CHECK(h.disk_read_error == 1);
        CHECK(ui_history_state(&h, end) == UI_HIST_OK);
        CHECK(ui_history_notice_key(&h, end) == NULL);
        CHECK(ui_history_disk_notice_key(&h) != NULL);
        CHECK(strcmp(ui_history_disk_notice_key(&h),
                     "history.disk_unavailable") == 0);
        /* Switching to a readable disk clears the disk error. */
        CHECK(ui_history_load_disk(&h, &cfg, "vda") == 0);
        CHECK(h.disk_read_error == 0);
        CHECK(ui_history_disk_notice_key(&h) == NULL);
        /* Switching back fails again; aggregate (NULL) clears it. */
        CHECK(ui_history_load_disk(&h, &cfg, "vdbad") < 0);
        CHECK(ui_history_disk_notice_key(&h) != NULL);
        CHECK(ui_history_load_disk(&h, &cfg, NULL) == 0);
        CHECK(h.disk_read_error == 0);
        CHECK(ui_history_disk_notice_key(&h) == NULL);
        /* Retry after removing the bad file recovers to no data, no error. */
        CHECK(ui_history_load_disk(&h, &cfg, "vdbad") < 0);
        CHECK(unlink(badpath) == 0);
        CHECK(ui_history_load_disk(&h, &cfg, "vdbad") == 0);
        CHECK(h.disk_read_error == 0);
        CHECK(ui_history_disk_notice_key(&h) == NULL);
    }
    metric_ring_free(&ring);
    ui_series_free(&series);
    ui_history_free(&h);

    /* Disabled storage -> localized notice, live-only degradation */
    config_t cfg_off = cfg;
    cfg_off.storage_enabled = 0;
    ui_history_init(&h);
    CHECK(ui_history_load(&h, &cfg_off, 0, end) == 0);
    CHECK(ui_history_state(&h, end) == UI_HIST_DISABLED);
    CHECK(strcmp(ui_history_notice_key(&h, end), "history.disabled") == 0);
    ui_history_free(&h);
    /* Empty storage (daemon not running / no history) -> none notice */
    char emptydir[512];
    snprintf(emptydir, sizeof(emptydir), "%.400s/empty_storage", root);
    CHECK(storage_ensure_dirs(emptydir, err, sizeof(err)) == STORAGE_OK);
    config_t cfg_empty = cfg;
    snprintf(cfg_empty.storage_dir, sizeof(cfg_empty.storage_dir), "%.500s",
             emptydir);
    ui_history_init(&h);
    CHECK(ui_history_load(&h, &cfg_empty, 0, end) == 0);
    CHECK(ui_history_host_records(&h) == 0);
    CHECK(ui_history_state(&h, end) == UI_HIST_NONE);
    CHECK(strcmp(ui_history_notice_key(&h, end), "history.none") == 0);
    ui_history_free(&h);
    /* Missing/unreadable storage dir also degrades gracefully */
    config_t cfg_missing = cfg;
    snprintf(cfg_missing.storage_dir, sizeof(cfg_missing.storage_dir),
             "%.400s/no_such_storage_dir", root);
    ui_history_init(&h);
    CHECK(ui_history_load(&h, &cfg_missing, 0, end) == 0);
    ui_hist_state_t mstate = ui_history_state(&h, end);
    CHECK(mstate == UI_HIST_UNAVAILABLE || mstate == UI_HIST_NONE);
    CHECK(ui_history_notice_key(&h, end) != NULL);
    ui_history_free(&h);
    /* default_range config mapping */
    cfg.ui_default_range = CONFIG_RANGE_7D;
    CHECK(ui_range_from_config(cfg.ui_default_range) == 2);
    remove_tree(root);
}

/* ---------------- v0.4b PTY integration tests ---------------- */

#define PTY_MAX_ROWS 32
#define PTY_MAX_COLS 124

typedef struct {
    int master;
    pid_t pid;
    int rows;
    int cols;
    uint32_t grid[PTY_MAX_ROWS][PTY_MAX_COLS];
    int r;
    int c;
    int state; /* 0 normal, 1 esc, 2 csi, 3 osc, 4 charset, 5 osc esc */
    char csi[80];
    int csi_len;
    int u_need;
    uint32_t u_cp;
    char *raw;
    size_t raw_len;
    size_t raw_cap;
    int eof;
} pty_session_t;

static size_t pty_encode_cp(uint32_t cp, char out[4]) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static void pty_put_cp(pty_session_t *t, uint32_t cp) {
    if (cp == 0) return;
    int width = wcwidth((wchar_t)cp);
    if (width < 0) width = 1;
    if (width == 0) return;
    if (t->r >= 0 && t->r < t->rows && t->c >= 0 && t->c < t->cols) {
        t->grid[t->r][t->c] = cp;
        if (width == 2 && t->c + 1 < t->cols) t->grid[t->r][t->c + 1] = 0;
    }
    t->c += width;
    if (t->c >= t->cols) t->c = t->cols - 1;
}

static void pty_csi_handle(pty_session_t *t, const char *p, char final) {
    int ps[8] = {0};
    int n = 0;
    int cur = 0;
    int have = 0;
    for (const char *q = p; *q && n < 8; q++) {
        if (*q >= '0' && *q <= '9') {
            cur = cur * 10 + (*q - '0');
            have = 1;
        } else if (*q == ';') {
            ps[n++] = have ? cur : 0;
            cur = 0;
            have = 0;
        }
    }
    if (have && n < 8) ps[n++] = cur;
    int p0 = n > 0 && ps[0] ? ps[0] : 1;
    int p1 = n > 1 && ps[1] ? ps[1] : 1;
    switch (final) {
    case 'H':
    case 'f':
        t->r = p0 - 1;
        t->c = p1 - 1;
        break;
    case 'A':
        t->r -= p0;
        break;
    case 'B':
        t->r += p0;
        break;
    case 'C':
        t->c += p0;
        break;
    case 'D':
        t->c -= p0;
        break;
    case 'G':
        t->c = p0 - 1;
        break;
    case 'd':
        t->r = p0 - 1;
        break;
    case 'J': {
        int mode = n > 0 ? ps[0] : 0;
        if (mode == 2 || mode == 3) {
            memset(t->grid, 0, sizeof(t->grid));
        } else if (mode == 0) {
            for (int cc = t->c; cc < t->cols; cc++) t->grid[t->r][cc] = 0;
            for (int rr = t->r + 1; rr < t->rows; rr++) {
                memset(t->grid[rr], 0, sizeof(t->grid[rr]));
            }
        } else if (mode == 1) {
            for (int cc = 0; cc <= t->c && cc < t->cols; cc++) {
                t->grid[t->r][cc] = 0;
            }
            for (int rr = 0; rr < t->r; rr++) {
                memset(t->grid[rr], 0, sizeof(t->grid[rr]));
            }
        }
        break;
    }
    case 'K': {
        int mode = n > 0 ? ps[0] : 0;
        if (mode == 0) {
            for (int cc = t->c; cc < t->cols; cc++) t->grid[t->r][cc] = 0;
        } else if (mode == 1) {
            for (int cc = 0; cc <= t->c && cc < t->cols; cc++) {
                t->grid[t->r][cc] = 0;
            }
        } else {
            memset(t->grid[t->r], 0, sizeof(t->grid[t->r]));
        }
        break;
    }
    case 'X':
        for (int cc = t->c; cc < t->cols && cc < t->c + p0; cc++) {
            t->grid[t->r][cc] = 0;
        }
        break;
    case 'P':
        for (int cc = t->c; cc < t->cols; cc++) {
            t->grid[t->r][cc] =
                (cc + p0 < t->cols) ? t->grid[t->r][cc + p0] : 0;
        }
        break;
    case '@':
        for (int cc = t->cols - 1; cc >= t->c; cc--) {
            t->grid[t->r][cc] =
                (cc - p0 >= t->c) ? t->grid[t->r][cc - p0] : 0;
        }
        break;
    case 'L':
        for (int k = 0; k < p0; k++) {
            for (int rr = t->rows - 1; rr > t->r; rr--) {
                memcpy(t->grid[rr], t->grid[rr - 1], sizeof(t->grid[rr]));
            }
            memset(t->grid[t->r], 0, sizeof(t->grid[t->r]));
        }
        break;
    case 'M':
        for (int k = 0; k < p0; k++) {
            for (int rr = t->r; rr < t->rows - 1; rr++) {
                memcpy(t->grid[rr], t->grid[rr + 1], sizeof(t->grid[rr]));
            }
            memset(t->grid[t->rows - 1], 0, sizeof(t->grid[t->rows - 1]));
        }
        break;
    case 'S':
        for (int k = 0; k < p0; k++) {
            for (int rr = 0; rr < t->rows - 1; rr++) {
                memcpy(t->grid[rr], t->grid[rr + 1], sizeof(t->grid[rr]));
            }
            memset(t->grid[t->rows - 1], 0, sizeof(t->grid[t->rows - 1]));
        }
        break;
    case 'T':
        for (int k = 0; k < p0; k++) {
            for (int rr = t->rows - 1; rr > 0; rr--) {
                memcpy(t->grid[rr], t->grid[rr - 1], sizeof(t->grid[rr]));
            }
            memset(t->grid[0], 0, sizeof(t->grid[0]));
        }
        break;
    case 'b': {
        uint32_t ch = 0;
        if (t->c > 0) ch = t->grid[t->r][t->c - 1];
        for (int k = 0; k < p0; k++) {
            if (t->c >= 0 && t->c < t->cols) t->grid[t->r][t->c] = ch;
            if (t->c < t->cols - 1) t->c++;
        }
        break;
    }
    case 'E':
        t->r += p0;
        t->c = 0;
        break;
    case 'F':
        t->r -= p0;
        t->c = 0;
        break;
    default:
        break;
    }
    if (t->r < 0) t->r = 0;
    if (t->r >= t->rows) t->r = t->rows - 1;
    if (t->c < 0) t->c = 0;
    if (t->c >= t->cols) t->c = t->cols - 1;
}

static void pty_feed(pty_session_t *t, const unsigned char *buf, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char b = buf[i];
        if (t->state != 0) {
            if (t->state == 1) {
                if (b == '[') {
                    t->state = 2;
                    t->csi_len = 0;
                } else if (b == '(' || b == ')' || b == '#' || b == '%') {
                    t->state = 4;
                } else if (b == ']') {
                    t->state = 3;
                } else {
                    t->state = 0;
                }
            } else if (t->state == 4) {
                t->state = 0;
            } else if (t->state == 3) {
                if (b == 0x07) t->state = 0;
                else if (b == 0x1b) t->state = 5;
            } else if (t->state == 5) {
                if (b == '\\') t->state = 0;
                else if (b != 0x1b) t->state = 3;
            } else if (t->state == 2) {
                if (b >= 0x40 && b <= 0x7E) {
                    t->csi[t->csi_len] = '\0';
                    pty_csi_handle(t, t->csi, (char)b);
                    t->state = 0;
                } else if (b == 0x1b) {
                    t->state = 1;
                } else if (t->csi_len < (int)sizeof(t->csi) - 1) {
                    t->csi[t->csi_len++] = (char)b;
                }
            }
            continue;
        }
        if (t->u_need > 0) {
            if ((b & 0xC0) == 0x80) {
                t->u_cp = (t->u_cp << 6) | (uint32_t)(b & 0x3F);
                t->u_need--;
                if (t->u_need == 0) pty_put_cp(t, t->u_cp);
                continue;
            }
            t->u_need = 0;
        }
        if (b < 0x80) {
            switch (b) {
            case '\r':
                t->c = 0;
                break;
            case '\n':
                if (t->r < t->rows - 1) t->r++;
                break;
            case '\b':
                if (t->c > 0) t->c--;
                break;
            case '\t': {
                int nc = ((t->c / 8) + 1) * 8;
                t->c = nc < t->cols ? nc : t->cols - 1;
                break;
            }
            case 0x1b:
                t->state = 1;
                break;
            case 0x07:
                break;
            default:
                if (b >= 0x20 && b != 0x7F) pty_put_cp(t, b);
                break;
            }
        } else if ((b & 0xE0) == 0xC0) {
            t->u_cp = b & 0x1F;
            t->u_need = 1;
        } else if ((b & 0xF0) == 0xE0) {
            t->u_cp = b & 0x0F;
            t->u_need = 2;
        } else if ((b & 0xF8) == 0xF0) {
            t->u_cp = b & 0x07;
            t->u_need = 3;
        }
    }
}

static void pty_raw_append(pty_session_t *t, const char *buf, size_t n) {
    if (t->raw_len + n + 1 > t->raw_cap) {
        size_t cap = t->raw_cap ? t->raw_cap * 2 : 8192;
        while (cap < t->raw_len + n + 1) cap *= 2;
        char *nr = (char *)realloc(t->raw, cap);
        if (!nr) return;
        t->raw = nr;
        t->raw_cap = cap;
    }
    memcpy(t->raw + t->raw_len, buf, n);
    t->raw_len += n;
    t->raw[t->raw_len] = '\0';
}

static void pty_grid_text(const pty_session_t *t, char *out, size_t outsz) {
    size_t pos = 0;
    if (!out || outsz == 0) return;
    out[0] = '\0';
    for (int r = 0; r < t->rows; r++) {
        for (int c = 0; c < t->cols; c++) {
            uint32_t cp = t->grid[r][c];
            if (cp == 0) continue;
            char enc[4];
            size_t el = pty_encode_cp(cp, enc);
            if (pos + el + 2 >= outsz) break;
            memcpy(out + pos, enc, el);
            pos += el;
        }
        if (pos + 2 >= outsz) break;
        out[pos++] = '\n';
    }
    out[pos] = '\0';
}

static void pty_line_text(const pty_session_t *t, int row, char *out,
                          size_t outsz) {
    if (!out || outsz == 0) return;
    out[0] = '\0';
    if (row < 0 || row >= t->rows) return;
    size_t pos = 0;
    for (int c = 0; c < t->cols; c++) {
        uint32_t cp = t->grid[row][c];
        if (cp == 0) continue;
        char enc[4];
        size_t el = pty_encode_cp(cp, enc);
        if (pos + el + 1 >= outsz) break;
        memcpy(out + pos, enc, el);
        pos += el;
    }
    while (pos > 0 && out[pos - 1] == ' ') pos--;
    out[pos] = '\0';
}

static int pty_pump(pty_session_t *t, int timeout_ms) {
    if (!t || t->master < 0 || t->eof) return 0;
    struct pollfd pfd;
    pfd.fd = t->master;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr <= 0) return 0;
    if (pfd.revents & (POLLIN | POLLHUP)) {
        char buf[4096];
        ssize_t n = read(t->master, buf, sizeof(buf));
        if (n > 0) {
            pty_raw_append(t, buf, (size_t)n);
            pty_feed(t, (const unsigned char *)buf, (size_t)n);
            return 1;
        }
        if (n == 0) {
            t->eof = 1;
            return 0;
        }
        if (errno == EINTR || errno == EAGAIN) return 0;
        t->eof = 1;
    }
    return 0;
}

static int pty_wait_text(pty_session_t *t, const char *needle,
                         int timeout_ms) {
    char buf[32768];
    double start = test_mono_s();
    for (;;) {
        pty_grid_text(t, buf, sizeof(buf));
        if (strstr(buf, needle) != NULL) return 1;
        if ((test_mono_s() - start) * 1000.0 >= (double)timeout_ms) return 0;
        if (!pty_pump(t, 20) && t->eof) {
            pty_grid_text(t, buf, sizeof(buf));
            return strstr(buf, needle) != NULL;
        }
    }
}

static int pty_wait_no_text(pty_session_t *t, const char *needle,
                            int timeout_ms) {
    char buf[32768];
    double start = test_mono_s();
    for (;;) {
        pty_grid_text(t, buf, sizeof(buf));
        if (strstr(buf, needle) == NULL) return 1;
        if ((test_mono_s() - start) * 1000.0 >= (double)timeout_ms) return 0;
        if (!pty_pump(t, 20) && t->eof) return 0;
    }
}

static int pty_wait_raw_growth(pty_session_t *t, size_t before,
                               int timeout_ms) {
    double start = test_mono_s();
    while (t->raw_len <= before) {
        if ((test_mono_s() - start) * 1000.0 >= (double)timeout_ms) return 0;
        if (!pty_pump(t, 20) && t->eof) return t->raw_len > before;
    }
    return 1;
}

static void pty_drain(pty_session_t *t, int ms) {
    double start = test_mono_s();
    while ((test_mono_s() - start) * 1000.0 < (double)ms) {
        if (!pty_pump(t, 20) && t->eof) break;
    }
}

static void pty_send(pty_session_t *t, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(t->master, data + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static void pty_send_str(pty_session_t *t, const char *s) {
    pty_send(t, s, strlen(s));
}

static int pty_spawn(pty_session_t *t, const char *const argv[],
                     const char *term, int rows, int cols) {
    memset(t, 0, sizeof(*t));
    t->master = -1;
    t->rows = rows;
    t->cols = cols;
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) return -1;
    if (grantpt(master) != 0 || unlockpt(master) != 0) {
        close(master);
        return -1;
    }
    const char *slave_name = ptsname(master);
    if (!slave_name) {
        close(master);
        return -1;
    }
    char slave[256];
    snprintf(slave, sizeof(slave), "%s", slave_name);
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_row = (unsigned short)rows;
    ws.ws_col = (unsigned short)cols;
    (void)ioctl(master, TIOCSWINSZ, &ws);
    pid_t pid = fork();
    if (pid < 0) {
        close(master);
        return -1;
    }
    if (pid == 0) {
        close(master);
        (void)setsid();
        int sfd = open(slave, O_RDWR | O_NOCTTY);
        if (sfd < 0) _exit(127);
        (void)ioctl(sfd, TIOCSCTTY, 0);
        (void)dup2(sfd, STDIN_FILENO);
        (void)dup2(sfd, STDOUT_FILENO);
        (void)dup2(sfd, STDERR_FILENO);
        if (sfd > 2) close(sfd);
        setenv("TERM", term, 1);
        setenv("LC_ALL", "C.UTF-8", 1);
        setenv("LANG", "C.UTF-8", 1);
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    t->master = master;
    t->pid = pid;
    return 0;
}

static int pty_finish(pty_session_t *t, int timeout_ms, int *exit_code,
                      int *term_sig) {
    if (exit_code) *exit_code = -1;
    if (term_sig) *term_sig = 0;
    if (!t || t->pid <= 0) return 0;
    double start = test_mono_s();
    int done = 0;
    for (;;) {
        int st = 0;
        pid_t r = waitpid(t->pid, &st, WNOHANG);
        if (r == t->pid) {
            if (exit_code) *exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
            if (term_sig) *term_sig = WIFSIGNALED(st) ? WTERMSIG(st) : 0;
            done = 1;
            break;
        }
        if (r < 0 && errno == ECHILD) {
            done = 1;
            break;
        }
        if ((test_mono_s() - start) * 1000.0 >= (double)timeout_ms) {
            kill(t->pid, SIGKILL);
            (void)waitpid(t->pid, &st, 0);
            t->pid = 0;
            return 0;
        }
        (void)pty_pump(t, 20);
    }
    /* Drain any remaining terminal restore output. */
    for (int i = 0; i < 20; i++) {
        if (!pty_pump(t, 5)) {
            if (t->eof) break;
            if (i > 2) break;
        }
    }
    t->pid = 0;
    return done;
}

static void pty_free(pty_session_t *t) {
    if (!t) return;
    if (t->pid > 0) {
        kill(t->pid, SIGKILL);
        int st = 0;
        (void)waitpid(t->pid, &st, 0);
        t->pid = 0;
    }
    if (t->master >= 0) {
        close(t->master);
        t->master = -1;
    }
    free(t->raw);
    t->raw = NULL;
    t->raw_len = 0;
    t->raw_cap = 0;
}

static int pty_screen_has_braille(pty_session_t *t) {
    char buf[32768];
    pty_grid_text(t, buf, sizeof(buf));
    const unsigned char *p = (const unsigned char *)buf;
    while (*p) {
        if (p[0] == 0xE2 && p[1] >= 0xA0 && p[1] <= 0xA3) return 1;
        p++;
    }
    return 0;
}

/* True when the raw terminal stream contains an SGR foreground color escape
 * (basic 30-37 or 256-color 38;5;N) equal to color. */
static int raw_has_sgr_fg(const char *raw, int color) {
    if (!raw) return 0;
    const char *p = raw;
    while ((p = strstr(p, "\x1b[")) != NULL) {
        p += 2;
        int params[16];
        int n = 0;
        int cur = 0;
        int have = 0;
        while (*p && (*p == ';' || (*p >= '0' && *p <= '9'))) {
            if (*p == ';') {
                if (n < 16) params[n++] = have ? cur : 0;
                cur = 0;
                have = 0;
            } else {
                cur = cur * 10 + (*p - '0');
                have = 1;
            }
            p++;
        }
        if (have && n < 16) params[n++] = cur;
        if (*p == 'm') {
            for (int i = 0; i < n; i++) {
                if (params[i] == 30 + color) return 1;
                if (params[i] == 38 && i + 2 < n && params[i + 1] == 5 &&
                    params[i + 2] == color) {
                    return 1;
                }
            }
        }
        if (*p) p++;
    }
    return 0;
}

static int pty_find_line(pty_session_t *t, const char *needle) {
    char line[1024];
    for (int r = 0; r < t->rows; r++) {
        pty_line_text(t, r, line, sizeof(line));
        if (strstr(line, needle) != NULL) return r;
    }
    return -1;
}

static int pty_first_contains_row(pty_session_t *t, const char *a,
                                  const char *b) {
    int ra = pty_find_line(t, a);
    int rb = pty_find_line(t, b);
    if (ra < 0 || rb < 0) return -1;
    return ra < rb ? 1 : 0;
}

static int pty_wait_order(pty_session_t *t, const char *a, const char *b,
                          int a_first, int timeout_ms) {
    double start = test_mono_s();
    for (;;) {
        if (pty_first_contains_row(t, a, b) == a_first) return 1;
        if ((test_mono_s() - start) * 1000.0 >= (double)timeout_ms) return 0;
        if (!pty_pump(t, 20) && t->eof) {
            return pty_first_contains_row(t, a, b) == a_first;
        }
    }
}

static void write_atomic_test_file(const char *path, const char *content) {
    char tmp[1400];
    snprintf(tmp, sizeof(tmp), "%.1300s.tmp", path);
    if (write_text_file(tmp, content) == 0) (void)rename(tmp, path);
}

static void cgroup_progress_write(const char *cgroot, unsigned n) {
    const char *alpha_rel =
        "system.slice/alpha-very-long-service-name-0123456789.service";
    const char *beta_rel = "system.slice/beta.service";
    char path[2048];
    char buf[256];
    snprintf(path, sizeof(path), "%.700s/%.600s/cpu.stat", cgroot, alpha_rel);
    snprintf(buf, sizeof(buf), "usage_usec %llu\n",
             1000000ULL + (unsigned long long)n * 2000000ULL);
    write_atomic_test_file(path, buf);
    snprintf(path, sizeof(path), "%.700s/%.600s/io.stat", cgroot, alpha_rel);
    snprintf(buf, sizeof(buf), "8:0 rbytes=%llu wbytes=%llu\n",
             1000ULL + (unsigned long long)n * 8000ULL,
             2000ULL + (unsigned long long)n * 16000ULL);
    write_atomic_test_file(path, buf);
    snprintf(path, sizeof(path), "%.700s/%.600s/cpu.stat", cgroot, beta_rel);
    snprintf(buf, sizeof(buf), "usage_usec %llu\n",
             500000ULL + (unsigned long long)n * 1000000ULL);
    write_atomic_test_file(path, buf);
    snprintf(path, sizeof(path), "%.700s/%.600s/io.stat", cgroot, beta_rel);
    snprintf(buf, sizeof(buf), "8:0 rbytes=%llu wbytes=%llu\n",
             (unsigned long long)n * 4000ULL,
             500ULL + (unsigned long long)n * 4000ULL);
    write_atomic_test_file(path, buf);
}

static int write_tui_config(const char *path, const char *lang,
                            const char *storage_dir, int storage_enabled,
                            const char *range, int disk_usage_seconds,
                            int interval,
                            int services_seconds) {
    char buf[2048];
    snprintf(buf, sizeof(buf),
             "[general]\nlanguage = %s\n\n"
             "[sampling]\ninterval_seconds = %d\nhistory_seconds = 900\n"
             "disk_usage_seconds = %d\nservices_seconds = %d\n\n"
             "[storage]\nenabled = %s\ndir = %s\n\n"
             "[report]\nenabled = false\n\n"
             "[alerts]\nenabled = false\n\n"
             "[ui]\ndefault_range = %s\n",
             lang, interval, disk_usage_seconds, services_seconds,
             storage_enabled ? "true" : "false", storage_dir, range);
    return write_text_file(path, buf);
}

static void test_ui_pty(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char root_abs[512];
    abs_from_cwd(root, root_abs, sizeof(root_abs));
    static const char *const env_names[] = {
        "MTRTOOL_TEST_NOW_EPOCH", "MTRTOOL_CGROUP_ROOT",
        "MTRTOOL_PROC_MOUNTS", "MTRTOOL_MOUNT_PROBE_HELPER",
        "MTRTOOL_DEV_ROOT", "MTRTOOL_SYS_DRM_ROOT",
        "MTRTOOL_NVIDIA_SMI_PATH", "MTRTOOL_PROC_DISKSTATS",
        "MTRTOOL_SYS_BLOCK_ROOT"
    };
    enum { ENV_COUNT = 9 };
    saved_env_t saved[ENV_COUNT];
    for (int i = 0; i < ENV_COUNT; i++) {
        saved[i] = save_env_var(env_names[i]);
    }
    int64_t base = local_epoch(2026, 12, 22, 12, 0, 0);
    char base_s[32];
    snprintf(base_s, sizeof(base_s), "%lld", (long long)base);

    char storage_a[512], storage_b[512], storage_c[512];
    snprintf(storage_a, sizeof(storage_a), "%.400s/storage_a", root_abs);
    snprintf(storage_b, sizeof(storage_b), "%.400s/storage_b", root_abs);
    snprintf(storage_c, sizeof(storage_c), "%.400s/storage_c", root_abs);
    char err[256];
    CHECK(storage_ensure_dirs(storage_a, err, sizeof(err)) == STORAGE_OK);
    CHECK(storage_ensure_dirs(storage_b, err, sizeof(err)) == STORAGE_OK);
    CHECK(storage_ensure_dirs(storage_c, err, sizeof(err)) == STORAGE_OK);
    char cfg_a[512], cfg_b[512], cfg_c[512];
    snprintf(cfg_a, sizeof(cfg_a), "%.480s/a.ini", root_abs);
    snprintf(cfg_b, sizeof(cfg_b), "%.480s/b.ini", root_abs);
    snprintf(cfg_c, sizeof(cfg_c), "%.480s/c.ini", root_abs);
    CHECK(write_tui_config(cfg_a, "en", storage_a, 1, "1h", 5, 1, 1) == 0);
    CHECK(write_tui_config(cfg_b, "en", storage_b, 1, "7d", 5, 1, 1) == 0);
    CHECK(write_tui_config(cfg_c, "en", storage_c, 1, "1h", 5, 1, 1) == 0);

    char helper[512];
    snprintf(helper, sizeof(helper), "%.440s/probe.sh", root_abs);
    write_exec_script(
        helper,
        "#!/bin/sh\nprintf 'OK 424242 1000000 600000 400000 4096\\n'\n");
    char nocg[512], nodev[512], nodrm[512], nosmi[512], nomounts[512];
    snprintf(nocg, sizeof(nocg), "%.440s/no_cgroup", root_abs);
    snprintf(nodev, sizeof(nodev), "%.440s/no_dev", root_abs);
    snprintf(nodrm, sizeof(nodrm), "%.440s/no_drm", root_abs);
    snprintf(nosmi, sizeof(nosmi), "%.440s/no_smi", root_abs);
    snprintf(nomounts, sizeof(nomounts), "%.440s/no_mounts", root_abs);

    /* ================= Scenario A: 80x24 empty storage ================= */
    setenv("MTRTOOL_TEST_NOW_EPOCH", base_s, 1);
    setenv("MTRTOOL_CGROUP_ROOT", nocg, 1);
    setenv("MTRTOOL_PROC_MOUNTS", "tests/fixtures/mounts.txt", 1);
    setenv("MTRTOOL_MOUNT_PROBE_HELPER", helper, 1);
    setenv("MTRTOOL_DEV_ROOT", nodev, 1);
    setenv("MTRTOOL_SYS_DRM_ROOT", nodrm, 1);
    setenv("MTRTOOL_NVIDIA_SMI_PATH", nosmi, 1);
    setenv("MTRTOOL_PROC_DISKSTATS", "tests/fixtures/diskstats_a.txt", 1);
    setenv("MTRTOOL_SYS_BLOCK_ROOT", "tests/fixtures/sys_block", 1);
    pty_session_t t;
    const char *argv_a[] = {MTRTOOL_TEST_BIN, "tui", "--config", cfg_a, NULL};
    CHECK(pty_spawn(&t, argv_a, "xterm-256color", 24, 80) == 0);
    CHECK(pty_wait_text(&t, "\xE2\x96\x88\xE2\x96\x88\xE2\x96\x88", 2000));
    CHECK(pty_wait_text(&t, "mtrtool 0.5.3", 1000));
    {
        char splash[32768];
        pty_drain(&t, 100);
        pty_grid_text(&t, splash, sizeof(splash));
        CHECK(strstr(splash, "\xE2\x96\x88\xE2\x96\x88\xE2\x96\x88") != NULL);
        CHECK(strstr(splash, "mtrtool 0.5.3") != NULL);
        CHECK(strstr(splash, "Press any key to continue") == NULL);
        CHECK(strstr(splash, "entering dashboard") == NULL);
        CHECK(strstr(splash,
                     "\xE6\x8C\x89\xE4\xBB\xBB\xE6\x84\x8F\xE9\x94\xAE\xE7\xBB\xA7"
                     "\xE7\xBB\xAD") == NULL);
        CHECK(strstr(splash,
                     "\xE5\x8D\xB3\xE5\xB0\x86\xE8\xBF\x9B\xE5\x85\xA5\xE4\xBB\xAA"
                     "\xE8\xA1\xA8\xE7\x9B\x98") == NULL);
        CHECK(strstr(splash, "Lightweight host monitor") == NULL);
        CHECK(strstr(splash,
                     "\xE8\xBD\xBB\xE9\x87\x8F\xE5\x8D\x95\xE6\x9C\xBA\xE7\xBB\x88"
                     "\xE7\xAB\xAF\xE7\x9B\x91\xE6\x8E\xA7") == NULL);
    }
    pty_send_str(&t, "1"); /* any key dismisses splash */
    CHECK(pty_wait_text(&t, "CPU Usage", 2500));
    CHECK(pty_wait_text(&t, "Quit", 1000));
    {
        char screen[32768];
        pty_grid_text(&t, screen, sizeof(screen));
        CHECK(strstr(screen, "mtrtool 0.5.3") != NULL);
        CHECK(strstr(screen, "1/5") != NULL);
        CHECK(strstr(screen, "System") != NULL);
        CHECK(strstr(screen, "Quit") != NULL);
        CHECK(strstr(screen, "Memory Used") != NULL);
        CHECK(strstr(screen, "Memory Usage") != NULL);
        CHECK(strstr(screen, "Swap Used") != NULL);
        CHECK(strstr(screen, "Swap Usage") != NULL);
        CHECK(strstr(screen, "min ") != NULL);
        CHECK(strstr(screen, "max ") != NULL);
        CHECK(strstr(screen, "avg ") != NULL);
        CHECK(strstr(screen, "Daemon not running or no history") != NULL);
        CHECK(strstr(screen, "showing live data only") != NULL);
        for (int r = 0; r < 24; r++) {
            char line[1024];
            pty_line_text(&t, r, line, sizeof(line));
            CHECK((int)utf8_display_width(line) <= 80);
        }
    }
    CHECK(pty_screen_has_braille(&t));
    /* Time range switching left/right */
    pty_send_str(&t, "\x1b[C");
    CHECK(pty_wait_text(&t, "24h (60s)", 1200));
    CHECK(pty_wait_text(&t, "Range: 24h", 800));
    pty_send_str(&t, "\x1b[C");
    CHECK(pty_wait_text(&t, "7d (300s)", 1200));
    CHECK(pty_wait_text(&t, "Range: 7d", 800));
    CHECK(pty_wait_text(&t, "12-22", 800));
    pty_send_str(&t, "\x1b[D");
    CHECK(pty_wait_text(&t, "24h (60s)", 1200));
    pty_send_str(&t, "\x1b[D");
    CHECK(pty_wait_text(&t, "1h (10s)", 1200));
    CHECK(pty_wait_text(&t, "Range: 1h", 800));
    /* Live language switching */
    pty_send_str(&t, "l");
    CHECK(pty_wait_text(&t, "\xE7\xB3\xBB\xE7\xBB\x9F", 1200));
    CHECK(pty_wait_text(&t, "CPU \xE5\x88\xA9\xE7\x94\xA8\xE7\x8E\x87", 800));
    CHECK(pty_wait_text(&t, "\xE8\x8C\x83\xE5\x9B\xB4: 1h", 800));
    for (int r = 0; r < 24; r++) {
        char line[1024];
        pty_line_text(&t, r, line, sizeof(line));
        CHECK((int)utf8_display_width(line) <= 80);
    }
    pty_send_str(&t, "l");
    CHECK(pty_wait_text(&t, "CPU Usage", 1200));
    /* Page 2: network + GPU none notice */
    pty_send_str(&t, "2");
    CHECK(pty_wait_text(&t, "Network & GPU", 1200));
    CHECK(pty_wait_text(&t, "Daemon not running or no history", 1200));
    CHECK(pty_wait_text(&t, "Public TX", 800));
    CHECK(pty_wait_text(&t, "Internal TX", 800));
    CHECK(pty_wait_text(&t, "No GPU detected", 800));
    /* Page 3: mount donut + legend */
    pty_send_str(&t, "3");
    CHECK(pty_wait_text(&t, "Disks", 1200));
    CHECK(pty_wait_text(&t, "50.0%", 2500));
    CHECK(pty_wait_text(&t, "/dev/vda2", 1200));
    CHECK(pty_screen_has_braille(&t));
    pty_drain(&t, 100);
    {
        char screen[32768];
        pty_grid_text(&t, screen, sizeof(screen));
        CHECK(strstr(screen, "/dev/vda2") != NULL);
        CHECK(strstr(screen, "ext4") != NULL);
        CHECK(strstr(screen, "GB /") != NULL);
        CHECK(strstr(screen, "Daemon not running or no history") == NULL);
        CHECK(strstr(screen, "Refresh: 5s") != NULL);
    }
    /* Failed mount probe -> stale card shows "-- [stale]" and stays usable. */
    write_exec_script(helper, "#!/bin/sh\nprintf 'ERR\\n'\n");
    pty_send_str(&t, "f");
    CHECK(pty_wait_text(&t, "Mount usage refreshed", 1200));
    CHECK(pty_wait_text(&t, "-- [stale]", 3000));
    write_exec_script(
        helper,
        "#!/bin/sh\nprintf 'OK 424242 1000000 600000 400000 4096\\n'\n");
    /* Page 4: disk IO + disk selector */
    pty_send_str(&t, "4");
    CHECK(pty_wait_text(&t, "Disk IO", 1200));
    CHECK(pty_wait_text(&t, "Disk Read", 800));
    CHECK(pty_wait_text(&t, "Disk Write", 800));
    CHECK(pty_wait_text(&t, "IO Await", 800));
    CHECK(pty_wait_text(&t, "IO Svctm", 800));
    CHECK(pty_wait_text(&t, "IO Busy", 800));
    CHECK(pty_wait_text(&t, "Aggregate", 800));
    CHECK(pty_wait_text(&t, "100%", 800));
    pty_drain(&t, 100);
    {
        char screen[32768];
        pty_grid_text(&t, screen, sizeof(screen));
        CHECK(strstr(screen, "green ok / yellow warn / red crit") == NULL);
        CHECK(strstr(screen, "Showing:") != NULL);
        CHECK(strstr(screen, "d cycles Aggregate / single disk") != NULL);
    }
    pty_send_str(&t, "d");
    CHECK(pty_wait_text(&t, "Disk: vda", 1200));
    pty_send_str(&t, "d");
    CHECK(pty_wait_text(&t, "Disk: Aggregate (all disks)", 1200));
    /* Page 5: services headers + sort keys (empty cgroup fixture) */
    pty_send_str(&t, "5");
    CHECK(pty_wait_text(&t, "Services", 1200));
    CHECK(pty_wait_text(&t, "Input/s", 800));
    CHECK(pty_wait_text(&t, "Output/s", 800));
    CHECK(pty_wait_text(&t, "No active services", 800));
    CHECK(pty_wait_text(&t, "%CPU \xE2\x96\xBC", 800));
    CHECK(pty_wait_text(&t, "t Tasks c CPU m Mem i In o Out n Name P PID",
                        4500));
    pty_drain(&t, 100);
    {
        char screen[32768];
        pty_grid_text(&t, screen, sizeof(screen));
        CHECK(strstr(screen, "t Tasks c CPU") != NULL);
        CHECK(strstr(screen, "Daemon not running or no history") == NULL);
    }
    pty_send_str(&t, "c");
    CHECK(pty_wait_text(&t, "%CPU \xE2\x96\xB2", 1000));
    struct {
        const char *key;
        const char *arrow;
    } sort_seq[] = {
        {"t", "Tasks \xE2\x96\xBC"}, {"t", "Tasks \xE2\x96\xB2"},
        {"m", "Memory \xE2\x96\xBC"}, {"m", "Memory \xE2\x96\xB2"},
        {"i", "Input/s \xE2\x96\xBC"}, {"i", "Input/s \xE2\x96\xB2"},
        {"o", "Output/s \xE2\x96\xBC"}, {"o", "Output/s \xE2\x96\xB2"},
        {"n", "Service \xE2\x96\xB2"}, {"n", "Service \xE2\x96\xBC"},
        {"P", "PID \xE2\x96\xB2"}, {"P", "PID \xE2\x96\xBC"}
    };
    for (size_t i = 0; i < sizeof(sort_seq) / sizeof(sort_seq[0]); i++) {
        pty_send_str(&t, sort_seq[i].key);
        CHECK(pty_wait_text(&t, sort_seq[i].arrow, 1000));
    }
    /* Help overlay: logo, scrolling, language toggle inside help, close */
    pty_send_str(&t, "?");
    CHECK(pty_wait_text(&t, "mtrtool Help", 1200));
    CHECK(pty_wait_text(&t, "any other key closes", 1000));
    {
        char screen[32768];
        pty_grid_text(&t, screen, sizeof(screen));
        CHECK(strstr(screen, "\xE2\x96\x88\xE2\x96\x88\xE2\x96\x88") != NULL);
        CHECK(strstr(screen, "Pages:") != NULL);
        CHECK(strstr(screen, "any other key closes") != NULL);
        CHECK(strstr(screen, "mtrtool 0.5.3") != NULL);
        CHECK(strstr(screen, "v0.4b") == NULL);
        CHECK(strstr(screen, "five-page") == NULL);
        CHECK(strstr(screen, "Lightweight host monitor") == NULL);
        CHECK(strstr(screen, "Daemon not running or no history") != NULL);
    }
    for (int i = 0; i < 48; i++) {
        pty_send_str(&t, "j");
        pty_drain(&t, 15);
    }
    CHECK(pty_wait_text(&t, "Data sources:", 1200));
    CHECK(pty_wait_text(&t, "Time windows", 800));
    pty_send_str(&t, "l");
    CHECK(pty_wait_text(&t, "\xE5\x88\x87\xE6\x8D\xA2\xE8\xAF\xAD\xE8\xA8\x80",
                        1200));
    pty_send_str(&t, "x");
    CHECK(pty_wait_text(&t, "\xE6\x9A\x82\xE6\x97\xA0\xE6\xB4\xBB\xE8\xB7\x83"
                            "\xE6\x9C\x8D\xE5\x8A\xA1",
                        1200));
    pty_send_str(&t, "l");
    CHECK(pty_wait_text(&t, "Services", 1200));
    CHECK(pty_wait_text(&t, "No active services", 800));
    /* KEY_RESIZE: resize PTY to 120x30 and back to 80x24 */
    {
        struct winsize ws;
        memset(&ws, 0, sizeof(ws));
        ws.ws_row = 30;
        ws.ws_col = 120;
        CHECK(ioctl(t.master, TIOCSWINSZ, &ws) == 0);
        CHECK(kill(t.pid, SIGWINCH) == 0);
        t.rows = 30;
        t.cols = 120;
        memset(t.grid, 0, sizeof(t.grid));
        CHECK(pty_wait_text(&t, "Services", 2000));
        CHECK(pty_wait_text(&t, "No active services", 1000));
        memset(&ws, 0, sizeof(ws));
        ws.ws_row = 24;
        ws.ws_col = 80;
        CHECK(ioctl(t.master, TIOCSWINSZ, &ws) == 0);
        CHECK(kill(t.pid, SIGWINCH) == 0);
        t.rows = 24;
        t.cols = 80;
        memset(t.grid, 0, sizeof(t.grid));
        CHECK(pty_wait_text(&t, "Services", 2000));
    }
    /* Paused help: boundary scroll keys do not repaint; middle scroll,
     * PgUp/PgDn, language toggle and '?' close still work. */
    pty_send_str(&t, "p");
    CHECK(pty_wait_text(&t, "PAUSED", 1200));
    pty_send_str(&t, "?");
    CHECK(pty_wait_text(&t, "mtrtool Help", 1200));
    CHECK(pty_wait_text(&t, "any other key closes", 800));
    pty_drain(&t, 300);
    {
        char screen[32768];
        pty_grid_text(&t, screen, sizeof(screen));
        CHECK(strstr(screen, "Daemon not running or no history") != NULL);
        CHECK(strstr(screen, "Lightweight host monitor") == NULL);
    }
    size_t raw_top = t.raw_len;
    pty_send_str(&t, "\x1b[A");
    pty_send_str(&t, "k");
    pty_drain(&t, 300);
    CHECK(t.raw_len == raw_top);
    pty_send_str(&t, "j");
    CHECK(pty_wait_raw_growth(&t, raw_top, 1200));
    pty_drain(&t, 100);
    size_t raw_mid = t.raw_len;
    for (int i = 0; i < 10; i++) {
        pty_send_str(&t, "\x1b[6~"); /* PageDown */
        pty_drain(&t, 40);
    }
    CHECK(pty_wait_text(&t, "Data sources:", 1200));
    pty_drain(&t, 300);
    size_t raw_bottom = t.raw_len;
    CHECK(raw_bottom > raw_mid);
    pty_send_str(&t, "\x1b[B");
    pty_send_str(&t, "j");
    pty_send_str(&t, "\x1b[6~");
    pty_drain(&t, 300);
    CHECK(t.raw_len == raw_bottom);
    pty_send_str(&t, "l");
    CHECK(pty_wait_text(&t, "\xE5\x88\x87\xE6\x8D\xA2\xE8\xAF\xAD\xE8\xA8\x80",
                        1200));
    CHECK(pty_wait_raw_growth(&t, raw_bottom, 1200));
    pty_send_str(&t, "?");
    CHECK(pty_wait_text(&t, "\xE6\x9A\x82\xE6\x97\xA0\xE6\xB4\xBB\xE8\xB7\x83"
                            "\xE6\x9C\x8D\xE5\x8A\xA1",
                        1200));
    CHECK(pty_wait_no_text(&t, "\xE5\x88\x87\xE6\x8D\xA2\xE8\xAF\xAD\xE8\xA8\x80",
                           800));
    pty_drain(&t, 100);
    {
        char screen[32768];
        pty_grid_text(&t, screen, sizeof(screen));
        CHECK(strstr(screen, "t \xE4\xBB\xBB\xE5\x8A\xA1 c CPU") != NULL);
        CHECK(strstr(screen, "Daemon not running") == NULL);
    }
    pty_send_str(&t, "l");
    CHECK(pty_wait_text(&t, "No active services", 1200));
    pty_send_str(&t, "p");
    CHECK(pty_wait_text(&t, "Running", 1000));
    /* q exits cleanly and restores terminal/cursor */
    pty_send_str(&t, "q");
    int code = -1, sig = 0;
    CHECK(pty_finish(&t, 2500, &code, &sig));
    CHECK(code == 0 && sig == 0);
    CHECK(t.raw != NULL && strstr(t.raw, "\x1b[?1049h") != NULL);
    CHECK(t.raw != NULL && strstr(t.raw, "\x1b[?1049l") != NULL);
    CHECK(t.raw != NULL && strstr(t.raw, "\x1b[?25l") != NULL);
    CHECK(t.raw != NULL && strstr(t.raw, "\x1b[?25h") != NULL);
    pty_free(&t);

    /* ============ Scenario A1: zh splash hides hint and auto-dismisses === */
    {
        const char *argv_a1[] = {MTRTOOL_TEST_BIN, "tui", "--lang", "zh",
                                 "--config", cfg_a, NULL};
        CHECK(pty_spawn(&t, argv_a1, "xterm-256color", 24, 80) == 0);
        CHECK(pty_wait_text(&t, "\xE2\x96\x88\xE2\x96\x88\xE2\x96\x88", 2000));
        CHECK(pty_wait_text(&t, "mtrtool 0.5.3", 1000));
        {
            char splash[32768];
            pty_drain(&t, 100);
            pty_grid_text(&t, splash, sizeof(splash));
            CHECK(strstr(splash, "mtrtool 0.5.3") != NULL);
            CHECK(strstr(splash, "Press any key to continue") == NULL);
            CHECK(strstr(splash, "entering dashboard") == NULL);
            CHECK(strstr(splash,
                         "\xE6\x8C\x89\xE4\xBB\xBB\xE6\x84\x8F\xE9\x94\xAE\xE7\xBB\xA7"
                         "\xE7\xBB\xAD") == NULL);
            CHECK(strstr(splash,
                         "\xE5\x8D\xB3\xE5\xB0\x86\xE8\xBF\x9B\xE5\x85\xA5\xE4\xBB\xAA"
                         "\xE8\xA1\xA8\xE7\x9B\x98") == NULL);
        }
        /* No key sent: splash dismisses after ~2 s and enters the zh TUI. */
        CHECK(pty_wait_text(&t, "CPU \xE5\x88\xA9\xE7\x94\xA8\xE7\x8E\x87",
                            3500));
        pty_send_str(&t, "q");
        CHECK(pty_finish(&t, 2500, &code, &sig));
        CHECK(code == 0 && sig == 0);
        pty_free(&t);
    }

    /* ================= Scenario A2: stale history notice placement ======= */
    {
        storage_host_record_t hr =
            host_rec_default(base - 3600, 12.5, 1500.0, 37.5);
        CHECK(storage_append_host(storage_a, &hr) == STORAGE_OK);
        hr = host_rec_default(base - 1000, 25.0, 1600.0, 40.0);
        CHECK(storage_append_host(storage_a, &hr) == STORAGE_OK);
    }
    setenv("MTRTOOL_TEST_NOW_EPOCH", base_s, 1);
    setenv("MTRTOOL_CGROUP_ROOT", nocg, 1);
    setenv("MTRTOOL_PROC_MOUNTS", "tests/fixtures/mounts.txt", 1);
    setenv("MTRTOOL_MOUNT_PROBE_HELPER", helper, 1);
    setenv("MTRTOOL_DEV_ROOT", nodev, 1);
    setenv("MTRTOOL_SYS_DRM_ROOT", nodrm, 1);
    setenv("MTRTOOL_NVIDIA_SMI_PATH", nosmi, 1);
    setenv("MTRTOOL_PROC_DISKSTATS", "tests/fixtures/diskstats_a.txt", 1);
    setenv("MTRTOOL_SYS_BLOCK_ROOT", "tests/fixtures/sys_block", 1);
    {
        const char *argv_s2[] = {MTRTOOL_TEST_BIN, "tui", "--config", cfg_a, NULL};
        CHECK(pty_spawn(&t, argv_s2, "xterm-256color", 24, 80) == 0);
        CHECK(pty_wait_text(&t, "\xE2\x96\x88\xE2\x96\x88\xE2\x96\x88", 2000));
        CHECK(pty_wait_text(&t, "mtrtool 0.5.3", 1000));
        pty_send_str(&t, " ");
        CHECK(pty_wait_text(&t, "CPU Usage", 2500));
        CHECK(pty_wait_text(&t, "Daemon not running or history stale", 2000));
        pty_send_str(&t, "2");
        CHECK(pty_wait_text(&t, "Network & GPU", 1200));
        CHECK(pty_wait_text(&t, "Daemon not running or history stale", 1200));
        pty_send_str(&t, "3");
        CHECK(pty_wait_text(&t, "Disks", 1200));
        CHECK(pty_wait_text(&t, "50.0%", 2500));
        pty_drain(&t, 100);
        {
            char screen[32768];
            pty_grid_text(&t, screen, sizeof(screen));
            CHECK(strstr(screen, "Daemon not running or history stale") ==
                  NULL);
            CHECK(strstr(screen, "Refresh: 5s") != NULL);
        }
        pty_send_str(&t, "4");
        CHECK(pty_wait_text(&t, "Disk IO", 1200));
        CHECK(pty_wait_text(&t, "Daemon not running or history stale", 1200));
        pty_send_str(&t, "5");
        CHECK(pty_wait_text(&t, "Services", 1200));
        CHECK(pty_wait_text(&t, "t Tasks c CPU", 1200));
        pty_drain(&t, 100);
        {
            char screen[32768];
            pty_grid_text(&t, screen, sizeof(screen));
            CHECK(strstr(screen, "Daemon not running or history stale") ==
                  NULL);
            CHECK(strstr(screen, "t Tasks c CPU") != NULL);
        }
        pty_send_str(&t, "q");
        CHECK(pty_finish(&t, 2500, &code, &sig));
        CHECK(code == 0 && sig == 0);
        pty_free(&t);
    }

    /* ================= Scenario B: 120x30 seeded 7d history ================= */
    {
        storage_host_record_t hr = host_rec_default(base - 604800 + 500, 12.5,
                                                    1500.0, 37.5);
        CHECK(storage_append_host(storage_b, &hr) == STORAGE_OK);
        hr = host_rec_default(base - 60, 25.0, 1600.0, 40.0);
        CHECK(storage_append_host(storage_b, &hr) == STORAGE_OK);
    }
    setenv("MTRTOOL_TEST_NOW_EPOCH", base_s, 1);
    setenv("MTRTOOL_CGROUP_ROOT", nocg, 1);
    setenv("MTRTOOL_PROC_MOUNTS", nomounts, 1);
    setenv("MTRTOOL_MOUNT_PROBE_HELPER", helper, 1);
    setenv("MTRTOOL_DEV_ROOT", nodev, 1);
    setenv("MTRTOOL_SYS_DRM_ROOT", nodrm, 1);
    setenv("MTRTOOL_NVIDIA_SMI_PATH", nosmi, 1);
    setenv("MTRTOOL_PROC_DISKSTATS", "tests/fixtures/diskstats_a.txt", 1);
    setenv("MTRTOOL_SYS_BLOCK_ROOT", "tests/fixtures/sys_block", 1);
    const char *argv_b[] = {MTRTOOL_TEST_BIN, "tui", "--config", cfg_b, NULL};
    CHECK(pty_spawn(&t, argv_b, "xterm-256color", 30, 120) == 0);
    CHECK(pty_wait_text(&t, "\xE2\x96\x88\xE2\x96\x88\xE2\x96\x88", 2000));
    CHECK(pty_wait_text(&t, "mtrtool 0.5.3", 1000));
    {
        char splash[32768];
        pty_drain(&t, 100);
        pty_grid_text(&t, splash, sizeof(splash));
        CHECK(strstr(splash, "mtrtool 0.5.3") != NULL);
        CHECK(strstr(splash, "Press any key to continue") == NULL);
        CHECK(strstr(splash, "entering dashboard") == NULL);
        CHECK(strstr(splash,
                     "\xE6\x8C\x89\xE4\xBB\xBB\xE6\x84\x8F\xE9\x94\xAE\xE7\xBB\xA7"
                     "\xE7\xBB\xAD") == NULL);
        CHECK(strstr(splash,
                     "\xE5\x8D\xB3\xE5\xB0\x86\xE8\xBF\x9B\xE5\x85\xA5\xE4\xBB\xAA"
                     "\xE8\xA1\xA8\xE7\x9B\x98") == NULL);
    }
    pty_send_str(&t, " "); /* dismiss splash */
    CHECK(pty_wait_text(&t, "System", 2500));
    CHECK(pty_wait_text(&t, "7d (300s)", 1500));
    CHECK(pty_wait_text(&t, "Range: 7d", 800));
    CHECK(pty_wait_text(&t, "12-22", 1200));
    {
        char screen[32768];
        pty_grid_text(&t, screen, sizeof(screen));
        CHECK(strstr(screen, "12-15") != NULL);
        CHECK(strstr(screen, "Daemon not running or no history") == NULL);
        CHECK(strstr(screen, "History shorter") == NULL);
        CHECK(strstr(screen, "History storage disabled") == NULL);
        CHECK(strstr(screen, "100%") != NULL);
        CHECK(strstr(screen, "75%") != NULL);
        CHECK(strstr(screen, "G") != NULL);
        CHECK(strstr(screen, "min ") != NULL);
    }
    /* Range switch to 1h shows insufficient history notice */
    pty_send_str(&t, "\x1b[D");
    CHECK(pty_wait_text(&t, "24h (60s)", 1200));
    CHECK(pty_wait_text(&t, "History shorter than 24h", 2000));
    /* Services page suppresses the history notice and keeps sort.keys. */
    pty_send_str(&t, "5");
    CHECK(pty_wait_text(&t, "Services", 1200));
    CHECK(pty_wait_text(&t, "t Tasks c CPU", 1200));
    CHECK(pty_wait_text(&t, "No active services", 800));
    CHECK(pty_wait_no_text(&t, "History shorter than 24h", 600));
    pty_send_str(&t, "1");
    CHECK(pty_wait_text(&t, "History shorter than 24h", 2000));
    pty_send_str(&t, "\x1b[C");
    CHECK(pty_wait_text(&t, "7d (300s)", 1200));
    CHECK(pty_wait_no_text(&t, "History shorter", 2500));
    /* Pause freezes the display clock; resume advances it again */
    char hdr_paused[1024], hdr_paused2[1024], hdr_resumed[1024];
    pty_send_str(&t, "p");
    CHECK(pty_wait_text(&t, "PAUSED", 1200));
    pty_drain(&t, 1200);
    pty_line_text(&t, 0, hdr_paused, sizeof(hdr_paused));
    pty_drain(&t, 1100);
    pty_line_text(&t, 0, hdr_paused2, sizeof(hdr_paused2));
    CHECK(strcmp(hdr_paused, hdr_paused2) == 0);
    pty_drain(&t, 1100);
    pty_line_text(&t, 0, hdr_paused2, sizeof(hdr_paused2));
    CHECK(strcmp(hdr_paused, hdr_paused2) == 0);
    pty_send_str(&t, "p");
    CHECK(pty_wait_text(&t, "Running", 1200));
    pty_drain(&t, 1400);
    pty_line_text(&t, 0, hdr_resumed, sizeof(hdr_resumed));
    CHECK(strcmp(hdr_paused, hdr_resumed) != 0);
    /* r resets live baselines, keeps history storage file untouched */
    char date8[9];
    util_format_local_date(base - 60, date8);
    char hpath[1200];
    snprintf(hpath, sizeof(hpath), "%.400s/history/host-%s.bin", storage_b,
             date8);
    long hsize_before = file_size_test(hpath);
    CHECK(hsize_before > 0);
    pty_send_str(&t, "r");
    CHECK(pty_wait_text(&t, "Live baseline reset (history kept)", 1200));
    CHECK(file_size_test(hpath) == hsize_before);
    CHECK(pty_wait_text(&t, "min ", 1200));
    pty_send_str(&t, "q");
    CHECK(pty_finish(&t, 2500, &code, &sig));
    CHECK(code == 0 && sig == 0);
    pty_free(&t);

    /* ================= Scenario C: 80x24 services/mount/f/reset ============ */
    {
        storage_host_record_t hr = host_rec_default(base, 5.0, 1000.0, 25.0);
        CHECK(storage_append_host(storage_c, &hr) == STORAGE_OK);
    }
    char cgroot[512];
    snprintf(cgroot, sizeof(cgroot), "%.440s/cgroup", root_abs);
    CHECK(mkdir(cgroot, 0755) == 0);
    const char *alpha_rel =
        "system.slice/alpha-very-long-service-name-0123456789.service";
    const char *beta_rel = "system.slice/beta.service";
    write_cgroup_files(cgroot, alpha_rel, "4\n", "104857600\n",
                       "usage_usec 1000000\n", "8:0 rbytes=1000 wbytes=2000\n");
    write_cgroup_procs(cgroot, alpha_rel, "4321\n1111\n2222\n");
    write_cgroup_files(cgroot, beta_rel, "2\n", "52428800\n",
                       "usage_usec 500000\n", "8:0 rbytes=0 wbytes=500\n");
    write_cgroup_procs(cgroot, beta_rel, "777\n");
    pid_t updater = fork();
    if (updater == 0) {
        for (unsigned n = 1; n <= 400; n++) {
            cgroup_progress_write(cgroot, n);
            usleep(250000);
        }
        _exit(0);
    }
    CHECK(updater > 0);
    setenv("MTRTOOL_TEST_NOW_EPOCH", base_s, 1);
    setenv("MTRTOOL_CGROUP_ROOT", cgroot, 1);
    setenv("MTRTOOL_PROC_MOUNTS", "tests/fixtures/mounts.txt", 1);
    setenv("MTRTOOL_MOUNT_PROBE_HELPER", helper, 1);
    setenv("MTRTOOL_DEV_ROOT", nodev, 1);
    setenv("MTRTOOL_SYS_DRM_ROOT", nodrm, 1);
    setenv("MTRTOOL_NVIDIA_SMI_PATH", nosmi, 1);
    setenv("MTRTOOL_PROC_DISKSTATS", "tests/fixtures/diskstats_a.txt", 1);
    setenv("MTRTOOL_SYS_BLOCK_ROOT", "tests/fixtures/sys_block", 1);
    const char *argv_c[] = {MTRTOOL_TEST_BIN, "tui", "--config", cfg_c, NULL};
    CHECK(pty_spawn(&t, argv_c, "xterm-256color", 24, 80) == 0);
    CHECK(pty_wait_text(&t, "\xE2\x96\x88\xE2\x96\x88\xE2\x96\x88", 2000));
    CHECK(pty_wait_text(&t, "mtrtool 0.5.3", 1000));
    pty_send_str(&t, " ");
    CHECK(pty_wait_text(&t, "CPU Usage", 2500));
    CHECK(pty_wait_text(&t, "History shorter than 1h", 2000));
    /* Disk page: initial 50% donut, then 'f' manual refresh -> 94.7% */
    pty_send_str(&t, "3");
    CHECK(pty_wait_text(&t, "Disks", 1200));
    CHECK(pty_wait_text(&t, "50.0%", 2500));
    CHECK(pty_wait_text(&t, "/dev/vda2", 1200));
    CHECK(pty_screen_has_braille(&t));
    pty_drain(&t, 100);
    {
        char screen[32768];
        pty_grid_text(&t, screen, sizeof(screen));
        CHECK(strstr(screen, "History shorter than 1h") == NULL);
        CHECK(strstr(screen, "Refresh: 5s") != NULL);
    }
    write_exec_script(
        helper,
        "#!/bin/sh\nprintf 'OK 424242 1000000 100000 50000 4096\\n'\n");
    size_t raw_before_high = t.raw_len;
    pty_send_str(&t, "f");
    CHECK(pty_wait_text(&t, "Mount usage refreshed", 1200));
    CHECK(pty_wait_text(&t, "94.7%", 2500));
    /* >90% mount usage is highlighted red in the terminal stream. */
    {
        size_t seg_len = t.raw_len > raw_before_high
                             ? t.raw_len - raw_before_high
                             : 0;
        char *seg = (char *)malloc(seg_len + 1);
        CHECK(seg != NULL);
        if (seg) {
            memcpy(seg, t.raw + raw_before_high, seg_len);
            seg[seg_len] = '\0';
            CHECK(raw_has_sgr_fg(seg, 1));
            free(seg);
        }
    }
    /* Services page: PID, truncation, detail, sorting all columns */
    pty_send_str(&t, "5");
    CHECK(pty_wait_text(&t, "Services", 1200));
    CHECK(pty_wait_text(&t, "t Tasks c CPU", 4500));
    CHECK(pty_wait_no_text(&t, "History shorter than 1h", 800));
    CHECK(pty_wait_text(&t, "alpha-very-long-servi", 2500));
    pty_drain(&t, 2500); /* wait for second services sample (CPU/IO deltas) */
    CHECK(pty_wait_text(&t, "1111", 1500));
    CHECK(pty_wait_text(&t, "777", 1500));
    {
        char screen[32768];
        pty_grid_text(&t, screen, sizeof(screen));
        CHECK(strstr(screen, "\xE2\x80\xA6") != NULL);
        CHECK(strstr(screen,
                     "alpha-very-long-service-name-0123456789.service") != NULL);
        CHECK(strstr(screen,
                     "cgroup: system.slice/alpha-very-long-service-name-0123456789.service") !=
              NULL);
        int ra = pty_find_line(&t, "1111");
        char line[1024];
        if (ra >= 0) {
            pty_line_text(&t, ra, line, sizeof(line));
            CHECK(strstr(line, "\xE2\x80\xA6") != NULL);
            CHECK(strstr(line, "alpha-very-long-service-name-0123456789.service") ==
                  NULL);
        }
    }
    /* Default CPU descending: alpha (PID 1111) before beta (PID 777) */
    CHECK(pty_wait_text(&t, "%CPU \xE2\x96\xBC", 800));
    CHECK(pty_wait_order(&t, "1111", "777", 1, 1000));
    pty_send_str(&t, "c"); /* asc */
    CHECK(pty_wait_text(&t, "%CPU \xE2\x96\xB2", 1000));
    CHECK(pty_wait_order(&t, "777", "1111", 1, 1000));
    pty_send_str(&t, "c"); /* desc */
    CHECK(pty_wait_text(&t, "%CPU \xE2\x96\xBC", 1000));
    CHECK(pty_wait_order(&t, "1111", "777", 1, 1000));
    struct {
        const char *key;
        const char *arrow;
        int alpha_first;
    } c_sorts[] = {
        {"t", "Tasks \xE2\x96\xBC", 1}, {"t", "Tasks \xE2\x96\xB2", 0},
        {"m", "Memory \xE2\x96\xBC", 1}, {"m", "Memory \xE2\x96\xB2", 0},
        {"i", "Input/s \xE2\x96\xBC", 1}, {"i", "Input/s \xE2\x96\xB2", 0},
        {"o", "Output/s \xE2\x96\xBC", 1}, {"o", "Output/s \xE2\x96\xB2", 0},
        {"n", "Service \xE2\x96\xB2", 1}, {"n", "Service \xE2\x96\xBC", 0},
        {"P", "PID \xE2\x96\xB2", 0}, {"P", "PID \xE2\x96\xBC", 1}
    };
    for (size_t i = 0; i < sizeof(c_sorts) / sizeof(c_sorts[0]); i++) {
        pty_send_str(&t, c_sorts[i].key);
        CHECK(pty_wait_text(&t, c_sorts[i].arrow, 1000));
        if (c_sorts[i].alpha_first) {
            CHECK(pty_wait_order(&t, "1111", "777", 1, 1000));
        } else {
            CHECK(pty_wait_order(&t, "777", "1111", 1, 1000));
        }
    }
    /* Selection via up/down updates detail to full name/cgroup path */
    pty_send_str(&t, "c"); /* CPU desc -> alpha first if currently P desc? ensure */
    CHECK(pty_wait_text(&t, "%CPU \xE2\x96\xBC", 1000));
    CHECK(pty_wait_text(&t, "PID 1111", 800));
    pty_send_str(&t, "\x1b[B");
    CHECK(pty_wait_text(&t, "PID 777", 1000));
    CHECK(pty_wait_text(&t, "beta.service", 800));
    pty_send_str(&t, "\x1b[A");
    CHECK(pty_wait_text(&t, "PID 1111", 1000));
    /* Pause + f reports paused status; resume works */
    pty_send_str(&t, "p");
    CHECK(pty_wait_text(&t, "PAUSED", 1000));
    pty_send_str(&t, "f");
    CHECK(pty_wait_text(&t, "Paused: press p to resume before refreshing",
                        1200));
    pty_send_str(&t, "p");
    CHECK(pty_wait_text(&t, "Running", 1000));
    /* r reset message */
    pty_send_str(&t, "r");
    CHECK(pty_wait_text(&t, "Live baseline reset (history kept)", 1200));
    pty_send_str(&t, "q");
    CHECK(pty_finish(&t, 2500, &code, &sig));
    CHECK(code == 0 && sig == 0);
    pty_free(&t);
    if (updater > 0) {
        kill(updater, SIGKILL);
        int ust = 0;
        (void)waitpid(updater, &ust, 0);
    }

    /* ===== Scenario D: non-default refresh period + per-disk history error === */
    {
        char storage_d[512], cfg_d[512], cfg_d_path[512];
        snprintf(storage_d, sizeof(storage_d), "%.400s/storage_d", root_abs);
        char errd[256];
        CHECK(storage_ensure_dirs(storage_d, errd, sizeof(errd)) ==
              STORAGE_OK);
        storage_host_record_t hr = host_rec_default(base - 3590, 5.0, 1000.0,
                                                    25.0);
        CHECK(storage_append_host(storage_d, &hr) == STORAGE_OK);
        hr = host_rec_default(base - 5, 8.0, 2000.0, 30.0);
        CHECK(storage_append_host(storage_d, &hr) == STORAGE_OK);
        char ddate[9], diskpath[1200], exttarget[1200];
        util_format_local_date(base, ddate);
        fmt_path_buf(diskpath, sizeof(diskpath),
                     "%s/history/disk-vda-%s.bin", storage_d, ddate);
        fmt_path_buf(exttarget, sizeof(exttarget), "%s/ext_disk_target",
                     root_abs);
        CHECK(write_text_file(exttarget, "target") == 0);
        CHECK(symlink(exttarget, diskpath) == 0);
        snprintf(cfg_d_path, sizeof(cfg_d_path), "%.480s/d.ini", root_abs);
        snprintf(cfg_d, sizeof(cfg_d), "%s", cfg_d_path);
        CHECK(write_tui_config(cfg_d, "en", storage_d, 1, "1h", 10, 1, 1) ==
              0);
        setenv("MTRTOOL_TEST_NOW_EPOCH", base_s, 1);
        setenv("MTRTOOL_CGROUP_ROOT", nocg, 1);
        setenv("MTRTOOL_PROC_MOUNTS", "tests/fixtures/mounts.txt", 1);
        setenv("MTRTOOL_MOUNT_PROBE_HELPER", helper, 1);
        setenv("MTRTOOL_DEV_ROOT", nodev, 1);
        setenv("MTRTOOL_SYS_DRM_ROOT", nodrm, 1);
        setenv("MTRTOOL_NVIDIA_SMI_PATH", nosmi, 1);
        setenv("MTRTOOL_PROC_DISKSTATS", "tests/fixtures/diskstats_a.txt", 1);
        setenv("MTRTOOL_SYS_BLOCK_ROOT", "tests/fixtures/sys_block", 1);
        const char *argv_d[] = {MTRTOOL_TEST_BIN, "tui", "--config", cfg_d, NULL};
        CHECK(pty_spawn(&t, argv_d, "xterm-256color", 24, 80) == 0);
        CHECK(pty_wait_text(&t, "\xE2\x96\x88\xE2\x96\x88\xE2\x96\x88", 2000));
        CHECK(pty_wait_text(&t, "mtrtool 0.5.3", 1000));
        pty_send_str(&t, " ");
        CHECK(pty_wait_text(&t, "CPU Usage", 2500));
        /* Mount refresh period follows cfg.disk_usage_seconds (10s, not 5s). */
        pty_send_str(&t, "3");
        CHECK(pty_wait_text(&t, "Disks", 1200));
        CHECK(pty_wait_text(&t, "Refresh: 10s", 1500));
        CHECK(pty_wait_no_text(&t, "Refresh: 5s", 500));
        /* Host history is readable; selecting a disk whose history file is a
           symlink (unreadable) must show a disk-specific notice. */
        pty_send_str(&t, "4");
        CHECK(pty_wait_text(&t, "Disk IO", 1200));
        pty_send_str(&t, "d");
        CHECK(pty_wait_text(&t, "Disk: vda", 1200));
        CHECK(pty_wait_text(&t, "Cannot read history storage for the selected disk",
                            2000));
        /* Aggregate mode uses Host state, so the disk notice clears. */
        pty_send_str(&t, "d");
        CHECK(pty_wait_text(&t, "Disk: Aggregate (all disks)", 1200));
        CHECK(pty_wait_no_text(&t, "selected disk", 1500));
        /* Selecting the bad disk again fails; removing the bad file and
           forcing a refresh recovers (no fabricated history, notice clears). */
        pty_send_str(&t, "d");
        CHECK(pty_wait_text(&t, "selected disk", 2000));
        CHECK(unlink(diskpath) == 0);
        pty_send_str(&t, "4");
        CHECK(pty_wait_no_text(&t, "selected disk", 2500));
        pty_send_str(&t, "q");
        CHECK(pty_finish(&t, 2500, &code, &sig));
        CHECK(code == 0 && sig == 0);
        pty_free(&t);
    }

    /* ================= signal handling and terminal restore ================ */
    for (int si = 0; si < 2; si++) {
        const char *argv_s[] = {MTRTOOL_TEST_BIN, "tui", "--config", cfg_a, NULL};
        CHECK(pty_spawn(&t, argv_s, "xterm-256color", 24, 80) == 0);
        CHECK(pty_wait_text(&t, "\xE2\x96\x88\xE2\x96\x88\xE2\x96\x88", 2000));
        CHECK(pty_wait_text(&t, "mtrtool 0.5.3", 1000));
        pty_send_str(&t, " ");
        CHECK(pty_wait_text(&t, "CPU Usage", 2500));
        int sigsent = si == 0 ? SIGINT : SIGTERM;
        CHECK(kill(t.pid, sigsent) == 0);
        CHECK(pty_finish(&t, 2500, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(t.raw != NULL && strstr(t.raw, "\x1b[?1049l") != NULL);
        CHECK(t.raw != NULL && strstr(t.raw, "\x1b[?25h") != NULL);
        pty_free(&t);
    }

    /* ================= TERM=dumb / missing terminfo / non-TTY =========== */
    {
        const char *argv_e[] = {MTRTOOL_TEST_BIN, "tui", "--config", cfg_a, NULL};
        CHECK(pty_spawn(&t, argv_e, "dumb", 24, 80) == 0);
        CHECK(pty_finish(&t, 2000, &code, &sig));
        CHECK(code == 1 && sig == 0);
        char screen[32768];
        pty_grid_text(&t, screen, sizeof(screen));
        CHECK(strstr(screen, "TERM=dumb is not supported") != NULL);
        pty_free(&t);
    }
    {
        const char *argv_e[] = {MTRTOOL_TEST_BIN, "tui", "--config", cfg_a, NULL};
        CHECK(pty_spawn(&t, argv_e, "no_such_term_xyz", 24, 80) == 0);
        CHECK(pty_finish(&t, 2000, &code, &sig));
        CHECK(code == 1 && sig == 0);
        char screen[32768];
        pty_grid_text(&t, screen, sizeof(screen));
        CHECK(strstr(screen, "cannot load terminfo") != NULL);
        pty_free(&t);
    }
    {
        /* Monochrome vt100 terminal: no colors, must render and exit cleanly. */
        const char *argv_e[] = {MTRTOOL_TEST_BIN, "tui", "--config", cfg_a, NULL};
        CHECK(pty_spawn(&t, argv_e, "vt100", 24, 80) == 0);
        CHECK(pty_wait_text(&t, "\xE2\x96\x88\xE2\x96\x88\xE2\x96\x88", 2500));
        CHECK(pty_wait_text(&t, "mtrtool 0.5.3", 1000));
        pty_send_str(&t, " ");
        CHECK(pty_wait_text(&t, "CPU Usage", 3000));
        CHECK(t.raw != NULL && strstr(t.raw, "\x1b[31m") == NULL);
        CHECK(t.raw != NULL && strstr(t.raw, "\x1b[32m") == NULL);
        pty_send_str(&t, "q");
        CHECK(pty_finish(&t, 2500, &code, &sig));
        CHECK(code == 0 && sig == 0);
        pty_free(&t);
    }
    {
        char out_f[512], err_f[512];
        snprintf(out_f, sizeof(out_f), "%.440s/nontty.out", root_abs);
        snprintf(err_f, sizeof(err_f), "%.440s/nontty.err", root_abs);
        const char *argv_nt[] = {MTRTOOL_TEST_BIN, "tui", "--lang", "en",
                                 "--config", cfg_a, NULL};
        pid_t pid = spawn_capture_argv(argv_nt, out_f, err_f);
        CHECK(pid > 0);
        CHECK(wait_child_exit(pid, 3000, &code, &sig));
        CHECK(code == 1 && sig == 0);
        char ebuf[1024];
        CHECK(read_text_file_test(err_f, ebuf, sizeof(ebuf)) > 0);
        CHECK(strstr(ebuf, "must run in a real terminal") != NULL);
    }

    for (int i = 0; i < ENV_COUNT; i++) {
        restore_env_var(env_names[i], &saved[i]);
    }
    remove_tree(root);
}

/* ---------------- second security/hardening batch tests ---------------- */

static int test_count_event_lines_cb(const char *line, void *user) {
    (void)line;
    (*(int *)user)++;
    return 0;
}

static int test_count_open_fds(void) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        n++;
    }
    closedir(d);
    return n;
}

static void test_util_sanitize_display(void) {
    char out[256], again[256];
    const char hostile[] =
        "svc\x1b[31m\tname\r\n\xe2\x80\xae" /* U+202E */
        "\xc2\x85"                         /* C1 NEL */
        "\xe4\xb8\xad\xe6\x96\x87";       /* 中文 */
    size_t n = util_sanitize_display(hostile, out, sizeof(out));
    CHECK(n > 0 && n == strlen(out));
    CHECK(strstr(out, "\x1b") == NULL);
    CHECK(strchr(out, '\n') == NULL);
    CHECK(strchr(out, '\r') == NULL);
    CHECK(strchr(out, '\t') == NULL);
    CHECK(strstr(out, "\xe2\x80\xae") == NULL);
    CHECK(strstr(out, "\xe4\xb8\xad\xe6\x96\x87") != NULL);
    CHECK(strchr(out, '?') != NULL);
    CHECK(util_sanitize_display(out, again, sizeof(again)) == n);
    CHECK(strcmp(out, again) == 0);

    const char invalid[] = "a\xff\xfe\xe4\xb8z";
    CHECK(util_sanitize_display(invalid, out, sizeof(out)) > 0);
    CHECK(strstr(out, "\xEF\xBF\xBD") != NULL);
    CHECK(strstr(out, "a") != NULL && strstr(out, "z") != NULL);
    CHECK(util_sanitize_display("abcdef", out, 4) == 3);
    CHECK(strcmp(out, "abc") == 0);
    CHECK(util_sanitize_display(NULL, out, sizeof(out)) == 0);
    CHECK(out[0] == '\0');
    CHECK(util_sanitize_display("x", out, 0) == 0);
}

static void test_input_limits_and_config(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char path[1200], err[512];
    config_t cfg;
    config_set_warnings_enabled(0);

    /* Overlong config line is rejected as a whole. */
    snprintf(path, sizeof(path), "%s/long.ini", root);
    FILE *fp = fopen(path, "wb");
    CHECK(fp != NULL);
    if (fp) {
        fputs("[general]\nlanguage = ", fp);
        for (int i = 0; i < 20000; i++) fputc('a', fp);
        fputc('\n', fp);
        fclose(fp);
    }
    err[0] = '\0';
    CHECK(config_load(path, &cfg, err, sizeof(err)) == -1);
    CHECK(strstr(err, "too long") != NULL);

    /* Embedded NUL in a config line is rejected. */
    snprintf(path, sizeof(path), "%s/nul.ini", root);
    const char nul_line[] = "[general]\nlanguage = en\0hidden\n";
    CHECK(write_bytes_file(path, nul_line, sizeof(nul_line) - 1) == 0);
    err[0] = '\0';
    CHECK(config_load(path, &cfg, err, sizeof(err)) == -1);
    CHECK(strstr(err, "NUL") != NULL);

    /* Duplicate sections/keys keep last-value-wins semantics. */
    snprintf(path, sizeof(path), "%s/dup.ini", root);
    CHECK(write_text_file(path,
        "[general]\nlanguage = en\nlanguage = zh\n"
        "[sampling]\ninterval_seconds = 2\ninterval_seconds = 3\n") == 0);
    err[0] = '\0';
    CHECK(config_load(path, &cfg, err, sizeof(err)) == 0);
    if (err[0] == '\0') {
        CHECK(strcmp(cfg.language, "zh") == 0);
        CHECK(cfg.interval_seconds == 3);
    }
    config_free(&cfg);

    /* A line within the limit still rejects an over-CONFIG_STR_MAX value. */
    snprintf(path, sizeof(path), "%s/longval.ini", root);
    fp = fopen(path, "wb");
    CHECK(fp != NULL);
    if (fp) {
        fputs("[alerts.feishu]\nwebhook = ", fp);
        for (int i = 0; i < 600; i++) fputc('a', fp);
        fputc('\n', fp);
        fclose(fp);
    }
    err[0] = '\0';
    CHECK(config_load(path, &cfg, err, sizeof(err)) == -1);
    CHECK(strstr(err, "too long") != NULL);

    /* Storage text inputs: overlong/NUL lines are skipped whole, valid lines
       still load, and existing identity data stays intact. */
    char dir[1024], absdir[400];
    snprintf(dir, sizeof(dir), "%s/storage", root);
    abs_from_cwd(dir, absdir, sizeof(absdir));
    CHECK(storage_ensure_dirs(absdir, err, sizeof(err)) == STORAGE_OK);
    int64_t now = local_epoch(2026, 12, 22, 12, 0, 0);

    char meta_dir[1300], meta_path[1400];
    snprintf(meta_path, sizeof(meta_path), "%s/meta", absdir);
    CHECK(mkdir(meta_path, 0700) == 0 || errno == EEXIST);
    snprintf(meta_path, sizeof(meta_path), "%s/meta/services.tsv", absdir);
    const char *svc_path = "system.slice/limit-ok.service";
    char svc_hash[STORAGE_HASH_HEX_SIZE];
    storage_hash_hex(svc_path, svc_hash);
    fp = fopen(meta_path, "wb");
    CHECK(fp != NULL);
    if (fp) {
        (void)fchmod(fileno(fp), 0600);
        for (int i = 0; i < 40000; i++) fputc('x', fp);
        fputc('\n', fp);
        fprintf(fp, "%s\t%s\tlimit-ok.service\n", svc_hash, svc_path);
        fclose(fp);
    }
    storage_service_meta_t sm;
    memset(&sm, 0, sizeof(sm));
    CHECK(storage_meta_lookup_service(absdir, svc_hash, &sm) == 1);
    CHECK(strcmp(sm.path, svc_path) == 0);
    (void)meta_dir;

    char state_path[1300];
    snprintf(state_path, sizeof(state_path), "%s/state", absdir);
    fp = fopen(state_path, "wb");
    CHECK(fp != NULL);
    if (fp) {
        (void)fchmod(fileno(fp), 0600);
        for (int i = 0; i < 20000; i++) fputc('y', fp);
        fputs("\nlast_report_date=2026-12-23\npending_report_date=\n", fp);
        fclose(fp);
    }
    storage_state_t st;
    CHECK(storage_state_load(absdir, &st) == STORAGE_OK);
    CHECK(strcmp(st.last_report_date, "2026-12-23") == 0);
    /* Embedded NUL state line is ignored instead of truncating into a date. */
    const char state_nul[] =
        "last_report_date=2026-01-01\0evil\npending_report_date=2026-12-24\n";
    CHECK(write_bytes_file(state_path, state_nul, sizeof(state_nul) - 1) == 0);
    CHECK(storage_state_load(absdir, &st) == STORAGE_OK);
    CHECK(st.last_report_date[0] == '\0');
    CHECK(strcmp(st.pending_report_date, "2026-12-24") == 0);

    char ev_path[1300];
    snprintf(ev_path, sizeof(ev_path), "%s/events/events-20261222.log",
             absdir);
    CHECK(storage_event_append(absdir, now, "daemon_start", "info", "first",
                               NULL) == STORAGE_OK);
    fp = fopen(ev_path, "ab");
    CHECK(fp != NULL);
    if (fp) {
        for (int i = 0; i < 40000; i++) fputc('z', fp);
        fputc('\n', fp);
        fclose(fp);
    }
    CHECK(storage_event_append(absdir, now + 1, "daemon_start", "info",
                               "second", NULL) == STORAGE_OK);
    int ev_lines = 0;
    storage_read_stats_t estats;
    storage_read_stats_reset(&estats);
    CHECK(storage_read_event_lines(absdir, now - 10, now + 10,
                                   test_count_event_lines_cb, &ev_lines,
                                   &estats) == STORAGE_OK);
    CHECK(ev_lines == 2);

    remove_tree(root);
}

static void test_csv_formula_and_display(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dir[1024], absdir[400], err[512];
    snprintf(dir, sizeof(dir), "%s/storage", root);
    abs_from_cwd(dir, absdir, sizeof(absdir));
    CHECK(storage_ensure_dirs(absdir, err, sizeof(err)) == STORAGE_OK);
    int64_t now = local_epoch(2026, 12, 22, 12, 0, 0);

    /* Mount meta with formula-leading key/mount, control chars, normal values. */
    const char *keys[3] = {"=cmd", "/mnt/ctrl", "/mnt/normal"};
    const char *labels[3] = {" +1+2", "\x1b[31mSafe\tName",
                             "Normal, \"Q\""};
    storage_mount_meta_t mm[3];
    memset(mm, 0, sizeof(mm));
    storage_mount_record_t mr;
    memset(&mr, 0, sizeof(mr));
    mr.epoch = now - 10;
    mr.used_bytes = 1000.0;
    mr.total_bytes = 4000.0;
    mr.avail_bytes = 3000.0;
    mr.use_pct = 25.0;
    for (int i = 0; i < 3; i++) {
        storage_hash_hex(keys[i], mm[i].hash);
        snprintf(mm[i].key, sizeof(mm[i].key), "%s", keys[i]);
        snprintf(mm[i].mount, sizeof(mm[i].mount), "%s", labels[i]);
        snprintf(mm[i].device, sizeof(mm[i].device), "/dev/vd%c", 'a' + i);
        snprintf(mm[i].fstype, sizeof(mm[i].fstype), "ext4");
        CHECK(storage_append_mount(absdir, mm[i].hash, &mr) == STORAGE_OK);
    }
    CHECK(storage_meta_upsert_mounts(absdir, mm, 3) == STORAGE_OK);

    const char *svc_paths[2] = {"=svcpath", "system.slice/ok.service"};
    const char *svc_names[2] = {"@evil", "ok.service"};
    storage_service_meta_t sm[2];
    memset(sm, 0, sizeof(sm));
    storage_service_record_t sr;
    memset(&sr, 0, sizeof(sr));
    sr.epoch = now - 10;
    sr.tasks = 1;
    sr.cpu_pct = 2.5;
    sr.memory_bytes = 4096.0;
    for (int i = 0; i < 2; i++) {
        storage_hash_hex(svc_paths[i], sm[i].hash);
        snprintf(sm[i].path, sizeof(sm[i].path), "%s", svc_paths[i]);
        snprintf(sm[i].name, sizeof(sm[i].name), "%s", svc_names[i]);
        CHECK(storage_append_service(absdir, sm[i].hash, &sr) == STORAGE_OK);
    }
    CHECK(storage_meta_upsert_services(absdir, sm, 2) == STORAGE_OK);

    config_t cfg;
    config_set_defaults(&cfg);
    snprintf(cfg.storage_dir, sizeof(cfg.storage_dir), "%s", absdir);
    char out[1200], csvbuf[16384];
    snprintf(out, sizeof(out), "%s/mount.csv", root);
    size_t rows = 0;
    err[0] = '\0';
    CHECK(history_export_run(&cfg, now - 3600, now, "mount", NULL, out,
                             &rows, NULL, err, sizeof(err)) == 0);
    CHECK(rows == 3);
    CHECK(read_text_file_test(out, csvbuf, sizeof(csvbuf)) > 0);
    CHECK(strstr(csvbuf, ",'=cmd,' +1+2,") != NULL);
    CHECK(strstr(csvbuf, "?[31mSafe Name") != NULL);
    CHECK(strstr(csvbuf, "\x1b") == NULL);
    CHECK(strchr(csvbuf, '\t') == NULL);
    CHECK(strstr(csvbuf, "\"Normal, \"\"Q\"\"\"") != NULL);
    CHECK(strstr(csvbuf, ",'1000") == NULL);
    CHECK(strstr(csvbuf, ",'25") == NULL);

    snprintf(out, sizeof(out), "%s/service.csv", root);
    rows = 0;
    err[0] = '\0';
    CHECK(history_export_run(&cfg, now - 3600, now, "service", NULL, out,
                             &rows, NULL, err, sizeof(err)) == 0);
    CHECK(rows == 2);
    CHECK(read_text_file_test(out, csvbuf, sizeof(csvbuf)) > 0);
    CHECK(strstr(csvbuf, ",'=svcpath,'@evil,") != NULL);
    CHECK(strstr(csvbuf, ",ok.service,") != NULL);
    remove_tree(root);
}

static void test_display_sanitization_outputs(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dir[1024], absdir[400], err[512];
    snprintf(dir, sizeof(dir), "%s/storage", root);
    abs_from_cwd(dir, absdir, sizeof(absdir));
    CHECK(storage_ensure_dirs(absdir, err, sizeof(err)) == STORAGE_OK);
    int64_t now = local_epoch(2026, 12, 22, 12, 0, 0);
    const char *evil = "/mnt/evil\x1b[31m\t\n\r\xe2\x80\xae";
    const char *evil_svc =
        "evil\x1b[31m\t\n\r\xe2\x80\xae.service";
    storage_mount_meta_t mm;
    memset(&mm, 0, sizeof(mm));
    storage_hash_hex(evil, mm.hash);
    snprintf(mm.key, sizeof(mm.key), "%s", evil);
    snprintf(mm.mount, sizeof(mm.mount), "%s", evil);
    snprintf(mm.device, sizeof(mm.device), "/dev/vda2");
    snprintf(mm.fstype, sizeof(mm.fstype), "ext4");
    CHECK(storage_meta_upsert_mounts(absdir, &mm, 1) == STORAGE_OK);
    storage_mount_record_t mr;
    memset(&mr, 0, sizeof(mr));
    mr.epoch = now - 10;
    mr.used_bytes = 100.0;
    mr.total_bytes = 200.0;
    mr.avail_bytes = 100.0;
    mr.use_pct = 50.0;
    CHECK(storage_append_mount(absdir, mm.hash, &mr) == STORAGE_OK);
    storage_service_meta_t sm;
    memset(&sm, 0, sizeof(sm));
    storage_hash_hex("system.slice/evil.service", sm.hash);
    snprintf(sm.path, sizeof(sm.path), "system.slice/evil.service");
    snprintf(sm.name, sizeof(sm.name), "%s", evil_svc);
    CHECK(storage_meta_upsert_services(absdir, &sm, 1) == STORAGE_OK);
    storage_service_record_t sr;
    memset(&sr, 0, sizeof(sr));
    sr.epoch = now - 10;
    sr.tasks = 1;
    sr.cpu_pct = 1.0;
    sr.memory_bytes = 1024.0;
    CHECK(storage_append_service(absdir, sm.hash, &sr) == STORAGE_OK);

    /* Raw identity preserved in meta storage. */
    storage_service_meta_t sm_out;
    memset(&sm_out, 0, sizeof(sm_out));
    CHECK(storage_meta_lookup_service(absdir, sm.hash, &sm_out) == 1);
    CHECK(strstr(sm_out.name, "\x1b") != NULL);
    CHECK(strstr(sm_out.name, "\xe2\x80\xae") != NULL);

    config_t cfg;
    config_set_defaults(&cfg);
    snprintf(cfg.language, sizeof(cfg.language), "en");
    snprintf(cfg.storage_dir, sizeof(cfg.storage_dir), "%s", absdir);
    cfg.raw_interval_seconds = 5;
    cfg.disk_usage_seconds = 5;
    char *text = NULL;
    report_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    CHECK(report_generate(&cfg, I18N_LANG_EN, now, 3600, &text, &meta) ==
          STORAGE_OK);
    CHECK(text != NULL);
    if (text) {
        CHECK(strstr(text, "\x1b") == NULL);
        CHECK(strstr(text, "\xe2\x80\xae") == NULL);
        CHECK(strchr(text, '\t') == NULL);
        CHECK(strchr(text, '\r') == NULL);
        CHECK(strstr(text, "/mnt/evil?[31m") != NULL);
        CHECK(strstr(text, "evil?[31m") != NULL);
        free(text);
    }

    /* Event log sanitizes controls/bidi before JSON escaping. */
    storage_event_extra_t ex;
    memset(&ex, 0, sizeof(ex));
    ex.has_reason = 1;
    ex.reason = "reason\x1b[31m\t\xe2\x80\xae";
    CHECK(storage_event_append(absdir, now, "test_evt", "warn",
                               "bad\x1b[31m\tline\xe2\x80\xae", &ex) ==
          STORAGE_OK);
    char evpath[1300], evbuf[4096];
    snprintf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
             absdir);
    CHECK(read_text_file_test(evpath, evbuf, sizeof(evbuf)) > 0);
    CHECK(strstr(evbuf, "\x1b") == NULL);
    CHECK(strstr(evbuf, "\xe2\x80\xae") == NULL);
    CHECK(strstr(evbuf, "\\u001b") == NULL);
    CHECK(strchr(evbuf, '\t') == NULL);
    CHECK(strstr(evbuf, "bad?[31m line?") != NULL);

    /* Feishu alert payload hostname and text payloads stay safe. */
    snprintf(cfg.feishu_webhook, sizeof(cfg.feishu_webhook), "%s",
             "https://example.invalid/hook?token=wsecret");
    cfg.feishu_secret[0] = '\0';
    feishu_alert_t alert;
    memset(&alert, 0, sizeof(alert));
    snprintf(alert.hostname, sizeof(alert.hostname), "%s",
             "node\x1b[31m\t\xe2\x80\xae");
    snprintf(alert.rule_name, sizeof(alert.rule_name), "%s", "cpu");
    alert.level = ALERT_LEVEL_WARN;
    alert.value = 90.0;
    alert.threshold = 80.0;
    alert.duration_seconds = 5.0;
    alert.timestamp = (double)now;
    char pbuf[8192];
    CHECK(feishu_build_payload(&alert, &cfg, pbuf, sizeof(pbuf)) ==
          MTRTOOL_OK);
    CHECK(json_is_valid(pbuf));
    CHECK(strstr(pbuf, "\x1b") == NULL);
    CHECK(strstr(pbuf, "\xe2\x80\xae") == NULL);
    CHECK(strstr(pbuf, "\\u001b") == NULL);
    CHECK(strstr(pbuf, "node?[31m") != NULL);
    char *text2 = NULL;
    CHECK(report_generate(&cfg, I18N_LANG_EN, now, 3600, &text2, &meta) ==
          STORAGE_OK);
    if (text2) {
        CHECK(feishu_build_text_payload(&cfg, text2, pbuf, sizeof(pbuf)) ==
              MTRTOOL_OK);
        CHECK(json_is_valid(pbuf));
        CHECK(strstr(pbuf, "\x1b") == NULL);
        CHECK(strstr(pbuf, "\xe2\x80\xae") == NULL);
        free(text2);
    }
    remove_tree(root);
}

static void test_storage_file_safety_checks(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dir[1024], absdir[400], err[512], date8[9];
    snprintf(dir, sizeof(dir), "%s/storage", root);
    abs_from_cwd(dir, absdir, sizeof(absdir));
    CHECK(storage_ensure_dirs(absdir, err, sizeof(err)) == STORAGE_OK);
    int64_t now = local_epoch(2026, 12, 22, 12, 0, 0);
    util_format_local_date(now, date8);

    storage_host_record_t hr = host_rec_default(now, 1.0, 1.0, 1.0);
    CHECK(storage_append_host(absdir, &hr) == STORAGE_OK);
    char hpath[1300], hlink[1300];
    snprintf(hpath, sizeof(hpath), "%s/history/host-%s.bin", absdir, date8);
    snprintf(hlink, sizeof(hlink), "%s/host_alias.bin", root);
    long hsize = file_size_test(hpath);
    CHECK(hsize > 0);
    CHECK(link(hpath, hlink) == 0);
    storage_host_record_t hr2 = host_rec_default(now + 5, 2.0, 2.0, 2.0);
    CHECK(storage_append_host(absdir, &hr2) != STORAGE_OK);
    CHECK(file_size_test(hpath) == hsize);
    CHECK(file_size_test(hlink) == hsize);
    CHECK(unlink(hlink) == 0);
    CHECK(storage_append_host(absdir, &hr2) == STORAGE_OK);
    CHECK(file_size_test(hpath) > hsize);
    hsize = file_size_test(hpath);
    CHECK(chmod(hpath, 0660) == 0);
    storage_host_record_t hr3 = host_rec_default(now + 10, 3.0, 3.0, 3.0);
    CHECK(storage_append_host(absdir, &hr3) != STORAGE_OK);
    CHECK(file_size_test(hpath) == hsize);
    CHECK(chmod(hpath, 0644) == 0);
    CHECK(storage_append_host(absdir, &hr3) == STORAGE_OK);
    CHECK(chmod(hpath, 0600) == 0);

    /* Events log hard link and group-writable mode are rejected unchanged. */
    CHECK(storage_event_append(absdir, now, "daemon_start", "info", "ok",
                               NULL) == STORAGE_OK);
    char evpath[1300], evlink[1300];
    snprintf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
             absdir);
    snprintf(evlink, sizeof(evlink), "%s/ev_alias.log", root);
    long evsize = file_size_test(evpath);
    CHECK(link(evpath, evlink) == 0);
    CHECK(storage_event_append(absdir, now + 1, "daemon_start", "info",
                               "blocked", NULL) != STORAGE_OK);
    CHECK(file_size_test(evpath) == evsize);
    CHECK(unlink(evlink) == 0);
    CHECK(chmod(evpath, 0660) == 0);
    CHECK(storage_event_append(absdir, now + 1, "daemon_start", "info",
                               "blocked", NULL) != STORAGE_OK);
    CHECK(file_size_test(evpath) == evsize);
    CHECK(chmod(evpath, 0600) == 0);
    CHECK(storage_event_append(absdir, now + 1, "daemon_start", "info",
                               "after", NULL) == STORAGE_OK);

    /* Meta/state hard links and loose modes are rejected without edits. */
    storage_mount_meta_t mm;
    memset(&mm, 0, sizeof(mm));
    snprintf(mm.hash, sizeof(mm.hash), "aaaaaaaaaaaaaaaa");
    snprintf(mm.key, sizeof(mm.key), "/p");
    snprintf(mm.mount, sizeof(mm.mount), "/p");
    snprintf(mm.device, sizeof(mm.device), "/dev/p");
    snprintf(mm.fstype, sizeof(mm.fstype), "ext4");
    CHECK(storage_meta_upsert_mounts(absdir, &mm, 1) == STORAGE_OK);
    char meta_path[1300], meta_link[1300];
    snprintf(meta_path, sizeof(meta_path), "%s/meta/mounts.tsv", absdir);
    snprintf(meta_link, sizeof(meta_link), "%s/meta_alias.tsv", root);
    CHECK(link(meta_path, meta_link) == 0);
    mm.key[0] = '\0';
    snprintf(mm.key, sizeof(mm.key), "/p2");
    CHECK(storage_meta_upsert_mounts(absdir, &mm, 1) != STORAGE_OK);
    CHECK(storage_meta_lookup_mount(absdir, "aaaaaaaaaaaaaaaa", NULL) != 1);
    CHECK(unlink(meta_link) == 0);
    CHECK(storage_meta_upsert_mounts(absdir, &mm, 1) == STORAGE_OK);

    storage_state_t st;
    storage_state_init(&st);
    snprintf(st.last_report_date, sizeof(st.last_report_date), "2026-12-22");
    CHECK(storage_state_save(absdir, &st) == STORAGE_OK);
    char state_path[1300], state_link[1300];
    snprintf(state_path, sizeof(state_path), "%s/state", absdir);
    snprintf(state_link, sizeof(state_link), "%s/state_alias", root);
    CHECK(link(state_path, state_link) == 0);
    storage_state_t loaded;
    CHECK(storage_state_load(absdir, &loaded) != STORAGE_OK);
    CHECK(unlink(state_link) == 0);
    CHECK(chmod(state_path, 0660) == 0);
    CHECK(storage_state_load(absdir, &loaded) != STORAGE_OK);
    CHECK(chmod(state_path, 0600) == 0);
    CHECK(storage_state_load(absdir, &loaded) == STORAGE_OK);
    CHECK(strcmp(loaded.last_report_date, "2026-12-22") == 0);

    /* report-state delivery proof hard link/loose mode is rejected. */
    char rsdir[1300], rspath[1400], rs_link[1400];
    snprintf(rsdir, sizeof(rsdir), "%s/report-state", absdir);
    CHECK(mkdir(rsdir, 0700) == 0 || errno == EEXIST);
    snprintf(rspath, sizeof(rspath), "%s/2026-12-22", rsdir);
    const char *reccontent =
        "version=1\ndate=2026-12-22\nstatus=delivered\nattempt=1\n"
        "started_ts=1700000000\nupdated_ts=1700000000\ntoken=1\n"
        "prev_attempt=0\nprev_started_ts=0\nprev_updated_ts=0\n";
    CHECK(write_text_file(rspath, reccontent) == 0);
    CHECK(chmod(rspath, 0600) == 0);
    config_t rcfg;
    config_set_defaults(&rcfg);
    snprintf(rcfg.language, sizeof(rcfg.language), "en");
    snprintf(rcfg.storage_dir, sizeof(rcfg.storage_dir), "%s", absdir);
    snprintf(rcfg.feishu_webhook, sizeof(rcfg.feishu_webhook), "%s",
             "https://example.invalid/hook?token=wsecret");
    rcfg.feishu_timeout_seconds = 1;
    int64_t rnow = local_epoch(2026, 12, 22, 12, 0, 0);
    storage_state_t rst;
    storage_state_init(&rst);
    report_attempt_result_t res;
    memset(&res, 0, sizeof(res));
    unlink(state_path);
    CHECK(report_attempt(&rcfg, I18N_LANG_EN, rnow, &rst, 0, &res) ==
          STORAGE_OK);
    CHECK(res.already_sent == 1);
    snprintf(rs_link, sizeof(rs_link), "%s/rs_alias", root);
    CHECK(link(rspath, rs_link) == 0);
    storage_state_init(&rst);
    memset(&res, 0, sizeof(res));
    unlink(state_path);
    CHECK(report_attempt(&rcfg, I18N_LANG_EN, rnow, &rst, 0, &res) ==
          STORAGE_OK);
    CHECK(res.state_corrupt == 1);
    CHECK(unlink(rs_link) == 0);
    CHECK(chmod(rspath, 0660) == 0);
    storage_state_init(&rst);
    memset(&res, 0, sizeof(res));
    unlink(state_path);
    CHECK(report_attempt(&rcfg, I18N_LANG_EN, rnow, &rst, 0, &res) ==
          STORAGE_OK);
    CHECK(res.state_corrupt == 1);
    CHECK(chmod(rspath, 0600) == 0);
    storage_state_init(&rst);
    memset(&res, 0, sizeof(res));
    unlink(state_path);
    CHECK(report_attempt(&rcfg, I18N_LANG_EN, rnow, &rst, 0, &res) ==
          STORAGE_OK);
    CHECK(res.already_sent == 1);
    remove_tree(root);
}

static void test_storage_bounded_lock_wait(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char dir[1024], absdir[400], err[512], date8[9];
    snprintf(dir, sizeof(dir), "%s/storage", root);
    abs_from_cwd(dir, absdir, sizeof(absdir));
    CHECK(storage_ensure_dirs(absdir, err, sizeof(err)) == STORAGE_OK);
    int64_t now = local_epoch(2026, 12, 22, 12, 0, 0);
    util_format_local_date(now, date8);

    /* History append skips the write after a bounded wait while another
       process/open description holds LOCK_EX; existing data is unchanged. */
    storage_host_record_t hr = host_rec_default(now, 1.0, 1.0, 1.0);
    CHECK(storage_append_host(absdir, &hr) == STORAGE_OK);
    char hpath[1300];
    snprintf(hpath, sizeof(hpath), "%s/history/host-%s.bin", absdir, date8);
    long hsize = file_size_test(hpath);
    int hfd = open(hpath, O_RDWR | O_CLOEXEC);
    CHECK(hfd >= 0);
    if (hfd < 0) {
        remove_tree(root);
        return;
    }
    CHECK(flock(hfd, LOCK_EX) == 0);
    storage_host_record_t hr2 = host_rec_default(now + 5, 2.0, 2.0, 2.0);
    double t0 = test_mono_s();
    int rc = storage_append_host(absdir, &hr2);
    double elapsed = test_mono_s() - t0;
    CHECK(rc == STORAGE_ERR_LOCKED);
    CHECK(elapsed >= 0.05 && elapsed < 1.5);
    CHECK(file_size_test(hpath) == hsize);
    CHECK(flock(hfd, LOCK_UN) == 0);
    close(hfd);
    CHECK(storage_append_host(absdir, &hr2) == STORAGE_OK);
    CHECK(file_size_test(hpath) > hsize);

    /* Event append uses the same bounded wait and preserves the log. */
    CHECK(storage_event_append(absdir, now, "daemon_start", "info", "ok",
                               NULL) == STORAGE_OK);
    char evpath[1300], ev_before[4096], ev_after[4096];
    snprintf(evpath, sizeof(evpath), "%s/events/events-20261222.log",
             absdir);
    CHECK(read_text_file_test(evpath, ev_before, sizeof(ev_before)) > 0);
    int evfd = open(evpath, O_RDWR | O_CLOEXEC);
    CHECK(evfd >= 0);
    if (evfd < 0) {
        remove_tree(root);
        return;
    }
    CHECK(flock(evfd, LOCK_EX) == 0);
    t0 = test_mono_s();
    rc = storage_event_append(absdir, now + 1, "daemon_start", "info",
                              "blocked", NULL);
    elapsed = test_mono_s() - t0;
    CHECK(rc == STORAGE_ERR_LOCKED);
    CHECK(elapsed >= 0.05 && elapsed < 1.5);
    CHECK(read_text_file_test(evpath, ev_after, sizeof(ev_after)) > 0);
    CHECK(strcmp(ev_before, ev_after) == 0);

    /* Signal interruption ends the wait immediately (no infinite EINTR retry). */
    struct sigaction old_sa;
    memset(&old_sa, 0, sizeof(old_sa));
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = test_alarm_handler;
    sigemptyset(&sa.sa_mask);
    CHECK(sigaction(SIGALRM, &sa, &old_sa) == 0);
    struct itimerval it;
    memset(&it, 0, sizeof(it));
    it.it_value.tv_usec = 30000;
    CHECK(setitimer(ITIMER_REAL, &it, NULL) == 0);
    t0 = test_mono_s();
    rc = storage_event_append(absdir, now + 2, "daemon_start", "info",
                              "interrupted", NULL);
    elapsed = test_mono_s() - t0;
    memset(&it, 0, sizeof(it));
    (void)setitimer(ITIMER_REAL, &it, NULL);
    (void)sigaction(SIGALRM, &old_sa, NULL);
    CHECK(rc == STORAGE_ERR_LOCKED);
    CHECK(elapsed < 0.5);
    CHECK(flock(evfd, LOCK_UN) == 0);
    close(evfd);
    CHECK(storage_event_append(absdir, now + 3, "daemon_start", "info",
                               "after", NULL) == STORAGE_OK);

    /* Daemon integration: holding the host history file lock must not freeze
       sampling/events or exceed the shutdown budget. */
    char cfgpath[1200], out[1200], errp[1200];
    snprintf(cfgpath, sizeof(cfgpath), "%s/daemon_lock.ini", root);
    snprintf(out, sizeof(out), "%s/daemon_lock.out", root);
    snprintf(errp, sizeof(errp), "%s/daemon_lock.err", root);
    char ddir[1024], absd[400];
    snprintf(ddir, sizeof(ddir), "%s/daemon_storage", root);
    abs_from_cwd(ddir, absd, sizeof(absd));
    CHECK(storage_ensure_dirs(absd, err, sizeof(err)) == STORAGE_OK);
    CHECK(write_role_config(cfgpath, "en", absd, 1, 1, "10:00", 0, 0,
                            "", "", 0, 0.1, 99.0, 1, 60) == 0);
    static const char *const env_names[] = {
        "MTRTOOL_TEST_NOW_EPOCH", "MTRTOOL_CGROUP_ROOT",
        "MTRTOOL_PROC_MOUNTS", "MTRTOOL_MOUNT_PROBE_HELPER",
        "MTRTOOL_DEV_ROOT", "MTRTOOL_SYS_DRM_ROOT",
        "MTRTOOL_NVIDIA_SMI_PATH", "MTRTOOL_PROC_DISKSTATS",
        "MTRTOOL_SYS_BLOCK_ROOT"
    };
    enum { LOCK_ENV_COUNT = 9 };
    saved_env_t saved[LOCK_ENV_COUNT];
    for (int i = 0; i < LOCK_ENV_COUNT; i++) {
        saved[i] = save_env_var(env_names[i]);
    }
    setenv("MTRTOOL_TEST_NOW_EPOCH", "1797912000", 1);
    setenv("MTRTOOL_CGROUP_ROOT", "tests/fixtures/no_such_cgroup", 1);
    setenv("MTRTOOL_PROC_MOUNTS", "tests/fixtures/mounts.txt", 1);
    setenv("MTRTOOL_MOUNT_PROBE_HELPER",
           "tests/fixtures/mount_probe_ok.sh", 1);
    setenv("MTRTOOL_DEV_ROOT", "tests/fixtures/no_such_dev", 1);
    setenv("MTRTOOL_SYS_DRM_ROOT", "tests/fixtures/no_such_drm", 1);
    unsetenv("MTRTOOL_NVIDIA_SMI_PATH");
    setenv("MTRTOOL_PROC_DISKSTATS", "tests/fixtures/diskstats_a.txt", 1);
    setenv("MTRTOOL_SYS_BLOCK_ROOT", "tests/fixtures/sys_block", 1);
    const char *argv[] = {MTRTOOL_TEST_BIN, "daemon", "--config", cfgpath,
                          NULL};
    pid_t dpid = spawn_capture_argv(argv, out, errp);
    CHECK(dpid > 0);
    if (dpid > 0) {
        CHECK(wait_file_contains(errp, "daemon started", 4000));
        char ddate[9];
        util_format_local_date(1797912000, ddate);
        char dhpath[1300], devpath[1300];
        snprintf(dhpath, sizeof(dhpath), "%s/history/host-%s.bin", absd,
                 ddate);
        snprintf(devpath, sizeof(devpath), "%s/events/events-%s.log", absd,
                 ddate);
        double dw = test_mono_s();
        while (!file_exists_test(dhpath) &&
               (test_mono_s() - dw) < 3000.0) {
            usleep(20000);
        }
        CHECK(file_exists_test(dhpath));
        int dfd = open(dhpath, O_RDWR | O_CLOEXEC);
        CHECK(dfd >= 0);
        struct stat dst;
        if (dfd >= 0) {
            CHECK(flock(dfd, LOCK_EX) == 0);
            CHECK(fstat(dfd, &dst) == 0);
        }
        long dsize = dfd >= 0 ? (long)dst.st_size : file_size_test(dhpath);
        CHECK(wait_file_contains(devpath, "\"type\":\"storage_error\"", 4000));
        usleep(300000);
        CHECK(pid_is_alive(dpid) == 1);
        CHECK(file_size_test(dhpath) == dsize);
        double tsig = test_mono_s();
        CHECK(kill(dpid, SIGTERM) == 0);
        int code = -1, sig = 0;
        CHECK(wait_child_exit(dpid, 3000, &code, &sig));
        CHECK(code == 0 && sig == 0);
        CHECK(test_mono_s() - tsig < 2.5);
        if (dfd >= 0) {
            CHECK(flock(dfd, LOCK_UN) == 0);
            close(dfd);
        }
    }
    for (int i = 0; i < LOCK_ENV_COUNT; i++) {
        restore_env_var(env_names[i], &saved[i]);
    }
    remove_tree(root);
}

static void test_collectors_input_limits(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char err[128];
    config_t cfg;
    config_set_defaults(&cfg);
    collectors_paths_t paths;
    metrics_snapshot_t snap;

    /* Mounts: an overlong line is skipped whole; the following valid line
       is still parsed and probed. */
    char mounts[1200];
    snprintf(mounts, sizeof(mounts), "%s/mounts_big.txt", root);
    FILE *fp = fopen(mounts, "wb");
    CHECK(fp != NULL);
    if (fp) {
        fputs("none ", fp);
        for (int i = 0; i < 40000; i++) fputc('a', fp);
        fputs(" ext4 rw 0 0\n", fp);
        fputs("/dev/vda2 /mnt/limit-ok ext4 rw 0 0\n", fp);
        fclose(fp);
    }
    set_missing_paths(&paths);
    set_ok_probe_helper(&paths);
    fmt_path_buf(paths.proc_mounts, sizeof(paths.proc_mounts), "%s", mounts);
    collectors_ctx_t *ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(wait_disk_usage_update(ctx, 100.0, &snap, err, sizeof(err)) ==
              1);
        CHECK(snap.disk_usage_count == 1);
        collectors_ctx_destroy(ctx);
    }

    /* /proc/diskstats: overlong line, overlong/invalid names are rejected;
       only the valid disk is tracked. */
    char dspath[1200];
    snprintf(dspath, sizeof(dspath), "%s/diskstats_bad.txt", root);
    fp = fopen(dspath, "wb");
    CHECK(fp != NULL);
    if (fp) {
        for (int i = 0; i < 40000; i++) fputc(' ', fp);
        fputs("\n", fp);
        fputs("   8       0 bad/name 1 0 10 1 0 0 0 0 0 2 2 0\n", fp);
        fputs("   8       0 verylongdeviceeeeeeeeeeeeeeeeeeeeeeeee "
              "1 0 10 1 0 0 0 0 0 2 2 0\n", fp);
        fputs("   8       1 vda 1 0 10 1 0 0 0 0 0 2 2 0\n", fp);
        fclose(fp);
    }
    set_missing_paths(&paths);
    fmt_path_buf(paths.proc_diskstats, sizeof(paths.proc_diskstats), "%s",
                 dspath);
    snprintf(paths.sys_block_root, sizeof(paths.sys_block_root),
             "tests/fixtures/sys_block");
    ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(snap.disk_io_count == 1);
        collectors_ctx_destroy(ctx);
    }

    /* /proc/net/dev: overlong line and overlong iface name are skipped. */
    char netpath[1200];
    snprintf(netpath, sizeof(netpath), "%s/netdev_bad.txt", root);
    fp = fopen(netpath, "wb");
    CHECK(fp != NULL);
    if (fp) {
        for (int i = 0; i < 40000; i++) fputc('n', fp);
        fputs("\n", fp);
        fputs("verylonginterfacenameeeeeeeeeeeeeeeeeeeee: 1 0 0 0 0 0 0 0 "
              "1000 0 0 0 0 0 0 0\n", fp);
        fputs("  eth0: 100 0 0 0 0 0 0 0 1000 0 0 0 0 0 0 0\n", fp);
        fclose(fp);
    }
    set_missing_paths(&paths);
    fmt_path_buf(paths.proc_net_dev, sizeof(paths.proc_net_dev), "%s",
                 netpath);
    ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(isnan(snap.net_public_tx_mbps));
        fp = fopen(netpath, "wb");
        CHECK(fp != NULL);
        if (fp) {
            for (int i = 0; i < 40000; i++) fputc('n', fp);
            fputs("\n", fp);
            fputs("verylonginterfacenameeeeeeeeeeeeeeeeeeeee: 1 0 0 0 0 0 0 0 "
                  "1000 0 0 0 0 0 0 0\n", fp);
            fputs("  eth0: 100 0 0 0 0 0 0 0 2000 0 0 0 0 0 0 0\n", fp);
            fclose(fp);
        }
        CHECK(test_collect_at(ctx, 101.0, &snap, err, sizeof(err)) == 0);
        CHECK(near(snap.net_public_tx_mbps, 0.008));
        collectors_ctx_destroy(ctx);
    }

    /* cgroup io.stat: an overlong line rejects the file as a whole, yielding
       unavailable rates instead of parsing a truncated prefix. */
    char cgroot[1024], rel_path[2048], io_path[2300];
    snprintf(cgroot, sizeof(cgroot), "%s/cg_limit", root);
    CHECK(mkdir(cgroot, 0755) == 0);
    write_cgroup_files(cgroot, "system.slice/big-io.service", "1\n",
                       "4096\n", "usage_usec 100000\n", NULL);
    snprintf(rel_path, sizeof(rel_path),
             "%s/system.slice/big-io.service", cgroot);
    snprintf(io_path, sizeof(io_path), "%s/io.stat", rel_path);
    fp = fopen(io_path, "wb");
    CHECK(fp != NULL);
    if (fp) {
        for (int i = 0; i < 20000; i++) fputc('a', fp);
        fputs("\n8:0 rbytes=10 wbytes=20\n", fp);
        fclose(fp);
    }
    set_missing_paths(&paths);
    fmt_path_buf(paths.cgroup_root, sizeof(paths.cgroup_root), "%s", cgroot);
    ctx = test_ctx_create(&cfg);
    CHECK(ctx != NULL);
    if (ctx) {
        collectors_ctx_set_paths(ctx, &paths);
        CHECK(test_collect_at(ctx, 100.0, &snap, err, sizeof(err)) == 0);
        CHECK(snap.service_count == 1);
        if (snap.service_count == 1) {
            CHECK(isnan(snap.services[0].input_bps));
            CHECK(isnan(snap.services[0].output_bps));
        }
        collectors_ctx_destroy(ctx);
    }
    remove_tree(root);
}

static void test_subprocess_parent_death_fd_hygiene(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char helper[1200], pidfile[1200];
    snprintf(helper, sizeof(helper), "%s/hang_holder.sh", root);
    snprintf(pidfile, sizeof(pidfile), "%s/holder.pid", root);
    char script[2048];
    snprintf(script, sizeof(script),
             "#!/bin/sh\nprintf '%%s\\n' \"$$\" > '%s'\nexec sleep 30\n",
             pidfile);
    write_exec_script(helper, script);

    /* Mount probe helper exits when its parent process is SIGKILLed. */
    {
        unlink(pidfile);
        pid_t child = fork();
        if (child == 0) {
            config_t c;
            config_set_defaults(&c);
            c.disk_usage_seconds = 5;
            collectors_paths_t p;
            set_missing_paths(&p);
            fixture_path_into("mounts.txt", p.proc_mounts,
                              sizeof(p.proc_mounts));
            fmt_path_buf(p.mount_probe_helper, sizeof(p.mount_probe_helper),
                         "%s", helper);
            collectors_ctx_t *cctx = test_ctx_create(&c);
            if (!cctx) _exit(2);
            collectors_ctx_set_paths(cctx, &p);
            metrics_snapshot_t cs;
            char cerr[128];
            (void)test_collect_at(cctx, 100.0, &cs, cerr, sizeof(cerr));
            for (;;) pause();
        }
        CHECK(child > 0);
        double w0 = test_mono_s();
        while (!file_exists_test(pidfile) &&
               (test_mono_s() - w0) < 3000.0) {
            usleep(10000);
        }
        CHECK(file_exists_test(pidfile));
        char pbuf[64] = {0};
        CHECK(read_text_file_test(pidfile, pbuf, sizeof(pbuf)) > 0);
        pid_t holder = (pid_t)strtol(pbuf, NULL, 10);
        CHECK(holder > 0 && pid_is_alive(holder) == 1);
        CHECK(kill(child, SIGKILL) == 0);
        int st = 0;
        CHECK(waitpid(child, &st, 0) == child);
        double w1 = test_mono_s();
        while (pid_is_alive(holder) && (test_mono_s() - w1) < 2500.0) {
            usleep(10000);
        }
        CHECK(pid_is_alive(holder) == 0);
    }

    /* NVIDIA probe helper exits when its parent process is SIGKILLed. */
    {
        char devroot[1200], smi[1200], smipid[1200], smiscript[2048];
        snprintf(devroot, sizeof(devroot), "%s/dev_nv", root);
        CHECK(mkdir(devroot, 0755) == 0);
        char nvnode[1300];
        snprintf(nvnode, sizeof(nvnode), "%s/nvidia0", devroot);
        CHECK(write_text_file(nvnode, "") == 0);
        snprintf(smi, sizeof(smi), "%s/fake_smi.sh", root);
        snprintf(smipid, sizeof(smipid), "%s/smi.pid", root);
        snprintf(smiscript, sizeof(smiscript),
                 "#!/bin/sh\nprintf '%%s\\n' \"$$\" > '%s'\nexec sleep 30\n",
                 smipid);
        write_exec_script(smi, smiscript);
        unlink(smipid);
        pid_t child = fork();
        if (child == 0) {
            config_t c;
            config_set_defaults(&c);
            collectors_paths_t p;
            set_missing_paths(&p);
            fmt_path_buf(p.dev_root, sizeof(p.dev_root), "%s", devroot);
            fmt_path_buf(p.nvidia_smi_path, sizeof(p.nvidia_smi_path), "%s",
                         smi);
            collectors_ctx_t *cctx = test_ctx_create(&c);
            if (!cctx) _exit(2);
            collectors_ctx_set_paths(cctx, &p);
            metrics_snapshot_t cs;
            char cerr[128];
            (void)test_collect_at(cctx, 100.0, &cs, cerr, sizeof(cerr));
            for (;;) pause();
        }
        CHECK(child > 0);
        double w0 = test_mono_s();
        while (!file_exists_test(smipid) &&
               (test_mono_s() - w0) < 3000.0) {
            usleep(10000);
        }
        CHECK(file_exists_test(smipid));
        char pbuf[64] = {0};
        CHECK(read_text_file_test(smipid, pbuf, sizeof(pbuf)) > 0);
        pid_t holder = (pid_t)strtol(pbuf, NULL, 10);
        CHECK(holder > 0 && pid_is_alive(holder) == 1);
        CHECK(kill(child, SIGKILL) == 0);
        int st = 0;
        CHECK(waitpid(child, &st, 0) == child);
        double w1 = test_mono_s();
        while (pid_is_alive(holder) && (test_mono_s() - w1) < 2500.0) {
            usleep(10000);
        }
        CHECK(pid_is_alive(holder) == 0);
    }

    /* curl child exits when its parent process is SIGKILLed, and inherited
       non-CLOEXEC parent fds are closed before exec while fd 3 payload stays. */
    {
        char curlpath[1200], curlpid[1200], curlscript[2048];
        snprintf(curlpath, sizeof(curlpath), "%s/hang_curl.sh", root);
        snprintf(curlpid, sizeof(curlpid), "%s/curl.pid", root);
        snprintf(curlscript, sizeof(curlscript),
                 "#!/bin/sh\nprintf '%%s\\n' \"$$\" > '%s'\nexec sleep 30\n",
                 curlpid);
        write_exec_script(curlpath, curlscript);
        unlink(curlpid);
        saved_env_t sv = save_env_var("MTRTOOL_CURL_PATH");
        setenv("MTRTOOL_CURL_PATH", curlpath, 1);
        pid_t child = fork();
        if (child == 0) {
            config_t c;
            config_set_defaults(&c);
            snprintf(c.language, sizeof(c.language), "en");
            snprintf(c.feishu_webhook, sizeof(c.feishu_webhook), "%s",
                     "https://example.invalid/hook/token");
            c.feishu_timeout_seconds = 10;
            feishu_alert_t a;
            memset(&a, 0, sizeof(a));
            snprintf(a.hostname, sizeof(a.hostname), "h");
            snprintf(a.rule_name, sizeof(a.rule_name), "cpu");
            a.level = ALERT_LEVEL_WARN;
            char e[128];
            (void)feishu_send_alert(&c, &a, e, sizeof(e));
            for (;;) pause();
        }
        CHECK(child > 0);
        double w0 = test_mono_s();
        while (!file_exists_test(curlpid) &&
               (test_mono_s() - w0) < 3000.0) {
            usleep(10000);
        }
        CHECK(file_exists_test(curlpid));
        char pbuf[64] = {0};
        CHECK(read_text_file_test(curlpid, pbuf, sizeof(pbuf)) > 0);
        pid_t holder = (pid_t)strtol(pbuf, NULL, 10);
        CHECK(holder > 0 && pid_is_alive(holder) == 1);
        CHECK(kill(child, SIGKILL) == 0);
        int st = 0;
        CHECK(waitpid(child, &st, 0) == child);
        double w1 = test_mono_s();
        while (pid_is_alive(holder) && (test_mono_s() - w1) < 2500.0) {
            usleep(10000);
        }
        CHECK(pid_is_alive(holder) == 0);
        restore_env_var("MTRTOOL_CURL_PATH", &sv);
    }

    /* FD hygiene for curl: a non-CLOEXEC sentinel fd in the parent must not
       reach the child, the payload fd 3 must remain readable, and repeated
       sends must not leak fds in the parent. */
    {
        char sentinel[1200], flagfile[1200], scriptpath[1200], log[1200];
        snprintf(sentinel, sizeof(sentinel), "%s/sentinel.dat", root);
        snprintf(flagfile, sizeof(flagfile), "%s/fd_check.log", root);
        snprintf(scriptpath, sizeof(scriptpath), "%s/fd_curl.sh", root);
        snprintf(log, sizeof(log), "%s/fd_curl.log", root);
        CHECK(write_text_file(sentinel, "SENTINEL") == 0);
        char sc[4096];
        snprintf(sc, sizeof(sc),
                 "#!/bin/sh\n"
                 "out='%s'\n"
                 "sent='%s'\n"
                 "cat >/dev/null\n"
                 "for f in /proc/self/fd/*; do\n"
                 "  t=$(readlink \"$f\" 2>/dev/null) || continue\n"
                 "  if [ \"$t\" = \"$sent\" ]; then echo LEAK >> \"$out\"; fi\n"
                 "done\n"
                 "b=$(cat /dev/fd/3 2>/dev/null)\n"
                 "case \"$b\" in *mtrtool*) echo BODYOK >> \"$out\";; esac\n"
                 "printf '{\"code\":0}\\n200'\n",
                 flagfile, sentinel);
        write_exec_script(scriptpath, sc);
        int sfd = open(sentinel, O_RDONLY);
        CHECK(sfd >= 0);
        if (sfd >= 0) {
            CHECK(dup2(sfd, 10) == 10);
            close(sfd);
            int fl = fcntl(10, F_GETFD, 0);
            if (fl >= 0) (void)fcntl(10, F_SETFD, fl & ~FD_CLOEXEC);
        }
        saved_env_t svcurl = save_env_var("MTRTOOL_CURL_PATH");
        saved_env_t svlog = save_env_var("FAKE_CURL_LOG");
        setenv("MTRTOOL_CURL_PATH", scriptpath, 1);
        unsetenv("FAKE_CURL_LOG");
        config_t c;
        config_set_defaults(&c);
        snprintf(c.language, sizeof(c.language), "en");
        snprintf(c.feishu_webhook, sizeof(c.feishu_webhook), "%s",
                 "https://example.invalid/hook/token");
        c.feishu_timeout_seconds = 2;
        int before = test_count_open_fds();
        char e[256];
        int saved_out = -1;
        CHECK(capture_stdout_begin(log, &saved_out) == 0);
        for (int i = 0; i < 3; i++) {
            e[0] = '\0';
            CHECK(feishu_send_test(&c, e, sizeof(e)) == MTRTOOL_OK);
        }
        capture_stdout_end(saved_out);
        int after = test_count_open_fds();
        CHECK(before > 0 && before == after);
        char flog[512];
        CHECK(read_text_file_test(flagfile, flog, sizeof(flog)) > 0);
        CHECK(strstr(flog, "LEAK") == NULL);
        CHECK(strstr(flog, "BODYOK") != NULL);
        unlink(sentinel);
        restore_env_var("MTRTOOL_CURL_PATH", &svcurl);
        restore_env_var("FAKE_CURL_LOG", &svlog);
        close(10);
    }

    /* Mount probe helper also has all fds >= 3 closed (sentinel invisible). */
    {
        char mpflag[1200], mpscript[4096];
        snprintf(mpflag, sizeof(mpflag), "%s/mp_fd.log", root);
        snprintf(mpscript, sizeof(mpscript), "%s/fd_helper.sh", root);
        char sentinel[1200];
        snprintf(sentinel, sizeof(sentinel), "%s/mp_sentinel", root);
        CHECK(write_text_file(sentinel, "S") == 0);
        char sc[4096];
        snprintf(sc, sizeof(sc),
                 "#!/bin/sh\n"
                 "out='%s'\n"
                 "sent='%s'\n"
                 "for f in /proc/self/fd/*; do\n"
                 "  t=$(readlink \"$f\" 2>/dev/null) || continue\n"
                 "  if [ \"$t\" = \"$sent\" ]; then echo LEAK >> \"$out\"; fi\n"
                 "done\n"
                 "echo CHECKED >> \"$out\"\n"
                 "printf 'OK 424242 1000000 600000 400000 4096\\n'\n",
                 mpflag, sentinel);
        write_exec_script(mpscript, sc);
        int sfd = open(sentinel, O_RDONLY);
        CHECK(sfd >= 0);
        if (sfd >= 0) {
            CHECK(dup2(sfd, 11) == 11);
            close(sfd);
            int fl = fcntl(11, F_GETFD, 0);
            if (fl >= 0) (void)fcntl(11, F_SETFD, fl & ~FD_CLOEXEC);
        }
        config_t c;
        config_set_defaults(&c);
        c.disk_usage_seconds = 5;
        collectors_paths_t p;
        set_missing_paths(&p);
        fixture_path_into("mounts.txt", p.proc_mounts, sizeof(p.proc_mounts));
        fmt_path_buf(p.mount_probe_helper, sizeof(p.mount_probe_helper), "%s",
                     mpscript);
        collectors_ctx_t *cctx = test_ctx_create(&c);
        CHECK(cctx != NULL);
        if (cctx) {
            collectors_ctx_set_paths(cctx, &p);
            metrics_snapshot_t cs;
            char cerr[128];
            CHECK(test_collect_at(cctx, 100.0, &cs, cerr, sizeof(cerr)) == 0);
            CHECK(wait_disk_usage_update(cctx, 100.0, &cs, cerr,
                                         sizeof(cerr)) == 1);
            collectors_ctx_destroy(cctx);
        }
        char flog[512];
        CHECK(read_text_file_test(mpflag, flog, sizeof(flog)) > 0);
        CHECK(strstr(flog, "LEAK") == NULL);
        close(11);
    }
    remove_tree(root);
}

static void test_diagnostics_redaction_fragments(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    saved_env_t svcurl = save_env_var("MTRTOOL_CURL_PATH");
    saved_env_t svlog = save_env_var("FAKE_CURL_LOG");
    unsetenv("FAKE_CURL_LOG");
    config_t cfg;
    config_set_defaults(&cfg);
    snprintf(cfg.language, sizeof(cfg.language), "en");
    const char *token = "tok_AbCdEf1234567890XYZ";
    snprintf(cfg.feishu_webhook, sizeof(cfg.feishu_webhook),
             "https://example.invalid/open-apis/bot/v2/hook/%s", token);
    snprintf(cfg.feishu_secret, sizeof(cfg.feishu_secret), "%s",
             "sec_TopSecret_987654321");
    cfg.feishu_timeout_seconds = 2;
    char err[1024];

    /* Truncated URL token prefix in curl stderr. */
    char script[1200], sc[2048];
    snprintf(script, sizeof(script), "%s/trunc_err.sh", root);
    snprintf(sc, sizeof(sc),
             "#!/bin/sh\n"
             "cat >/dev/null\n"
             "cat /dev/fd/3 >/dev/null 2>&1\n"
             "printf '%%s' 'curl: truncated "
             "https://example.invalid/open-apis/bot/v2/hook/tok_AbCdEf1234' "
             ">&2\n"
             "exit 7\n");
    write_exec_script(script, sc);
    setenv("MTRTOOL_CURL_PATH", script, 1);
    err[0] = '\0';
    CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "[redacted]") != NULL);
    CHECK(strstr(err, "tok_AbCdEf") == NULL);
    CHECK(strstr(err, "AbCdEf1234") == NULL);
    CHECK(strstr(err, token) == NULL);

    /* Percent-encoded token (and mixed raw/encoded) in stderr. */
    snprintf(script, sizeof(script), "%s/enc_err.sh", root);
    snprintf(sc, sizeof(sc),
             "#!/bin/sh\n"
             "cat >/dev/null\n"
             "cat /dev/fd/3 >/dev/null 2>&1\n"
             "printf '%%s' 'curl: enc "
             "https://example.invalid/open-apis/bot/v2/hook/"
             "%%74%%6f%%6b%%5F%%41%%62%%43%%64%%45%%66%%31%%32%%33%%34' >&2\n"
             "exit 7\n");
    write_exec_script(script, sc);
    setenv("MTRTOOL_CURL_PATH", script, 1);
    err[0] = '\0';
    CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "[redacted]") != NULL);
    CHECK(strstr(err, "%74%6f%6b%5F") == NULL);
    CHECK(strstr(err, "AbCdEf1234") == NULL);

    /* Standalone secret fragment (no URL) is redacted. */
    snprintf(script, sizeof(script), "%s/secret_frag.sh", root);
    snprintf(sc, sizeof(sc),
             "#!/bin/sh\n"
             "cat >/dev/null\n"
             "cat /dev/fd/3 >/dev/null 2>&1\n"
             "printf '%%s' 'curl: leaked TopSecret_987 fragment' >&2\n"
             "exit 7\n");
    write_exec_script(script, sc);
    setenv("MTRTOOL_CURL_PATH", script, 1);
    err[0] = '\0';
    CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "[redacted]") != NULL);
    CHECK(strstr(err, "TopSecret_987") == NULL);

    /* Response body echoing a truncated URL/token fragment is redacted too. */
    snprintf(script, sizeof(script), "%s/body_frag.sh", root);
    snprintf(sc, sizeof(sc),
             "#!/bin/sh\n"
             "cat >/dev/null\n"
             "cat /dev/fd/3 >/dev/null 2>&1\n"
             "printf '%%s' '{\"code\":9,\"msg\":\"bad "
             "https://example.invalid/open-apis/bot/v2/hook/tok_AbCdEf1234\"}'"
             "\n"
             "printf '\\n200'\n"
             "exit 0\n");
    write_exec_script(script, sc);
    setenv("MTRTOOL_CURL_PATH", script, 1);
    err[0] = '\0';
    CHECK(feishu_send_test(&cfg, err, sizeof(err)) < 0);
    CHECK(strstr(err, "[redacted]") != NULL);
    CHECK(strstr(err, "tok_AbCdEf") == NULL);
    CHECK(strstr(err, "AbCdEf1234") == NULL);
    restore_env_var("MTRTOOL_CURL_PATH", &svcurl);
    restore_env_var("FAKE_CURL_LOG", &svlog);
    remove_tree(root);
}

static void test_production_hooks_ignored(void) {
    char rootdir[1024], err[512];
    char *root = make_test_temp_dir(rootdir, sizeof(rootdir));
    CHECK(root != NULL);
    if (!root) return;
    const char *prodbin = "./mtrtool";
    CHECK(access(prodbin, X_OK) == 0);
    static const char *const env_names[] = {
        "MTRTOOL_TEST_NOW_EPOCH", "MTRTOOL_CURL_PATH",
        "MTRTOOL_CGROUP_ROOT", "MTRTOOL_PROC_MOUNTS",
        "MTRTOOL_MOUNT_PROBE_HELPER", "MTRTOOL_DEV_ROOT",
        "MTRTOOL_SYS_DRM_ROOT", "MTRTOOL_NVIDIA_SMI_PATH",
        "MTRTOOL_PROC_DISKSTATS", "MTRTOOL_SYS_BLOCK_ROOT",
        "no_proxy", "NO_PROXY", "MTRTOOL_FEISHU_WEBHOOK",
        "MTRTOOL_FEISHU_SECRET", "MTRTOOL_STORAGE_DIR"
    };
    enum { PROD_ENV_COUNT = 15 };
    saved_env_t saved[PROD_ENV_COUNT];
    for (int i = 0; i < PROD_ENV_COUNT; i++) {
        saved[i] = save_env_var(env_names[i]);
    }
    unsetenv("MTRTOOL_FEISHU_WEBHOOK");
    unsetenv("MTRTOOL_FEISHU_SECRET");
    unsetenv("MTRTOOL_STORAGE_DIR");

    /* MTRTOOL_TEST_NOW_EPOCH is honored by the test binary and ignored by
       the production binary. */
    char dir[1024], absdir[400], cfgpath[1200], out[1200], errp[1200];
    snprintf(dir, sizeof(dir), "%s/storage", root);
    abs_from_cwd(dir, absdir, sizeof(absdir));
    CHECK(storage_ensure_dirs(absdir, err, sizeof(err)) == STORAGE_OK);
    int64_t real_now = (int64_t)time(NULL);
    storage_host_record_t hr =
        host_rec_default(real_now - 10, 10.0, 1000.0, 25.0);
    CHECK(storage_append_host(absdir, &hr) == STORAGE_OK);
    snprintf(cfgpath, sizeof(cfgpath), "%s/report.ini", root);
    CHECK(write_role_config(cfgpath, "en", absdir, 1, 300, "10:00", 0, 0,
                            "", "", 0, 0.1, 99.0, 1, 60) == 0);
    snprintf(out, sizeof(out), "%s/now.out", root);
    snprintf(errp, sizeof(errp), "%s/now.err", root);
    setenv("MTRTOOL_TEST_NOW_EPOCH", "946684800", 1);
    const char *test_argv[] = {MTRTOOL_TEST_BIN, "report", "--config",
                               cfgpath, "--lang", "en", NULL};
    pid_t tp = spawn_capture_argv(test_argv, out, errp);
    CHECK(tp > 0);
    int code = -1, sig = 0;
    CHECK(wait_child_exit(tp, 4000, &code, &sig));
    CHECK(code == 1 && sig == 0);
    const char *prod_argv[] = {prodbin, "report", "--config", cfgpath,
                               "--lang", "en", NULL};
    pid_t pp = spawn_capture_argv(prod_argv, out, errp);
    CHECK(pp > 0);
    CHECK(wait_child_exit(pp, 4000, &code, &sig));
    CHECK(code == 0 && sig == 0);
    char outbuf[65536];
    CHECK(read_text_file_test(out, outbuf, sizeof(outbuf)) > 0);
    CHECK(strstr(outbuf, "2000-01-01") == NULL);
    char year[16];
    time_t rt = time(NULL);
    struct tm tmv;
    CHECK(localtime_r(&rt, &tmv) != NULL);
    snprintf(year, sizeof(year), "%04d-", tmv.tm_year + 1900);
    CHECK(strstr(outbuf, year) != NULL);

    /* MTRTOOL_CURL_PATH is ignored by production (fake marker not created). */
    char marker[1200], fakecurl[1200], sc[2048];
    snprintf(marker, sizeof(marker), "%s/fake_marker", root);
    snprintf(fakecurl, sizeof(fakecurl), "%s/fake_curl.sh", root);
    snprintf(sc, sizeof(sc),
             "#!/bin/sh\nprintf 'called\\n' > '%s'\n"
             "printf '{\"code\":0}\\n200'\n", marker);
    write_exec_script(fakecurl, sc);
    char fcfg[1200];
    snprintf(fcfg, sizeof(fcfg), "%s/feishu.ini", root);
    CHECK(write_feishu_config_file(fcfg, "en",
                                   "https://127.0.0.1:1/hook/token", "", 1) ==
          0);
    setenv("MTRTOOL_CURL_PATH", fakecurl, 1);
    setenv("no_proxy", "127.0.0.1", 1);
    setenv("NO_PROXY", "127.0.0.1", 1);
    const char *prod_feishu[] = {prodbin, "test-feishu", "--config", fcfg,
                                 "--lang", "en", NULL};
    unlink(marker);
    pp = spawn_capture_argv(prod_feishu, out, errp);
    CHECK(pp > 0);
    CHECK(wait_child_exit(pp, 5000, &code, &sig));
    CHECK(code != 0 && sig == 0);
    CHECK(file_exists_test(marker) == 0);

    /* Collector path overrides are ignored by production TUI. */
    char cgroot[1024], mountsfile[1200], helper[1200], dsfile[1200];
    snprintf(cgroot, sizeof(cgroot), "%s/prod_cgroup", root);
    CHECK(mkdir(cgroot, 0755) == 0);
    write_cgroup_files(cgroot, "system.slice/prod-hook-marker.service", "1\n",
                       "4096\n", "usage_usec 100000\n", NULL);
    snprintf(mountsfile, sizeof(mountsfile), "%s/prod_mounts.txt", root);
    CHECK(write_text_file(mountsfile,
                          "/dev/vda2 /mnt/prod-hook-marker ext4 rw 0 0\n") ==
          0);
    snprintf(helper, sizeof(helper), "%s/prod_probe.sh", root);
    write_exec_script(helper,
                      "#!/bin/sh\nprintf 'OK 1 1000 500 500 4096\\n'\n");
    snprintf(dsfile, sizeof(dsfile), "%s/prod_diskstats.txt", root);
    CHECK(write_text_file(dsfile,
        "   8       0 hookmarker0 1 0 10 1 0 0 0 0 0 2 2 0\n") == 0);
    char tcfg[1200], sdir[512], sdir_abs[700];
    snprintf(sdir, sizeof(sdir), "%s/nostorage", root);
    abs_from_cwd(sdir, sdir_abs, sizeof(sdir_abs));
    snprintf(tcfg, sizeof(tcfg), "%s/prod_tui.ini", root);
    CHECK(write_tui_config(tcfg, "en", sdir_abs, 0, "1h", 5, 1, 1) == 0);
    setenv("MTRTOOL_CGROUP_ROOT", cgroot, 1);
    setenv("MTRTOOL_PROC_MOUNTS", mountsfile, 1);
    setenv("MTRTOOL_MOUNT_PROBE_HELPER", helper, 1);
    setenv("MTRTOOL_DEV_ROOT", "tests/fixtures/no_such_dev", 1);
    setenv("MTRTOOL_SYS_DRM_ROOT", "tests/fixtures/no_such_drm", 1);
    unsetenv("MTRTOOL_NVIDIA_SMI_PATH");
    setenv("MTRTOOL_PROC_DISKSTATS", dsfile, 1);
    setenv("MTRTOOL_SYS_BLOCK_ROOT", "tests/fixtures/sys_block", 1);
    pty_session_t t;
    const char *prod_tui[] = {prodbin, "tui", "--config", tcfg, NULL};
    CHECK(pty_spawn(&t, prod_tui, "xterm-256color", 24, 100) == 0);
    CHECK(pty_wait_text(&t, "\xE2\x96\x88\xE2\x96\x88\xE2\x96\x88", 2500));
    CHECK(pty_wait_text(&t, "mtrtool 0.5.3", 1500));
    pty_send_str(&t, " ");
    CHECK(pty_wait_text(&t, "CPU Usage", 3000));
    pty_send_str(&t, "5");
    CHECK(pty_wait_text(&t, "Services", 1500));
    pty_drain(&t, 500);
    char screen[32768];
    pty_grid_text(&t, screen, sizeof(screen));
    CHECK(strstr(screen, "prod-hook-marker") == NULL);
    pty_send_str(&t, "3");
    CHECK(pty_wait_text(&t, "Disks", 1500));
    pty_drain(&t, 700);
    pty_grid_text(&t, screen, sizeof(screen));
    CHECK(strstr(screen, "prod-hook-marker") == NULL);
    pty_send_str(&t, "4");
    CHECK(pty_wait_text(&t, "Disk IO", 1500));
    pty_drain(&t, 700);
    pty_grid_text(&t, screen, sizeof(screen));
    CHECK(strstr(screen, "hookmarker0") == NULL);
    pty_send_str(&t, "q");
    CHECK(pty_finish(&t, 2500, &code, &sig));
    CHECK(code == 0 && sig == 0);
    pty_free(&t);
    for (int i = 0; i < PROD_ENV_COUNT; i++) {
        restore_env_var(env_names[i], &saved[i]);
    }
    remove_tree(root);
}

static void test_ui_hostile_names_pty(void) {
    char tmpdir[512];
    char *root = make_test_temp_dir(tmpdir, sizeof(tmpdir));
    CHECK(root != NULL);
    if (!root) return;
    char root_abs[512];
    abs_from_cwd(root, root_abs, sizeof(root_abs));
    static const char *const env_names[] = {
        "MTRTOOL_TEST_NOW_EPOCH", "MTRTOOL_CGROUP_ROOT",
        "MTRTOOL_PROC_MOUNTS", "MTRTOOL_MOUNT_PROBE_HELPER",
        "MTRTOOL_DEV_ROOT", "MTRTOOL_SYS_DRM_ROOT",
        "MTRTOOL_NVIDIA_SMI_PATH", "MTRTOOL_PROC_DISKSTATS",
        "MTRTOOL_SYS_BLOCK_ROOT"
    };
    enum { HOSTILE_ENV_COUNT = 9 };
    saved_env_t saved[HOSTILE_ENV_COUNT];
    for (int i = 0; i < HOSTILE_ENV_COUNT; i++) {
        saved[i] = save_env_var(env_names[i]);
    }
    char cgroot[1024], mountsfile[1200], cfg[1200], sdir[1024];
    snprintf(cgroot, sizeof(cgroot), "%s/cg_hostile", root_abs);
    CHECK(mkdir(cgroot, 0755) == 0);
    const char *evil_rel =
        "system.slice/evil\x1b]0;PWNED_TITLE\x07\t\n\xe2\x80\xae.service";
    write_cgroup_files(cgroot, evil_rel, "1\n", "4096\n",
                       "usage_usec 100000\n", "8:0 rbytes=10 wbytes=20\n");
    snprintf(mountsfile, sizeof(mountsfile), "%s/mounts_hostile.txt",
             root_abs);
    CHECK(write_text_file(mountsfile,
        "none /mnt/evil\\033]0;PWNED_TITLE\\007\\011\\012\\342\\200\\256 "
        "ext4 rw 0 0\n") == 0);
    snprintf(sdir, sizeof(sdir), "%s/nostorage", root_abs);
    snprintf(cfg, sizeof(cfg), "%s/hostile.ini", root_abs);
    CHECK(write_tui_config(cfg, "en", sdir, 0, "1h", 1, 1, 1) == 0);
    int64_t base = local_epoch(2026, 12, 22, 12, 0, 0);
    char base_s[32];
    snprintf(base_s, sizeof(base_s), "%lld", (long long)base);
    setenv("MTRTOOL_TEST_NOW_EPOCH", base_s, 1);
    setenv("MTRTOOL_CGROUP_ROOT", cgroot, 1);
    setenv("MTRTOOL_PROC_MOUNTS", mountsfile, 1);
    setenv("MTRTOOL_MOUNT_PROBE_HELPER",
           "tests/fixtures/mount_probe_ok.sh", 1);
    setenv("MTRTOOL_DEV_ROOT", "tests/fixtures/no_such_dev", 1);
    setenv("MTRTOOL_SYS_DRM_ROOT", "tests/fixtures/no_such_drm", 1);
    unsetenv("MTRTOOL_NVIDIA_SMI_PATH");
    setenv("MTRTOOL_PROC_DISKSTATS", "tests/fixtures/no_such_diskstats.txt",
           1);
    setenv("MTRTOOL_SYS_BLOCK_ROOT", "tests/fixtures/no_such_sysblock", 1);
    pty_session_t t;
    const char *argv[] = {MTRTOOL_TEST_BIN, "tui", "--config", cfg, NULL};
    CHECK(pty_spawn(&t, argv, "xterm-256color", 24, 100) == 0);
    CHECK(pty_wait_text(&t, "\xE2\x96\x88\xE2\x96\x88\xE2\x96\x88", 2500));
    CHECK(pty_wait_text(&t, "mtrtool 0.5.3", 1500));
    pty_send_str(&t, " ");
    CHECK(pty_wait_text(&t, "CPU Usage", 3000));
    pty_send_str(&t, "5");
    CHECK(pty_wait_text(&t, "Services", 1500));
    CHECK(pty_wait_text(&t, "evil", 3000));
    pty_drain(&t, 300);
    char screen[32768];
    pty_grid_text(&t, screen, sizeof(screen));
    CHECK(strstr(screen, "evil") != NULL);
    CHECK(t.raw != NULL &&
          strstr(t.raw, "\x1b]0;PWNED_TITLE") == NULL);
    CHECK(t.raw != NULL && strstr(t.raw, "\xe2\x80\xae") == NULL);
    pty_send_str(&t, "3");
    CHECK(pty_wait_text(&t, "Disks", 1500));
    CHECK(pty_wait_text(&t, "/mnt/evil", 3000));
    pty_drain(&t, 300);
    pty_grid_text(&t, screen, sizeof(screen));
    CHECK(strstr(screen, "/mnt/evil") != NULL);
    CHECK(t.raw != NULL &&
          strstr(t.raw, "\x1b]0;PWNED_TITLE") == NULL);
    CHECK(t.raw != NULL && strstr(t.raw, "\xe2\x80\xae") == NULL);
    pty_send_str(&t, "q");
    int code = -1, sig = 0;
    CHECK(pty_finish(&t, 2500, &code, &sig));
    CHECK(code == 0 && sig == 0);
    pty_free(&t);
    for (int i = 0; i < HOSTILE_ENV_COUNT; i++) {
        restore_env_var(env_names[i], &saved[i]);
    }
    remove_tree(root);
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--mount-probe-helper") == 0) {
        return collectors_mount_probe_helper_main(argc, argv);
    }
    (void)argc;
    (void)argv;
    /* Enable UTF-8 wcwidth behaviour for CJK width checks. */
    const char *loc = setlocale(LC_ALL, "C.UTF-8");
    if (!loc) loc = setlocale(LC_ALL, "C.utf8");
    if (!loc) loc = setlocale(LC_ALL, "");
    if (!loc) {
        fprintf(stderr, "WARNING: could not set a UTF-8 locale; width tests may fail\n");
    }

    printf("mtrtool unit tests\n");
    printf("locale: %s\n\n", loc ? loc : "(none)");
    g_test_only = getenv("MTRTOOL_TEST_ONLY");

    run_test("i18n", test_i18n);
    run_test("config_defaults", test_config_defaults);
    run_test("config_load_full", test_config_load_full);
    run_test("config_comments_quotes", test_config_comments_quotes);
    run_test("config_errors", test_config_errors);
    run_test("config_unknown_keys", test_config_unknown_keys);
    run_test("example_config_matches_defaults", test_example_config_matches_defaults);
    run_test("config_env_override", test_config_env_override);
    run_test("config_permission_warnings", test_config_permission_warnings);
    run_test("utf8_width", test_utf8_width);
    run_test("format_helpers", test_format_helpers);
    run_test("metrics_snapshot", test_metrics_snapshot);
    run_test("ring_buffer", test_ring_buffer);
    run_test("counter_delta", test_counter_delta);
    run_test("braille_canvas", test_braille_canvas);
    run_test("braille_chart", test_braille_chart);
    run_test("collectors_cpu", test_collectors_cpu);
    run_test("collectors_memory", test_collectors_memory);
    run_test("collectors_network", test_collectors_network);
    run_test("collectors_disk_io", test_collectors_disk_io);
    run_test("collectors_disk_io_overflow_sum",
             test_collectors_disk_io_overflow_sum);
    run_test("collectors_disk_read_clock", test_collectors_disk_read_clock);
    run_test("collectors_mount_probe_async", test_collectors_mount_probe_async);
    run_test("collectors_mount_probe_slots", test_collectors_mount_probe_slots);
    run_test("collectors_mount_helper_shorter_response",
             test_collectors_mount_helper_shorter_response);
    run_test("collectors_mount_identity_change",
             test_collectors_mount_identity_change);
    run_test("collectors_mount_aliases_dedup",
             test_collectors_mount_aliases_dedup);
    run_test("collectors_mount_pause_timestamp",
             test_collectors_mount_pause_timestamp);
    run_test("collectors_disk_usage", test_collectors_disk_usage);
    run_test("collectors_mount_filter", test_collectors_mount_filter);
    run_test("collectors_services", test_collectors_services);
    run_test("collectors_services_many", test_collectors_services_many);
    run_test("collectors_services_beyond_512",
             test_collectors_services_beyond_512);
    run_test("collectors_services_topk_union",
             test_collectors_services_topk_union);
    run_test("collectors_services_same_name_slices",
             test_collectors_services_same_name_slices);
    run_test("collectors_services_many_refresh",
             test_collectors_services_many_refresh);
    run_test("collectors_services_io_stat_large",
             test_collectors_services_io_stat_large);
    run_test("collectors_gpu_absent", test_collectors_gpu_absent);
    run_test("collectors_malformed", test_collectors_malformed);
    run_test("collectors_network_many", test_collectors_network_many);
    run_test("collectors_disk_multi", test_collectors_disk_multi);
    run_test("collectors_disk_many", test_collectors_disk_many);
    run_test("collectors_disk_usage_long_and_dedup",
             test_collectors_disk_usage_long_and_dedup);
    run_test("collectors_schedule", test_collectors_schedule);
    run_test("collectors_gpu_nvidia_fake", test_collectors_gpu_nvidia_fake);
    run_test("collectors_gpu_pause_async", test_collectors_gpu_pause_async);
    run_test("collectors_gpu_pause_timestamp",
             test_collectors_gpu_pause_timestamp);
    run_test("collectors_gpu_flood", test_collectors_gpu_flood);
    run_test("collectors_sample_wall_epoch",
             test_collectors_sample_wall_epoch);
    run_test("metrics_store_window_reset", test_metrics_store_window_reset);
    run_test("metrics_store_recycling", test_metrics_store_recycling);
    run_test("metrics_store_identity_and_group_masks",
             test_metrics_store_identity_and_group_masks);
    run_test("metrics_mount_per_update_timestamps",
             test_metrics_mount_per_update_timestamps);
    run_test("metrics_history_capacity", test_metrics_history_capacity);
    run_test("metrics_sort_services", test_metrics_sort_services);
    run_test("i18n_extra_keys", test_i18n_extra_keys);
    run_test("utf8_truncate_width", test_utf8_truncate_width);
    run_test("locale_helpers", test_locale_helpers);
    run_test("gpu_memory_format", test_gpu_memory_format);
    run_test("braille_chart_extras", test_braille_chart_extras);
    run_test("braille_chart_timed", test_braille_chart_timed);
    run_test("braille_chart_thresholds", test_braille_chart_thresholds);
    run_test("braille_chart_threshold_split",
             test_braille_chart_threshold_split);
    run_test("chart_reference_line_class",
             test_chart_reference_line_class);
    run_test("status_strings", test_status_strings);
    run_test("config_apply_env_overrides", test_config_apply_env_overrides);
    run_test("alerts_state_machine", test_alerts_state_machine);
    run_test("alerts_zero_timestamp_boundary",
             test_alerts_zero_timestamp_boundary);
    run_test("feishu_sign_and_payload", test_feishu_sign_and_payload);
    run_test("feishu_send_fake_curl", test_feishu_send_fake_curl);
    run_test("cli_help_version", test_cli_help_version);
    run_test("feishu_cli_integration", test_feishu_cli_integration);
    run_test("default_config_env_fallback",
             test_default_config_env_fallback);
    run_test("lang_override_runtime", test_lang_override_runtime);
    run_test("watch_integration", test_watch_integration);
    run_test("storage_codec", test_storage_codec);
    run_test("storage_files", test_storage_files);
    run_test("storage_cleanup", test_storage_cleanup);
    run_test("storage_symlink_safety", test_storage_symlink_safety);
    run_test("history_aggregation", test_history_aggregation);
    run_test("history_export", test_history_export);
    run_test("history_export_safety_locale",
             test_history_export_safety_locale);
    run_test("config_v04", test_config_v04);
    run_test("report_generation", test_report_generation);
    run_test("report_attempt_and_cli", test_report_attempt_and_cli);
    run_test("daemon_integration", test_daemon_integration);
    run_test("logo_and_ui_model", test_logo_and_ui_model);
    run_test("collectors_service_pid_and_refresh",
             test_collectors_service_pid_and_refresh);
    run_test("ui_history_data", test_ui_history_data);
    run_test("ui_pty", test_ui_pty);
    run_test("util_sanitize_display", test_util_sanitize_display);
    run_test("input_limits_and_config", test_input_limits_and_config);
    run_test("csv_formula_and_display", test_csv_formula_and_display);
    run_test("display_sanitization_outputs",
             test_display_sanitization_outputs);
    run_test("storage_file_safety_checks",
             test_storage_file_safety_checks);
    run_test("storage_bounded_lock_wait", test_storage_bounded_lock_wait);
    run_test("collectors_input_limits", test_collectors_input_limits);
    run_test("subprocess_parent_death_fd_hygiene",
             test_subprocess_parent_death_fd_hygiene);
    run_test("diagnostics_redaction_fragments",
             test_diagnostics_redaction_fragments);
    run_test("production_hooks_ignored", test_production_hooks_ignored);
    run_test("ui_hostile_names_pty", test_ui_hostile_names_pty);

    printf("\n------------------------------------------------------------\n");
    printf("Total: %d tests, %d checks, %d failures\n", g_tests, g_checks, g_failures);
    printf("RESULT: %s\n", g_failures == 0 ? "PASS" : "FAIL");
    return g_failures == 0 ? 0 : 1;
}
