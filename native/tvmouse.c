/*
 * tvmouse - 电视本地遥控鼠标守护进程（原生版）
 *
 * 读 /dev/input/event1（红外接收器），写 /dev/input/event4（鼠标设备）。
 *
 * 编译（NDK）：
 *   armv7a-linux-androideabi21-clang -O2 -o tvmouse tvmouse.c
 *
 * 用法：
 *   tvmouse [-g] [-P] [-V] [-d] [-s 最高速度] [-i 起步速度] [-h 光标保持秒数] [-b right|side|back] [-t 切换键] [-j 长按启动组件] [-W 屏宽] [-H 屏高] [-k 键设备] [-m 鼠标设备] [-n]
 *   tvmouse -l [-k 键设备]      学习模式：只打印按键码，不做任何动作
 *
 * 映射文件（默认 /data/local/tmp/tvmouse.map），每行 `键码=动作`：
 *   158=right       返回键 → 鼠标右键
 *   139=wheelup     设置键 → 滚轮上
 *   动作：left right middle wheelup wheeldown back home pass none
 *
 * -j：长按切换键 >= LONG_MS 时启动指定组件（pkg/.Activity），短按仍切换鼠标/遥控。
 * 目标组件为空则关闭长按启动。结果写入 /data/local/tmp/jumpkey.log（logcat 被 ROM 过滤）。
 *
 * 非映射键的默认行为：方向键移动、OK 左键、HOME 走 input、其它键原样补发。
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <poll.h>
#include <time.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <stdarg.h>

#define BACK_RIGHT 0
#define BACK_SIDE  1
#define BACK_REAL  2

#define ACT_NONE      0
#define ACT_LEFT      1
#define ACT_RIGHT     2
#define ACT_MIDDLE    3
#define ACT_WHEELUP   4
#define ACT_WHEELDOWN 5
#define ACT_BACK      6
#define ACT_HOME      7
#define ACT_PASS      8

#define MAX_MAP 64
#define LONG_MS      1000   /* 长按切换键阈值；短按仍走原切换逻辑 */
#define LONG_COOL_MS 1500   /* 长按启动冷却，防连发 */

static volatile int g_running = 1;
static void on_sig(int s) { (void)s; g_running = 0; }

static int g_mfd = -1;
static char g_mouse_path[64];       /* 当前鼠标设备路径，节点重建后更新 */
static ino_t g_mouse_ino = 0;       /* 打开时记录，主循环比对以防 fd 变 (deleted) */
static int g_back_mode = BACK_RIGHT;
static int g_toggle = 0;    /* 接管/释放切换键的键码，0=未设置 */
static int g_active = 1;    /* 当前是否处于接管状态 */
static int g_grabbed = 0;
static int g_pending_grab = 0;  /* 释放态按下切换键后，等抬起再重新抓取 */
static char g_jump_comp[192];   /* -j：长按切换键启动的组件，空=关闭 */
static char g_wake_comp[192];   /* -u：待机唤醒启动的组件，空=回退 -j */
static int g_wake_jump = 0;             /* -w：待机唤醒自动跳板开关 */
static long long g_wake_delay_ms = 2000;/* -w 参数：reattach → 跳的延迟 */
static long long g_wake_pending_ms = 0; /* 已排程触发时刻，0=无 */
static long long g_last_wake_jump_ms = 0;/* 上次 wake 跳时刻，3s debounce 用 */
#define WAKE_DEBOUNCE_MS 3000           /* 两次 wake 跳最小间隔 */
static long long g_toggle_down_ms = 0;  /* 切换键按下时刻，用于长按判定 */
static long long g_last_jump_ms = 0;    /* 上次长按启动时刻，用于冷却 */
static int g_autotest_sec = 0;          /* -A：光标自检（仅开机广播传），0=关闭；只注入位移不改模式 */
static long long g_last_autotest_ms = 0;
static long long g_suspend_delta_ms = 0;  /* BOOTTIME - MONOTONIC 基线，suspend 后跳增 */
static long long g_hide_ms = 15000;  /* 光标保持可见时长，0=永不隐藏 */
static double g_v0 = 30.0;           /* 起步速度 px/s：决定轻点一下走多远 */
static int g_screen_w = 1920;        /* 屏幕宽，-W 传入，用于滚轮贴边补偿 */
static int g_screen_h = 1080;        /* 屏幕高，-H 传入 */
static int g_pos_x = -1, g_pos_y = -1;  /* 估算光标位置，-1=未初始化 */
static int g_passthrough = 0;        /* -p：释放态仍独占，按键回放给红外设备 */
static int g_start_paused = 0;       /* -P：启动即遥控模式，按切换键才接管 */
static int g_vol_direct = 0;         /* -V：接收器支持音量键，直接写回设备走系统原生音量，不走 App */
static int g_daemon = 0;             /* -d：自守护，脱离 adb shell 独立常驻（App 可退出） */

