package org.purplish.app;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.RectF;
import android.view.MotionEvent;
import android.view.View;

import org.json.JSONArray;
import org.json.JSONObject;

/** The last frame from the API, scaled to fit, and one-finger to multi-finger touch back to the guest. */
final class FrameView extends View {
    private final Paint paint = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final RectF at = new RectF();
    private Bitmap frame;
    FrameClient client;

    FrameView(Context c) {
        super(c);
    }

    void show(Bitmap b) {
        frame = b;
        invalidate();
    }

    @Override
    protected void onDraw(Canvas c) {
        if (frame == null) return;
        float s = Math.min((float) getWidth() / frame.getWidth(), (float) getHeight() / frame.getHeight());
        float w = frame.getWidth() * s, h = frame.getHeight() * s;
        at.set((getWidth() - w) / 2, (getHeight() - h) / 2, (getWidth() + w) / 2, (getHeight() + h) / 2);
        c.drawBitmap(frame, null, at, paint);
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        if (frame == null || client == null || at.isEmpty()) return false;
        int action = e.getActionMasked(), changed = e.getActionIndex();
        boolean all = action == MotionEvent.ACTION_MOVE || action == MotionEvent.ACTION_CANCEL;
        try {
            JSONArray list = new JSONArray();
            for (int i = 0; i < e.getPointerCount(); i++) {
                if (!all && i != changed) continue;
                String phase = action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN ? "began"
                        : action == MotionEvent.ACTION_MOVE ? "moved" : "ended";
                int x = (int) ((e.getX(i) - at.left) * frame.getWidth() / at.width());
                int y = (int) ((e.getY(i) - at.top) * frame.getHeight() / at.height());
                list.put(new JSONObject().put("id", e.getPointerId(i)).put("phase", phase)
                        .put("x", Math.max(0, Math.min(x, frame.getWidth() - 1)))
                        .put("y", Math.max(0, Math.min(y, frame.getHeight() - 1))));
            }
            client.send(new JSONObject().put("op", "touch").put("touches", list).toString());
        } catch (org.json.JSONException x) {
            throw new IllegalStateException(x);
        }
        return true;
    }
}
