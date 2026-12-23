// SPDX-License-Identifier: GPL-2.0-or-later
package io.github.harryl0l.chameleon;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.ActivityInfo;
import android.content.res.ColorStateList;
import android.content.res.Configuration;
import android.graphics.Color;
import android.graphics.Rect;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.InsetDrawable;
import android.graphics.drawable.LayerDrawable;
import android.graphics.drawable.StateListDrawable;
import android.hardware.display.DisplayManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.TypedValue;
import android.view.Display;
import android.view.DisplayCutout;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.PointerIcon;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.view.inputmethod.InputMethodManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.ImageButton;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;
import android.widget.Toast;

import java.util.Collections;
import java.util.List;

/**
 * Full-screen SurfaceView. The native presenter attaches an ASurfaceControl to
 * it and shows AHardwareBuffers from a Termux process (for KWin, after one GPU
 * copy; see presenter.cpp), over a socket the Termux broker hands over
 * (BrokerLink).
 *
 * Input goes back over the same socket: touches (direct or as a trackpad),
 * mouse, hardware keys and the Android keyboard. A small toolbar in the top
 * corner opens the keyboard and the settings.
 *
 * The surface's size goes to the producer too; the KWin shim makes KWin's
 * screen follow it, so rotating the phone (and, if enabled, opening the
 * keyboard, which shrinks the surface) resizes the desktop.
 */
