package com.tv.remotemouse.v2;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.SharedPreferences;
import android.os.Build;
import android.os.IBinder;
import android.util.Base64;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;

/**
 * 接管服务：用内建 adb 客户端连本机 adbd，把守护脚本推到 /data/local/tmp 并启动。
 *
 * 注意：本 ROM 的 adbd 在连接断开时会杀掉 shell 的整个进程树（setsid 也挡不住），
 * 所以这里**保持 adb 连接常驻**——连接在，守护进程就在；释放时断开连接即可。
 */
public class MouseService extends Service {

    static final String TAG = "RemoteMouse";
    static final String ACTION_TAKEOVER = "com.tv.remotemouse.TAKEOVER";
    static final String ACTION_RELEASE = "com.tv.remotemouse.RELEASE";
    static final String ACTION_RESTART = "com.tv.remotemouse.RESTART";
    /** 静默启动：守护进程默认落在遥控模式（PAUSED），切换键仍可随时接管 */
    static final String EXTRA_START_PAUSED = "com.tv.remotemouse.START_PAUSED";
    /** 用户主动点「启动鼠标」：即使 daemon 已在跑也强制重启，让新设置生效 */
    static final String EXTRA_FORCE = "com.tv.remotemouse.FORCE";
    /** 光标自检秒数：开机时注入一小段位移让光标闪现，模式仍保持遥控 */
    static final String EXTRA_AUTOTEST = "com.tv.remotemouse.AUTOTEST";
    static final String CH_ID = "mouse";
    static final String PREF = "status";

    private volatile AdbClient live;
    private Thread worker;
    private volatile boolean quiet = false;   // 调参数触发的静默重启，不显示中间状态
    private final StringBuilder lineBuf = new StringBuilder();  // 守护进程 stdout 行缓冲
    private boolean volHintShown = false;
    private long unsupShownAt = 0;
    /** 音量键注入用独立连接 + 单线程队列：input keyevent 约 1.4s，不能占用主连接 */
    private final java.util.concurrent.ExecutorService keyExec =
            java.util.concurrent.Executors.newSingleThreadExecutor();

    @Override
    public void onCreate() {
        super.onCreate();
        // 自恢复开机自启：优化工具/ROM 会把 BootReceiver 置 disabled，
        // 冷启动后 daemon 不拉起、光标消失。App 自身有权改回 enabled。
        try {
            ComponentName boot = new ComponentName(this, BootReceiver.class);
            if (getPackageManager().getComponentEnabledSetting(boot)
                    != PackageManager.COMPONENT_ENABLED_STATE_ENABLED) {
                getPackageManager().setComponentEnabledSetting(boot,
                        PackageManager.COMPONENT_ENABLED_STATE_ENABLED,
                        PackageManager.DONT_KILL_APP);
            }
        } catch (Throwable ignored) { }
        if (Build.VERSION.SDK_INT >= 26) {
            NotificationManager nm = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
            NotificationChannel ch = new NotificationChannel(CH_ID, getString(R.string.app_name), NotificationManager.IMPORTANCE_MIN);
            ch.setShowBadge(false);
            nm.createNotificationChannel(ch);
        }
        startForeground(1, buildNotification("idle"));
    }

