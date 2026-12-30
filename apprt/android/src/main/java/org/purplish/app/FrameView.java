package org.purplish.app;

import android.content.Context;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;

/**
 * The Surface the core draws the guest's screen into, kept in the guest's shape, and its touches in guest pixels.
 * The core scales to fill the Surface (app.h), so the view has to have the right shape itself.
 */
final class FrameView extends SurfaceView implements SurfaceHolder.Callback {
    interface Core {
        void surface(android.view.Surface s);   // null: take it away, and do not return before the core has
        void touches(long[] ids, int[] phases, int[] xy);
    }

    private final Core core;
    private int guestWidth = 640, guestHeight = 1136;

    FrameView(Context c, Core core) {
        super(c);
        this.core = core;
        getHolder().addCallback(this);
    }

    void guest(int width, int height) {
        if (width <= 0 || height <= 0 || width == guestWidth && height == guestHeight) return;
        guestWidth = width;
        guestHeight = height;
        requestLayout();
    }

    @Override
    protected void onMeasure(int widthSpec, int heightSpec) {
        int w = MeasureSpec.getSize(widthSpec), h = MeasureSpec.getSize(heightSpec);
        if ((long) w * guestHeight > (long) h * guestWidth) w = (int) ((long) h * guestWidth / guestHeight);
        else h = (int) ((long) w * guestHeight / guestWidth);
        setMeasuredDimension(w, h);
    }

    // Before Android 12 a SurfaceView is only an "android.view.View" to uiautomator, which the tests look it up by.
    @Override
    public CharSequence getAccessibilityClassName() {
        return SurfaceView.class.getName();
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {}   // surfaceChanged follows

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        core.surface(holder.getSurface());
    }

    /** Android destroys the Surface when this returns. */
    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        core.surface(null);
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        if (getWidth() == 0 || getHeight() == 0) return false;
        int action = e.getActionMasked(), changed = e.getActionIndex();
        boolean all = action == MotionEvent.ACTION_MOVE || action == MotionEvent.ACTION_CANCEL;
        int phase = action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN ? 0
                : action == MotionEvent.ACTION_MOVE ? 1 : 2;
        int n = all ? e.getPointerCount() : 1;
        long[] ids = new long[n];
        int[] phases = new int[n], xy = new int[2 * n];
        for (int k = 0; k < n; k++) {
            int i = all ? k : changed;
            ids[k] = e.getPointerId(i);
            phases[k] = phase;
            xy[2 * k] = Math.max(0, Math.min((int) (e.getX(i) * guestWidth / getWidth()), guestWidth - 1));
            xy[2 * k + 1] = Math.max(0, Math.min((int) (e.getY(i) * guestHeight / getHeight()), guestHeight - 1));
        }
        core.touches(ids, phases, xy);
        return true;
    }
}
