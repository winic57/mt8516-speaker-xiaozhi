/*
 * bt_audio_helper.c —— 叮咚融合终端蓝牙音箱(A2DP SINK)守护助手
 *
 * 来源：经真机验证的 bt_spk_test.c / ddmini RPC方案。正式集成版改动：
 *   1. 不再启动 masd、不再直接打开 hw:0,0；btservice 由本进程以专用
 *      ALSA_CONFIG_PATH=/data/xiaozhi/bt/asound.conf 启动，原厂解码输出 sub2
 *      被重定向到融合核心提供的 FIFO /tmp/xz-bt/bt.pcm，由 audio_bus::BtAudio
 *      统一混音/音量/静音/duck。
 *   2. glibc动态程序（不能链接进musl核心）；核心只负责fork/exec、读FIFO、
 *      管生命周期。PR_SET_PDEATHSIG确保核心异常退出时助手关闭射频、停子进程、
 *      恢复系统6627_btservice.service。
 *   3. 日志全部在/tmp/xz-bt；不写/tmp/masd_vol，不碰原厂rootfs。
 */
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WORK_DIR     "/tmp/xz-bt"
#define LOG_FILE     WORK_DIR "/helper.log"
#define STACK_LOG    WORK_DIR "/stack.log"
#define STDOUT_LOG   WORK_DIR "/stdout.log"
#define IPC_SERVER   "/tmp/mas_ipc_server"
#define BT_SOCK      "/tmp/mtk_bt_service"
#define PCM_STATUS   "/proc/asound/card0/pcm0p/sub0/status"

static atomic_int g_quit = 0;
static int g_pty_fd = -1;
static pid_t g_btsvc_pid = -1;
static FILE *g_stack_fp = NULL;
static char g_bt_name[64] = "DingDong-XYZ";

static void log_msg(const char *fmt, ...)
{
    FILE *f = fopen(LOG_FILE, "a");
    if (!f) return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tmv;
    localtime_r(&ts.tv_sec, &tmv);
    fprintf(f, "[%02d:%02d:%02d.%03d] ", tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
            (int)(ts.tv_nsec / 1000000));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fflush(f);
    fclose(f);
}

static void stack_log_line(const char *s)
{
    if (!g_stack_fp) return;
    fprintf(g_stack_fp, "%s\n", s);
    fflush(g_stack_fp);
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void on_signal(int sig)
{
    (void)sig;
    atomic_store(&g_quit, 1);
}

/* ---------------- 进程辅助 ---------------- */

static int find_comm(const char *want, pid_t *out, int max)
{
    DIR *d = opendir("/proc");
    if (!d) return 0;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < max) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        char p[320], buf[64];
        snprintf(p, sizeof(p), "/proc/%s/comm", de->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        if (fgets(buf, sizeof(buf), f)) {
            buf[strcspn(buf, "\r\n")] = 0;
            if (strcmp(buf, want) == 0)
                out[n++] = (pid_t)strtol(de->d_name, NULL, 10);
        }
        fclose(f);
    }
    closedir(d);
    return n;
}

static int pid_alive(pid_t pid)
{
    if (pid <= 0) return 0;
    return kill(pid, 0) == 0 || errno != ESRCH;
}

/* 直接子进程不能用 kill(pid,0) 判活：退出后会成僵尸，kill仍成功。
 * 用WNOHANG同时探测并回收；确认退出后清空PID，stop_child不再对已回收PID发信号。 */
static int child_alive(pid_t *pidp)
{
    pid_t pid = *pidp;
    if (pid <= 0) return 0;
    int st = 0;
    pid_t r;
    do {
        r = waitpid(pid, &st, WNOHANG);
    } while (r < 0 && errno == EINTR);
    if (r == pid) {
        *pidp = -1;
        return 0;
    }
    if (r == 0) return 1;             /* 直接子进程仍运行（含被暂停） */
    if (errno == ECHILD) return pid_alive(pid);
    return pid_alive(pid);
}

static int file_exists(const char *p)
{
    return access(p, F_OK) == 0;
}

