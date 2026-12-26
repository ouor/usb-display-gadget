/*
 * MainActivity.java — Fullscreen Android 11 USB Display receiver Activity.
 *
 * Coordinates:
 *   - Native NDK RGB565 decoder/renderer (`libdl165_android.so` via SurfaceView)
 *   - `HudOverlay` (control panel and the placeholder shown before the first picture)
 *   - `CtlClient` (localhost `:5566` USB gadget mode & EDID orientation switcher)
 *   - Sensor or fixed orientation, with the PC resolution following it
 *
 * Tap the picture to show or hide the control panel.
 */

package com.firehd10.dl165;

import android.app.Activity;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.content.res.Configuration;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.Toast;

public class MainActivity extends Activity implements SurfaceHolder.Callback, HudOverlay.Listener {

    static {
        System.loadLibrary("dl165_android");
    }

    /* Native JNI methods implemented in android-app/jni/jni_bridge.c. */
    private native void nativeStart(String host, int port);
    private native void nativeSetSurface(Surface surface);
    private native void nativeStop();
    private native String nativeGetStatus();
    private native void nativeSetContrast(int percent);
    private native void nativeRequestRedraw();

    /* Localhost DisplayLink/GUD stream bridge and USB mode-switch helper ports. */
    private static final String DEFAULT_HOST = "127.0.0.1";
    private static final int STREAM_PORT = 5565;
    private static final int CTL_PORT = 5566;

    private static final String PREFS_NAME = "dl165_prefs";
    private static final String PREF_ORIENTATION = "orientation";
    private static final String PREF_BRIGHTNESS_PCT = "brightness_pct";
    private static final String PREF_CONTRAST_PCT = "contrast_pct";

    private static final long ORIENT_DEBOUNCE_MS = 400L;
    private static final long ORIENT_RESUME_SYNC_MS = 400L;
    private static final long STATUS_POLL_MS = 200L;
    /* A mode, size or orientation change interrupts the picture for about this long. */
    private static final long PICTURE_GAP_MS = 6000L;

    private SharedPreferences prefs;
    private HudOverlay hud;
    private CtlClient ctlClient;

    private final Handler uiHandler = new Handler(Looper.getMainLooper());

    private String currentMode = "unknown";
    private String currentRes = "1280x800";
    private String daemonOrient = "landscape";
    private boolean daemonOrientKnown = false;

    /* An ActivityInfo.SCREEN_ORIENTATION_* value: FULL_SENSOR, or the one kept by the user. */
    private int orientation = ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR;
    private long lastPictureMs = -PICTURE_GAP_MS;
    private int brightnessPct = -1; /* -1 = system default (BRIGHTNESS_OVERRIDE_NONE) */
    private int contrastPct = 100;

    private String pendingOrientTarget = null;
    private final Runnable orientSyncRunnable = new Runnable() {
        @Override
        public void run() {
            final String target = pendingOrientTarget;
            pendingOrientTarget = null;
            if (target == null) {
                return;
            }
            if (daemonOrientKnown && target.equals(daemonOrient)) {
                return;
            }
            String cmd = "portrait".equals(target) ? "orient_portrait" : "orient_landscape";
            sendCtlCommand(cmd, false);
        }
    };

