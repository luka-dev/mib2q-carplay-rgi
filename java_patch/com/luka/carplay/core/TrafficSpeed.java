/*
 * TrafficSpeed -- rolling mean of the car's own wheel speed over the last 90 s,
 * standstill included: "how fast we are really getting along" for the
 * Following Turn chip (#232).
 *
 * VehicleDataModule feeds it from its 200 ms snapshot loop. Each wall-clock second
 * is one bucket (mean of its samples); the result is the mean of the buckets with
 * data in the window, so a stop at a light lowers it gradually and a data gap is
 * skipped rather than counted as 0. Fewer than MIN_SECONDS of data, or a clock jump
 * that leaves no bucket in the window, gives -1 (unknown) and the caller falls back.
 *
 * Thread-safe (feeder and reader are different threads). Java 1.4.
 */
package com.luka.carplay.core;

public final class TrafficSpeed {
    public static final int WINDOW_SECONDS = 90;
    public static final int MIN_SECONDS = 15;

    private final long[] second = new long[WINDOW_SECONDS];
    private final long[] sum = new long[WINDOW_SECONDS];
    private final int[] count = new int[WINDOW_SECONDS];

    public TrafficSpeed() { reset(); }

    public synchronized void reset() {
        for (int i = 0; i < WINDOW_SECONDS; i++) { second[i] = Long.MIN_VALUE; sum[i] = 0; count[i] = 0; }
    }

    /** One wheel-speed sample in cm/s; a negative value (unknown) is ignored. */
    public synchronized void add(long nowMs, int speedCms) {
        if (speedCms < 0 || nowMs < 0) return;
        long s = nowMs / 1000L;
        int i = (int) (s % WINDOW_SECONDS);
        if (second[i] != s) { second[i] = s; sum[i] = 0; count[i] = 0; }
        sum[i] += speedCms;
        count[i]++;
    }

    /** Mean cm/s over the window, or -1 with fewer than MIN_SECONDS of data. */
    public synchronized int averageCms(long nowMs) {
        if (nowMs < 0) return -1;
        long s = nowMs / 1000L, total = 0;
        int seconds = 0;
        for (int i = 0; i < WINDOW_SECONDS; i++) {
            long age = s - second[i];
            if (count[i] == 0 || second[i] == Long.MIN_VALUE || age < 0 || age >= WINDOW_SECONDS) continue;
            total += sum[i] / count[i];
            seconds++;
        }
        return seconds < MIN_SECONDS ? -1 : (int) (total / seconds);
    }
}
