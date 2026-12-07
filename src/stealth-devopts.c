/*
 * stealth-devopts — Zero-polling native ARM64 daemon for KernelSU / APatch / Magisk
 *
 * Hides Developer options and ADB settings while selected apps launch or run,
 * then restores original values. Zero hooks, zero injection, 0% idle CPU.
 *
 * Event sources (multiplexed in epoll_wait with infinite timeout when idle):
 *   1. Linux NETLINK_CONNECTOR (CN_IDX_PROC / PROC_EVENT_COMM) — sub-ms cold launch
 *   2. Linux inotify on /data/user/0/<pkg>/{,shared_prefs,cache,files} — warm resume
 *   3. Optional logcat -b events pipe — auto-disabled if logcat is stubbed/unavailable
 *   4. Linux inotify on /data/adb/stealth_devopts/ — instant config/packages/cmd hot-reload
 *   5. Linux signalfd (SIGTERM/SIGINT/SIGHUP) — clean restore on exit & signal reload
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/cn_proc.h>
#include <linux/connector.h>
#include <linux/netlink.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DATA_DIR    "/data/adb/stealth_devopts"
#define PKGS_FILE   DATA_DIR "/packages.txt"
#define CONF_FILE   DATA_DIR "/config.sh"
#define STATE_FILE  DATA_DIR "/original.state"
#define STATUS_FILE DATA_DIR "/status"
#define LOG_FILE    DATA_DIR "/log.txt"
#define PID_FILE    DATA_DIR "/daemon.pid"
#define CMD_FILE    DATA_DIR "/cmd"

#define MAX_PKGS      256
#define MAX_KEYS      16
#define MAX_WATCHES   1024
#define MAX_LOG_BYTES 200000

typedef struct {
    char ns[32];
    char key[96];
} SettingKey;

typedef struct {
    int wd;
    int pkg_idx;
} AppWatch;

/* ---- Global state ---- */
static char g_pkgs[MAX_PKGS][160];
static time_t g_pkg_last_inotify[MAX_PKGS];
static int g_pkg_count = 0;

static SettingKey g_keys[MAX_KEYS];
static int g_key_count = 0;

static int g_poll_sec = 2;
static int g_restore_delay = 3;
static int g_launch_grace = 10;
static int g_hold_while_running = 0;
static int g_keep_adb_on = 0;
static int g_verify_writes = 0;
static int g_sdk = 0;

static int g_spoofed = 0;
static time_t g_last_hit = 0;
static time_t g_grace_until = 0;

static int g_epoll_fd = -1;
static int g_sig_fd = -1;
static int g_nl_fd = -1;
static int g_cfg_inotify_fd = -1;
static int g_app_inotify_fd = -1;
static int g_logcat_fd = -1;
static pid_t g_logcat_pid = -1;

static AppWatch g_app_watches[MAX_WATCHES];
static int g_app_watch_count = 0;

/* ---- Time & logging ---- */
static time_t mono_sec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) return ts.tv_sec;
    return time(NULL);
}

static void rotate_log_if_needed(void) {
    struct stat st;
    if (stat(LOG_FILE, &st) != 0 || st.st_size <= MAX_LOG_BYTES) return;
    FILE *fp = fopen(LOG_FILE, "r");
    if (!fp) return;
    long offset = st.st_size - 32768;
    if (offset < 0) offset = 0;
    fseek(fp, offset, SEEK_SET);
    int c;
    if (offset > 0) {
        while ((c = fgetc(fp)) != EOF && c != '\n') {}
    }
    char tmp_path[256];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", LOG_FILE);
    FILE *out = fopen(tmp_path, "w");
    if (out) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
            fwrite(buf, 1, n, out);
        }
        fclose(out);
        rename(tmp_path, LOG_FILE);
    }
    fclose(fp);
}

static void log_msg(const char *fmt, ...) {
    rotate_log_if_needed();
    FILE *fp = fopen(LOG_FILE, "a");
    if (!fp) return;
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char tbuf[32];
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tm_now);
    fprintf(fp, "%s ", tbuf);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(fp, fmt, ap);
    va_end(ap);
    fputc('\n', fp);
    fclose(fp);
}