/* 优雅终止子进程并回收，超时后 SIGKILL */
static void stop_child(pid_t *pidp, int timeout_ms)
{
    pid_t pid = *pidp;
    if (pid <= 0) return;
    kill(pid, SIGTERM);
    int waited = 0;
    while (waited < timeout_ms) {
        int st;
        if (waitpid(pid, &st, WNOHANG) == pid) {
            *pidp = -1;
            return;
        }
        sleep_ms(50);
        waited += 50;
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    *pidp = -1;
}

static void kill_comm_all(const char *comm)
{
    pid_t pids[16];
    int n = find_comm(comm, pids, 16);
    for (int i = 0; i < n; i++) kill(pids[i], SIGTERM);
    if (n > 0) sleep_ms(100);
    n = find_comm(comm, pids, 16);
    for (int i = 0; i < n; i++) kill(pids[i], SIGKILL);
}

static int run_cmd_timeout(char *const argv[], int timeout_ms)
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
        setpgid(0, 0);
        execvp(argv[0], argv);
        _exit(127);
    }
    int waited = 0;
    while (waited < timeout_ms) {
        int st;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        sleep_ms(50);
        waited += 50;
    }
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    return -2;
}

/* ---------------- btservice 子进程启动 ---------------- */

static void child_reset_signals(void)
{
    signal(SIGCHLD, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
}

static pid_t spawn_btservice_pty(int *pty_master_out)
{
    int m = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (m < 0) { log_msg("posix_openpt failed: %s", strerror(errno)); return -1; }
    if (grantpt(m) != 0 || unlockpt(m) != 0) { close(m); return -1; }
    char *ps = ptsname(m);
    if (!ps) { close(m); return -1; }
    char sname[128];
    snprintf(sname, sizeof(sname), "%s", ps);
    int s = open(sname, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (s < 0) { close(m); return -1; }

    pid_t pid = fork();
    if (pid < 0) { close(m); close(s); return -1; }
    if (pid == 0) {
        setpgid(0, 0);
        child_reset_signals();
        close(m);
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, 0); if (dn != 0) close(dn); }
        dup2(s, 1);
        dup2(s, 2);
        if (s > 2) close(s);
        char *av[] = { "btservice", NULL };
        execv("/usr/bin/btservice", av);
        _exit(127);
    }
    close(s);
    *pty_master_out = m;
    return pid;
}

/* ---------------- BT 事件解析 ---------------- */

typedef struct {
    int a2dp_connected;
    int transport_playing;
    int have_fs;
    int fs, ch;
    int last_fs, last_ch;
    int sink_inited;      /* 1=已启动, 0=未启动, -1=需要先 stop_player 归位 */
    int need_sink_init;
    int need_sink_reinit;
} bt_state_t;

static void parse_line(const char *line, bt_state_t *st)
{
    stack_log_line(line);

    if (strstr(line, "bt_mw_a2dp_sink_playback_start@302")) {
        const char *p = strstr(line, "fs:");
        if (p) {
            int fs = 0, ch = 0;
            if (sscanf(p, "fs:%d channel:%d", &fs, &ch) == 2 && fs > 0 && ch > 0) {
                st->fs = fs;
                st->ch = ch;
                st->have_fs = 1;
            }
        }
        if (!st->sink_inited) st->need_sink_init = 1;
        else if (st->have_fs && (st->fs != st->last_fs || st->ch != st->last_ch)) {
            st->need_sink_reinit = 1;
            log_msg("[bt] format changed fs=%d ch=%d, need reinit", st->fs, st->ch);
        }
        log_msg("[bt] playback_start event fs=%d ch=%d", st->fs, st->ch);
    } else if (strstr(line, "BTMW_A2DP_STREAM_CONFIG")) {
        if (!st->sink_inited) st->need_sink_init = 1;
        log_msg("[bt] BTMW_A2DP_STREAM_CONFIG (need_init=%d)", st->need_sink_init);
    } else if (strstr(line, "BTMW_A2DP_CONNECTED")) {
        st->a2dp_connected = 1;
        log_msg("[bt] A2DP connected");
    } else if (strstr(line, "BTMW_A2DP_DISCONNECTED") ||
               strstr(line, "BTMW_A2DP_DISCONNECTING") ||
               strstr(line, "acl is disconnected")) {
        st->a2dp_connected = 0;
        st->transport_playing = 0;
        st->have_fs = 0;
        st->need_sink_init = 0;
        st->need_sink_reinit = 0;
        log_msg("[bt] A2DP disconnected");
        st->sink_inited = -1; /* 主循环执行 stop_player */
    } else if (strstr(line, "BTMW_A2DP_STREAM_START")) {
        st->transport_playing = 1;
        log_msg("[bt] A2DP stream start event");
    } else if (strstr(line, "BTMW_A2DP_STREAM_SUSPEND")) {
        st->transport_playing = 0;
        log_msg("[bt] A2DP stream suspend event");
    }

    if (strstr(line, "dsp_open@555") || strstr(line, "wrong status") ||
        strstr(line, "Cannot open") || strstr(line, "BT_A2DP_ALSA_PB_EVENT_STOP")) {
        log_msg("[bt][stack-warn] %s", line);
    }
}