/* Linux input 键码 → Android keycode（只列常用系统/媒体键） */
static int android_key(int lcode) {
    switch (lcode) {
        case KEY_BACK:      return 4;
        case KEY_HOME:
        case KEY_HOMEPAGE:  return 3;
        case KEY_MENU:      return 82;
        case KEY_POWER:     return 26;
        case KEY_VOLUMEUP:  return 24;
        case KEY_VOLUMEDOWN:return 25;
        case KEY_MUTE:      return 164;
        case KEY_PLAYPAUSE: return 85;
        case KEY_STOP:      return 86;
        case KEY_NEXTSONG:  return 87;
        case KEY_PREVIOUSSONG: return 88;
        case KEY_REWIND:    return 89;
        case KEY_FASTFORWARD: return 90;
        case KEY_CHANNELUP: return 166;
        case KEY_CHANNELDOWN: return 167;
        case KEY_INFO:      return 165;
        default:            return -1;
    }
}

/* 注入 Android 系统按键：fork + exec /system/bin/input（daemon 化后同样有效）。
   子进程立刻退出，父进程用 waitpid 回收，避免僵尸。 */
static void inject_android_key(int lcode) {
    int a = android_key(lcode);
    if (a <= 0) return;
    pid_t p = fork();
    if (p == 0) {
        char code[16];
        snprintf(code, sizeof code, "%d", a);
        execl("/system/bin/input", "input", "keyevent", code, (char *)NULL);
        _exit(127);
    } else if (p > 0) {
        int st;
        waitpid(p, &st, 0);
    }
}

/* 自守护：二次 fork + setsid + 重定向 stdio，脱离 adb shell 会话后仍存活。
   adbd 在 shell 会话结束时会 kill 整个进程组，只有新会话（setsid）+ 非会话首进程
   才能逃逸；重定向 stdio 是为了不持有已关闭的 pty。 */
static void daemonize(void) {
    int fd = open("/dev/null", O_RDWR);
    pid_t p = fork();
    if (p < 0) return;
    if (p > 0) {
        /* 父进程多活 400ms：等子进程 setsid 完成再退出。
           否则 adb shell 通道一关，adbd 立刻 kill 进程组，子进程还没逃逸就被杀。 */
        usleep(400000);
        _exit(0);
    }
    setsid();                      /* 新会话，脱离 adbd 的进程组 */
    p = fork();
    if (p < 0) return;
    if (p > 0) _exit(0);          /* 二次 fork，确保不是会话首进程（无法再获得控制终端） */
    if (fd >= 0) {
        dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
        if (fd > 2) close(fd);
    }
    signal(SIGHUP, SIG_IGN);       /* 忽略挂断 */
}
static long long g_skip_until = 0;   /* 回放期间忽略自己写回去的事件 */

/* 鼠标设备支持的 EV_KEY 位图：换接收器后常见"只支持鼠标按钮"的设备，
   往里写音量/返回等键会被内核静默丢弃，必须先查能力再决定怎么发 */
static unsigned char g_mkeys[(KEY_MAX + 7) / 8];
static int g_mkeys_ok = 0;
static int g_last_vol_code = -1;  /* 音量键去抖：遥控器短按会连发多个 down */
static long long g_last_vol_ms = 0;

static int mouse_supports(int code) {
    if (!g_mkeys_ok || code < 0 || code > KEY_MAX) return 1;
    return (g_mkeys[code / 8] >> (code % 8)) & 1;
}

static struct { int code; int act; } g_map[MAX_MAP];
static int g_mapn = 0;

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* BOOTTIME 计入 suspend 时间，MONOTONIC 不计。两者差值跳增即发生过待机唤醒。 */
static long long boot_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ROM 过滤 logcat，长按结果写文件便于现场核对 */
static void jump_log(const char *msg) {
    FILE *f = fopen("/data/local/tmp/jumpkey.log", "a");
    if (!f) return;
    fprintf(f, "%lld %s\n", now_ms(), msg);
    fclose(f);
}