/* ---- Subprocess helpers ---- */
static int run_cmd_capture(const char *cmd, char *out, size_t out_sz) {
    if (out && out_sz > 0) out[0] = '\0';
    FILE *fp = popen(cmd, "r");
    if (!fp) return -1;
    if (out && out_sz > 0) {
        size_t total = 0;
        while (total + 1 < out_sz) {
            size_t n = fread(out + total, 1, out_sz - 1 - total, fp);
            if (n == 0) break;
            total += n;
        }
        out[total] = '\0';
        while (total > 0 && (out[total - 1] == '\n' || out[total - 1] == '\r' || out[total - 1] == ' ')) {
            out[--total] = '\0';
        }
    }
    int status = pclose(fp);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

static int exec_quiet(char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        execv(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static void read_sdk(void) {
    char buf[32];
    if (run_cmd_capture("/system/bin/getprop ro.build.version.sdk 2>/dev/null", buf, sizeof(buf)) == 0) {
        g_sdk = atoi(buf);
    }
}

/* ---- Settings get/put/del ---- */
static void sget(const char *ns, const char *key, char *val, size_t val_sz) {
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "/system/bin/cmd settings get %s %s 2>/dev/null </dev/null", ns, key);
    if (run_cmd_capture(cmd, val, val_sz) == 0 && val[0] != '\0') return;

    snprintf(cmd, sizeof(cmd), "/system/bin/settings get %s %s 2>/dev/null </dev/null", ns, key);
    if (run_cmd_capture(cmd, val, val_sz) == 0 && val[0] != '\0') return;

    snprintf(val, val_sz, "null");
}

static int sput_single(const char *ns, const char *key, const char *val) {
    char *argv_cmd[] = { "/system/bin/cmd", "settings", "put", (char *)ns, (char *)key, (char *)val, NULL };
    if (!g_verify_writes) {
        if (exec_quiet(argv_cmd) == 0) return 0;
    }

    char cur[64];
    sget(ns, key, cur, sizeof(cur));
    if (strcmp(cur, val) == 0) return 0;

    if (exec_quiet(argv_cmd) == 0) {
        sget(ns, key, cur, sizeof(cur));
        if (strcmp(cur, val) == 0) return 0;
    }

    char *argv_set[] = { "/system/bin/settings", "put", (char *)ns, (char *)key, (char *)val, NULL };
    if (exec_quiet(argv_set) == 0) {
        sget(ns, key, cur, sizeof(cur));
        if (strcmp(cur, val) == 0) return 0;
    }

    char uri[128], bind_val[128], where[128];
    snprintf(uri, sizeof(uri), "content://settings/%s", ns);
    snprintf(bind_val, sizeof(bind_val), "value:s:%s", val);
    snprintf(where, sizeof(where), "name='%s'", key);
    char *argv_upd[] = { "/system/bin/content", "update", "--uri", uri, "--bind", bind_val, "--where", where, NULL };
    exec_quiet(argv_upd);
    sget(ns, key, cur, sizeof(cur));
    if (strcmp(cur, val) == 0) return 0;

    log_msg("WARN: could not set %s:%s=%s", ns, key, val);
    return -1;
}

static int sdel_single(const char *ns, const char *key) {
    char *argv_cmd[] = { "/system/bin/cmd", "settings", "delete", (char *)ns, (char *)key, NULL };
    if (exec_quiet(argv_cmd) == 0) return 0;
    char *argv_set[] = { "/system/bin/settings", "delete", (char *)ns, (char *)key, NULL };
    return exec_quiet(argv_set);
}

/* ---- Status snapshot ---- */
static void write_status(void) {
    char watchers[96] = "";
    if (g_nl_fd >= 0) strcat(watchers, "netlink");
    if (g_app_watch_count > 0) {
        if (watchers[0]) strcat(watchers, "+");
        strcat(watchers, "inotify");
    }
    if (g_logcat_fd >= 0) {
        if (watchers[0]) strcat(watchers, "+");
        strcat(watchers, "logcat");
    }
    if (!watchers[0]) strcpy(watchers, g_pkg_count == 0 ? "idle" : "none");

    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", STATUS_FILE);
    FILE *fp = fopen(tmp, "w");
    if (!fp) return;

    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char tbuf[32];
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tm_now);

    fprintf(fp, "SPOOFED=%d\n", g_spoofed);
    fprintf(fp, "SDK=%d\n", g_sdk);
    fprintf(fp, "PKG_COUNT=%d\n", g_pkg_count);
    fprintf(fp, "WATCHERS=%s\n", watchers);
    fprintf(fp, "APP_WATCHES=%d\n", g_app_watch_count);
    fprintf(fp, "KEEP_ADB_ON=%d\n", g_keep_adb_on);
    fprintf(fp, "KEYS=");
    for (int i = 0; i < g_key_count; i++) {
        fprintf(fp, "%s%s:%s", i ? " " : "", g_keys[i].ns, g_keys[i].key);
    }
    fprintf(fp, "\nUPDATED=%s\n", tbuf);
    fclose(fp);
    rename(tmp, STATUS_FILE);
}

/* ---- Spoof & restore ---- */
static void spoof_now(const char *reason) {
    if (g_spoofed || g_key_count == 0) return;

    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", STATE_FILE);
    FILE *fp = fopen(tmp, "w");
    if (!fp) {
        log_msg("ERROR: cannot write %s", tmp);
        return;
    }

    char summary[512] = "";
    for (int i = 0; i < g_key_count; i++) {
        char val[64];
        sget(g_keys[i].ns, g_keys[i].key, val, sizeof(val));
        fprintf(fp, "%s:%s=%s\n", g_keys[i].ns, g_keys[i].key, val);
        char item[160];
        snprintf(item, sizeof(item), "%s%s:%s=%s", i ? " " : "", g_keys[i].ns, g_keys[i].key, val);
        strncat(summary, item, sizeof(summary) - strlen(summary) - 1);
    }
    fclose(fp);
    rename(tmp, STATE_FILE);

    /* Parallel writes to beat app-launch race */
    pid_t pids[MAX_KEYS];
    int n_pids = 0;
    for (int i = 0; i < g_key_count; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            _exit(sput_single(g_keys[i].ns, g_keys[i].key, "0") == 0 ? 0 : 1);
        } else if (pid > 0) {
            pids[n_pids++] = pid;
        }
    }
    for (int i = 0; i < n_pids; i++) {
        int st = 0;
        while (waitpid(pids[i], &st, 0) < 0 && errno == EINTR) {}
    }

    g_spoofed = 1;
    write_status();
    log_msg("spoofed [%s] (%s)", reason ? reason : "event", summary);
}

