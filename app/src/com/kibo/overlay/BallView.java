package com.kibo.overlay;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.util.TypedValue;
import android.view.MotionEvent;
import android.view.View;

/**
 * 悬浮小球：菜单折叠后的入口（半透明圆圈 + "K"），可拖动；
 * 点击 = 展开菜单，长按 = 弹出「隐藏小球 / 退出」。
 */
final class BallView extends View {

    interface Listener {
        void onTap();

        void onLongPress();

        void onDragBy(float dx, float dy);

        void onDragEnd();
    }

    private static final long LONG_PRESS_MS = 520;

    private final Paint bgPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint ringPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF rect = new RectF();
    private final Listener listener;

    private float downX, downY;
    private float lastX, lastY;
    private boolean dragged;
    private boolean longFired;
    private final Runnable longPressRunnable = new Runnable() {
        @Override
        public void run() {
            longFired = true;
            listener.onLongPress();
        }
    };

    BallView(Context ctx, Listener listener) {
        super(ctx);
        this.listener = listener;
        setClickable(true);
        bgPaint.setColor(Color.argb(190, 28, 34, 44));
        ringPaint.setStyle(Paint.Style.STROKE);
        ringPaint.setStrokeWidth(dp(2));
        ringPaint.setColor(Color.argb(230, 79, 163, 255));
        textPaint.setColor(Color.argb(240, 200, 224, 255));
        textPaint.setTextSize(dp(18));
        textPaint.setTextAlign(Paint.Align.CENTER);
        textPaint.setFakeBoldText(true);
    }

    private float dp(float v) {
        return TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v,
                getResources().getDisplayMetrics());
    }

    @Override
    protected void onDraw(Canvas canvas) {
        final float r = Math.min(getWidth(), getHeight()) * 0.5f - dp(1.5f);
        final float cx = getWidth() * 0.5f;
        final float cy = getHeight() * 0.5f;
        canvas.drawCircle(cx, cy, r, bgPaint);
        canvas.drawCircle(cx, cy, r - ringPaint.getStrokeWidth() * 0.5f, ringPaint);
        final Paint.FontMetrics fm = textPaint.getFontMetrics();
        final float baseline = cy - (fm.ascent + fm.descent) * 0.5f;
        canvas.drawText("K", cx, baseline, textPaint);
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                downX = lastX = e.getRawX();
                downY = lastY = e.getRawY();
                dragged = false;
                longFired = false;
                postDelayed(longPressRunnable, LONG_PRESS_MS);
                return true;
            case MotionEvent.ACTION_MOVE: {
                float x = e.getRawX();
                float y = e.getRawY();
                float dx = x - lastX;
                float dy = y - lastY;
                lastX = x;
                lastY = y;
                if (!dragged && (Math.abs(x - downX) > dp(6) || Math.abs(y - downY) > dp(6))) {
                    dragged = true;
                    removeCallbacks(longPressRunnable);
                }
                if (dragged) listener.onDragBy(dx, dy);
                return true;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_CANCEL: {
                removeCallbacks(longPressRunnable);
                if (dragged) {
                    listener.onDragEnd();
                } else if (!longFired) {
                    listener.onTap();
                }
                return true;
            }
            default:
                return true;
        }
    }
}
