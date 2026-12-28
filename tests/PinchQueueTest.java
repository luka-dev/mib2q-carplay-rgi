package com.luka.carplay.input;

import com.luka.carplay.bus.CarplayBus;
import com.luka.carplay.framework.Log;
import java.io.ByteArrayOutputStream;
import java.io.FileOutputStream;
import java.lang.reflect.Field;
import java.net.Socket;

/** Leave the writer stopped so that each input deterministically fills the real ring. */
public final class PinchQueueTest implements PadGestures.Output {
    private static final CarplayBus bus = CarplayBus.getInstance();
    private static final PinchTransport pinch = PinchTransport.get();
    private static final byte[] ready = {1, 2, 3, 4};
    private static final int CAPACITY = 32;
    private int produced, lastX, lastY, lastBX, lastBY;

    private static void check(boolean ok, String why) {
        if (!ok) throw new AssertionError(why);
    }

    private static Field field(Object obj, String name) throws Exception {
        Field f = obj.getClass().getDeclaredField(name);
        f.setAccessible(true);
        return f;
    }

    private static void connect(int generation) throws Exception {
        field(bus, "running").setBoolean(bus, true);
        field(bus, "out").set(bus, new ByteArrayOutputStream());
        field(bus, "sock").set(bus, new Socket());
        field(bus, "connectionGeneration").setInt(bus, generation);
    }

    private static void notifyReady() {
        pinch.onFrame(CarplayBus.EVT_PINCH_READY, CarplayBus.FLAG_BINARY | CarplayBus.FLAG_STICKY,
            ready, ready.length);
    }

    public boolean hasPairInput() { return pinch.available(); }
    public void click(int x, int y) { throw new AssertionError("unexpected click"); }

    public void touch(int count, int x, int y, int bx, int by, boolean pair) {
        check(pair, "unexpected single contact");
        if (count != 0) {
            lastX = x;
            lastY = y;
            lastBX = bx;
            lastBY = by;
        }
        produced++;
        pinch.touch(count, x, y, bx, by);
    }

    private void gesture(int frames) {
        PadGestures pad = new PadGestures(1024, 480, 1024, false, this);
        pad.sample(2, 512, 512, 110, 0, false, 1000);
        for (int i = 0; i < frames - 1; i++)
            pad.sample(2, 512, 512, 140 + 3 * i, 0, false, 1040 + 12 * i);
        pad.sample(0, 512, 512, 0, 0, false, 1040 + 12 * frames);
        check(produced == frames, "gesture fixture changed, produced=" + produced);
    }

    private static int le16(byte[] p, int i) {
        return (p[i] & 255) | ((p[i + 1] & 255) << 8);
    }

    private void verify(String name, String path, int expectedAcks) throws Exception {
        Object[] q = (Object[])field(bus, "writeQueue").get(bus);
        int head = field(bus, "writeHead").getInt(bus);
        int count = field(bus, "writeCount").getInt(bus);
        check(count <= CAPACITY, "unbounded ring");
        StringBuffer ops = new StringBuffer();
        int acks = 0;
        boolean ordered = true;
        byte[] move = null;
        FileOutputStream out = new FileOutputStream(path);
        try {
            for (int i = 0; i < count; i++) {
                Object item = q[(head + i) % q.length];
                byte[] p = (byte[])field(item, "packet").get(item);
                check(field(item, "generation").getInt(item) == bus.getConnectionGeneration(), "stale item");
                int type = ((p[8] & 255) << 8) | (p[9] & 255);
                if (type == CarplayBus.CMD_AUDIO_TYPE_ACK) {
                    if (p[16] != (byte)(acks % 2)) ordered = false;
                    acks++;
                }
                if (type != CarplayBus.CMD_PINCH_INPUT) continue;
                check(p.length == 29 && p[10] == CarplayBus.FLAG_BINARY && p[15] == 13, "bad format");
                out.write(p, CarplayBus.HEADER_SIZE, 13);
                ops.append(p[20]);
                if (p[20] == 2) move = p;
            }
        } finally {
            out.close();
        }
        System.out.println(name + " produced=" + produced + " queued=" + count + " ACK=" + acks + " ops=" + ops);
        check(acks == expectedAcks, "lost audio ACK");
        check(ordered, "ACK order");
        String order = ops.toString();
        if ("audio".equals(name)) {
            check(order.length() == 0, "input displaced an ACK");
        } else if ("release".equals(name)) {
            check("0".equals(order), "queued lift lost after delivered press");
        } else {
            check(order.startsWith("1") && order.endsWith("0"), "lost press or lift");
            for (int i = 1; i < order.length() - 1; i++)
                check(order.charAt(i) == '2' || order.charAt(i) == '3', "interleaved gestures");
            check(move != null && le16(move, 21) == lastX && le16(move, 23) == lastY
                && le16(move, 25) == lastBX && le16(move, 27) == lastBY, "missing final position");
        }
    }

    public static void main(String[] args) throws Exception {
        Log.setLevel(-1);
        connect(1);
        notifyReady();
        PinchQueueTest test = new PinchQueueTest();
        String name = args[0];
        int acks = "audio".equals(name) ? CAPACITY : "mixed".equals(name) ? 4 : 0;
        for (int i = 0; i < acks; i++)
            check(bus.sendBinary(CarplayBus.CMD_AUDIO_TYPE_ACK, new byte[] { (byte)(i % 2) }), "ACK rejected");
        if ("release".equals(name)) {
            pinch.touch(2, 100, 100, 200, 200);
            check(field(bus, "writeCount").getInt(bus) == 1, "press missing");
            // Advance past the press as if the socket had already consumed it.
            java.lang.reflect.Method drain = bus.getClass().getDeclaredMethod("clearWriteQueue", new Class[0]);
            drain.setAccessible(true);
            drain.invoke(bus, new Object[0]);
            pinch.release();
            for (int i = 0; i < 2 * CAPACITY; i++)
                bus.sendBinary(CarplayBus.CMD_ALT_ZOOM, new byte[] { 1 });
        } else if ("reconnect".equals(name)) {
            pinch.touch(2, 100, 100, 200, 200);
            bus.stop();
            connect(2);
            pinch.renew();
            pinch.renew();
            notifyReady(); // A socket reconnect does not require the HID device token to change.
            pinch.renew();
            pinch.release();
            test.gesture(9);
        } else if ("flood".equals(name)) {
            test.touch(2, 100, 100, 200, 200, true);
            test.touch(2, 90, 100, 210, 200, true);
            pinch.release();
            for (int i = 0; i < 2 * CAPACITY; i++)
                bus.sendBinary(CarplayBus.CMD_ALT_ZOOM, new byte[] { 1 });
        } else if ("heartbeat".equals(name)) {
            test.touch(2, 100, 100, 200, 200, true);
            test.touch(2, 90, 100, 210, 200, true);
            for (int i = 0; i < 2 * CAPACITY; i++) pinch.renew();
            pinch.release();
        } else {
            test.gesture(acks > 0 ? 42 : Integer.parseInt(name));
        }
        test.verify(name, args[1], acks);
        bus.stop();
    }
}