static const char *find_mouse_dev(char *buf, size_t buflen);

/* 鼠标设备节点可能被内核重建（USB 接收器重枚举）：旧 fd 变 (deleted)，
   写入被静默丢弃，光标不动。这里每轮 stat 比对 inode，变了就重探重开。
   只换 g_mfd，不碰 kfd/grab/g_active，切换键与模式状态不受影响。 */
static void refresh_mouse_fd(char *mbuf, size_t buflen) {
    struct stat st;
    if (g_mouse_path[0] && stat(g_mouse_path, &st) == 0 && st.st_ino == g_mouse_ino) return;
    /* 同轮内只重探一次，避免频繁 open 全部 event 节点 */
    const char *p = find_mouse_dev(mbuf, buflen);
    if (!p) return;
    int fd = open(p, O_RDWR);
    if (fd < 0) fd = open(p, O_WRONLY);
    if (fd < 0) return;
    if (stat(p, &st) != 0) { close(fd); return; }
    close(g_mfd);
    g_mfd = fd;
    snprintf(g_mouse_path, sizeof g_mouse_path, "%s", p);
    g_mouse_ino = st.st_ino;
    g_mkeys_ok = 0;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof g_mkeys), g_mkeys) >= 0) g_mkeys_ok = 1;
    char msg[128];
    snprintf(msg, sizeof msg, "MOUSE reattached %s ino=%lu", p, (unsigned long)st.st_ino);
    jump_log(msg);
    printf("%s\n", msg);
    fflush(stdout);

    /* 待机唤醒自动跳板：USB 重枚举必然触发本分支；冷启动/daemon 重启因 inode
       基线一致不会走到这里。3s debounce 由 g_last_wake_jump_ms 保证，
       一次唤醒的多次枚举抖动合并成一次 pending。 */
    if (g_wake_jump && !g_wake_pending_ms) {
        long long t = now_ms();
        if (t - g_last_wake_jump_ms >= WAKE_DEBOUNCE_MS) {
            const char *target = g_wake_comp[0] ? g_wake_comp : g_jump_comp;
            if (target[0]) {
                g_wake_pending_ms = t + g_wake_delay_ms;
                jump_log("WAKE scheduled");
                printf("WAKE scheduled in %lldms\n", g_wake_delay_ms);
                fflush(stdout);
            }
        } else {
            jump_log("WAKE skipped debounce");
        }
    }
}

/* 组件名只允许字母数字和 . / _ : $，避免把配置写成 shell 参数注入 */
static int valid_component(const char *s) {
    if (!s || !*s) return 0;
    for (const char *p = s; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')
              || (*p >= '0' && *p <= '9') || strchr("./_:$", *p))) return 0;
    }
    return strchr(s, '/') != NULL;
}

/* fork + execl am start：与 inject_android_key 同机制，daemon 化后同样可用。
   入参 comp：复用整个 launch 逻辑，长按传 g_jump_comp，唤醒传 g_wake_comp。 */
static void launch_comp(const char *comp) {
    if (!comp || !comp[0]) return;
    pid_t p = fork();
    if (p == 0) {
        execl("/system/bin/am", "am", "start", "-n", comp, (char *)NULL);
        _exit(127);
    } else if (p > 0) {
        int st;
        waitpid(p, &st, 0);
    }
}

static void launch_jump(void) { launch_comp(g_jump_comp); }

static void emit(int fd, int type, int code, int value) {
    struct input_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = type;
    ev.code = code;
    ev.value = value;
    if (write(fd, &ev, sizeof ev) != (ssize_t)sizeof ev) { /* 忽略 */ }
}

static void move_by(int fd, int dx, int dy) {
    if (dx) emit(fd, EV_REL, REL_X, dx);
    if (dy) emit(fd, EV_REL, REL_Y, dy);
    emit(fd, EV_SYN, SYN_REPORT, 0);
}

static void click_btn(int fd, int btn) {
    emit(fd, EV_KEY, btn, 1);
    emit(fd, EV_SYN, SYN_REPORT, 0);
    emit(fd, EV_KEY, btn, 0);
    emit(fd, EV_SYN, SYN_REPORT, 0);
}

