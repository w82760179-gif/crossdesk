package cn.crossdesk.mobile;

import java.util.concurrent.Executor;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;

/** Keep the newest position between ordered RTC commands. Buttons and keys are barriers. */
final class OrderedPointerQueue {
    interface Sender { void move(float x, float y); }
    interface TouchSender { void touch(int[] ids, int[] phases, float[] xs, float[] ys, int count); }
    interface GamepadSender {
        void gamepad(int index, boolean connected, int buttons, int lt, int rt, int lx, int ly, int rx, int ry);
    }
    interface Scheduler {
        ScheduledFuture<?> schedule(Runnable command, long delayNanos);
    }
    interface Clock {
        long nanoTime();
    }

    private final Executor executor;
    private final Scheduler scheduler;
    private final Clock clock;
    private final Sender sender;
    private final TouchSender touchSender;
    private final GamepadSender gamepadSender;
    private final long minMoveIntervalNanos;
    private Move pending;
    private boolean hasDelayedMove;
    private float delayedX, delayedY;
    private ScheduledFuture<?> delayedMoveFuture;
    private long delayedMoveGeneration;
    private boolean hasLastMoveSent;
    private long lastMoveSentNanos;
    private TouchMove pendingTouch;
    private final GamepadMove[] pendingGamepad = new GamepadMove[4];

    OrderedPointerQueue(Executor executor, Sender sender) {
        this(executor, null, System::nanoTime, sender, null, null, 0L);
    }

    OrderedPointerQueue(Executor executor, Sender sender, TouchSender touchSender) {
        this(executor, null, System::nanoTime, sender, touchSender, null, 0L);
    }

    OrderedPointerQueue(Executor executor, Sender sender, TouchSender touchSender, GamepadSender gamepadSender) {
        this(executor, null, System::nanoTime, sender, touchSender, gamepadSender, 0L);
    }

    OrderedPointerQueue(ScheduledExecutorService executor, Sender sender, TouchSender touchSender,
                        GamepadSender gamepadSender, long minMoveIntervalNanos) {
        this(executor,
            minMoveIntervalNanos > 0
                ? (command, delayNanos) -> executor.schedule(command, delayNanos, TimeUnit.NANOSECONDS)
                : null,
            System::nanoTime, sender, touchSender, gamepadSender, minMoveIntervalNanos);
    }

    OrderedPointerQueue(Executor executor, Scheduler scheduler, Clock clock, Sender sender,
                        TouchSender touchSender, GamepadSender gamepadSender, long minMoveIntervalNanos) {
        this.executor = executor;
        this.scheduler = scheduler;
        this.clock = clock != null ? clock : System::nanoTime;
        this.sender = sender;
        this.touchSender = touchSender;
        this.gamepadSender = gamepadSender;
        this.minMoveIntervalNanos = Math.max(0L, minMoveIntervalNanos);
    }

    synchronized void move(float x, float y) {
        pendingTouch = null;
        if (pending != null) {
            pending.x = x;
            pending.y = y;
            return;
        }
        if (minMoveIntervalNanos > 0 && scheduler != null) {
            if (hasDelayedMove) {
                delayedX = x;
                delayedY = y;
                return;
            }
            if (hasLastMoveSent) {
                long elapsed = clock.nanoTime() - lastMoveSentNanos;
                if (elapsed >= 0 && elapsed < minMoveIntervalNanos) {
                    long delay = minMoveIntervalNanos - elapsed;
                    hasDelayedMove = true;
                    delayedX = x;
                    delayedY = y;
                    long generation = ++delayedMoveGeneration;
                    delayedMoveFuture = scheduler.schedule(() -> runDelayedMove(generation), delay);
                    return;
                }
            }
        }
        pending = new Move(x, y);
        executor.execute(pending);
    }

    synchronized void touchMove(int[] ids, int[] phases, float[] xs, float[] ys, int count) {
        if (touchSender == null) return;
        cancelDelayedMoveLocked();
        pending = null;
        if (pendingTouch == null) {
            pendingTouch = new TouchMove(ids, phases, xs, ys, count);
            executor.execute(pendingTouch);
        } else {
            pendingTouch.ids = ids;
            pendingTouch.phases = phases;
            pendingTouch.xs = xs;
            pendingTouch.ys = ys;
            pendingTouch.count = count;
        }
    }

