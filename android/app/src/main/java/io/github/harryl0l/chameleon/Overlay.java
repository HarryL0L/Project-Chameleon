// SPDX-License-Identifier: GPL-2.0-or-later
package io.github.harryl0l.chameleon;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.widget.ScrollView;

/**
 * Covers the window with a card on it, dimming what is below or hiding it.
 * A button the card is about can shine through, with a ring around it.
 * Takes every touch and the mouse, so none reaches the desktop.
 */
final class Overlay extends ViewGroup {
    final Card card;
    private final ScrollView mScroll; // a tall card in a low window
    private int mColor;
    private boolean mLow;
    private View mTarget;
    private Runnable mOnTarget;
    private final RectF mHole = new RectF(); // around the target; empty without one
    private final Path mPath = new Path();
    private final Paint mRing = new Paint(Paint.ANTI_ALIAS_FLAG);

    Overlay(Context context, int accent) {
        super(context);
        card = new Card(context, accent);
        mScroll = new ScrollView(context);
        mScroll.addView(card);
        addView(mScroll);
        setWillNotDraw(false);
        setClickable(true);
        mRing.setColor(accent);
        mRing.setStyle(Paint.Style.STROKE);
        mRing.setStrokeWidth(card.dp(2));
    }

    /** hide: nothing of the desktop shows. low: the card near the bottom, not in the middle. */
    void configure(boolean hide, boolean low) {
        mColor = hide ? Color.BLACK : 0xb3000000;
        mLow = low;
        requestLayout();
        invalidate();
    }

    /** The button the card is about (null: none), and what a tap on it does. */
    void setTarget(View target, Runnable onTap) {
        mTarget = target;
        mOnTarget = onTap;
        requestLayout();
        invalidate();
    }

    /** The target may have moved or come. */
    void updateTarget() {
        RectF before = new RectF(mHole);
        findHole();
        if (!before.equals(mHole)) {
            requestLayout();
            invalidate();
        }
    }

    void fadeIn() {
        setVisibility(VISIBLE);
        setAlpha(0);
        animate().alpha(1).setDuration(250);
    }

    private void findHole() {
        mHole.setEmpty();
        if (mTarget == null || !mTarget.isShown() || mTarget.getWidth() == 0)
            return;
        int[] at = new int[2], own = new int[2];
        mTarget.getLocationInWindow(at);
        getLocationInWindow(own);
        float x = at[0] - own[0], y = at[1] - own[1];
        mHole.set(x, y, x + mTarget.getWidth(), y + mTarget.getHeight());
        mHole.inset(-card.dp(6), -card.dp(6));
    }

    @Override
    protected void onMeasure(int widthSpec, int heightSpec) {
        int width = MeasureSpec.getSize(widthSpec), height = MeasureSpec.getSize(heightSpec), margin = card.dp(16);
        mScroll.measure(
                MeasureSpec.makeMeasureSpec(Math.max(0, Math.min(width - 2 * margin, card.dp(380))), MeasureSpec.EXACTLY),
                MeasureSpec.makeMeasureSpec(Math.max(0, height - 2 * margin), MeasureSpec.AT_MOST));
        setMeasuredDimension(width, height);
    }

    @Override
    protected void onLayout(boolean changed, int l, int t, int r, int b) {
        findHole();
        int width = r - l, height = b - t, w = mScroll.getMeasuredWidth(), h = mScroll.getMeasuredHeight();
        int margin = card.dp(16), x = (width - w) / 2, y = (height - h) / 2;
        if (mLow) {
            y = Math.max(margin, height - h - card.dp(48));
            // At the top instead where it would cover the button; in a window
            // too low for both, at the side away from it.
            if (!mHole.isEmpty() && mHole.bottom > y && height - mHole.bottom < mHole.top)
                y = margin;
            if (RectF.intersects(mHole, new RectF(x, y, x + w, y + h)))
                x = mHole.centerX() > width / 2f ? margin : width - w - margin;
        }
        mScroll.layout(x, y, x + w, y + h);
    }

    @Override
    protected void onDraw(Canvas canvas) {
        int save = canvas.save();
        float round = mHole.height() / 2;
        if (!mHole.isEmpty()) {
            mPath.reset();
            mPath.addRoundRect(mHole, round, round, Path.Direction.CW);
            canvas.clipOutPath(mPath);
        }
        canvas.drawColor(mColor);
        canvas.restoreToCount(save);
        if (!mHole.isEmpty())
            canvas.drawRoundRect(mHole, round, round, mRing);
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        if (e.getActionMasked() == MotionEvent.ACTION_UP && mHole.contains(e.getX(), e.getY()))
            mOnTarget.run();
        return true;
    }

    @Override
    public boolean onGenericMotionEvent(MotionEvent e) {
        return true;
    }
}