/* 光标自检：往鼠标设备注入一小段位移（右→下→左→上，回到原点），
   让系统光标短暂出现、证明注入链路活着。不改 g_active/grab/kfd，
   家人始终在遥控模式。位数小、耗时 <200ms，无感。 */
static void self_test_cursor(void) {
    if (g_mfd < 0 || g_autotest_sec <= 0) return;
    long long t = now_ms();
    if (g_last_autotest_ms && t - g_last_autotest_ms < 3000) return;  /* 3s 内不重复 */
    g_last_autotest_ms = t;
    int step = 90;   /* 每步 90px，画一个大方框的四个边 */
    move_by(g_mfd, step, 0);  usleep(40000);
    move_by(g_mfd, 0, step);  usleep(40000);
    move_by(g_mfd, -step, 0); usleep(40000);
    move_by(g_mfd, 0, -step);
    jump_log("CURSOR self-test");
}

static void wheel(int fd, int dir) {
    /* 贴边补偿：光标在屏幕最上/最下时，滚轮会落在状态栏/导航栏上导致无效，
       先往屏幕中间挪 1/4 屏，再发滚轮。 */
    if (g_pos_y >= 0 && g_screen_h > 0) {
        int quarter = g_screen_h / 4;
        if (g_pos_y < g_screen_h / 8) {
            move_by(fd, 0, quarter);
            g_pos_y += quarter;
        } else if (g_pos_y > g_screen_h * 7 / 8) {
            move_by(fd, 0, -quarter);
            g_pos_y -= quarter;
        }
    }
    emit(fd, EV_REL, REL_WHEEL, dir);
    emit(fd, EV_SYN, SYN_REPORT, 0);
}

/* 普通键补发：优先写鼠标设备；设备不支持该键时交给 App 处理。
   音量/静音完全由 -V 选项决定，不再软件判断接收器是否支持音量事件：
   勾选 -V 一律写回鼠标设备，强制走安卓系统原生音量；
   不勾则输出 VOL= 交 App 处理，不调出安卓音量。 */
static void pass_key(int code) {
    if (code == KEY_VOLUMEUP || code == KEY_VOLUMEDOWN || code == KEY_MUTE) {
        if (g_vol_direct && g_mfd >= 0) {
            /* 勾选：无条件写回鼠标设备，强制调出安卓系统原生音量 */
            emit(g_mfd, EV_KEY, code, 1);
            emit(g_mfd, EV_SYN, SYN_REPORT, 0);
            emit(g_mfd, EV_KEY, code, 0);
            emit(g_mfd, EV_SYN, SYN_REPORT, 0);
            return;
        }
        /* 不勾：不调出安卓音量。daemon 模式下直接吞掉（App 已退出，无人处理） */
        if (g_daemon) return;
        printf("VOL=%s\n", code == KEY_VOLUMEUP ? "up"
                         : code == KEY_VOLUMEDOWN ? "down" : "mute");
        fflush(stdout);
        return;
    }
    if (code == KEY_HOME || code == KEY_HOMEPAGE) {
        if (g_daemon) { inject_android_key(code); return; }
        printf("PASS=%d\n", code);
        fflush(stdout);
        return;
    }
    if (g_mfd < 0) return;
    if (!mouse_supports(code)) {
        /* 设备没有这个键的能力（菜单/侧键等）：daemon 下自行注入，否则交 App */
        if (g_daemon) { inject_android_key(code); return; }
        printf("UNSUP=%d\n", code);
        fflush(stdout);
        return;
    }
    emit(g_mfd, EV_KEY, code, 1);
    emit(g_mfd, EV_SYN, SYN_REPORT, 0);
    emit(g_mfd, EV_KEY, code, 0);
    emit(g_mfd, EV_SYN, SYN_REPORT, 0);
}

static int act_from_name(const char *s) {
    if (!strcmp(s, "left")) return ACT_LEFT;
    if (!strcmp(s, "right")) return ACT_RIGHT;
    if (!strcmp(s, "middle")) return ACT_MIDDLE;
    if (!strcmp(s, "wheelup")) return ACT_WHEELUP;
    if (!strcmp(s, "wheeldown")) return ACT_WHEELDOWN;
    if (!strcmp(s, "back")) return ACT_BACK;
    if (!strcmp(s, "home")) return ACT_HOME;
    if (!strcmp(s, "pass")) return ACT_PASS;
    if (!strcmp(s, "none")) return ACT_NONE;
    return -1;
}