    private Notification buildNotification(String state) {
        Notification.Builder b = Build.VERSION.SDK_INT >= 26
                ? new Notification.Builder(this, CH_ID)
                : new Notification.Builder(this);
        // 常驻通知即设置入口：静默模式下点这里能显式打开设置页
        Intent i = new Intent(this, MainActivity.class)
                .putExtra(MainActivity.EXTRA_OPEN_SETTINGS, true)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
        int flags = PendingIntent.FLAG_UPDATE_CURRENT;
        if (Build.VERSION.SDK_INT >= 23) flags |= PendingIntent.FLAG_IMMUTABLE;
        PendingIntent pi = PendingIntent.getActivity(this, 1, i, flags);
        String label;
        switch (state) {
            case "active": label = getString(R.string.state_mouse); break;
            case "paused": label = getString(R.string.state_remote); break;
            case "waiting": label = getString(R.string.state_waiting); break;
            case "fail": label = getString(R.string.state_fail); break;
            default: label = getString(R.string.state_remote);
        }
        return b.setContentTitle(getString(R.string.app_name))
                .setContentText(label + " \u00b7 " + getString(R.string.notify_open_settings))
                .setSmallIcon(android.R.drawable.ic_menu_mylocation)
                .setContentIntent(pi)
                .setOngoing(true)
                .build();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        final String action = intent == null ? ACTION_TAKEOVER : intent.getAction();

        if (ACTION_RELEASE.equals(action)) {
            final AdbClient old = live;
            final Thread prev = worker;
            new Thread(() -> {
                try { if (old != null) old.close(); } catch (Exception ignored) { }
                if (prev != null) { try { prev.join(1500); } catch (InterruptedException ignored) { } }
                release();
                setStatus("released", "detail_released");
                stopSelf();
            }, "adb-release").start();
            return START_NOT_STICKY;
        }

        // 开机广播与桌面自启动会各发一次 TAKEOVER。守护进程已 daemon 化常驻时
        // 直接跳过（daemon 不依赖本服务的连接），否则 pkill 会重置切换键状态。
        // pgrep 要走 adb，放到 worker 线程里判断，避免阻塞主线程。

        // 静默启动可要求守护进程以遥控模式起步；调参数重启时保持当前模式
        boolean paused = intent != null && intent.getBooleanExtra(EXTRA_START_PAUSED, false);
        if (ACTION_RESTART.equals(action)) {
            quiet = true;   // 调参数触发的重启，不显示中间状态
            paused = "paused".equals(getSharedPreferences(PREF, MODE_PRIVATE)
                    .getString("state", ""));
        }
        final boolean startPaused = paused;
        final int autotest = intent == null ? 0 : intent.getIntExtra(EXTRA_AUTOTEST, 0);
        // ACTION_RESTART（调参数）与用户点「启动鼠标」（EXTRA_FORCE）都强制重启
        final boolean force = ACTION_RESTART.equals(action)
                || (intent != null && intent.getBooleanExtra(EXTRA_FORCE, false));

        // 断开旧连接、等旧线程退出都放到后台线程，避免阻塞主线程导致 ANR
        final AdbClient oldLive = live;
        final Thread prev = worker;
        worker = new Thread(() -> {
            try { if (oldLive != null) oldLive.close(); } catch (Exception ignored) { }
            if (prev != null && prev != Thread.currentThread()) {
                try { prev.join(1500); } catch (InterruptedException ignored) { }
            }
            takeover(startPaused, force, autotest);
            // daemon 已独立常驻，服务不再需要存活：停掉自身，进程可被系统回收，
            // 常驻内存只剩 tvmouse 的约 0.3MB。
            stopSelf();
        }, "adb-worker");
        worker.start();
        return START_NOT_STICKY;
    }

    /** 连接 adbd；开机时 adbd 可能还没就绪，重试约 2 分钟。 */
    /** 读取用户配置的 adb 地址，默认 127.0.0.1:5555 */
    static String[] splitAddr(String raw) {
        String a = raw == null ? "" : raw.trim();
        if (a.isEmpty()) a = "127.0.0.1:5555";
        int i = a.lastIndexOf(':');
        if (i <= 0 || i == a.length() - 1) return new String[]{a, "5555"};
        return new String[]{a.substring(0, i), a.substring(i + 1)};
    }

    private String[] addr() {
        return splitAddr(getSharedPreferences("cfg", MODE_PRIVATE)
                .getString("addr", "127.0.0.1:5555"));
    }

    private AdbClient connectWithRetry(AdbKey key) throws Exception {
        Exception last = null;
        for (int i = 0; i < 24; i++) {
            AdbClient c = null;
            try {
                String[] a = addr();
                c = new AdbClient(a[0], Integer.parseInt(a[1]), 3000);
                c.handshake(key, 60000);
                return c;
            } catch (Exception e) {
                last = e;
                if (c != null) c.close();
                Log.w(TAG, "connect attempt " + (i + 1) + " failed: " + e);
                if (i == 0) setStatus("waiting", "detail_waiting");
                Thread.sleep(5000);
            }
        }
        throw last == null ? new Exception("无法连接 adbd") : last;
    }