public class PresenterActivity extends Activity
        implements SurfaceHolder.Callback, DisplayManager.DisplayListener {
    static {
        System.loadLibrary("chameleon_presenter");
    }

    private static native void nativeStart();
    private static native void nativeSurfaceCreated(Object surface);
    private static native void nativeSurfaceChanged(int width, int height, int windowWidth, int windowHeight,
            int refreshMilliHz);
    private static native void nativeSurfaceDestroyed();
    private static native void nativeSetFrameRateVote(float hz);
    // nativeStatus(), as presenter.cpp has them.
    private static final int STATUS_SHOWING = 0, STATUS_WAITING = 1, STATUS_CONNECTED = 2, STATUS_STUCK = 3,
            STATUS_MISMATCH = 4;
    private static native int nativeStatus();
    private static native boolean nativeLostProducer();
    /** A connection from KWin's shim, passed on by the Termux broker (BrokerLink). */
    static native void nativeConnection(int fd);
    private static native boolean nativeScreenOff();

    private static final String PREFS = "chameleon";
    private static final String PREF_MODE = "input_mode";
    private static final String PREF_BACK = "back_key";
    private static final String PREF_ORIENTATION = "orientation";
    private static final String PREF_KEYBOARD_RESIZE = "keyboard_resize";
    private static final String PREF_EXTRA_KEYS = "extra_keys";
    private static final String PREF_CLIPBOARD = "clipboard_sharing";
    private static final String PREF_TOUR_SEEN = "tour_seen";
    private static final String PREF_KEYS_TIP_SEEN = "keys_tip_seen";

    private static final String REPO = "https://github.com/HarryL0L/Project-Chameleon/";
    private static final String SETUP_URL = REPO + "blob/main/README.md#getting-started";
    private static final String FAQ_URL = REPO + "blob/main/docs/FAQ.md";

    /** The activity while its window has focus, for KeyService (main thread). */
    static PresenterActivity sFocused;

    private static boolean sStarted;
    private int mWidth, mHeight;
    private TextView mWakeHint;
    private Overlay mMessage;
    private int mMessageTitle; // the message shown; 0 for none
    private int mPolls;        // status polls in a row with the same status
    private int mLastStatus;
    private SurfaceView mSurface;
    private int mImeBottom;
    private List<Rect> mCutouts = Collections.emptyList();
    private SharedPreferences mPrefs;
    private ClipboardShare mClipboard;
    private TouchInput mTouch;
    private final KeyInput mKeys = new KeyInput();
    private ImeView mImeView;
    private FloatingMenu mMenu;
    private ImageButton mKeyboardButton, mSettingsButton;
    private Overlay mTour; // while it is shown
    private int mTourStep;
    private HorizontalScrollView mExtraKeys;
    private Button mCtrlKey, mAltKey;
    private boolean mKeyboardShown;
    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private final Runnable mStatusPoll = new Runnable() {
        @Override
        public void run() {
            boolean off = nativeScreenOff();
            mWakeHint.setVisibility(off ? View.VISIBLE : View.GONE);
            int status = nativeStatus(); // also asks the desktop whether it is there
            updateMessage(off ? STATUS_SHOWING : status);
            mHandler.postDelayed(this, 500);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        // Let content use the notch area instead of leaving a black strip when
        // the bars are hidden (minSdk 29, so SHORT_EDGES always exists).
        WindowManager.LayoutParams attrs = getWindow().getAttributes();
        attrs.layoutInDisplayCutoutMode = Build.VERSION.SDK_INT >= Build.VERSION_CODES.R
                ? WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
                : WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        getWindow().setAttributes(attrs);
        // Android 10 lays the content out behind the bars through the flags
        // of hideSystemBars() instead.
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R)
            getWindow().setDecorFitsSystemWindows(false);
        // Bars are hidden through WindowInsetsController (Android 10: the
        // system UI flags) instead, and without FLAG_FULLSCREEN the keyboard's
        // insets are reported. The window itself is not resized;
        // updateSurfaceArea() decides what the keyboard does.
        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN);
        getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);

        requestHighestRefreshRate();

        mPrefs = getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        mTouch = new TouchInput();
        mClipboard = ClipboardShare.get(this);
        applyInputPrefs();
        applyOrientation();

        SurfaceView view = new SurfaceView(this);
        mSurface = view;
        view.getHolder().addCallback(this);
        view.setOnTouchListener(mTouch);
        view.setOnGenericMotionListener(mTouch);
        TouchInput.unbuffered(view);
        // KWin draws its own cursor in the frames; Android's would be a second one.
        view.setPointerIcon(PointerIcon.getSystemIcon(this, PointerIcon.TYPE_NULL));
        // KWin turned its screen off (idle): a tap wakes it. The tap is ours,
        // so it can't click whatever is under the finger.
        mWakeHint = new TextView(this);
        mWakeHint.setText(R.string.screen_off);
        mWakeHint.setTextColor(Color.LTGRAY);
        mWakeHint.setTextSize(16);
        mWakeHint.setGravity(Gravity.CENTER);
        mWakeHint.setBackgroundColor(Color.BLACK);
        mWakeHint.setVisibility(View.GONE);
        mWakeHint.setOnClickListener(v -> wakeScreen());
        mWakeHint.setOnGenericMotionListener((v, e) -> { // a mouse
            wakeScreen();
            return true;
        });
        mMessage = new Overlay(this, accentColor());
        mMessage.setVisibility(View.GONE);
        mImeView = new ImeView(this, mKeys);
        // A captured mouse goes to the focused view: the soft keyboard's
        // view usually holds the focus, else the surface.
        view.setOnCapturedPointerListener(mTouch);
        mImeView.setOnCapturedPointerListener(mTouch);
        TouchInput.unbuffered(mImeView);
        FrameLayout root = new FrameLayout(this);
        root.addView(view, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));
        root.addView(mWakeHint, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));
        root.addView(mMessage, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));
        root.addView(mImeView, new FrameLayout.LayoutParams(1, 1));
        mKeyboardButton = toolbarButton(R.drawable.ic_keyboard, R.string.keyboard, v -> toggleKeyboard());
        mSettingsButton = toolbarButton(R.drawable.ic_tune, R.string.settings, v -> showSettings());
        mMenu = new FloatingMenu(this, mPrefs, mKeyboardButton, mSettingsButton);
        root.addView(buildExtraKeys(), new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.BOTTOM));
        // Last, so it stays above the extra keys.
        root.addView(mMenu, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.TOP | Gravity.START));
        // Not from inside the layout pass: the surface's size follows the row's.
        mExtraKeys.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> v.post(this::updateSurfaceArea));
        root.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> v.post(this::updateMenuInsets));
        mMenu.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> v.post(() -> {
            if (mTour != null)
                mTour.updateTarget();
        }));
        setContentView(root);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            // Touches and the mouse as they come, not batched once per frame:
            // each event carries its own time (TouchInput), so the desktop
            // gets them sooner and still evenly spaced. Once attached, so the
            // request reaches the window.
            int sources = InputDevice.SOURCE_CLASS_POINTER | InputDevice.SOURCE_CLASS_TRACKBALL;
            view.post(() -> {
                view.requestUnbufferedDispatch(sources);
                mImeView.requestUnbufferedDispatch(sources); // the captured mouse, while it has the focus
            });
        }
        root.setOnApplyWindowInsetsListener((v, insets) -> {
            onInsets(insets);
            return insets;
        });
        mKeys.setLatchListener((ctrl, alt) -> {
            mCtrlKey.setActivated(ctrl);
            mAltKey.setActivated(alt);
        });

        if (!sStarted) {
            nativeStart(); // serves the connections the Termux broker passes on
            BrokerLink.listen(this);
            sStarted = true;
        }
    }

    // ---- what the app says ----

    /** A card while there is no working desktop, and the first time the tour. */
    private void updateMessage(int status) {
        mPolls = status == mLastStatus ? mPolls + 1 : 1;
        mLastStatus = status;
        switch (status) {
            case STATUS_SHOWING:
                showMessage(0, 0, false);
                if (mTour == null)
                    showKeysTip();
                break;
            case STATUS_WAITING:
                // The session's service went first: at a logout the session
                // follows in a moment; else the desktop has lost it.
                if (!BrokerLink.sessionRuns())
                    showMessage(R.string.start_title, R.string.start_waiting, true,
                            link(R.string.setup_guide, SETUP_URL), link(R.string.more_help_faq, FAQ_URL));
                else if (nativeLostProducer())
                    showMessage(R.string.stopped_title, R.string.stopped, false,
                            link(R.string.more_help, FAQ_URL + "#the-desktop-stops-by-itself"));
                // A running session connects within moments of the app's start.
                if (mPolls > 3 && mMessageTitle == R.string.start_title && mTour == null
                        && !mPrefs.getBoolean(PREF_TOUR_SEEN, false))
                    startTour();
                break;
            case STATUS_CONNECTED:
                // Back in front of a running desktop it lasts a moment only.
                if (mMessageTitle != 0 || mPolls > 3)
                    showMessage(R.string.start_title, R.string.start_connected, true);
                break;
            case STATUS_STUCK:
                showMessage(R.string.stuck_title, R.string.stuck, false);
                break;
            case STATUS_MISMATCH:
                showMessage(R.string.update_title, R.string.update, true,
                        link(R.string.update_get, REPO + "releases/latest"));
                break;
        }
    }

    /** One link of a message. */
    private static final class Link {
        final int text;
        final String url;

        Link(int text, String url) {
            this.text = text;
            this.url = url;
        }
    }

    private static Link link(int text, String url) {
        return new Link(text, url);
    }

    /** title 0: none. page: on black, else in a box over the dimmed desktop. */
    private void showMessage(int title, int text, boolean page, Link... links) {
        if (title == mMessageTitle && Integer.valueOf(text).equals(mMessage.getTag()))
            return;
        boolean fade = mMessageTitle == 0;
        mMessageTitle = title;
        mMessage.setTag(text);
        if (title == 0) {
            mMessage.setVisibility(View.GONE);
            return;
        }
        mMessage.configure(page, false);
        mMessage.card.fill(title, text, !page, true);
        if (links.length > 0) {
            LinearLayout row = mMessage.card.row();
            for (Link l : links) {
                if (row.getChildCount() > 0)
                    row.addView(mMessage.card.text(R.string.dot, 14, Color.LTGRAY));
                row.addView(mMessage.card.link(l.text, () -> open(l.url)));
            }
        }
        mSurface.releasePointerCapture(); // the mouse, for the links
        if (fade)
            mMessage.fadeIn();
    }

    private void open(String url) {
        try {
            startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(url)));
        } catch (ActivityNotFoundException e) { // no browser
            Toast.makeText(this, url, Toast.LENGTH_LONG).show();
        }
    }

    private void startTour() {
        if (mTour != null)
            return;
        if (mKeyboardShown)
            toggleKeyboard();
        mSurface.releasePointerCapture(); // the mouse, for the tour's buttons
        mTour = new Overlay(this, accentColor());
        mTour.configure(false, true);
        mMessage.card.setVisibility(View.INVISIBLE); // one card at a time
        ((FrameLayout) mSurface.getParent()).addView(mTour, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        showTourStep(0);
        mTour.fadeIn();
    }

    /** A step before the first or after the last ends the tour. */
    private void showTourStep(int step) {
        int[] titles = {R.string.tour_menu_title, R.string.tour_touch_title, R.string.tour_keyboard_title,
                R.string.settings};
        int[] texts = {R.string.tour_menu, R.string.tour_touch, R.string.tour_keyboard, R.string.tour_settings};
        View[] targets = {mMenu, null, mKeyboardButton, mSettingsButton};
        if (step < 0 || step >= titles.length) {
            mPrefs.edit().putBoolean(PREF_TOUR_SEEN, true).apply();
            mMenu.pin(false);
            ((FrameLayout) mSurface.getParent()).removeView(mTour);
            mTour = null;
            mMessage.card.setVisibility(View.VISIBLE);
            return;
        }
        mTourStep = step;
        boolean last = step == titles.length - 1;
        Card card = mTour.card.fill(titles[step], texts[step], true, false);
        if (step == 1)
            card.row().addView(modeChoice(Color.WHITE, () -> {}));
        LinearLayout row = card.row();
        row.getLayoutParams().width = LinearLayout.LayoutParams.MATCH_PARENT;
        TextView count = card.text(0, 13, 0x99ffffff);
        count.setText(getString(R.string.tour_count, step + 1, titles.length));
        row.addView(count, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1));
        if (!last)
            row.addView(card.button(R.string.tour_skip, Color.TRANSPARENT, Color.WHITE,
                    () -> showTourStep(titles.length)));
        Runnable next = () -> showTourStep(step + 1);
        row.addView(card.button(last ? R.string.tour_done : R.string.tour_next, accentColor(),
                onColor(accentColor()), next));
        mMenu.pin(step >= 2);
        mTour.setTarget(targets[step], next);
    }

    /** Once, with a hardware keyboard there: Alt+Tab needs KeyService. */
    private void showKeysTip() {
        if (getResources().getConfiguration().keyboard != Configuration.KEYBOARD_QWERTY
                || mPrefs.getBoolean(PREF_KEYS_TIP_SEEN, false) || KeyService.sOn || !hasHardwareKeyboard())
            return;
        mPrefs.edit().putBoolean(PREF_KEYS_TIP_SEEN, true).apply();
        FrameLayout root = (FrameLayout) mSurface.getParent();
        Card tip = new Card(this, accentColor()).fill(R.string.keys_tip_title, R.string.keys_tip, true, false);
        Runnable gone = () -> root.removeView(tip);
        tip.row().addView(tip.link(R.string.keys_tip_open, () -> {
            gone.run();
            showSettings();
        }));
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        lp.setMargins(dp(16), 0, dp(16), dp(64)); // above a desktop's panel
        root.addView(tip, lp);
        mSurface.releasePointerCapture(); // the mouse, for the link
        mHandler.postDelayed(gone, 10_000);
    }

    private static boolean hasHardwareKeyboard() {
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d != null && !d.isVirtual() && d.isExternal()
                    && d.getKeyboardType() == InputDevice.KEYBOARD_TYPE_ALPHABETIC)
                return true;
        }
        return false;
    }

    // ---- toolbar, keyboard and extra keys ----

    private int dp(float v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }

    private ImageButton toolbarButton(int icon, int description, View.OnClickListener onClick) {
        ImageButton b = new ImageButton(this);
        b.setImageResource(icon);
        b.setBackgroundResource(R.drawable.toolbar_button);
        b.setContentDescription(getString(description));
        b.setFocusable(false);
        b.setOnClickListener(onClick);
        return b;
    }

    private Button extraKey(LinearLayout row, String label, Runnable action) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setTextColor(Color.WHITE);
        b.setTextSize(14);
        b.setBackgroundResource(R.drawable.extra_key);
        b.setFocusable(false);
        b.setMinWidth(dp(48));
        b.setMinimumWidth(dp(48));
        b.setMinHeight(dp(40));
        b.setMinimumHeight(dp(40));
        b.setPadding(dp(8), 0, dp(8), 0);
        b.setOnClickListener(v -> action.run());
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, dp(40));
        lp.setMargins(dp(3), dp(4), dp(3), dp(4));
        row.addView(b, lp);
        return b;
    }

    private View buildExtraKeys() {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(dp(4), 0, dp(4), 0);
        extraKey(row, "Esc", () -> mKeys.tapKey(KeyInput.KEY_ESC, 0));
        extraKey(row, "Tab", () -> mKeys.tapKey(KeyInput.KEY_TAB, 0));
        mCtrlKey = extraKey(row, "Ctrl", mKeys::toggleCtrl);
        mAltKey = extraKey(row, "Alt", mKeys::toggleAlt);
        extraKey(row, "\u2190", () -> mKeys.tapKey(KeyInput.KEY_LEFT, 0));
        extraKey(row, "\u2193", () -> mKeys.tapKey(KeyInput.KEY_DOWN, 0));
        extraKey(row, "\u2191", () -> mKeys.tapKey(KeyInput.KEY_UP, 0));
        extraKey(row, "\u2192", () -> mKeys.tapKey(KeyInput.KEY_RIGHT, 0));
        extraKey(row, "Home", () -> mKeys.tapKey(KeyInput.KEY_HOME, 0));
        extraKey(row, "End", () -> mKeys.tapKey(KeyInput.KEY_END, 0));
        extraKey(row, "PgUp", () -> mKeys.tapKey(KeyInput.KEY_PAGEUP, 0));
        extraKey(row, "PgDn", () -> mKeys.tapKey(KeyInput.KEY_PAGEDOWN, 0));
        mExtraKeys = new HorizontalScrollView(this);
        mExtraKeys.setBackgroundColor(0xE6202124);
        mExtraKeys.setHorizontalScrollBarEnabled(false);
        mExtraKeys.addView(row);
        mExtraKeys.setVisibility(View.GONE);
        return mExtraKeys;
    }

    private void toggleKeyboard() {
        InputMethodManager imm = getSystemService(InputMethodManager.class);
        if (mKeyboardShown) {
            imm.hideSoftInputFromWindow(mImeView.getWindowToken(), 0);
            setKeyboardShown(false);
        } else {
            mImeView.requestFocus();
            imm.showSoftInput(mImeView, InputMethodManager.SHOW_IMPLICIT);
            setKeyboardShown(true);
        }
    }

    private void setKeyboardShown(boolean shown) {
        mKeyboardShown = shown;
        boolean extraKeys = shown && mPrefs.getBoolean(PREF_EXTRA_KEYS, true);
        mExtraKeys.setVisibility(extraKeys ? View.VISIBLE : View.GONE);
        updateSurfaceArea();
    }

    /**
     * With "shrink the desktop above the keyboard", the surface ends above the
     * keyboard and the extra keys; its new size reaches KWin as a new screen
     * size. Otherwise the keyboard covers the bottom of the desktop.
     */
    private void updateSurfaceArea() {
        int bottom = 0;
        if (mKeyboardShown && mPrefs.getBoolean(PREF_KEYBOARD_RESIZE, true)) {
            bottom = mImeBottom;
            if (mExtraKeys.getVisibility() == View.VISIBLE)
                bottom += mExtraKeys.getHeight();
            // A full-size keyboard in landscape can leave a strip a couple of
            // hundred pixels tall, shorter than Plasma's panel. Below 40% of
            // the window the keyboard covers the desktop instead.
            View root = (View) mSurface.getParent();
            int height = root != null ? root.getHeight() : 0;
            if (height > 0 && height - bottom < height * 2 / 5)
                bottom = 0;
        }
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) mSurface.getLayoutParams();
        if (lp == null || lp.bottomMargin == bottom)
            return;
        lp.bottomMargin = bottom;
        mSurface.setLayoutParams(lp);
    }

    private void applyOrientation() {
        switch (mPrefs.getString(PREF_ORIENTATION, "auto")) {
            case "portrait":
                setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_USER_PORTRAIT);
                break;
            case "landscape":
                setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_USER_LANDSCAPE);
                break;
            default:
                // Follows the sensor unless the user locked rotation.
                setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_FULL_USER);
                break;
        }
    }

    /** Keeps the menu clear of the camera cutouts, the keyboard and the extra keys. */
    private void updateMenuInsets() {
        int bottom = mImeBottom + (mExtraKeys.getVisibility() == View.VISIBLE ? mExtraKeys.getHeight() : 0);
        mMenu.setObstacles(bottom, mCutouts);
    }

    /** Keeps the menu clear of the cutout and the extra keys above the IME. */
    private void onInsets(WindowInsets insets) {
        DisplayCutout cutout = insets.getDisplayCutout();
        mCutouts = cutout != null ? cutout.getBoundingRects() : Collections.emptyList();
        boolean imeVisible;
        int imeBottom;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            imeVisible = insets.isVisible(WindowInsets.Type.ime());
            imeBottom = insets.getInsets(WindowInsets.Type.ime()).bottom;
        } else {
            // Android 10 has no inset of the keyboard's own. The bottom inset
            // is the keyboard's or, until the bars are hidden, the navigation
            // bar's, which is never a sixth of the window.
            imeBottom = insets.getSystemWindowInsetBottom();
            imeVisible = imeBottom > 0 && imeBottom * 6 > mSurface.getRootView().getHeight();
            if (!imeVisible)
                imeBottom = 0;
        }
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) mExtraKeys.getLayoutParams();
        if (lp.bottomMargin != imeBottom) {
            lp.bottomMargin = imeBottom;
            mExtraKeys.setLayoutParams(lp);
        }
        mImeBottom = imeBottom;
        updateMenuInsets();
        if (imeVisible != mKeyboardShown)
            setKeyboardShown(imeVisible); // e.g. closed with the keyboard's own button
        else
            updateSurfaceArea();
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (TouchInput.mouseBackKey(event))
            return true;
        int code = event.getKeyCode();
        switch (code) {
            case KeyEvent.KEYCODE_VOLUME_UP:
            case KeyEvent.KEYCODE_VOLUME_DOWN:
            case KeyEvent.KEYCODE_VOLUME_MUTE:
            case KeyEvent.KEYCODE_POWER:
            case KeyEvent.KEYCODE_APP_SWITCH:
            case KeyEvent.KEYCODE_HOME:
                return super.dispatchKeyEvent(event);
            case KeyEvent.KEYCODE_BACK:
                if (mTour != null) {
                    if (event.getAction() == KeyEvent.ACTION_UP)
                        showTourStep(mTourStep - 1);
                } else if (!backLeavesApp()) {
                    if (event.getRepeatCount() == 0) {
                        InputSender.time(event.getEventTime() * 1_000_000L);
                        InputSender.key(KeyInput.KEY_ESC, event.getAction() == KeyEvent.ACTION_DOWN);
                    }
                } else if (event.getAction() == KeyEvent.ACTION_UP) {
                    moveTaskToBack(true);
                }
                return true;
        }
        return mKeys.onKeyEvent(event) || super.dispatchKeyEvent(event);
    }

    /**
     * A key KeyService saw before Android's shortcuts: a hardware keyboard's
     * keys are handled as if delivered to the window, except the ones
     * Android keeps (volume, power...). Returns true if it was taken.
     */
    boolean onShortcutKey(KeyEvent event) {
        if (!KeyInput.isHardwareKey(event))
            return false;
        switch (event.getKeyCode()) {
            case KeyEvent.KEYCODE_VOLUME_UP:
            case KeyEvent.KEYCODE_VOLUME_DOWN:
            case KeyEvent.KEYCODE_VOLUME_MUTE:
            case KeyEvent.KEYCODE_POWER:
            case KeyEvent.KEYCODE_APP_SWITCH:
            case KeyEvent.KEYCODE_HOME:
                return false;
        }
        dispatchKeyEvent(event);
        return true;
    }

    /** Wakes KWin's screen like a mouse would: the pointer a pixel right and back. */
    private void wakeScreen() {
        InputSender.time(0);
        InputSender.mouseMotion(1, 0);
        InputSender.mouseMotion(-1, 0);
        mWakeHint.setVisibility(View.GONE); // back if the screen stays off
    }

    // ---- settings ----

    private void applyInputPrefs() {
        mTouch.configure(isTrackpad() ? TouchInput.Mode.TRACKPAD : TouchInput.Mode.DIRECT);
        mClipboard.setEnabled(mPrefs.getBoolean(PREF_CLIPBOARD, true));
    }

    private boolean isTrackpad() {
        return "trackpad".equals(mPrefs.getString(PREF_MODE, "direct"));
    }

    private boolean backLeavesApp() {
        return "leave".equals(mPrefs.getString(PREF_BACK, "escape"));
    }

    /** A rounded card with a heading, added to box; the section's rows go into it. */
    private LinearLayout settingsCard(LinearLayout box, int heading) {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(16), dp(12), dp(16), dp(8));
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(dp(20));
        bg.setColor(accentColor() & 0x00ffffff | 0x1f000000);
        card.setBackground(bg);
        TextView t = new TextView(this);
        t.setText(heading);
        t.setAllCaps(true);
        t.setTextSize(12);
        t.setTextColor(accentColor());
        t.setPadding(0, 0, 0, dp(4));
        card.addView(t);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(12);
        box.addView(card, lp);
        return card;
    }

    private TextView settingsHint(int text) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextSize(13);
        t.setAlpha(0.7f);
        t.setPadding(0, 0, 0, dp(6));
        return t;
    }

    /** A label on the left, its control on the right. */
    private LinearLayout settingsRow(TextView label, View control) {
        LinearLayout row = new LinearLayout(this);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setMinimumHeight(dp(48));
        row.addView(label, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        row.addView(control);
        return row;
    }

    private LinearLayout settingsRow(int label, View control) {
        TextView t = new TextView(this);
        t.setText(label);
        t.setTextSize(16);
        return settingsRow(t, control);
    }

    /** Saved and applied at once. Drawn like a Material 3 switch: an outlined
     *  track with a small dot when off, a filled one with a checked dot when on. */
    private Switch settingsSwitch(String pref) {
        Switch s = new Switch(this);
        int accent = accentColor();
        int outline = new TextView(this).getCurrentTextColor() & 0x00ffffff | 0x99000000;

        GradientDrawable trackOn = new GradientDrawable();
        trackOn.setCornerRadius(dp(16));
        trackOn.setSize(dp(52), dp(32));
        trackOn.setColor(accent);
        GradientDrawable trackOff = new GradientDrawable();
        trackOff.setCornerRadius(dp(16));
        trackOff.setSize(dp(52), dp(32));
        trackOff.setStroke(dp(2), outline);
        StateListDrawable track = new StateListDrawable();
        track.addState(new int[] {android.R.attr.state_checked}, trackOn);
        track.addState(new int[0], trackOff);

        GradientDrawable dotOn = new GradientDrawable();
        dotOn.setShape(GradientDrawable.OVAL);
        dotOn.setSize(dp(24), dp(24));
        dotOn.setColor(onColor(accent));
        Drawable check = getDrawable(R.drawable.ic_check).mutate();
        check.setTint(accent);
        LayerDrawable thumbOn = new LayerDrawable(new Drawable[] {dotOn, check});
        // The thumb is 26 dp wide, as a switch is at least twice its thumb's
        // width: the dots sit off-centre in it to land where Material 3 puts them.
        thumbOn.setLayerInset(0, 0, dp(4), dp(2), dp(4));
        thumbOn.setLayerInset(1, dp(4), dp(8), dp(6), dp(8));
        GradientDrawable dotOff = new GradientDrawable();
        dotOff.setShape(GradientDrawable.OVAL);
        dotOff.setSize(dp(16), dp(16));
        dotOff.setColor(outline);
        LayerDrawable thumbOff = new LayerDrawable(new Drawable[] {dotOff});
        thumbOff.setLayerInset(0, dp(8), dp(8), dp(2), dp(8));
        StateListDrawable thumb = new StateListDrawable();
        thumb.addState(new int[] {android.R.attr.state_checked}, thumbOn);
        thumb.addState(new int[0], thumbOff);

        s.setTrackDrawable(track);
        s.setThumbDrawable(thumb);
        s.setSwitchMinWidth(dp(52));
        s.setChecked(mPrefs.getBoolean(pref, true));
        s.setOnCheckedChangeListener((v, on) -> {
            mPrefs.edit().putBoolean(pref, on).apply();
            applySettings();
        });
        return s;
    }

    /** Two or three side-by-side buttons, one of them selected; returns the group. */
    private RadioGroup settingsChoice(int[] labels, String[] values, String current, OnChoice onChoice) {
        return settingsChoice(labels, values, current, new TextView(this).getCurrentTextColor(), onChoice);
    }

    private RadioGroup settingsChoice(int[] labels, String[] values, String current, int textColor,
            OnChoice onChoice) {
        RadioGroup group = new RadioGroup(this);
        group.setOrientation(LinearLayout.HORIZONTAL);
        int accent = accentColor();
        ColorStateList text = new ColorStateList(
                new int[][] {{android.R.attr.state_checked}, {}},
                new int[] {onColor(accent), textColor});
        for (int i = 0; i < labels.length; i++) {
            RadioButton b = new RadioButton(this);
            b.setText(labels[i]);
            b.setId(View.generateViewId());
            b.setTag(values[i]);
            b.setButtonDrawable(null);
            b.setTextColor(text);
            b.setGravity(Gravity.CENTER);
            b.setPadding(dp(12), dp(6), dp(12), dp(6));
            GradientDrawable on = new GradientDrawable();
            on.setCornerRadius(dp(16));
            on.setColor(accent);
            GradientDrawable off = new GradientDrawable();
            off.setCornerRadius(dp(16));
            off.setStroke(dp(1), accent);
            StateListDrawable bg = new StateListDrawable();
            bg.addState(new int[] {android.R.attr.state_checked}, on);
            bg.addState(new int[0], off);
            b.setBackground(bg);
            RadioGroup.LayoutParams lp = new RadioGroup.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT);
            if (i > 0)
                lp.setMarginStart(dp(6));
            group.addView(b, lp);
            if (values[i].equals(current))
                group.check(b.getId());
        }
        group.setOnCheckedChangeListener((g, id) -> onChoice.chosen((String) g.findViewById(id).getTag()));
        return group;
    }

    private interface OnChoice {
        void chosen(String value);
    }

    /** Direct or trackpad. */
    private RadioGroup modeChoice(int textColor, Runnable changed) {
        return settingsChoice(
                new int[] {R.string.mode_direct, R.string.mode_trackpad}, new String[] {"direct", "trackpad"},
                isTrackpad() ? "trackpad" : "direct", textColor, value -> {
                    mPrefs.edit().putString(PREF_MODE, value).apply();
                    applySettings();
                    changed.run();
                });
    }

    /** A row's button, shaped like an unselected choice button. */
    private Button settingsButton(int text, Runnable action) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(TypedValue.COMPLEX_UNIT_PX, new RadioButton(this).getTextSize());
        b.setTextColor(new TextView(this).getCurrentTextColor());
        b.setStateListAnimator(null); // no shadow
        b.setMinHeight(0);
        b.setMinimumHeight(0);
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setPadding(dp(12), dp(6), dp(12), dp(6));
        GradientDrawable outline = new GradientDrawable();
        outline.setCornerRadius(dp(16));
        outline.setStroke(dp(1), accentColor());
        b.setBackground(outline);
        b.setOnClickListener(v -> action.run());
        return b;
    }

    private int accentColor() {
        TypedValue v = new TypedValue();
        return getTheme().resolveAttribute(android.R.attr.colorAccent, v, true) ? v.data : 0xff4f8ef7;
    }

    /** Black or white, whichever reads better on color. */
    private static int onColor(int color) {
        double l = 0.299 * Color.red(color) + 0.587 * Color.green(color) + 0.114 * Color.blue(color);
        return l > 150 ? 0xff1b1b1f : Color.WHITE;
    }

    private void applySettings() {
        applyInputPrefs();
        applyOrientation();
        setKeyboardShown(mKeyboardShown); // the extra keys, and the surface's area
    }

    /** Every change is saved and applied as it is made. */
    private void showSettings() {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(16), 0, dp(16), dp(8));

        LinearLayout touch = settingsCard(box, R.string.touch_input);
        TextView modeHint = settingsHint(isTrackpad() ? R.string.mode_trackpad_hint : R.string.mode_direct_hint);
        touch.addView(settingsRow(R.string.input_mode, modeChoice(new TextView(this).getCurrentTextColor(), () ->
                modeHint.setText(isTrackpad() ? R.string.mode_trackpad_hint : R.string.mode_direct_hint))));
        touch.addView(modeHint);

        LinearLayout keys = settingsCard(box, R.string.keys);
        keys.addView(settingsRow(R.string.back_button, settingsChoice(
                new int[] {R.string.back_escape, R.string.back_leave}, new String[] {"escape", "leave"},
                backLeavesApp() ? "leave" : "escape", value -> {
                    mPrefs.edit().putString(PREF_BACK, value).apply();
                    applySettings();
                })));
        keys.addView(settingsRow(R.string.extra_keys, settingsSwitch(PREF_EXTRA_KEYS)));
        keys.addView(settingsRow(R.string.shortcuts, settingsButton(R.string.open, () -> startActivity(
                new Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)))));
        keys.addView(settingsHint(R.string.shortcuts_hint));

        LinearLayout screen = settingsCard(box, R.string.screen);
        // Three choices don't fit beside the label: they go below it.
        TextView orientationLabel = new TextView(this);
        orientationLabel.setText(R.string.orientation);
        orientationLabel.setTextSize(16);
        orientationLabel.setPadding(0, dp(12), 0, dp(8));
        screen.addView(orientationLabel);
        screen.addView(settingsChoice(
                new int[] {R.string.orientation_auto, R.string.orientation_portrait, R.string.orientation_landscape},
                new String[] {"auto", "portrait", "landscape"}, mPrefs.getString(PREF_ORIENTATION, "auto"), value -> {
                    mPrefs.edit().putString(PREF_ORIENTATION, value).apply();
                    applySettings();
                }));
        screen.addView(settingsRow(R.string.keyboard_resize, settingsSwitch(PREF_KEYBOARD_RESIZE)));
        screen.addView(settingsHint(R.string.screen_hint));

        LinearLayout clipboard = settingsCard(box, R.string.clipboard);
        clipboard.addView(settingsRow(R.string.clipboard_sharing, settingsSwitch(PREF_CLIPBOARD)));
        clipboard.addView(settingsHint(R.string.clipboard_hint));

        LinearLayout help = settingsCard(box, R.string.help);
        Button tour = settingsButton(R.string.show, () -> {});
        help.addView(settingsRow(R.string.tour, tour));
        help.addView(settingsRow(R.string.setup_guide, settingsButton(R.string.open, () -> open(SETUP_URL))));
        help.addView(settingsRow(R.string.faq, settingsButton(R.string.open, () -> open(FAQ_URL))));

        ScrollView scroll = new ScrollView(this);
        scroll.addView(box);
        // Close below the scrolling cards, shaped like the choice buttons
        // (the dialog's own button bar can't take that shape).
        Button close = new Button(this);
        close.setText(R.string.close);
        close.setAllCaps(false);
        close.setTextSize(TypedValue.COMPLEX_UNIT_PX, new RadioButton(this).getTextSize());
        close.setTextColor(onColor(accentColor()));
        close.setStateListAnimator(null); // no shadow
        close.setMinHeight(0);
        close.setMinimumHeight(0);
        close.setPadding(dp(20), 0, dp(20), 0);
        GradientDrawable pill = new GradientDrawable();
        pill.setCornerRadius(dp(20));
        pill.setColor(accentColor());
        close.setBackground(pill);
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        // Between the title and the cards scrolling under it.
        View separator = new View(this);
        separator.setBackgroundColor(new TextView(this).getCurrentTextColor());
        separator.setAlpha(0.2f);
        LinearLayout.LayoutParams sp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(1));
        sp.setMargins(dp(24), dp(12), dp(24), 0);
        content.addView(separator, sp);
        content.addView(scroll, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT, 1)); // shrinks to fit, the button stays
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(40));
        lp.gravity = Gravity.END;
        lp.setMargins(0, dp(12), dp(16), dp(16));
        content.addView(close, lp);

        AlertDialog dialog = new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setTitle(R.string.settings_title)
                .setView(content)
                .setOnDismissListener(d -> hideSystemBars())
                .show();
        close.setOnClickListener(v -> dialog.dismiss());
        tour.setOnClickListener(v -> {
            dialog.dismiss();
            startTour();
        });
        // Rounder than the default dialog.
        TypedValue v = new TypedValue();
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(dp(28));
        bg.setColor(dialog.getContext().getTheme().resolveAttribute(android.R.attr.colorBackground, v, true)
                ? v.data : 0xff202124);
        dialog.getWindow().setBackgroundDrawable(new InsetDrawable(bg, dp(16)));
    }

    private Display display() {
        return Build.VERSION.SDK_INT >= 30 ? getDisplay() : getWindowManager().getDefaultDisplay();
    }

    /** Ask for the fastest mode at the current resolution (e.g. 120 Hz). */
    private void requestHighestRefreshRate() {
        Display display = display();
        if (display == null)
            return;
        Display.Mode current = display.getMode();
        Display.Mode best = current;
        for (Display.Mode mode : display.getSupportedModes()) {
            if (mode.getPhysicalWidth() == current.getPhysicalWidth()
                    && mode.getPhysicalHeight() == current.getPhysicalHeight()
                    && mode.getRefreshRate() > best.getRefreshRate())
                best = mode;
        }
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        lp.preferredDisplayModeId = best.getModeId();
        getWindow().setAttributes(lp);
        nativeSetFrameRateVote(best.getRefreshRate());
    }

    private int refreshMilliHz() {
        Display display = display();
        return Math.round((display != null ? display.getRefreshRate() : 60f) * 1000f);
    }

    @Override
    protected void onResume() {
        super.onResume();
        getSystemService(DisplayManager.class).registerDisplayListener(this, null);
        mHandler.post(mStatusPoll);
    }

    @Override
    protected void onPause() {
        mHandler.removeCallbacks(mStatusPoll);
        getSystemService(DisplayManager.class).unregisterDisplayListener(this);
        super.onPause();
    }

    // The panel switches modes after our request lands; tell the producer.
    @Override
    public void onDisplayChanged(int displayId) {
        Display display = display();
        if (display != null && display.getDisplayId() == displayId && mWidth > 0)
            surfaceChanged();
    }

    @Override
    public void onDisplayAdded(int displayId) {}

    @Override
    public void onDisplayRemoved(int displayId) {}

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus)
            sFocused = this;
        else if (sFocused == this)
            sFocused = null;
        if (hasFocus) {
            hideSystemBars();
            mClipboard.onPrimaryClipChanged(); // copied in another app meanwhile?
        }
    }

    private void hideSystemBars() {
        WindowInsetsController controller =
                Build.VERSION.SDK_INT >= 30 ? getWindow().getInsetsController() : null;
        if (controller != null) {
            controller.hide(WindowInsets.Type.systemBars());
            controller.setSystemBarsBehavior(
                    WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        } else {
            getWindow().getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                            // The content stays behind the bars and the
                            // keyboard; onInsets() hears of the keyboard.
                            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
        }
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        nativeSurfaceCreated(holder.getSurface());
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        mWidth = width;
        mHeight = height;
        surfaceChanged();
    }

    /** The surface's size, and the whole window's: the trackpad spans it, also under the keyboard. */
    private void surfaceChanged() {
        View root = (View) mSurface.getParent();
        nativeSurfaceChanged(mWidth, mHeight, root != null ? root.getWidth() : 0, root != null ? root.getHeight() : 0,
                refreshMilliHz());
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        mWidth = mHeight = 0;
        nativeSurfaceDestroyed();
    }
}