static void load_map(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[160];
    while (fgets(line, sizeof line, f)) {
        int code;
        char name[32];
        if (sscanf(line, "%d=%31s", &code, name) == 2) {
            int act = act_from_name(name);
            if (act >= 0 && g_mapn < MAX_MAP) {
                g_map[g_mapn].code = code;
                g_map[g_mapn].act = act;
                g_mapn++;
            }
        }
    }
    fclose(f);
}

static int lookup(int code) {
    for (int i = 0; i < g_mapn; i++)
        if (g_map[i].code == code) return g_map[i].act;
    return -1;
}

static int default_action(int code) {
    switch (code) {
        case KEY_ENTER:
        case KEY_KPENTER: return ACT_LEFT;
        case KEY_BACK:
            if (g_back_mode == BACK_RIGHT) return ACT_RIGHT;
            if (g_back_mode == BACK_SIDE)  return ACT_MIDDLE;
            return ACT_BACK;
        case KEY_HOME:
        case KEY_HOMEPAGE: return ACT_HOME;
        default: return ACT_PASS;
    }
}

static void do_action(int act, int code) {
    switch (act) {
        case ACT_LEFT:      click_btn(g_mfd, BTN_LEFT); break;
        case ACT_RIGHT:     click_btn(g_mfd, BTN_RIGHT); break;
        case ACT_MIDDLE:    click_btn(g_mfd, BTN_MIDDLE); break;
        case ACT_WHEELUP:   wheel(g_mfd, 1); break;
        case ACT_WHEELDOWN: wheel(g_mfd, -1); break;
        case ACT_BACK:      pass_key(KEY_BACK); break;
        case ACT_HOME:      pass_key(KEY_HOME); break;
        case ACT_PASS:      pass_key(code); break;
        case ACT_NONE:      break;
    }
}

/* 学习模式：打印按键码，供 App 采集 */
static int learn_mode(const char *keydev) {
    int kfd = open(keydev, g_passthrough ? O_RDWR : O_RDONLY);
    if (kfd < 0) { fprintf(stderr, "open %s: %s\n", keydev, strerror(errno)); return 1; }
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    printf("学习模式：请按遥控器上的键\n");
    fflush(stdout);
    struct pollfd pfd = { kfd, POLLIN, 0 };
    struct input_event ev;
    while (g_running) {
        if (poll(&pfd, 1, 200) <= 0) continue;
        if (read(kfd, &ev, sizeof ev) != (ssize_t)sizeof ev) continue;
        if (ev.type != EV_KEY || ev.value != 1) continue;
        printf("KEY code=%d\n", ev.code);
        fflush(stdout);
    }
    ioctl(kfd, EVIOCGRAB, 0);
    close(kfd);
    return 0;
}

/* 扫描 /dev/input/event*，找带 REL_X/REL_Y + BTN_LEFT 的鼠标设备。
   换无线接收器后 event 编号会变，不能再硬编码 event4。 */
static const char *find_mouse_dev(char *buf, size_t buflen) {
    for (int i = 0; i < 32; i++) {
        snprintf(buf, buflen, "/dev/input/event%d", i);
        int fd = open(buf, O_RDWR | O_NONBLOCK);
        if (fd < 0) continue;
        unsigned long relbit[2] = {0}, keybit[16] = {0};
        int ok = ioctl(fd, EVIOCGBIT(EV_REL, sizeof relbit), relbit) >= 0
              && ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keybit), keybit) >= 0
              && (relbit[0] & (1UL << REL_X))
              && (relbit[0] & (1UL << REL_Y))
              && (keybit[BTN_LEFT / (8 * sizeof(unsigned long))]
                  & (1UL << (BTN_LEFT % (8 * sizeof(unsigned long)))));
        close(fd);
        if (ok) return buf;
    }
    return NULL;
}

