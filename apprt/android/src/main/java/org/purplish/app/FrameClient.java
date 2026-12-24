package org.purplish.app;

import android.graphics.Bitmap;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import org.json.JSONObject;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.function.Consumer;

/**
 * The smallest client of the core's WebSocket API (native/host/api.cpp) that shows a picture: it pulls
 * frames a few times a second and sends input. A Surface replaces this in plan task A3.
 */
final class FrameClient {
    private static final int FRAME_GAP_MS = 200;

    private final int port;
    private final String token;
    private final Consumer<Bitmap> show;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final ExecutorService writer = Executors.newSingleThreadExecutor();
    private final SecureRandom random = new SecureRandom();
    private final Thread reader = new Thread(this::run, "frames");
    private volatile Socket socket;
    private volatile OutputStream out;
    private volatile boolean closed;

    FrameClient(int port, String token, Consumer<Bitmap> show) {
        this.port = port;
        this.token = token;
        this.show = show;
        reader.start();
    }

    void send(String json) {
        if (!writer.isShutdown()) writer.execute(() -> write(1, json.getBytes(StandardCharsets.UTF_8)));
    }

    void close() {
        closed = true;
        reader.interrupt();
        writer.shutdown();
        try {
            Socket s = socket;
            if (s != null) s.close();
        } catch (IOException ignored) {
        }
    }

    private synchronized void write(int opcode, byte[] data) {
        OutputStream o = out;
        if (o == null || data.length > 0xffff) return;
        ByteArrayOutputStream m = new ByteArrayOutputStream();
        m.write(0x80 | opcode);
        if (data.length < 126) {
            m.write(0x80 | data.length);
        } else {
            m.write(0x80 | 126);
            m.write(data.length >> 8);
            m.write(data.length & 0xff);
        }
        byte[] mask = new byte[4];
        random.nextBytes(mask);
        m.write(mask, 0, 4);
        for (int i = 0; i < data.length; i++) m.write(data[i] ^ mask[i & 3]);
        try {
            o.write(m.toByteArray());
            o.flush();
        } catch (IOException ignored) {   // the reader sees the same end
        }
    }

    private void run() {
        while (!closed) {
            try (Socket s = new Socket()) {
                socket = s;
                s.connect(new InetSocketAddress("127.0.0.1", port), 2000);
                serve(s);
            } catch (IOException e) {
                out = null;
                try {
                    Thread.sleep(500);
                } catch (InterruptedException x) {
                    return;
                }
            } catch (InterruptedException e) {   // close()
                return;
            } catch (Exception e) {
                Log.e(CoreService.TAG, "frames", e);
                return;
            }
        }
    }

    private void serve(Socket s) throws Exception {
        DataInputStream in = new DataInputStream(new BufferedInputStream(s.getInputStream()));
        byte[] key = new byte[16];
        random.nextBytes(key);
        s.getOutputStream().write(("GET /?token=" + token + " HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
                + "Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: "
                + android.util.Base64.encodeToString(key, android.util.Base64.NO_WRAP) + "\r\n\r\n")
                .getBytes(StandardCharsets.US_ASCII));
        StringBuilder head = new StringBuilder();
        while (!head.toString().endsWith("\r\n\r\n")) {
            head.append((char) in.readUnsignedByte());
            if (head.length() > 4096) throw new IOException("no handshake");
        }
        if (!head.toString().startsWith("HTTP/1.1 101")) throw new IOException("refused: " + head);
        out = s.getOutputStream();

        int width = 0, height = 0, seq = 0;
        byte[] pixels = null, data = new byte[0];
        while (!closed) {
            int opcode = in.readUnsignedByte() & 0x0f;
            long len = in.readUnsignedByte() & 0x7f;
            if (len == 126) len = in.readUnsignedShort();
            else if (len == 127) len = in.readLong();
            if (len < 0 || len > 1 << 26) throw new IOException("frame of " + len + " bytes");
            if (data.length < len) data = new byte[(int) len];
            in.readFully(data, 0, (int) len);
            if (opcode == 8) return;
            if (opcode == 1) {
                JSONObject m = new JSONObject(new String(data, 0, (int) len, StandardCharsets.UTF_8));
                if (m.optString("type").equals("hello")) {
                    width = m.getInt("width");
                    height = m.getInt("height");
                    pixels = new byte[width * height * 4];
                    ask(0);
                }
            } else if (opcode == 2 && pixels != null && len >= 16) {
                ByteBuffer h = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
                seq = h.getInt(4);
                int w = h.getShort(8) & 0xffff, y0 = h.getShort(12) & 0xffff, rows = h.getShort(14) & 0xffff;
                if (w != width || (y0 + rows) > height || len < 16 + (long) rows * w * 4) continue;
                System.arraycopy(data, 16, pixels, y0 * w * 4, rows * w * 4);
                Bitmap b = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
                b.copyPixelsFromBuffer(ByteBuffer.wrap(pixels));   // ARGB_8888 is R,G,B,A in memory
                main.post(() -> {
                    if (!closed) show.accept(b);
                });
                Thread.sleep(FRAME_GAP_MS);
                ask(seq);
            }
        }
    }

    private void ask(int after) {
        write(1, ("{\"op\":\"frame\",\"after\":" + (after & 0xffffffffL) + "}").getBytes(StandardCharsets.UTF_8));
    }
}