static void restore_now(void) {
    FILE *fp = fopen(STATE_FILE, "r");
    if (!fp) {
        if (g_spoofed) {
            g_spoofed = 0;
            write_status();
        }
        return;
    }
    int fail = 0;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0) continue;
        char *colon = strchr(line, ':');
        char *eq = colon ? strchr(colon + 1, '=') : NULL;
        if (!colon || !eq) continue;
        *colon = '\0';
        *eq = '\0';
        const char *ns = line;
        const char *key = colon + 1;
        const char *val = eq + 1;
        if (strcmp(val, "null") == 0) {
            if (sdel_single(ns, key) != 0) fail = 1;
        } else {
            if (sput_single(ns, key, val) != 0) fail = 1;
        }
    }
    fclose(fp);
    if (!fail) {
        unlink(STATE_FILE);
        g_spoofed = 0;
        write_status();
        log_msg("restored");
    } else {
        log_msg("restore incomplete, will retry");
    }
}

/* ---- Config & packages loading ---- */
static void add_keys_from_str(const char *str) {
    g_key_count = 0;
    char copy[512];
    strncpy(copy, str, sizeof(copy) - 1);
    copy[sizeof(copy) - 1] = '\0';

    char *saveptr = NULL;
    for (char *tok = strtok_r(copy, " \t", &saveptr); tok && g_key_count < MAX_KEYS; tok = strtok_r(NULL, " \t", &saveptr)) {
        char *colon = strchr(tok, ':');
        if (!colon) continue;
        *colon = '\0';
        const char *ns = tok;
        const char *k = colon + 1;
        if (!ns[0] || !k[0]) continue;
        if (g_keep_adb_on && (strcmp(k, "adb_enabled") == 0 || strcmp(k, "adb_wifi_enabled") == 0)) {
            continue;
        }
        strncpy(g_keys[g_key_count].ns, ns, sizeof(g_keys[0].ns) - 1);
        strncpy(g_keys[g_key_count].key, k, sizeof(g_keys[0].key) - 1);
        g_key_count++;
    }
}

