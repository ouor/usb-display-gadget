/*
 * HudOverlay.java — Control panel and "no picture yet" placeholder.
 *
 * Views come from res/layout/main.xml. While a picture is on screen the panel
 * hides itself after a few seconds; without one it stays, because it is the
 * only thing the user can act on.
 */

package com.firehd10.dl165;

import android.app.Activity;
import android.content.res.Configuration;
import android.os.Handler;
import android.os.Looper;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.widget.SeekBar;
import android.widget.TextView;

import java.util.function.IntConsumer;

final class HudOverlay {

    static final int BRIGHTNESS_MIN = 5;
    static final int BRIGHTNESS_MAX = 100;
    static final int CONTRAST_MIN = 50;
    static final int CONTRAST_MAX = 200;

    private static final int BRIGHTNESS_AUTO_THUMB = 50;
    private static final long HIDE_DELAY_MS = 4000L;
    private static final long FADE_MS = 150L;
    private static final int PANEL_MAX_WIDTH_DP = 560;
    private static final int PANEL_SIDE_MARGIN_DP = 16;

    private static final int[] MODE_IDS = {
            R.id.mode_udl, R.id.mode_gud, R.id.mode_test, R.id.mode_adb
    };
    private static final String[] MODES = {"udl", "gud", "test", "adb"};
    private static final int[] RES_IDS = {
            R.id.res_1280x800, R.id.res_1600x900, R.id.res_1920x1080, R.id.res_1920x1200
    };
    private static final String[] RESOLUTIONS = {
            "1280x800", "1600x900", "1920x1080", "1920x1200"
    };

    interface Listener {
        void onModeCommand(String cmd);
        void onResolutionSelected(String preset);
        void onAutoRotateToggled();
        void onBrightnessChanged(int pct);
        void onBrightnessCommitted();
        void onContrastChanged(int pct);
        void onContrastCommitted();
        void onControlsReset();
    }

    private final Activity activity;
    private final View panel;
    private final ViewGroup modes;
    private final ViewGroup resolutions;
    private final View autoRotateButton;
    private final View liveDot;
    private final TextView sizeText;
    private final TextView fpsText;
    private final View placeholder;
    private final TextView placeholderText;
    private final SeekBar brightness;
    private final TextView brightnessValue;
    private final SeekBar contrast;
    private final TextView contrastValue;

    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Runnable hideRunnable = () -> setPanelVisible(false);
    private boolean panelVisible = true;
    private boolean hasPicture = false;
    private boolean busy = false;

    HudOverlay(Activity activity, int brightnessPct, int contrastPct, Listener listener) {
        this.activity = activity;
        panel = activity.findViewById(R.id.panel);
        modes = activity.findViewById(R.id.modes);
        resolutions = activity.findViewById(R.id.resolutions);
        autoRotateButton = activity.findViewById(R.id.auto_rotate);
        liveDot = activity.findViewById(R.id.live_dot);
        sizeText = activity.findViewById(R.id.size);
        fpsText = activity.findViewById(R.id.fps);
        placeholder = activity.findViewById(R.id.placeholder);
        placeholderText = activity.findViewById(R.id.placeholder_text);
        brightness = activity.findViewById(R.id.brightness);
        brightnessValue = activity.findViewById(R.id.brightness_value);
        contrast = activity.findViewById(R.id.contrast);
        contrastValue = activity.findViewById(R.id.contrast_value);

        for (int i = 0; i < MODES.length; i++) {
            final String mode = MODES[i];
            activity.findViewById(MODE_IDS[i]).setOnClickListener(v -> listener.onModeCommand(mode));
        }
        for (int i = 0; i < RESOLUTIONS.length; i++) {
            final String res = RESOLUTIONS[i];
            activity.findViewById(RES_IDS[i]).setOnClickListener(v -> listener.onResolutionSelected(res));
        }
        autoRotateButton.setOnClickListener(v -> listener.onAutoRotateToggled());
        activity.findViewById(R.id.reset).setOnClickListener(v -> listener.onControlsReset());

        bindSlider(brightness, BRIGHTNESS_MIN, pct -> {
            showBrightness(pct);
            listener.onBrightnessChanged(pct);
        }, listener::onBrightnessCommitted);
        bindSlider(contrast, CONTRAST_MIN, pct -> {
            showContrast(pct);
            listener.onContrastChanged(pct);
        }, listener::onContrastCommitted);

        syncControls(brightnessPct, contrastPct);
        onConfigurationChanged(activity.getResources().getConfiguration());
    }

    private void bindSlider(SeekBar bar, int min, IntConsumer onChange, Runnable onCommit) {
        bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar b, int progress, boolean fromUser) {
                if (fromUser) {
                    onChange.accept(progress + min);
                }
            }