static void drain_pty(bt_state_t *st)
{
    if (g_pty_fd < 0) return;
    static char linebuf[2048];
    static size_t llen = 0;
    char buf[1024];
    for (;;) {
        ssize_t n = read(g_pty_fd, buf, sizeof(buf));
        if (n <= 0) {
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                log_msg("pty read error: %s (fd closed)", strerror(errno));
                close(g_pty_fd);
                g_pty_fd = -1;
            }
            break;
        }
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n' || llen >= sizeof(linebuf) - 1) {
                linebuf[llen] = 0;
                while (llen > 0 && linebuf[llen - 1] == ' ') linebuf[--llen] = 0;
                size_t s = 0;
                while (linebuf[s] && isspace((unsigned char)linebuf[s])) s++;
                if (linebuf[s] && st) parse_line(linebuf + s, st);
                else if (linebuf[s]) stack_log_line(linebuf + s);
                llen = 0;
            } else if (c != '\0' && c != '\r') {
                linebuf[llen++] = c;
            }
        }
    }
}

static void drain_for_ms(bt_state_t *st, int ms)
{
    int waited = 0;
    while (waited < ms && !atomic_load(&g_quit)) {
        drain_pty(st);
        sleep_ms(100);
        waited += 100;
    }
    drain_pty(st);
}

/* ---------------- RPC 控制 ---------------- */

typedef int (*fn_bt_rpc_init_t)(void *);
typedef int (*fn_rpc_init_t)(void);
typedef int (*fn_gap_base_init_t)(void *, void *);
typedef int (*fn_a2dp_reg_cb_t)(void *, void *);
typedef int (*fn_bt_on_off_t)(uint8_t);
typedef int (*fn_set_name_t)(char *);
typedef int (*fn_set_cd_t)(uint8_t, uint8_t, int);
typedef int (*fn_sink_enable_t)(uint8_t);
typedef int (*fn_sink_player_t)(void);

static void *g_h_client = NULL;
static fn_bt_rpc_init_t p_bt_rpc_init = NULL;
static fn_rpc_init_t p_rpc_init = NULL;
static fn_gap_base_init_t p_gap_base_init = NULL;
static fn_a2dp_reg_cb_t p_a2dp_register_cb = NULL;
static fn_bt_on_off_t p_bt_on_off = NULL;
static fn_set_name_t p_set_name = NULL;
static fn_set_cd_t p_set_cd = NULL;
static fn_sink_enable_t p_sink_enable = NULL;
static fn_sink_player_t p_sink_start = NULL;
static fn_sink_player_t p_sink_stop = NULL;
static int g_rpc_ready = 0;

static void cb0(void *a) { (void)a; }
static void cb1(void *a, void *b) { (void)a; (void)b; }
static void cb2(void *a) { (void)a; }
static void cb3(void *a) { (void)a; }
static void a2dp_cb(void *a) { (void)a; }

static void *gap_cbs[4] = { (void *)cb0, (void *)cb1, (void *)cb2, (void *)cb3 };