static void load_config(void) {
    g_poll_sec = 2;
    g_restore_delay = 3;
    g_launch_grace = 10;
    g_hold_while_running = 0;
    g_keep_adb_on = 0;
    g_verify_writes = 0;
    char keys_str[512] = "";

    FILE *fp = fopen(CONF_FILE, "r");
    if (fp) {
        char line[512];
        while (fgets(line, sizeof(line), fp)) {
            char *p = line;
            while (*p && isspace((unsigned char)*p)) p++;
            if (*p == '\0' || *p == '#') continue;
            char *eq = strchr(p, '=');
            if (!eq) continue;
            *eq = '\0';
            char *k = p;
            char *v = eq + 1;
            /* trim key */
            char *ke = eq - 1;
            while (ke >= k && isspace((unsigned char)*ke)) *ke-- = '\0';
            /* trim value & inline comment (outside quotes) */
            while (*v && isspace((unsigned char)*v)) v++;
            size_t vlen = strlen(v);
            while (vlen > 0 && isspace((unsigned char)v[vlen - 1])) v[--vlen] = '\0';
            if (vlen >= 2 && ((v[0] == '"' && v[vlen - 1] == '"') || (v[0] == '\'' && v[vlen - 1] == '\''))) {
                v[vlen - 1] = '\0';
                v++;
            } else {
                char *hash = strchr(v, '#');
                if (hash) {
                    *hash = '\0';
                    vlen = strlen(v);
                    while (vlen > 0 && isspace((unsigned char)v[vlen - 1])) v[--vlen] = '\0';
                }
            }

            if (strcmp(k, "POLL") == 0) {
                int x = atoi(v);
                if (x >= 1 && x <= 60) g_poll_sec = x;
            } else if (strcmp(k, "RESTORE_DELAY") == 0) {
                int x = atoi(v);
                if (x >= 0 && x <= 120) g_restore_delay = x;
            } else if (strcmp(k, "LAUNCH_GRACE") == 0) {
                int x = atoi(v);
                if (x >= 0 && x <= 120) g_launch_grace = x;
            } else if (strcmp(k, "HOLD_WHILE_RUNNING") == 0) {
                g_hold_while_running = (atoi(v) == 1);
            } else if (strcmp(k, "KEEP_ADB_ON") == 0) {
                g_keep_adb_on = (atoi(v) == 1);
            } else if (strcmp(k, "VERIFY_WRITES") == 0) {
                g_verify_writes = (atoi(v) == 1);
            } else if (strcmp(k, "KEYS") == 0) {
                strncpy(keys_str, v, sizeof(keys_str) - 1);
            }
        }
        fclose(fp);
    }

    if (!keys_str[0]) {
        strcpy(keys_str, "global:development_settings_enabled global:adb_enabled global:adb_wifi_enabled");
    }
    add_keys_from_str(keys_str);
}

static void load_pkgs(void) {
    g_pkg_count = 0;
    FILE *fp = fopen(PKGS_FILE, "r");
    if (!fp) return;
    char line[256];
    while (fgets(line, sizeof(line), fp) && g_pkg_count < MAX_PKGS) {
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        size_t len = strlen(p);
        while (len > 0 && isspace((unsigned char)p[len - 1])) p[--len] = '\0';
        if (len == 0 || len >= sizeof(g_pkgs[0])) continue;
        strncpy(g_pkgs[g_pkg_count], p, sizeof(g_pkgs[0]) - 1);
        g_pkgs[g_pkg_count][sizeof(g_pkgs[0]) - 1] = '\0';
        g_pkg_last_inotify[g_pkg_count] = 0;
        g_pkg_count++;
    }
    fclose(fp);
}

static int find_pkg_exact(const char *name) {
    if (!name || !name[0]) return -1;
    for (int i = 0; i < g_pkg_count; i++) {
        if (strcmp(g_pkgs[i], name) == 0) return i;
    }
    return -1;
}

/* ---- Top-app & running check (only called while active or verifying inotify) ---- */
static bool top_pkg_is_listed(char *matched_out, size_t matched_sz) {
    if (matched_out && matched_sz > 0) matched_out[0] = '\0';
    if (g_pkg_count == 0) return false;

    char pkg[160] = "";
    const char *cmds[] = {
        "/system/bin/dumpsys window displays 2>/dev/null | grep -E 'mCurrentFocus=|mFocusedApp=' | sed -n 's/.* \\([A-Za-z][A-Za-z0-9_.]*\\)\\/.*/\\1/p' | head -n1",
        "/system/bin/dumpsys activity activities 2>/dev/null | grep -E 'topResumedActivity=|ResumedActivity[:=]' | sed -n 's/.* \\([A-Za-z][A-Za-z0-9_.]*\\)\\/.*/\\1/p' | head -n1",
    };
    for (size_t i = 0; i < 2; i++) {
        if (run_cmd_capture(cmds[i], pkg, sizeof(pkg)) == 0 && pkg[0] != '\0') break;
    }
    if (find_pkg_exact(pkg) >= 0) {
        if (matched_out && matched_sz > 0) strncpy(matched_out, pkg, matched_sz - 1);
        return true;
    }
    return false;
}