            @Override
            public void onStartTrackingTouch(SeekBar b) { }

            @Override
            public void onStopTrackingTouch(SeekBar b) {
                onCommit.run();
            }
        });
    }

    void onConfigurationChanged(Configuration config) {
        float density = activity.getResources().getDisplayMetrics().density;
        int widthDp = Math.min(PANEL_MAX_WIDTH_DP, config.screenWidthDp - 2 * PANEL_SIDE_MARGIN_DP);
        ViewGroup.LayoutParams lp = panel.getLayoutParams();
        lp.width = Math.round(widthDp * density);
        panel.setLayoutParams(lp);
    }

    /* --- Picture state --- */

    void showPicture(int width, int height, int fps) {
        setText(sizeText, activity.getString(R.string.size, width, height));
        setText(fpsText, activity.getString(R.string.fps, fps));
        liveDot.setVisibility(View.VISIBLE);
        placeholder.setVisibility(View.GONE);
        setHasPicture(true);
    }

    /* The PC turned this monitor off: stay black like a real one. */
    void showStandby() {
        clearStats();
        placeholder.setVisibility(View.GONE);
        setHasPicture(true);
    }

    void showPlaceholder(int textRes) {
        clearStats();
        setText(placeholderText, textRes == 0 ? "" : activity.getString(textRes));
        placeholder.setVisibility(View.VISIBLE);
        setHasPicture(false);
    }

    private void clearStats() {
        setText(sizeText, "");
        setText(fpsText, "");
        liveDot.setVisibility(View.INVISIBLE);
    }

    private void setHasPicture(boolean value) {
        if (hasPicture == value) {
            return;
        }
        hasPicture = value;
        if (!value) {
            setPanelVisible(true);
        }
        scheduleHide();
    }

    /* --- Panel visibility --- */

    void togglePanel() {
        setPanelVisible(!panelVisible || !hasPicture);
        scheduleHide();
    }

    void onTouch(MotionEvent event) {
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) {
            handler.removeCallbacks(hideRunnable);
        } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            scheduleHide();
        }
    }

    void cancelTimers() {
        handler.removeCallbacks(hideRunnable);
    }

    void scheduleHide() {
        handler.removeCallbacks(hideRunnable);
        if (panelVisible && hasPicture && !busy) {
            handler.postDelayed(hideRunnable, HIDE_DELAY_MS);
        }
    }

    private void setPanelVisible(boolean visible) {
        if (panelVisible == visible) {
            return;
        }
        panelVisible = visible;
        panel.animate().cancel();
        if (visible) {
            panel.setVisibility(View.VISIBLE);
            panel.animate().alpha(1f).setDuration(FADE_MS).withEndAction(null);
        } else {
            /* GONE, not just transparent, so the picture gets a hardware layer to itself. */
            panel.animate().alpha(0f).setDuration(FADE_MS)
                    .withEndAction(() -> panel.setVisibility(View.GONE));
        }
    }

    /* --- Control state --- */

    void updateSelection(String mode, boolean autoRotate, String resolution) {
        for (int i = 0; i < MODES.length; i++) {
            activity.findViewById(MODE_IDS[i]).setSelected(MODES[i].equals(mode));
        }
        for (int i = 0; i < RESOLUTIONS.length; i++) {
            activity.findViewById(RES_IDS[i]).setSelected(RESOLUTIONS[i].equals(resolution));
        }
        autoRotateButton.setSelected(autoRotate);
    }

    /* Block mode and resolution taps while the gadget is being reconfigured. */
    void setBusy(boolean value) {
        busy = value;
        for (ViewGroup group : new ViewGroup[] {modes, resolutions}) {
            group.setAlpha(value ? 0.5f : 1f);
            for (int i = 0; i < group.getChildCount(); i++) {
                group.getChildAt(i).setEnabled(!value);
            }
        }
        scheduleHide();
    }

    void syncControls(int brightnessPct, int contrastPct) {
        brightness.setProgress((brightnessPct < 0 ? BRIGHTNESS_AUTO_THUMB : brightnessPct) - BRIGHTNESS_MIN);
        contrast.setProgress(contrastPct - CONTRAST_MIN);
        showBrightness(brightnessPct);
        showContrast(contrastPct);
    }

    private void showBrightness(int pct) {
        setText(brightnessValue, pct < 0
                ? activity.getString(R.string.auto)
                : activity.getString(R.string.percent, pct));
    }

    private void showContrast(int pct) {
        setText(contrastValue, activity.getString(R.string.percent, pct));
    }

    /* Avoid relayout (and an extra composition over the picture) when nothing changed. */
    private static void setText(TextView view, String text) {
        if (!text.contentEquals(view.getText())) {
            view.setText(text);
        }
    }
}