static int load_bt_libs(void)
{
    if (g_h_client) return 0;

    void *hipc = dlopen("/usr/lib64/libipcrpc.so", RTLD_NOW | RTLD_GLOBAL);
    if (!hipc) log_msg("dlopen libipcrpc.so warn: %s", dlerror());

    g_h_client = dlopen("libmtk_bt_service_client.so", RTLD_NOW | RTLD_GLOBAL);
    if (!g_h_client)
        g_h_client = dlopen("/usr/lib64/libmtk_bt_service_client.so", RTLD_NOW | RTLD_GLOBAL);
    if (!g_h_client) {
        log_msg("dlopen client failed: %s", dlerror());
        return -1;
    }
    p_bt_rpc_init = dlsym(g_h_client, "bt_rpc_init");
    if (!p_bt_rpc_init) p_bt_rpc_init = dlsym(RTLD_DEFAULT, "bt_rpc_init");
    p_rpc_init = dlsym(g_h_client, "c_rpc_init_mtk_bt_service_client");
    p_gap_base_init = dlsym(g_h_client, "a_mtkapi_gap_bt_base_init");
    p_a2dp_register_cb = dlsym(g_h_client, "a_mtkapi_a2dp_register_callback");
    p_bt_on_off = dlsym(g_h_client, "a_mtkapi_bt_gap_on_off");
    p_set_name = dlsym(g_h_client, "a_mtkapi_bt_gap_set_name");
    p_set_cd = dlsym(g_h_client, "a_mtkapi_bt_gap_set_connectable_and_discoverable");
    p_sink_enable = dlsym(g_h_client, "a_mtkapi_a2dp_sink_enable");
    p_sink_start = dlsym(g_h_client, "a_mtkapi_a2dp_sink_start_player");
    p_sink_stop = dlsym(g_h_client, "a_mtkapi_a2dp_sink_stop_player");

    if (!p_bt_rpc_init || !p_rpc_init || !p_gap_base_init || !p_a2dp_register_cb ||
        !p_bt_on_off || !p_set_name || !p_set_cd || !p_sink_enable || !p_sink_start || !p_sink_stop) {
        log_msg("missing symbol: init=%p rpc=%p gap=%p acb=%p onoff=%p name=%p cd=%p sen=%p st=%p sp=%p",
                (void *)p_bt_rpc_init, (void *)p_rpc_init, (void *)p_gap_base_init,
                (void *)p_a2dp_register_cb, (void *)p_bt_on_off, (void *)p_set_name,
                (void *)p_set_cd, (void *)p_sink_enable, (void *)p_sink_start, (void *)p_sink_stop);
        return -1;
    }
    return 0;
}

static int enable_radio(bt_state_t *st)
{
    int r = p_bt_on_off(1);
    log_msg("[bt] on_off(1)=%d", r);
    if (r < 0) return -1;
    drain_for_ms(st, 3000);
    r = p_set_name(g_bt_name);
    log_msg("[bt] set_name(%s)=%d", g_bt_name, r);
    r = p_sink_enable(1);
    log_msg("[bt] sink_enable(1)=%d", r);
    if (r < 0) return -1;
    r = p_set_cd(1, 1, 0);
    log_msg("[bt] set_cd(1,1,0)=%d", r);
    if (r < 0) return -1;
    g_rpc_ready = 1;
    st->sink_inited = 0;
    st->need_sink_reinit = 0;
    st->have_fs = 0;
    st->need_sink_init = 0;
    return 0;
}

static void disable_radio(bt_state_t *st)
{
    if (g_rpc_ready) {
        if (p_sink_stop) log_msg("[bt] off: sink_stop=%d", p_sink_stop());
        sleep_ms(150);
        if (p_sink_enable) log_msg("[bt] off: sink_enable(0)=%d", p_sink_enable(0));
        if (p_set_cd) log_msg("[bt] off: set_cd(0,0,0)=%d", p_set_cd(0, 0, 0));
        if (p_bt_on_off) log_msg("[bt] off: bt_on_off(0)=%d", p_bt_on_off(0));
    }
    g_rpc_ready = 0;
    st->a2dp_connected = 0;
    st->transport_playing = 0;
    st->sink_inited = 0;
    st->need_sink_init = 0;
    st->need_sink_reinit = 0;
    st->have_fs = 0;
}