    private void takeover(final boolean startPaused, final boolean force, final int autotest) {
        AdbClient c = null;
        volHintShown = false;   // 每次启动鼠标后，第一次按音量键都提示一次
        try {
            if (!quiet) setStatus("connecting", "detail_connecting");
            quiet = false;
            AdbKey key = new AdbKey(this);
            c = connectWithRetry(key);

            // 推原生守护进程（单进程完成读-判-写，比 shell 版快两个数量级）
            c.shell("echo '" + assetBase64("tvmouse.bin") + "' | base64 -d > /data/local/tmp/tvmouse"
                    + " && chmod 755 /data/local/tmp/tvmouse", 20000);
            // 推按键映射表
            String map = buildMap();
            if (map.length() > 0) {
                String b64 = Base64.encodeToString(map.getBytes("UTF-8"), Base64.NO_WRAP);
                c.shell("echo '" + b64 + "' | base64 -d > /data/local/tmp/tvmouse.map", 10000);
            } else {
                c.shell("rm -f /data/local/tmp/tvmouse.map", 5000);
            }
            // daemon 已在跑且非强制：说明是重复的 TAKEOVER（开机广播 + 桌面自启各一次），
            // 直接返回，不重启进程、不重置切换键状态。
            // force（用户点启动鼠标 / 调参数）时跳过此判断，强制重启让新设置生效。
            if (!force) {
                String running = c.shell("pgrep -x tvmouse | head -1", 6000).trim();
                if (!running.isEmpty()) {
                    Log.i(TAG, "daemon already alive, skip: pid=" + running);
                    setStatus("idle", "detail_running");
                    return;
                }
            }

            // 清掉可能残留的旧实例
            c.shell("pkill -x tvmouse; pkill -x tvmouse.sh; true", 8000);

            live = c;
            setStatus(startPaused ? "paused" : "active",
                    startPaused ? "detail_paused" : "detail_running");

            boolean grab = true;   // 始终独占，用切换键在"鼠标/遥控"之间切换
            String back = getSharedPreferences("cfg", MODE_PRIVATE).getString("back", "right");
            SharedPreferences cfg = getSharedPreferences("cfg", MODE_PRIVATE);
            int toggle = cfg.getInt("map.toggle", 0);
            int speed = cfg.getInt("speed", 300);
            int start = cfg.getInt("start", 30);
            int hide = cfg.getInt("hide", 15);
            boolean volDirect = cfg.getBoolean("vol_direct", false);
            boolean longJump = cfg.getBoolean("longjump", true);
            String jumpComp = cfg.getString("longjump.comp",
                    "com.tv.home.jump/.JumpActivity");
            if (!longJump || !jumpComp.matches("[A-Za-z0-9_.:/$]+")) jumpComp = "";
            // 不使用 -p 回放模式：暂停态直接放开独占，遥控恢复原生。
            // 切换键在「遥控→鼠标」时可能让电视弹一次 U 模式提示，可忽略；
            // 换来的是两个方向都能可靠切换。
            // 屏幕尺寸用于滚轮贴边补偿：指针贴顶/贴底时先往中间挪 1/4 屏
            int sw = getResources().getDisplayMetrics().widthPixels;
            int sh = getResources().getDisplayMetrics().heightPixels;
            String cmd = "/data/local/tmp/tvmouse -s " + speed + " -i " + start + " -h " + hide + " -b " + back
                    + " -W " + sw + " -H " + sh
                    + (toggle > 0 ? " -t " + toggle : "")
                    + (grab ? " -g" : "")
                    + (startPaused ? " -P" : "")
                    + (volDirect ? " -V" : "")
                    + (jumpComp.isEmpty() ? "" : " -j " + jumpComp)
                    + (autotest > 0 ? " -A " + autotest : "")
                    /* v2.1.52：移除另任务加的 -w 待机唤醒自动跳板。
                       该逻辑靠 USB 重枚举触发，无法区分真唤醒与偶发重枚举，
                       且会带起跳板清理链；长按切换键已是用户可控的进入方式。 */
                    + " -d";
            // -d：守护进程二次 fork 脱离 shell 会话独立常驻（约 0.3MB），
            // 本命令立即返回，App 无需保持连接——启动完即可退出进程。
            c.shell(cmd, 8000);
            // 等 daemon 完成 setsid 逃逸（native 侧父进程会多活 400ms）
            try { Thread.sleep(900); } catch (InterruptedException ignored) { }
            // 确认真的起来了（daemon 化后 pgrep 能看到）
            String alive = c.shell("pgrep -x tvmouse | head -1", 6000).trim();
            if (alive.isEmpty()) {
                setStatus("fail", "detail_exited");
                Log.e(TAG, "daemon did not survive after -d");
            } else {
                setStatus(startPaused ? "paused" : "active",
                        startPaused ? "detail_paused" : "detail_running");
                Log.i(TAG, "daemon detached, pid=" + alive);
            }
        } catch (Throwable t) {
            setStatus("fail", "detail_exited");
            Log.e(TAG, "takeover failed", t);
        } finally {
            // 只有当前连接仍是自己时才关闭，避免旧线程把新连接掐掉
            if (c != null && live == c) {
                try { c.close(); } catch (Exception ignored) { }
                live = null;
            }
        }
    }

