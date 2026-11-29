package cn.crossdesk.mobile;

import java.util.concurrent.Executor;

/** Keep the newest position between ordered RTC commands. Buttons and keys are barriers. */
final class OrderedPointerQueue {
    interface Sender { void move(float x, float y); }
    interface TouchSender { void touch(int[] ids, int[] phases, float[] xs, float[] ys, int count); }
    interface GamepadSender {
        void gamepad(int index, boolean connected, int buttons, int lt, int rt, int lx, int ly, int rx, int ry);
    }
    private final Executor executor;
    private final Sender sender;
    private final TouchSender touchSender;
    private final GamepadSender gamepadSender;
    private Move pending;
    private TouchMove pendingTouch;
    private final GamepadMove[] pendingGamepad = new GamepadMove[4];

    OrderedPointerQueue(Executor executor, Sender sender) {
        this(executor, sender, null, null);
    }

    OrderedPointerQueue(Executor executor, Sender sender, TouchSender touchSender) {
        this(executor, sender, touchSender, null);
    }

    OrderedPointerQueue(Executor executor, Sender sender, TouchSender touchSender, GamepadSender gamepadSender) {
        this.executor = executor;
        this.sender = sender;
        this.touchSender = touchSender;
        this.gamepadSender = gamepadSender;
    }

    synchronized void move(float x, float y) {
        pendingTouch = null;
        if (pending == null) {
            pending = new Move(x, y);
            executor.execute(pending);
        } else {
            pending.x = x;
            pending.y = y;
        }
    }

    synchronized void touchMove(int[] ids, int[] phases, float[] xs, float[] ys, int count) {
        if (touchSender == null) return;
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
        pending = null;
        pendingTouch = null;
        java.util.Arrays.fill(pendingGamepad, null);
        executor.execute(command);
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
