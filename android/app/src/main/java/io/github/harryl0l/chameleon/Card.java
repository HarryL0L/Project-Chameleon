// SPDX-License-Identifier: GPL-2.0-or-later
package io.github.harryl0l.chameleon;

import android.content.Context;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

/** What the app has to say: a title, a text and what can be tapped, in a rounded box. */
final class Card extends LinearLayout {
    private final int mAccent;
    private boolean mCentred;

    Card(Context context, int accent) {
        super(context);
        mAccent = accent;
        setOrientation(VERTICAL);
        setPadding(dp(20), dp(18), dp(20), dp(18));
        setClickable(true); // touches stay here
    }

    /** Starts it over: boxed or bare, its content centred or at the start. */
    Card fill(int title, int text, boolean box, boolean centred) {
        removeAllViews();
        mCentred = centred;
        setGravity(centred ? Gravity.CENTER_HORIZONTAL : Gravity.START);
        GradientDrawable bg = null;
        if (box) {
            bg = new GradientDrawable();
            bg.setCornerRadius(dp(24));
            bg.setColor(0xff2a2b30);
        }
        setBackground(bg);
        TextView t = text(title, 20, Color.WHITE);
        t.setGravity(centred ? Gravity.CENTER : Gravity.START);
        addView(t, new LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT));
        t = text(text, 15, 0xd9ffffff);
        t.setGravity(centred ? Gravity.CENTER : Gravity.START);
        t.setPadding(0, dp(8), 0, 0);
        addView(t, new LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT));
        return this;
    }

    /** A row below what is there. */
    LinearLayout row() {
        LinearLayout row = new LinearLayout(getContext());
        row.setGravity(Gravity.CENTER_VERTICAL);
        LayoutParams lp = new LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(12);
        addView(row, lp);
        return row;
    }

    TextView text(int text, int size, int color) {
        TextView t = new TextView(getContext());
        if (text != 0)
            t.setText(text);
        t.setTextSize(size);
        t.setTextColor(color);
        return t;
    }

    View link(int text, Runnable action) {
        TextView t = text(text, 14, mAccent);
        t.setPadding(mCentred ? dp(12) : 0, dp(12), dp(12), dp(12));
        t.setOnClickListener(v -> action.run());
        return t;
    }

    Button button(int text, int color, int textColor, Runnable action) {
        Button b = new Button(getContext());
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(15);
        b.setTextColor(textColor);
        b.setStateListAnimator(null); // no shadow
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setMinHeight(dp(40));
        b.setMinimumHeight(dp(40));
        b.setPadding(dp(18), 0, dp(18), 0);
        GradientDrawable pill = new GradientDrawable();
        pill.setCornerRadius(dp(20));
        pill.setColor(color);
        b.setBackground(pill);
        b.setOnClickListener(v -> action.run());
        return b;
    }

    int dp(float v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }
}