    private void release() {
        try {
            AdbClient c = live;
            if (c != null) {
                c.close();     // 断开连接 → adbd 回收 shell → 守护进程随之退出
                live = null;
            }
            // 再补一刀，保证停干净
            AdbKey key = new AdbKey(this);
            String[] a = addr();
            AdbClient k = new AdbClient(a[0], Integer.parseInt(a[1]), 3000);
            try {
                k.handshake(key, 15000);
                k.shell("pkill -x tvmouse; pkill -x tvmouse.sh; true", 8000);
            } finally {
                k.close();
            }
        } catch (Throwable ignored) { }
    }

    private String assetBase64(String name) throws Exception {
        ByteArrayOutputStream bos = new ByteArrayOutputStream();
        try (InputStream is = getAssets().open(name)) {
            byte[] buf = new byte[4096];
            int n;
            while ((n = is.read(buf)) > 0) bos.write(buf, 0, n);
        }
        return Base64.encodeToString(bos.toByteArray(), Base64.NO_WRAP);
    }

    /** 把 App 里保存的按键映射拼成守护进程能读的文本：`键码=动作` */
    private String buildMap() {
        SharedPreferences cfg = getSharedPreferences("cfg", MODE_PRIVATE);
        String[] acts = {"left", "right", "wheelup", "wheeldown", "home"};   // 返回键(158)由 -b 管，不进映射表
        StringBuilder sb = new StringBuilder();
        for (String a : acts) {
            int code = cfg.getInt("map." + a, 0);
            if (code > 0) sb.append(code).append('=').append(a).append('\n');
        }
        return sb.toString();
    }

    /** 守护进程 stdout：按行切分，避免一个 chunk 被截断导致漏处理 */
    private void onDaemonData(String chunk) {
        synchronized (lineBuf) {
            lineBuf.append(chunk);
            int i;
            while ((i = lineBuf.indexOf("\n")) >= 0) {
                String line = lineBuf.substring(0, i).trim();
                lineBuf.delete(0, i + 1);
                handleLine(line);
            }
            if (lineBuf.length() > 8192) lineBuf.setLength(0);   // 防御：异常输出不累积
        }
    }

    private void handleLine(String line) {
        if (line.isEmpty()) return;
        if (line.startsWith("ERR=no_mouse")) setStatus("fail", "detail_no_mouse");
        else if (line.startsWith("ERR=grab_failed")) setStatus("fail", "detail_grab_failed");
        else if (line.startsWith("STATE=PAUSED")) {
            setStatus("paused", "detail_paused");
            toast(R.string.mode_remote);
        } else if (line.startsWith("STATE=ACTIVE")) {
            setStatus("active", "detail_running");
            toast(R.string.mode_mouse, 2600);
        }
        else if (line.startsWith("pt=")) setStatus("active", "detail_running");
        else if (line.startsWith("VOL=")) adjustVolume(line.substring(4));
        else if (line.startsWith("UNSUP=")) onUnsupportedKey(line.substring(6));
        else if (line.startsWith("PASS=")) injectLinuxKey(line.substring(5), false);
    }

