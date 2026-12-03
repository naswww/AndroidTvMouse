package com.tv.remotemouse.v2;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.os.Build;

/** 开机自启 / 覆盖升级后自动重新接管遥控。 */
public class BootReceiver extends BroadcastReceiver {
    @Override
    public void onReceive(Context ctx, Intent intent) {
        String a = intent == null ? null : intent.getAction();
        if (!Intent.ACTION_BOOT_COMPLETED.equals(a)
                && !"android.intent.action.LOCKED_BOOT_COMPLETED".equals(a)
                && !Intent.ACTION_MY_PACKAGE_REPLACED.equals(a)) return;
        Intent i = new Intent(ctx, MouseService.class);
        i.setAction(MouseService.ACTION_TAKEOVER);
        i.putExtra(MouseService.EXTRA_START_PAUSED, MainActivity.startPaused(ctx));
        // 光标自检：开机注入一小段位移让光标闪现，证明链路正常；模式仍保持遥控。
        // 点 App 图标走的是 MainActivity.ensureDaemon()，不带此参数且强制 ACTIVE。
        i.putExtra(MouseService.EXTRA_AUTOTEST, 3);
        if (Build.VERSION.SDK_INT >= 26) ctx.startForegroundService(i);
        else ctx.startService(i);
    }
}