static void stop_stack(bt_state_t *st)
{
    disable_radio(st);
    stop_child(&g_btsvc_pid, 500);
    kill_comm_all("btservice");
    g_btsvc_pid = -1;
    if (g_pty_fd >= 0) { close(g_pty_fd); g_pty_fd = -1; }
    if (g_stack_fp) { fclose(g_stack_fp); g_stack_fp = NULL; }
}

static int start_stack(bt_state_t *st)
{
    log_msg("=== starting BT stack (bridged btservice only) ===");
    char *sc_argv[] = { "systemctl", "--no-pager", "stop", "6627_btservice.service", NULL };
    int rc = run_cmd_timeout(sc_argv, 8000);
    log_msg("systemctl stop 6627_btservice.service rc=%d", rc);

    kill_comm_all("btservice");
    for (int i = 0; i < 25; i++) {
        pid_t p[4];
        if (find_comm("btservice", p, 4) < 1) break;
        sleep_ms(100);
    }

    char tmp[64];
    for (int i = 0; i < 4; i++) {
        snprintf(tmp, sizeof(tmp), "/tmp/mtkac%d_opened", i);
        unlink(tmp);
    }
    unlink(IPC_SERVER);

    unlink(BT_SOCK);
    g_btsvc_pid = spawn_btservice_pty(&g_pty_fd);
    log_msg("spawn btservice pid=%d pty_fd=%d", (int)g_btsvc_pid, g_pty_fd);
    if (g_btsvc_pid < 0) { stop_stack(st); return -1; }
    g_stack_fp = fopen(STACK_LOG, "w");
    if (g_stack_fp) setvbuf(g_stack_fp, NULL, _IONBF, 0);

    int ok = 0;
    for (int i = 0; i < 50 && !atomic_load(&g_quit); i++) {
        if (file_exists(BT_SOCK)) { ok = 1; break; }
        if (!child_alive(&g_btsvc_pid)) { log_msg("btservice exited early"); break; }
        drain_pty(st);
        sleep_ms(100);
    }
    if (!ok) {
        log_msg("btservice socket not ready");
        stop_stack(st);
        return -1;
    }
    log_msg("/tmp/mtk_bt_service ready");
    drain_for_ms(st, 1000);

    if (load_bt_libs() != 0) { stop_stack(st); return -1; }
    int r = p_bt_rpc_init(NULL);
    log_msg("[bt] bt_rpc_init=%d", r);
    if (r < 0) { stop_stack(st); return -1; }
    drain_for_ms(st, 1000);

    int rpc_rc = -5;
    for (int i = 0; i < 12 && !atomic_load(&g_quit); i++) {
        drain_pty(st);
        rpc_rc = p_rpc_init();
        log_msg("[bt] rpc_init try %d = %d", i, rpc_rc);
        if (rpc_rc != -5) break;
        sleep_ms(250);
    }
    if (rpc_rc < 0) { log_msg("[bt] rpc_init failed"); stop_stack(st); return -1; }

    r = p_gap_base_init(gap_cbs, NULL);
    log_msg("[bt] gap_init=%d", r);
    r = p_a2dp_register_cb(a2dp_cb, NULL);
    log_msg("[bt] a2dp_cb=%d", r);

    if (enable_radio(st) != 0) {
        log_msg("[bt] enable_radio failed");
        stop_stack(st);
        return -1;
    }
    log_msg("=== BT speaker enabled, name=%s, pairable=on ===", g_bt_name);
    return 0;
}