    /*
     * Pulling the cable closes the app, and the daemon opens it again on the next
     * connection. USB power tells that apart from a mode or orientation change,
     * which only interrupts the data.
     */
    private final BroadcastReceiver unplugReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            if (!"adb".equals(currentMode) && !"no-ctl".equals(currentMode)) {
                finishAndRemoveTask();
            }
        }
    };

    private final Runnable statusPoller = new Runnable() {
        @Override
        public void run() {
            showStreamStatus(nativeGetStatus());
            uiHandler.postDelayed(this, STATUS_POLL_MS);
        }
    };

    /* Status words are produced by android-app/jni (see stream_common.h). */
    private void showStreamStatus(String status) {
        String[] parts = status.split(" ");
        switch (parts[0]) {
            case "live":
                hud.showPicture(Integer.parseInt(parts[1]), Integer.parseInt(parts[2]),
                        Integer.parseInt(parts[3]));
                lastPictureMs = SystemClock.uptimeMillis();
                setKeepScreenOn(true);
                return;
            case "standby":
                hud.showStandby();
                lastPictureMs = SystemClock.uptimeMillis();
                break;
            case "nomem":
                hud.showPlaceholder(R.string.out_of_memory);
                break;
            default:
                if ("no-ctl".equals(currentMode)) {
                    hud.showPlaceholder(R.string.no_module);
                } else if ("adb".equals(currentMode)) {
                    hud.showPlaceholder(R.string.choose_mode);
                } else if (SystemClock.uptimeMillis() - lastPictureMs < PICTURE_GAP_MS) {
                    hud.showStandby();
                    return;
                } else if ("waiting".equals(parts[0])) {
                    hud.showPlaceholder(R.string.waiting);
                } else {
                    hud.showPlaceholder(0);
                }
                break;
        }
        setKeepScreenOn(false);
    }

    /* Like a real monitor, stay lit only while the PC provides a picture. */
    private void setKeepScreenOn(boolean on) {
        if (on) {
            getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        } else {
            getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        }
    }

    private String getWindowOrientName(Configuration cfg) {
        return (cfg.orientation == Configuration.ORIENTATION_PORTRAIT) ? "portrait" : "landscape";
    }

    private int orientChoice() {
        switch (orientation) {
            case ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE:
            case ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE:
                return HudOverlay.ORIENT_LANDSCAPE;
            case ActivityInfo.SCREEN_ORIENTATION_PORTRAIT:
            case ActivityInfo.SCREEN_ORIENTATION_REVERSE_PORTRAIT:
                return HudOverlay.ORIENT_PORTRAIT;
            default:
                return HudOverlay.ORIENT_AUTO;
        }
    }

    /* Keep the side that is up now if the tablet is already held that way. */
    private int fixedOrientation(boolean portrait) {
        int rotation = getWindowManager().getDefaultDisplay().getRotation();
        boolean nowPortrait = "portrait".equals(getWindowOrientName(getResources().getConfiguration()));
        boolean quarterTurn = rotation == Surface.ROTATION_90 || rotation == Surface.ROTATION_270;
        boolean naturalPortrait = nowPortrait != quarterTurn;
        /* Which rotations Android calls "reverse" depends on the panel's natural side. */
        boolean reverse = nowPortrait == portrait && (rotation == Surface.ROTATION_180
                || rotation == (naturalPortrait ? Surface.ROTATION_270 : Surface.ROTATION_90));
        if (portrait) {
            return reverse ? ActivityInfo.SCREEN_ORIENTATION_REVERSE_PORTRAIT
                    : ActivityInfo.SCREEN_ORIENTATION_PORTRAIT;
        }
        return reverse ? ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE
                : ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE;
    }

    /* A kept orientation counts at once: at launch the window may still be the other way up. */
    private String getTargetOrientName(Configuration cfg) {
        switch (orientChoice()) {
            case HudOverlay.ORIENT_LANDSCAPE:
                return "landscape";
            case HudOverlay.ORIENT_PORTRAIT:
                return "portrait";
            default:
                return getWindowOrientName(cfg);
        }
    }

    private void scheduleOrientSync(String targetOrient, long delayMs) {
        if (daemonOrientKnown && targetOrient.equals(daemonOrient)) {
            pendingOrientTarget = null;
            uiHandler.removeCallbacks(orientSyncRunnable);
            return;
        }
        pendingOrientTarget = targetOrient;
        uiHandler.removeCallbacks(orientSyncRunnable);
        uiHandler.postDelayed(orientSyncRunnable, delayMs);
    }

    private void applyBrightness(int pct) {
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        if (pct < 0) {
            lp.screenBrightness = WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE;
        } else {
            int clamped = Math.max(HudOverlay.BRIGHTNESS_MIN,
                    Math.min(HudOverlay.BRIGHTNESS_MAX, pct));
            lp.screenBrightness = clamped / 100.0f;
        }
        getWindow().setAttributes(lp);
    }

    private void sendCtlCommand(final String cmd, final boolean checkOrientAfter) {
        final boolean changesGadget = !"status".equals(cmd);
        if (changesGadget) {
            hud.setBusy(true);
        }
        ctlClient.send(cmd, currentMode, daemonOrient, currentRes, resp -> {
            currentMode = resp.mode;
            if (resp.hasOrient) {
                daemonOrient = resp.orient;
                daemonOrientKnown = true;
            }
            if (resp.hasRes) {
                currentRes = resp.res;
            }
            hud.updateSelection(currentMode, orientChoice(), currentRes);
            if (changesGadget) {
                hud.setBusy(false);
                if (!resp.ok) {
                    Toast.makeText(this, R.string.command_failed, Toast.LENGTH_SHORT).show();
                }
            }
            if (checkOrientAfter && resp.hasOrient) {
                String winOrient = getTargetOrientName(getResources().getConfiguration());
                if (!winOrient.equals(resp.orient)) {
                    scheduleOrientSync(winOrient, ORIENT_RESUME_SYNC_MS);
                }
            }
        });
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        orientation = prefs.getInt(PREF_ORIENTATION, ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR);
        setRequestedOrientation(orientation);
        brightnessPct = prefs.getInt(PREF_BRIGHTNESS_PCT, -1);
        contrastPct = Math.max(HudOverlay.CONTRAST_MIN, Math.min(HudOverlay.CONTRAST_MAX,
                prefs.getInt(PREF_CONTRAST_PCT, 100)));

        /* Apply persisted backlight & contrast before the first frame arrives. */
        applyBrightness(brightnessPct);
        nativeSetContrast(contrastPct);

        ctlClient = new CtlClient(DEFAULT_HOST, CTL_PORT, uiHandler);

        /* Keeps receiving while the screen is off, so the picture is there when it wakes. */
        nativeStart(DEFAULT_HOST, STREAM_PORT);

        setContentView(R.layout.main);
        ((SurfaceView) findViewById(R.id.surface)).getHolder().addCallback(this);
        hud = new HudOverlay(this, brightnessPct, contrastPct, this);
        hud.updateSelection(currentMode, orientChoice(), currentRes);

        findViewById(R.id.root).setOnClickListener(v -> {
            hud.togglePanel();
            enterImmersiveFullscreen();
        });
        enterImmersiveFullscreen();
        registerReceiver(unplugReceiver, new IntentFilter(Intent.ACTION_POWER_DISCONNECTED));
    }

    @Override
    public boolean dispatchTouchEvent(MotionEvent event) {
        hud.onTouch(event);
        return super.dispatchTouchEvent(event);
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        hud.onConfigurationChanged(newConfig);
        enterImmersiveFullscreen();
        scheduleOrientSync(getTargetOrientName(newConfig), ORIENT_DEBOUNCE_MS);
        nativeRequestRedraw();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            enterImmersiveFullscreen();
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        uiHandler.post(statusPoller);
        hud.scheduleHide();
        sendCtlCommand("status", true);
    }

    @Override
    protected void onPause() {
        uiHandler.removeCallbacks(statusPoller);
        uiHandler.removeCallbacks(orientSyncRunnable);
        pendingOrientTarget = null;
        hud.cancelTimers();
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        unregisterReceiver(unplugReceiver);
        uiHandler.removeCallbacks(statusPoller);
        uiHandler.removeCallbacks(orientSyncRunnable);
        ctlClient.shutdown();
        nativeStop();
        super.onDestroy();
    }

    @SuppressWarnings("deprecation")
    private void enterImmersiveFullscreen() {
        View decor = getWindow().getDecorView();
        decor.setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                | View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
    }

    /* --- HudOverlay.Listener --- */

    @Override
    public void onModeCommand(String cmd) {
        sendCtlCommand(cmd, false);
    }

    @Override
    public void onResolutionSelected(String preset) {
        sendCtlCommand("res_" + preset, false);
    }

    @Override
    public void onOrientationSelected(int choice) {
        orientation = (choice == HudOverlay.ORIENT_AUTO)
                ? ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR
                : fixedOrientation(choice == HudOverlay.ORIENT_PORTRAIT);
        prefs.edit().putInt(PREF_ORIENTATION, orientation).apply();
        setRequestedOrientation(orientation);
        hud.updateSelection(currentMode, orientChoice(), currentRes);
    }

    @Override
    public void onBrightnessChanged(int pct) {
        brightnessPct = pct;
        applyBrightness(brightnessPct);
    }

    @Override
    public void onBrightnessCommitted() {
        prefs.edit().putInt(PREF_BRIGHTNESS_PCT, brightnessPct).apply();
    }

    @Override
    public void onContrastChanged(int pct) {
        contrastPct = pct;
        nativeSetContrast(contrastPct);
    }

    @Override
    public void onContrastCommitted() {
        prefs.edit().putInt(PREF_CONTRAST_PCT, contrastPct).apply();
    }

    @Override
    public void onControlsReset() {
        brightnessPct = -1;
        contrastPct = 100;
        applyBrightness(brightnessPct);
        nativeSetContrast(contrastPct);
        hud.syncControls(brightnessPct, contrastPct);
        prefs.edit()
                .putInt(PREF_BRIGHTNESS_PCT, brightnessPct)
                .putInt(PREF_CONTRAST_PCT, contrastPct)
                .apply();
    }

    /* --- SurfaceHolder.Callback: hand Surface lifecycle straight to C11 NDK --- */

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        nativeSetSurface(holder.getSurface());
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        /* Force immediate redraw after rotation so static desktops update cleanly. */
        nativeRequestRedraw();
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        nativeSetSurface(null);
    }
}