    /** 音量键：接收器的鼠标设备不支持这些键码。
        先改 Android 软件音量（音量条即时反馈），守护进程同时补发系统 KeyEvent 让电视真实音量跟上。 */
    private void adjustVolume(String what) {
        showVolHintOnce();
        try {
            android.media.AudioManager am =
                    (android.media.AudioManager) getSystemService(Context.AUDIO_SERVICE);
            if (am == null) return;
            int stream = android.media.AudioManager.STREAM_MUSIC;
            if ("mute".equals(what)) {
                am.adjustStreamVolume(stream, android.media.AudioManager.ADJUST_TOGGLE_MUTE,
                        android.media.AudioManager.FLAG_SHOW_UI);
                return;
            }
            int cur = am.getStreamVolume(stream);
            int max = am.getStreamMaxVolume(stream);
            int next = "up".equals(what) ? Math.min(max, cur + 1) : Math.max(0, cur - 1);
            if (next != cur) {
                am.setStreamVolume(stream, next, android.media.AudioManager.FLAG_SHOW_UI);
            }
        } catch (Throwable ignored) { }
        // 软件音量只是给音量条的即时反馈，电视真实音量要靠系统 KeyEvent
        injectKey("up".equals(what) ? 24 : "down".equals(what) ? 25 : 164);
    }

    /** 用一条独立 adb 连接执行 input keyevent，让电视真实音量跟上 */
    private void injectKey(int androidCode) {
        keyExec.execute(() -> {
            AdbClient c = null;
            try {
                String[] a = addr();
                c = new AdbClient(a[0], Integer.parseInt(a[1]), 3000);
                c.handshake(new AdbKey(this), 10000);
                c.shell("input keyevent " + androidCode, 15000);
            } catch (Throwable t) {
                Log.w(TAG, "inject key failed: " + androidCode, t);
            } finally {
                if (c != null) try { c.close(); } catch (Exception ignored) { }
            }
        });
    }

    private void toast(int resId) {
        toast(resId, 0);
    }

    /** 电视切到鼠标模式时会先弹自己的「U 模式」提示，延迟一下再弹我们的，避免被盖住 */
    private void toast(int resId, long delayMs) {
        new android.os.Handler(getMainLooper()).postDelayed(() ->
                android.widget.Toast.makeText(this, resId, android.widget.Toast.LENGTH_SHORT).show(), delayMs);
    }

    /** 接收器不支持的按键（菜单/侧键等）：能用 KeyEvent 模拟就模拟，模拟不了才提示无法映射。
        注入走独立 adb 连接，和音量键同一条路径。 */
    private void onUnsupportedKey(String linuxCode) {
        int android = injectLinuxKey(linuxCode, true);
        long now = System.currentTimeMillis();
        if (now - unsupShownAt < 3000) return;
        unsupShownAt = now;
        toast(android > 0 ? R.string.key_fallback : R.string.key_unsupported);
    }

    /** 按 Linux 键码注入对应 Android KeyEvent，返回映射到的 keycode（-1 = 无法映射） */
    private int injectLinuxKey(String linuxCode, boolean showHint) {
        try {
            int android = androidKey(Integer.parseInt(linuxCode.trim()));
            if (android > 0) injectKey(android);
            return android;
        } catch (Throwable t) {
            return -1;
        }
    }

    /** Linux input 键码 → Android keycode（只列常用系统/媒体键） */
    private static int androidKey(int linux) {
        switch (linux) {
            case 158: return 4;      // KEY_BACK
            case 102: case 172: return 3;   // KEY_HOME / HOMEPAGE
            case 139: return 82;     // KEY_MENU
            case 116: return 26;     // KEY_POWER
            case 164: return 85;     // KEY_PLAYPAUSE
            case 166: return 86;     // KEY_STOP
            case 163: return 87;     // KEY_NEXTSONG
            case 165: return 88;     // KEY_PREVIOUSSONG
            case 168: return 89;     // KEY_REWIND
            case 208: return 90;     // KEY_FASTFORWARD
            case 402: return 166;    // KEY_CHANNELUP
            case 403: return 167;    // KEY_CHANNELDOWN
            case 358: return 165;    // KEY_INFO
            default: return -1;
        }
    }

    /** 首次按音量键时提示一次：接收器不支持音量键 */
    private void showVolHintOnce() {
        if (volHintShown) return;
        volHintShown = true;
        try {
            toast(R.string.vol_hint);
        } catch (Throwable ignored) { }
    }

    private void setStatus(String state, String detail) {
        getSharedPreferences(PREF, MODE_PRIVATE).edit()
                .putString("state", state)
                .putString("detail", detail)
                .putLong("time", System.currentTimeMillis())
                .apply();
        try {
            NotificationManager nm = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
            nm.notify(1, buildNotification(state));
        } catch (Throwable ignored) { }
    }

    @Override
    public IBinder onBind(Intent intent) { return null; }
}