static bool any_listed_running(void) {
    if (g_pkg_count == 0) return false;
    DIR *dir = opendir("/proc");
    if (!dir) return false;
    struct dirent *de;
    bool found = false;
    while ((de = readdir(dir)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        char path[64], cmdline[256];
        snprintf(path, sizeof(path), "/proc/%s/cmdline", de->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        ssize_t n = read(fd, cmdline, sizeof(cmdline) - 1);
        close(fd);
        if (n <= 0) continue;
        cmdline[n] = '\0';
        if (find_pkg_exact(cmdline) >= 0) {
            found = true;
            break;
        }
    }
    closedir(dir);
    return found;
}

/* ---- App data inotify watches ---- */
static void rebuild_app_watches(void) {
    if (g_app_inotify_fd >= 0) {
        epoll_ctl(g_epoll_fd, EPOLL_CTL_DEL, g_app_inotify_fd, NULL);
        close(g_app_inotify_fd);
        g_app_inotify_fd = -1;
    }
    g_app_watch_count = 0;
    if (g_pkg_count == 0) return;

    g_app_inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (g_app_inotify_fd < 0) return;

    const char *subdirs[] = { "", "/shared_prefs", "/cache", "/files" };
    uint32_t mask = IN_OPEN | IN_MODIFY | IN_ATTRIB | IN_CREATE;

    for (int i = 0; i < g_pkg_count && g_app_watch_count < MAX_WATCHES; i++) {
        for (size_t s = 0; s < 4 && g_app_watch_count < MAX_WATCHES; s++) {
            char path[256];
            snprintf(path, sizeof(path), "/data/user/0/%s%s", g_pkgs[i], subdirs[s]);
            int wd = inotify_add_watch(g_app_inotify_fd, path, mask);
            if (wd >= 0) {
                g_app_watches[g_app_watch_count].wd = wd;
                g_app_watches[g_app_watch_count].pkg_idx = i;
                g_app_watch_count++;
            }
        }
    }

    if (g_app_watch_count > 0) {
        struct epoll_event ev = { .events = EPOLLIN, .data.fd = g_app_inotify_fd };
        epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, g_app_inotify_fd, &ev);
    } else {
        close(g_app_inotify_fd);
        g_app_inotify_fd = -1;
    }
}

/* ---- Netlink CN_IDX_PROC setup ---- */
static int setup_netlink_proc(void) {
    int fd = socket(PF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_CONNECTOR);
    if (fd < 0) return -1;

    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    sa.nl_groups = CN_IDX_PROC;
    sa.nl_pid = (uint32_t)getpid();
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }

    size_t msg_len = NLMSG_SPACE(sizeof(struct cn_msg) + sizeof(enum proc_cn_mcast_op));
    unsigned char buf[128] __attribute__((aligned(NLMSG_ALIGNTO)));
    memset(buf, 0, sizeof(buf));
    struct nlmsghdr *nl_hdr = (struct nlmsghdr *)buf;
    struct cn_msg *cn = (struct cn_msg *)NLMSG_DATA(nl_hdr);
    enum proc_cn_mcast_op *mcast = (enum proc_cn_mcast_op *)cn->data;

    nl_hdr->nlmsg_len = (uint32_t)msg_len;
    nl_hdr->nlmsg_pid = (uint32_t)getpid();
    nl_hdr->nlmsg_type = NLMSG_DONE;
    cn->id.idx = CN_IDX_PROC;
    cn->id.val = CN_VAL_PROC;
    cn->len = sizeof(enum proc_cn_mcast_op);
    *mcast = PROC_CN_MCAST_LISTEN;

    if (send(fd, buf, msg_len, 0) < 0) {
        close(fd);
        return -1;
    }

    struct epoll_event ev = { .events = EPOLLIN, .data.fd = fd };
    epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, fd, &ev);
    return fd;
}

static bool comm_might_match_pkg(const char *comm) {
    size_t clen = strlen(comm);
    if (clen < 3) return false;
    for (int i = 0; i < g_pkg_count; i++) {
        const char *pkg = g_pkgs[i];
        size_t plen = strlen(pkg);
        /* Match prefix (first 15 chars) or suffix (last 15 chars, used by Android setArgV0) */
        if (strncmp(pkg, comm, clen) == 0) return true;
        if (plen >= clen && strcmp(pkg + plen - clen, comm) == 0) return true;
    }
    return false;
}

static char g_backlight_path[256] = "";
static bool g_backlight_probed = false;

static void find_backlight_path(void) {
    if (g_backlight_probed) return;
    g_backlight_probed = true;
    DIR *dir = opendir("/sys/class/backlight");
    if (!dir) return;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char candidate[256];
        snprintf(candidate, sizeof(candidate), "/sys/class/backlight/%s/brightness", de->d_name);
        if (access(candidate, R_OK) == 0) {
            strncpy(g_backlight_path, candidate, sizeof(g_backlight_path) - 1);
            break;
        }
    }
    closedir(dir);
}

static bool is_screen_on(void) {
    find_backlight_path();
    if (g_backlight_path[0]) {
        int fd = open(g_backlight_path, O_RDONLY);
        if (fd >= 0) {
            char buf[32];
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n > 0) {
                buf[n] = '\0';
                return atoi(buf) > 0;
            }
        }
    }
    char out[128] = "";
    if (run_cmd_capture("/system/bin/dumpsys power 2>/dev/null | grep -m1 -E 'mWakefulness=|Display Power: state='", out, sizeof(out)) == 0 && out[0]) {
        if (strstr(out, "Asleep") || strstr(out, "Dozing") || strstr(out, "state=OFF")) {
            return false;
        }
    }
    return true;
}