    synchronized void gamepadAnalog(int index, boolean connected, int buttons, int lt, int rt,
                                    int lx, int ly, int rx, int ry) {
        if (gamepadSender == null || index < 0 || index >= pendingGamepad.length) return;
        GamepadMove cur = pendingGamepad[index];
        if (cur == null) {
            cur = new GamepadMove(index, connected, buttons, lt, rt, lx, ly, rx, ry);
            pendingGamepad[index] = cur;
            executor.execute(cur);
        } else {
            cur.connected = connected;
            cur.buttons = buttons;
            cur.lt = lt;
            cur.rt = rt;
            cur.lx = lx;
            cur.ly = ly;
            cur.rx = rx;
            cur.ry = ry;
        }
    }

    synchronized void execute(Runnable command) {
        if (hasDelayedMove) {
            final float flushX = delayedX;
            final float flushY = delayedY;
            cancelDelayedMoveLocked();
            executor.execute(() -> {
                synchronized (OrderedPointerQueue.this) {
                    hasLastMoveSent = true;
                    lastMoveSentNanos = clock.nanoTime();
                }
                sender.move(flushX, flushY);
            });
        }
        pending = null;
        pendingTouch = null;
        java.util.Arrays.fill(pendingGamepad, null);
        executor.execute(command);
    }

    synchronized void clearPending() {
        cancelDelayedMoveLocked();
        pending = null;
        pendingTouch = null;
        java.util.Arrays.fill(pendingGamepad, null);
    }

    private void cancelDelayedMoveLocked() {
        if (delayedMoveFuture != null) {
            delayedMoveFuture.cancel(false);
            delayedMoveFuture = null;
        }
        hasDelayedMove = false;
        ++delayedMoveGeneration;
    }

    private void runDelayedMove(long generation) {
        float sendX, sendY;
        synchronized (this) {
            if (generation != delayedMoveGeneration || !hasDelayedMove) return;
            hasDelayedMove = false;
            delayedMoveFuture = null;
            sendX = delayedX;
            sendY = delayedY;
            hasLastMoveSent = true;
            lastMoveSentNanos = clock.nanoTime();
        }
        sender.move(sendX, sendY);
    }

    private final class Move implements Runnable {
        float x, y;
        Move(float x, float y) { this.x = x; this.y = y; }
        public void run() {
            float sendX, sendY;
            synchronized (OrderedPointerQueue.this) {
                if (pending == this) pending = null;
                sendX = x;
                sendY = y;
                if (minMoveIntervalNanos > 0) {
                    hasLastMoveSent = true;
                    lastMoveSentNanos = clock.nanoTime();
                }
            }
            sender.move(sendX, sendY);
        }
    }

    private final class TouchMove implements Runnable {
        int[] ids, phases;
        float[] xs, ys;
        int count;
        TouchMove(int[] ids, int[] phases, float[] xs, float[] ys, int count) {
            this.ids = ids; this.phases = phases; this.xs = xs; this.ys = ys; this.count = count;
        }
        public void run() {
            int[] sendIds, sendPhases;
            float[] sendXs, sendYs;
            int sendCount;
            synchronized (OrderedPointerQueue.this) {
                if (pendingTouch == this) pendingTouch = null;
                sendIds = ids; sendPhases = phases; sendXs = xs; sendYs = ys; sendCount = count;
            }
            touchSender.touch(sendIds, sendPhases, sendXs, sendYs, sendCount);
        }
    }

    private final class GamepadMove implements Runnable {
        final int index;
        boolean connected;
        int buttons, lt, rt, lx, ly, rx, ry;
        GamepadMove(int index, boolean connected, int buttons, int lt, int rt, int lx, int ly, int rx, int ry) {
            this.index = index; this.connected = connected; this.buttons = buttons;
            this.lt = lt; this.rt = rt; this.lx = lx; this.ly = ly; this.rx = rx; this.ry = ry;
        }
        public void run() {
            boolean c; int b, ltV, rtV, lxV, lyV, rxV, ryV;
            synchronized (OrderedPointerQueue.this) {
                if (pendingGamepad[index] == this) pendingGamepad[index] = null;
                c = connected; b = buttons; ltV = lt; rtV = rt; lxV = lx; lyV = ly; rxV = rx; ryV = ry;
            }
            gamepadSender.gamepad(index, c, b, ltV, rtV, lxV, lyV, rxV, ryV);
        }
    }
}