int main(int argc, char **argv) {
    const char *keydev = "/dev/input/event1";
    const char *mousedev = "/dev/input/event4";
    const char *mapfile = "/data/local/tmp/tvmouse.map";
    int grab = 0, keepalive = 1, learn = 0;
    double speed = 900.0;
    char mbuf[64];   /* 自动识别的鼠标设备路径，必须活到 main 结束 */

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-g")) grab = 1;
        else if (!strcmp(argv[i], "-P")) g_start_paused = 1;
        else if (!strcmp(argv[i], "-V")) g_vol_direct = 1;
        else if (!strcmp(argv[i], "-d")) g_daemon = 1;
        else if (!strcmp(argv[i], "-n")) keepalive = 0;
        else if (!strcmp(argv[i], "-l")) learn = 1;
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) speed = atof(argv[++i]);
        else if (!strcmp(argv[i], "-h") && i + 1 < argc) g_hide_ms = atoll(argv[++i]) * 1000LL;
        else if (!strcmp(argv[i], "-i") && i + 1 < argc) g_v0 = atof(argv[++i]);
        else if (!strcmp(argv[i], "-p")) g_passthrough = 1;
        else if (!strcmp(argv[i], "-c") && i + 1 < argc) mapfile = argv[++i];
        else if (!strcmp(argv[i], "-t") && i + 1 < argc) g_toggle = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-j") && i + 1 < argc) {
            const char *v = argv[++i];
            if (valid_component(v)) {
                snprintf(g_jump_comp, sizeof g_jump_comp, "%s", v);
            }
        }
        else if (!strcmp(argv[i], "-u") && i + 1 < argc) {
            const char *v = argv[++i];
            if (valid_component(v)) {
                snprintf(g_wake_comp, sizeof g_wake_comp, "%s", v);
            }
        }
        else if (!strcmp(argv[i], "-w")) {
            g_wake_jump = 1;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9')
                g_wake_delay_ms = atoll(argv[++i]) * 1000LL;
        }
        else if (!strcmp(argv[i], "-W") && i + 1 < argc) g_screen_w = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-H") && i + 1 < argc) g_screen_h = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-b") && i + 1 < argc) {
            const char *m = argv[++i];
            if (!strcmp(m, "side")) g_back_mode = BACK_SIDE;
            else if (!strcmp(m, "back")) g_back_mode = BACK_REAL;
            else g_back_mode = BACK_RIGHT;
        }
        else if (!strcmp(argv[i], "-k") && i + 1 < argc) keydev = argv[++i];
        else if (!strcmp(argv[i], "-m") && i + 1 < argc) mousedev = argv[++i];
        else if (!strcmp(argv[i], "-A") && i + 1 < argc) g_autotest_sec = atoi(argv[++i]);
    }

    if (learn) return learn_mode(keydev);

    /* 红外设备需要可写：音量等系统键靠写回设备让电视走原生路径 */
    int kfd = open(keydev, O_RDWR);
    if (kfd < 0) kfd = open(keydev, O_RDONLY);
    if (kfd < 0) { fprintf(stderr, "open %s: %s\n", keydev, strerror(errno)); return 1; }
    /* 优先读写打开：需要 EVIOCGBIT 读按键能力，判断哪些键能直接写进设备 */
    int mfd = open(mousedev, O_RDWR);
    if (mfd < 0) mfd = open(mousedev, O_WRONLY);
    if (mfd < 0) {
        const char *found = find_mouse_dev(mbuf, sizeof mbuf);
        if (found) {
            mousedev = found;
            mfd = open(mousedev, O_RDWR);
            if (mfd < 0) mfd = open(mousedev, O_WRONLY);
        }
    }
    if (mfd < 0) {
        printf("ERR=no_mouse\n");
        fflush(stdout);
        fprintf(stderr, "no mouse device found\n");
        close(kfd);
        return 3;
    }
    g_mfd = mfd;
    snprintf(g_mouse_path, sizeof g_mouse_path, "%s", mousedev);
    struct stat mst;
    if (stat(mousedev, &mst) == 0) g_mouse_ino = mst.st_ino;
    if (ioctl(mfd, EVIOCGBIT(EV_KEY, sizeof g_mkeys), g_mkeys) >= 0) g_mkeys_ok = 1;

    load_map(mapfile);

    if (g_pos_x < 0) g_pos_x = g_screen_w / 2;
    if (g_pos_y < 0) g_pos_y = g_screen_h / 2;

    if (grab) {
        if (ioctl(kfd, EVIOCGRAB, 1) < 0) {
            /* 独占失败必须退出：降级运行会出现"光标和焦点同时动"的双触发 */
            printf("ERR=grab_failed\n");
            fflush(stdout);
            fprintf(stderr, "EVIOCGRAB failed: %s\n", strerror(errno));
            close(kfd);
            close(mfd);
            return 2;
        }
        g_grabbed = 1;
    }

    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    printf("tvmouse 启动 key=%s mouse=%s speed=%.0f start=%.0f grab=%d back=%d map=%d toggle=%d hide=%llds pt=%d vd=%d jump=%s autotest=%d\n",
           keydev, mousedev, speed, g_v0, grab, g_back_mode, g_mapn, g_toggle,
           g_hide_ms / 1000, g_passthrough, g_vol_direct, g_jump_comp[0] ? g_jump_comp : "off", g_autotest_sec);
    fflush(stdout);

    if (g_start_paused) {
        /* 静默启动落在遥控模式：放开独占，遥控器恢复原生。
           本进程仍旁听红外设备，切换键按下会重新 grab 进入鼠标模式。 */
        if (g_grabbed) ioctl(kfd, EVIOCGRAB, 0);
        g_active = 0;
        printf("STATE=PAUSED\n");
        fflush(stdout);
    }

    /* 设备已就绪、grab 已成功，此时再脱离 shell 会话独立常驻，
       App 的 adb 连接可以断开，进程继续运行（约 0.4MB）。 */
    if (g_daemon) {
        fflush(stdout);
        /* 先 fork 出 daemon，再让原进程多存活一会儿，
           避免 adb shell 通道关闭时把还没 setsid 的子进程一起杀掉 */
        daemonize();
    }

    /* 自检基线：BOOTTIME 计入 suspend、MONOTONIC 不计，差值跳增即待机唤醒过 */
    g_suspend_delta_ms = boot_ms() - now_ms();
    if (g_autotest_sec > 0) self_test_cursor();   /* 冷启动自检：光标闪现，模式不变 */

    int mask = 0;
    long long press_at = 0, last_move = now_ms(), last_tick = now_ms(), last_user_move = now_ms();
    double acc_x = 0, acc_y = 0;
    long long last_mouse_check = 0;
    struct pollfd pfd = { kfd, POLLIN, 0 };
    struct input_event ev;

    while (g_running) {
        int r = poll(&pfd, 1, 16);
        long long t = now_ms();
        if (t - last_mouse_check >= 2000) {
            last_mouse_check = t;
            refresh_mouse_fd(mbuf, sizeof mbuf);
            /* 待机唤醒自动跳板：pending 到期，执行 am start 并刷新 debounce 基线 */
            if (g_wake_pending_ms && t >= g_wake_pending_ms) {
                g_wake_pending_ms = 0;
                g_last_wake_jump_ms = t;
                const char *target = g_wake_comp[0] ? g_wake_comp : g_jump_comp;
                jump_log("WAKE jump fired");
                printf("WAKE jump fired -> %s\n", target);
                fflush(stdout);
                launch_comp(target);
            }
            /* 待机唤醒检测：BOOTTIME 比 MONOTONIC 多算了 suspend 时长 */
            if (g_autotest_sec > 0) {
                long long gap = boot_ms() - t - g_suspend_delta_ms;
                if (gap >= 2000) {
                    g_suspend_delta_ms += gap;
                    g_last_autotest_ms = 0;      /* 允许唤醒后立刻自检一次 */
                    self_test_cursor();
                }
            }
        }

        if (r > 0 && (pfd.revents & POLLIN)) {
            ssize_t n = read(kfd, &ev, sizeof ev);
            if (n == (ssize_t)sizeof ev && ev.type == EV_KEY) {
                /* 切换键：短按接管 ⇄ 释放；长按（>=LONG_MS）启动指定组件。
                   按下只记时、不切模式，抬起再分流：避免长按过程误切模式，
                   且抬起时 grab 不会让电视收到「只有 down 没有 up」的长按效果。 */
                if (g_toggle && ev.code == g_toggle) {
                    if (ev.value == 1) {
                        if (!g_toggle_down_ms) g_toggle_down_ms = t;
                    } else if (ev.value == 0 && g_toggle_down_ms) {
                        long long held = t - g_toggle_down_ms;
                        g_toggle_down_ms = 0;
                        g_pending_grab = 0;
                        if (held >= LONG_MS && g_jump_comp[0]) {
                            if (g_last_jump_ms == 0 || t - g_last_jump_ms >= LONG_COOL_MS) {
                                g_last_jump_ms = t;
                                printf("JUMP fired held=%lldms comp=%s\n", held, g_jump_comp);
                                fflush(stdout);
                                jump_log("JUMP fired");
                                launch_jump();
                                jump_log("JUMP done");
                            } else {
                                jump_log("JUMP skipped cooldown");
                            }
                        } else if (g_active) {
                            /* 短按：接管 → 释放 */
                            if (g_grabbed && !g_passthrough) ioctl(kfd, EVIOCGRAB, 0);
                            g_active = 0;
                            mask = 0;
                            printf("STATE=PAUSED\n");
                            fflush(stdout);
                        } else {
                            /* 短按：释放 → 接管（抬起后再抓，避免电视当长按） */
                            if (g_grabbed) ioctl(kfd, EVIOCGRAB, 1);
                            g_active = 1;
                            printf("STATE=ACTIVE\n");
                            fflush(stdout);
                        }
                    }
                    continue;
                }
                if (!g_active) {
                    if (g_passthrough) {
                        /* 保持独占，把按键原样写回红外设备：电视照常收到，
                           但切换键永远不会泄漏，也就没有 U 模式弹窗 */
                        if (t < g_skip_until) continue;
                        if (g_grabbed) ioctl(kfd, EVIOCGRAB, 0);
                        if (write(kfd, &ev, sizeof ev) != (ssize_t)sizeof ev) { /* 忽略 */ }
                        usleep(12000);
                        if (g_grabbed) ioctl(kfd, EVIOCGRAB, 1);
                        g_skip_until = now_ms() + 80;
                    }
                    continue;   /* 非回放模式：暂停时完全不干预，遥控恢复原生 */
                }

                int bit = 0;
                switch (ev.code) {
                    case KEY_UP:    bit = 1; break;
                    case KEY_DOWN:  bit = 2; break;
                    case KEY_LEFT:  bit = 4; break;
                    case KEY_RIGHT: bit = 8; break;
                    default: break;
                }
                if (bit) {
                    if (ev.value == 1) { if (!mask) press_at = t; mask |= bit; }
                    else if (ev.value == 0) mask &= ~bit;
                } else if (ev.value == 1) {
                    int act = lookup(ev.code);
                    if (act < 0) act = default_action(ev.code);
                    /* 音量/静音去抖：遥控器短按常连发多个 down，不去抖会一次加几十 */
                    if (ev.code == KEY_VOLUMEUP || ev.code == KEY_VOLUMEDOWN || ev.code == KEY_MUTE) {
                        if (ev.code == g_last_vol_code && t - g_last_vol_ms < 250) continue;
                        g_last_vol_code = ev.code;
                        g_last_vol_ms = t;
                    }
                    do_action(act, ev.code);
                }
            }
        }

        double dt = (t - last_tick) / 1000.0;
        last_tick = t;
        if (dt > 0.1) dt = 0.1;

        if (mask) {
            double held = (t - press_at) / 1000.0;
            double v0 = g_v0;
            double ramp = held / 1.0;
            if (ramp > 1.0) ramp = 1.0;
            double v = v0 + (speed - v0) * ramp;

            double dx = 0, dy = 0;
            if (mask & 4) dx -= 1;
            if (mask & 8) dx += 1;
            if (mask & 1) dy -= 1;
            if (mask & 2) dy += 1;
            if (dx && dy) { dx *= 0.7071; dy *= 0.7071; }

            acc_x += dx * v * dt;
            acc_y += dy * v * dt;
            int mx = (int)acc_x, my = (int)acc_y;
            if (mx || my) {
                acc_x -= mx;
                acc_y -= my;
                move_by(g_mfd, mx, my);
                g_pos_x += mx;
                g_pos_y += my;
                if (g_pos_x < 0) g_pos_x = 0;
                if (g_pos_x > g_screen_w) g_pos_x = g_screen_w;
                if (g_pos_y < 0) g_pos_y = 0;
                if (g_pos_y > g_screen_h) g_pos_y = g_screen_h;
                last_move = t;
                last_user_move = t;
            }
        } else if (g_active && keepalive
                   && (g_hide_ms == 0 || t - last_user_move < g_hide_ms)
                   && t - last_move > 2000) {
            move_by(g_mfd, 1, 0);
            move_by(g_mfd, -1, 0);
            last_move = t;
        }
    }

    if (g_grabbed) ioctl(kfd, EVIOCGRAB, 0);
    close(kfd);
    close(mfd);
    return 0;
}