static int read_oom_score_adj(pid_t pid) {
    char path[64], buf[32];
    snprintf(path, sizeof(path), "/proc/%d/oom_score_adj", pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    return atoi(buf);
}

static bool is_foreground_spawn(pid_t pid) {
    if (!is_screen_on()) return false;
    if (read_oom_score_adj(pid) > 200) return false;
    if (top_pkg_is_listed(NULL, 0)) return true;
    /* Brief wait in case WindowManager updates mFocusedApp right after Zygote setArgV0 */
    usleep(80000);
    if (read_oom_score_adj(pid) > 200) return false;
    return top_pkg_is_listed(NULL, 0);
}

static void handle_netlink_events(void) {
    char buf[4096] __attribute__((aligned(NLMSG_ALIGNTO)));
    for (;;) {
        ssize_t len = recv(g_nl_fd, buf, sizeof(buf), 0);
        if (len <= 0) break;
        if (g_pkg_count == 0) continue;

        struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
        for (; NLMSG_OK(nlh, (size_t)len); nlh = NLMSG_NEXT(nlh, len)) {
            if (nlh->nlmsg_type == NLMSG_NOOP || nlh->nlmsg_type == NLMSG_ERROR) continue;
            struct cn_msg *cn = (struct cn_msg *)NLMSG_DATA(nlh);
            if (cn->id.idx != CN_IDX_PROC || cn->id.val != CN_VAL_PROC) continue;
            struct proc_event *ev = (struct proc_event *)cn->data;

            pid_t target_pid = -1;
            if (ev->what == PROC_EVENT_COMM) {
                if (!comm_might_match_pkg(ev->event_data.comm.comm)) continue;
                target_pid = ev->event_data.comm.process_tgid;
            } else if (ev->what == PROC_EVENT_EXEC) {
                target_pid = ev->event_data.exec.process_tgid;
            } else {
                continue;
            }

            char path[64], cmdline[256];
            snprintf(path, sizeof(path), "/proc/%d/cmdline", target_pid);
            int fd = open(path, O_RDONLY);
            if (fd < 0) continue;
            ssize_t n = read(fd, cmdline, sizeof(cmdline) - 1);
            close(fd);
            if (n <= 0) continue;
            cmdline[n] = '\0';

            if (find_pkg_exact(cmdline) >= 0) {
                if (!is_foreground_spawn(target_pid)) continue;
                time_t now = mono_sec();
                char reason[200];
                snprintf(reason, sizeof(reason), "netlink:%s", cmdline);
                spoof_now(reason);
                g_last_hit = now;
                g_grace_until = now + g_launch_grace;
            }
        }
    }
}

/* ---- Optional logcat watcher (auto-disables if stubbed) ---- */
static void stop_logcat(void) {
    if (g_logcat_fd >= 0) {
        epoll_ctl(g_epoll_fd, EPOLL_CTL_DEL, g_logcat_fd, NULL);
        close(g_logcat_fd);
        g_logcat_fd = -1;
    }
    if (g_logcat_pid > 0) {
        kill(g_logcat_pid, SIGTERM);
        int st = 0;
        waitpid(g_logcat_pid, &st, WNOHANG);
        g_logcat_pid = -1;
    }
}

static void start_logcat(void) {
    stop_logcat();
    if (g_pkg_count == 0) return;

    int pipefd[2];
    if (pipe2(pipefd, O_NONBLOCK | O_CLOEXEC) < 0) return;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return;
    }
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        close(pipefd[0]);
        close(pipefd[1]);
        execl("/system/bin/logcat", "logcat", "-b", "events", "-T", "1", "-v", "brief", "-s",
              "wm_create_activity:I", "am_create_activity:I",
              "wm_set_resumed_activity:I", "wm_task_to_front:I", (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    g_logcat_pid = pid;
    g_logcat_fd = pipefd[0];

    struct epoll_event ev = { .events = EPOLLIN | EPOLLHUP, .data.fd = g_logcat_fd };
    epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, g_logcat_fd, &ev);
}

static bool is_delim(char c) {
    return c == '\0' || c == ' ' || c == ',' || c == '/' || c == ':' ||
           c == '[' || c == ']' || c == '{' || c == '}' || c == '(' || c == ')';
}

static int match_pkg_in_line(const char *line) {
    for (int i = 0; i < g_pkg_count; i++) {
        const char *pkg = g_pkgs[i];
        size_t plen = strlen(pkg);
        const char *p = line;
        while ((p = strstr(p, pkg)) != NULL) {
            char before = (p == line) ? ' ' : p[-1];
            char after = p[plen];
            if (is_delim(before) && is_delim(after)) return i;
            p += plen;
        }
    }
    return -1;
}

static void handle_logcat_events(void) {
    char buf[4096];
    for (;;) {
        ssize_t n = read(g_logcat_fd, buf, sizeof(buf) - 1);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            stop_logcat();
            write_status();
            break;
        }
        if (n == 0) {
            /* EOF — logcat exited (e.g. stubbed /system/bin/logcat) */
            stop_logcat();
            log_msg("logcat events closed/stubbed; relying on netlink + inotify");
            write_status();
            break;
        }
        buf[n] = '\0';
        char *saveptr = NULL;
        for (char *line = strtok_r(buf, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
            int idx = match_pkg_in_line(line);
            if (idx >= 0) {
                time_t now = mono_sec();
                char reason[200];
                snprintf(reason, sizeof(reason), "logcat:%s", g_pkgs[idx]);
                spoof_now(reason);
                g_last_hit = now;
                g_grace_until = now + g_launch_grace;
            }
        }
    }
}

/* ---- App inotify handler ---- */
static void handle_app_inotify(void) {
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    time_t now = mono_sec();
    for (;;) {
        ssize_t len = read(g_app_inotify_fd, buf, sizeof(buf));
        if (len <= 0) break;
        for (char *ptr = buf; ptr < buf + len; ) {
            struct inotify_event *ev = (struct inotify_event *)ptr;
            ptr += sizeof(struct inotify_event) + ev->len;

            int pkg_idx = -1;
            for (int i = 0; i < g_app_watch_count; i++) {
                if (g_app_watches[i].wd == ev->wd) {
                    pkg_idx = g_app_watches[i].pkg_idx;
                    break;
                }
            }
            if (pkg_idx < 0 || pkg_idx >= g_pkg_count) continue;
            if (now - g_pkg_last_inotify[pkg_idx] < 1) continue;
            g_pkg_last_inotify[pkg_idx] = now;

            if (!is_screen_on()) continue;

            if (g_spoofed) {
                continue;
            }

            /* Verify foreground to ignore background sync/backup touches */
            char top[160];
            if (top_pkg_is_listed(top, sizeof(top))) {
                char reason[200];
                snprintf(reason, sizeof(reason), "inotify:%s", top);
                spoof_now(reason);
                g_last_hit = now;
                g_grace_until = now + g_launch_grace;
            }
        }
    }
}

/* ---- Reload & control commands ---- */
static void reload_all(const char *src) {
    load_config();
    load_pkgs();
    rebuild_app_watches();
    start_logcat();
    if (g_pkg_count == 0 && g_spoofed) {
        g_grace_until = 0;
        restore_now();
    }
    write_status();
    log_msg("reloaded (%s: pkgs=%d app_watches=%d keep_adb=%d keys=%d)",
            src, g_pkg_count, g_app_watch_count, g_keep_adb_on, g_key_count);
}

static void handle_cmd_file(void) {
    FILE *fp = fopen(CMD_FILE, "r");
    if (!fp) return;
    char cmd[64] = "";
    if (fgets(cmd, sizeof(cmd), fp)) {
        size_t len = strlen(cmd);
        while (len > 0 && isspace((unsigned char)cmd[len - 1])) cmd[--len] = '\0';
    }
    fclose(fp);
    unlink(CMD_FILE);

    if (strcmp(cmd, "restore") == 0) {
        g_grace_until = 0;
        restore_now();
    } else if (strcmp(cmd, "reload") == 0) {
        reload_all("cmd");
    }
}

static void handle_cfg_inotify(void) {
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    bool need_reload = false;
    bool need_cmd = false;
    for (;;) {
        ssize_t len = read(g_cfg_inotify_fd, buf, sizeof(buf));
        if (len <= 0) break;
        for (char *ptr = buf; ptr < buf + len; ) {
            struct inotify_event *ev = (struct inotify_event *)ptr;
            ptr += sizeof(struct inotify_event) + ev->len;
            if (ev->len == 0) continue;
            if (strcmp(ev->name, "packages.txt") == 0 || strcmp(ev->name, "config.sh") == 0) {
                need_reload = true;
            } else if (strcmp(ev->name, "cmd") == 0) {
                need_cmd = true;
            }
        }
    }
    if (need_reload) reload_all("file");
    if (need_cmd) handle_cmd_file();
}

/* ---- Boot wait & single-instance lock ---- */
static void wait_for_boot_and_settings(void) {
    char buf[64];
    for (;;) {
        if (run_cmd_capture("/system/bin/getprop sys.boot_completed 2>/dev/null", buf, sizeof(buf)) == 0 &&
            strcmp(buf, "1") == 0) {
            break;
        }
        sleep(3);
    }
    for (;;) {
        sget("global", "adb_enabled", buf, sizeof(buf));
        if (strcmp(buf, "null") != 0 && buf[0] != '\0') break;
        sleep(2);
    }
}

static bool acquire_pidfile(void) {
    FILE *fp = fopen(PID_FILE, "r");
    if (fp) {
        pid_t old_pid = 0;
        if (fscanf(fp, "%d", &old_pid) == 1 && old_pid > 1 && kill(old_pid, 0) == 0) {
            fclose(fp);
            return false;
        }
        fclose(fp);
    }
    fp = fopen(PID_FILE, "w");
    if (fp) {
        fprintf(fp, "%d\n", getpid());
        fclose(fp);
    }
    return true;
}

int main(void) {
    mkdir(DATA_DIR, 0755);
    if (!acquire_pidfile()) return 0;

    wait_for_boot_and_settings();
    read_sdk();
    load_config();
    load_pkgs();

    /* Recover from previous crash/reboot */
    if (access(STATE_FILE, F_OK) == 0) {
        g_spoofed = 1;
        restore_now();
    }

    /* Set up epoll + signalfd */
    g_epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (g_epoll_fd < 0) {
        log_msg("FATAL: epoll_create1 failed: %s", strerror(errno));
        unlink(PID_FILE);
        return 1;
    }

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGHUP);
    sigaddset(&mask, SIGCHLD);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    g_sig_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (g_sig_fd >= 0) {
        struct epoll_event ev = { .events = EPOLLIN, .data.fd = g_sig_fd };
        epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, g_sig_fd, &ev);
    }

    /* Config directory inotify (zero-polling hot-reload) */
    g_cfg_inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (g_cfg_inotify_fd >= 0) {
        inotify_add_watch(g_cfg_inotify_fd, DATA_DIR, IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
        struct epoll_event ev = { .events = EPOLLIN, .data.fd = g_cfg_inotify_fd };
        epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, g_cfg_inotify_fd, &ev);
    }

    /* Kernel event watchers */
    g_nl_fd = setup_netlink_proc();
    if (g_nl_fd < 0) {
        log_msg("WARN: netlink proc connector unavailable (%s)", strerror(errno));
    }
    rebuild_app_watches();
    start_logcat();

    write_status();
    log_msg("started (sdk=%d pkgs=%d netlink=%s app_watches=%d logcat=%s)",
            g_sdk, g_pkg_count, g_nl_fd >= 0 ? "on" : "off",
            g_app_watch_count, g_logcat_fd >= 0 ? "on" : "off");

    bool running = true;
    struct epoll_event events[16];

    while (running) {
        /* INFINITE sleep (0% CPU) when idle; only wake every g_poll_sec while spoofed */
        int timeout_ms = g_spoofed ? (g_poll_sec * 1000) : -1;
        int nfds = epoll_wait(g_epoll_fd, events, 16, timeout_ms);
        if (nfds < 0) {
            if (errno == EINTR) continue;
            break;
        }

        for (int i = 0; i < nfds; i++) {
            int fd = events[i].data.fd;
            if (fd == g_sig_fd) {
                struct signalfd_siginfo si;
                while (read(g_sig_fd, &si, sizeof(si)) == sizeof(si)) {
                    if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT) {
                        running = false;
                    } else if (si.ssi_signo == SIGHUP) {
                        reload_all("sighup");
                    } else if (si.ssi_signo == SIGCHLD) {
                        int st = 0;
                        while (waitpid(-1, &st, WNOHANG) > 0) {}
                    }
                }
            } else if (fd == g_nl_fd) {
                handle_netlink_events();
            } else if (fd == g_app_inotify_fd) {
                handle_app_inotify();
            } else if (fd == g_logcat_fd) {
                handle_logcat_events();
            } else if (fd == g_cfg_inotify_fd) {
                handle_cfg_inotify();
            }
        }

        if (g_spoofed && running) {
            time_t now = mono_sec();
            if (top_pkg_is_listed(NULL, 0)) {
                g_last_hit = now;
            } else if (g_hold_while_running && any_listed_running()) {
                g_last_hit = now;
            }

            if (now >= g_grace_until && (now - g_last_hit) >= g_restore_delay) {
                restore_now();
            }
        }
    }

    stop_logcat();
    restore_now();
    unlink(PID_FILE);
    unlink(CMD_FILE);
    if (g_nl_fd >= 0) close(g_nl_fd);
    if (g_app_inotify_fd >= 0) close(g_app_inotify_fd);
    if (g_cfg_inotify_fd >= 0) close(g_cfg_inotify_fd);
    if (g_sig_fd >= 0) close(g_sig_fd);
    if (g_epoll_fd >= 0) close(g_epoll_fd);
    return 0;
}