static void load_bt_name(void)
{
    FILE *f = fopen("/data/misc/bluetooth_name.txt", "r");
    if (!f) return;
    char b[80];
    if (fgets(b, sizeof(b), f)) {
        b[strcspn(b, "\r\n")] = 0;
        if (strlen(b) > 0) snprintf(g_bt_name, sizeof(g_bt_name), "%.63s", b);
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);
    mkdir(WORK_DIR, 0755);
    load_bt_name();
    const char *name_override = getenv("XZ_BT_NAME");
    if (name_override && name_override[0])
        snprintf(g_bt_name, sizeof(g_bt_name), "%.63s", name_override);
    prctl(PR_SET_NAME, "bt_audio_helper", 0, 0, 0);

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);

    if (access("/data/xiaozhi/bt/asound.conf", R_OK) != 0) {
        log_msg("missing /data/xiaozhi/bt/asound.conf, refuse to take hardware directly");
        return 2;
    }
    setenv("ALSA_CONFIG_PATH", "/data/xiaozhi/bt/asound.conf", 1);
    log_msg("######## bt_audio_helper starting (name=%s, ALSA_CONFIG_PATH=%s) ########",
            g_bt_name, getenv("ALSA_CONFIG_PATH"));
    pid_t parent = getppid();
    prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0);
    if (parent <= 1 || getppid() != parent) {
        log_msg("parent core already gone, exit before touching BT stack");
        return 0;
    }

    bt_state_t st;
    memset(&st, 0, sizeof(st));

    int stack_started = 0;
    int64_t last_stack_attempt = 0;

    while (!atomic_load(&g_quit)) {
        if (!stack_started) {
            if (now_ms() - last_stack_attempt < 2000) {
                sleep_ms(100);
                continue;
            }
            last_stack_attempt = now_ms();
            memset(&st, 0, sizeof(st));
            if (start_stack(&st) == 0) {
                stack_started = 1;
            } else {
                log_msg("start_stack failed, will retry");
                sleep_ms(3000);
                continue;
            }
        }

        if (stack_started) {
            if (!child_alive(&g_btsvc_pid)) {
                /* 运行期原厂栈死掉后，本进程内的专有RPC/ALSA状态不一定能再次初始化
                 * （真机复测：同进程重启rpc_init持续-5、pty EIO）。
                 * 不在死栈上继续disable_radio/重入；退出让核心既有监督线程回收助手并
                 * fork全新进程，从干净状态启动协议栈。 */
                log_msg("btservice died -> helper exits for core supervisor restart");
                return 3;
            }

            drain_pty(&st);

            /* disconnect 后的播放器归位 */
            if (st.sink_inited == -1) {
                if (g_rpc_ready && p_sink_stop) {
                    int r = p_sink_stop();
                    log_msg("[bt] disconnect -> sink_stop ret=%d", r);
                }
                st.sink_inited = 0;
            }

            /* 采样率变了且当前已启动：先停旧流再重开 */
            if (st.need_sink_reinit && st.sink_inited == 1) {
                if (g_rpc_ready && p_sink_stop) {
                    int r = p_sink_stop();
                    log_msg("[bt] reinit sink_stop ret=%d", r);
                }
                st.sink_inited = 0;
            }

            /* 正式桥接版：btservice解码写FIFO，不再判断hw:0,0所有权，也不让位。 */
            if ((st.need_sink_init || st.need_sink_reinit) &&
                st.sink_inited == 0 && g_rpc_ready) {
                int r = p_sink_start();
                log_msg("[bt] sink_start() ret=%d fs=%d ch=%d -> ALSA bridge FIFO",
                        r, st.fs, st.ch);
                if (r >= 0) {
                    st.sink_inited = 1;
                    st.need_sink_init = 0;
                    st.need_sink_reinit = 0;
                    if (st.have_fs) { st.last_fs = st.fs; st.last_ch = st.ch; }
                } else {
                    sleep_ms(200);
                }
            }

            sleep_ms(100);
        } else {
            sleep_ms(200);
        }
    }

    log_msg("bt_audio_helper received exit signal, cleaning up...");
    stop_stack(&st);
    log_msg("restoring system 6627_btservice.service ...");
    char *sc_argv[] = { "systemctl", "--no-pager", "start", "6627_btservice.service", NULL };
    run_cmd_timeout(sc_argv, 8000);
    log_msg("######## bt_audio_helper exited ########");
    return 0;
}
