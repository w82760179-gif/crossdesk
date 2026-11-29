package cn.crossdesk.mobile;

import android.content.Context;
import android.hardware.input.InputManager;
import android.os.Build;
import android.os.CombinedVibration;
import android.os.Handler;
import android.os.Looper;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;

/** Captures physical Bluetooth/USB gamepads and forwards Xbox 360 state + rumble feedback. */
final class RemoteGamepadInput implements InputManager.InputDeviceListener {
    static final int MAX_SLOTS = 4;

    // XUSB_BUTTON bitmask (matches Windows ViGEmBus / XInput).
    private static final int BTN_DPAD_UP        = 0x0001;
    private static final int BTN_DPAD_DOWN      = 0x0002;
    private static final int BTN_DPAD_LEFT      = 0x0004;
    private static final int BTN_DPAD_RIGHT     = 0x0008;
    private static final int BTN_START          = 0x0010;
    private static final int BTN_BACK           = 0x0020;
    private static final int BTN_LEFT_THUMB     = 0x0040;
    private static final int BTN_RIGHT_THUMB    = 0x0080;
    private static final int BTN_LEFT_SHOULDER  = 0x0100;
    private static final int BTN_RIGHT_SHOULDER = 0x0200;
    private static final int BTN_GUIDE          = 0x0400;
    private static final int BTN_A              = 0x1000;
    private static final int BTN_B              = 0x2000;
    private static final int BTN_X              = 0x4000;
    private static final int BTN_Y              = 0x8000;

    private static final long RUMBLE_DURATION_MS = 1500L;

    interface Sender {
        void send(int index, boolean connected, int buttons, int lt, int rt,
                  int lx, int ly, int rx, int ry, boolean coalesce);
    }

    private static final class Slot {
        int deviceId = -1;
        int keyButtons;
        int hatButtons;
        boolean digitalL2;
        boolean digitalR2;
        int analogLt;
        int analogRt;
        int lx, ly, rx, ry;
        int lastButtons = -1;
        int lastLt = -1, lastRt = -1;
        int lastLx, lastLy, lastRx, lastRy;
        boolean sentConnected;

        void clearState() {
            keyButtons = 0;
            hatButtons = 0;
            digitalL2 = false;
            digitalR2 = false;
            analogLt = 0;
            analogRt = 0;
            lx = ly = rx = ry = 0;
        }
    }

    private final InputManager inputManager;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final Sender sender;
    private final Slot[] slots = new Slot[MAX_SLOTS];
    private boolean attached;
    private boolean active;

    RemoteGamepadInput(Context context, Sender sender) {
        this.inputManager = (InputManager) context.getApplicationContext().getSystemService(Context.INPUT_SERVICE);
        this.sender = sender;
        for (int i = 0; i < MAX_SLOTS; i++) slots[i] = new Slot();
    }

    static boolean isGamepadDevice(InputDevice device) {
        if (device == null || device.isVirtual()) return false;
        int sources = device.getSources();
        return (sources & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
            || (sources & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
    }

    void setActive(boolean ready) {
        if (this.active == ready) return;
        this.active = ready;
        if (ready) {
            attach();
            scanConnectedDevices();
        } else {
            disconnectAll();
            detach();
        }
    }

    private void attach() {
        if (attached || inputManager == null) return;
        inputManager.registerInputDeviceListener(this, mainHandler);
        attached = true;
    }

    void detach() {
        cancelAllRumble();
        if (attached && inputManager != null) {
            inputManager.unregisterInputDeviceListener(this);
            attached = false;
        }
        active = false;
        for (Slot slot : slots) {
            slot.deviceId = -1;
            slot.clearState();
            slot.sentConnected = false;
            slot.lastButtons = -1;
        }
    }

    void resetNeutral() {
        cancelAllRumble();
        if (!active) return;
        for (int i = 0; i < MAX_SLOTS; i++) {
            Slot slot = slots[i];
            if (slot.deviceId != -1 && slot.sentConnected) {
                slot.clearState();
                emitState(i, slot, false);
            }
        }
    }

    private void disconnectAll() {
        cancelAllRumble();
        for (int i = 0; i < MAX_SLOTS; i++) {
            Slot slot = slots[i];
            if (slot.deviceId != -1 && slot.sentConnected) {
                slot.clearState();
                slot.sentConnected = false;
                slot.lastButtons = -1;
                sender.send(i, false, 0, 0, 0, 0, 0, 0, 0, false);
            }
            slot.deviceId = -1;
        }
    }

    private void scanConnectedDevices() {
        if (inputManager == null || !active) return;
        for (int id : inputManager.getInputDeviceIds()) {
            InputDevice dev = InputDevice.getDevice(id);
            if (isGamepadDevice(dev)) {
                int idx = ensureSlot(id);
                if (idx >= 0) emitState(idx, slots[idx], false);
            }
        }
    }

    @Override
    public void onInputDeviceAdded(int deviceId) {
        if (!active) return;
        InputDevice dev = InputDevice.getDevice(deviceId);
        if (isGamepadDevice(dev)) {
            int idx = ensureSlot(deviceId);
            if (idx >= 0) emitState(idx, slots[idx], false);
        }
    }

    @Override
    public void onInputDeviceRemoved(int deviceId) {
        int idx = findSlot(deviceId);
        if (idx < 0) return;
        Slot slot = slots[idx];
        cancelDeviceRumble(deviceId);
        boolean wasSent = slot.sentConnected;
        slot.deviceId = -1;
        slot.clearState();
        slot.sentConnected = false;
        slot.lastButtons = -1;
        if (active && wasSent) {
            sender.send(idx, false, 0, 0, 0, 0, 0, 0, 0, false);
        }
    }

    @Override
    public void onInputDeviceChanged(int deviceId) {
        // No-op; next motion/key event reads current ranges.
    }

    private int findSlot(int deviceId) {
        for (int i = 0; i < MAX_SLOTS; i++) {
            if (slots[i].deviceId == deviceId) return i;
        }
        return -1;
    }

    private int ensureSlot(int deviceId) {
        int existing = findSlot(deviceId);
        if (existing >= 0) return existing;
        for (int i = 0; i < MAX_SLOTS; i++) {
            if (slots[i].deviceId == -1) {
                slots[i].deviceId = deviceId;
                slots[i].clearState();
                slots[i].sentConnected = false;
                slots[i].lastButtons = -1;
                return i;
            }
        }
        return -1;
    }

    boolean onKeyEvent(KeyEvent event) {
        if (!active || event == null) return false;
        int action = event.getAction();
        if (action != KeyEvent.ACTION_DOWN && action != KeyEvent.ACTION_UP) return false;

        int source = event.getSource();
        boolean fromGamepad = (source & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
            || (source & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
        InputDevice device = event.getDevice();
        if (!fromGamepad && !isGamepadDevice(device)) return false;

        int keyCode = event.getKeyCode();
        int bit = mapKeyCodeToButton(keyCode, fromGamepad);
        boolean isTriggerKey = (keyCode == KeyEvent.KEYCODE_BUTTON_L2 || keyCode == KeyEvent.KEYCODE_BUTTON_R2);
        if (bit == 0 && !isTriggerKey) return false;

        if (event.getRepeatCount() > 0) return true;

        int idx = ensureSlot(event.getDeviceId());
        if (idx < 0) return false;
        Slot slot = slots[idx];
        boolean down = (action == KeyEvent.ACTION_DOWN);

        if (bit != 0) {
            if (down) slot.keyButtons |= bit;
            else slot.keyButtons &= ~bit;
        } else if (keyCode == KeyEvent.KEYCODE_BUTTON_L2) {
            slot.digitalL2 = down;
        } else if (keyCode == KeyEvent.KEYCODE_BUTTON_R2) {
            slot.digitalR2 = down;
        }

        emitState(idx, slot, false);
        return true;
    }

    boolean onGenericMotionEvent(MotionEvent event) {
        if (!active || event == null) return false;
        if (event.getAction() != MotionEvent.ACTION_MOVE) return false;
        int source = event.getSource();
        boolean fromJoystick = (source & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
            || (source & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD;
        if (!fromJoystick) return false;

        InputDevice device = event.getDevice();
        if (!isGamepadDevice(device)) return false;

        int idx = ensureSlot(event.getDeviceId());
        if (idx < 0) return false;
        Slot slot = slots[idx];

        float lx = centeredAxis(event, device, MotionEvent.AXIS_X, source);
        float ly = -centeredAxis(event, device, MotionEvent.AXIS_Y, source);

        int rxAxis = hasAxis(device, MotionEvent.AXIS_Z, source) ? MotionEvent.AXIS_Z : MotionEvent.AXIS_RX;
        int ryAxis = hasAxis(device, MotionEvent.AXIS_RZ, source) ? MotionEvent.AXIS_RZ : MotionEvent.AXIS_RY;
        float rx = centeredAxis(event, device, rxAxis, source);
        float ry = -centeredAxis(event, device, ryAxis, source);

        float lt = triggerAxis(event, device, MotionEvent.AXIS_LTRIGGER, MotionEvent.AXIS_BRAKE, source);
        float rt = triggerAxis(event, device, MotionEvent.AXIS_RTRIGGER, MotionEvent.AXIS_GAS, source);

        float hatX = event.getAxisValue(MotionEvent.AXIS_HAT_X);
        float hatY = event.getAxisValue(MotionEvent.AXIS_HAT_Y);
        int hat = 0;
        if (hatX < -0.5f) hat |= BTN_DPAD_LEFT;
        else if (hatX > 0.5f) hat |= BTN_DPAD_RIGHT;
        if (hatY < -0.5f) hat |= BTN_DPAD_UP;
        else if (hatY > 0.5f) hat |= BTN_DPAD_DOWN;

        int oldButtons = slot.keyButtons | slot.hatButtons;
        slot.hatButtons = hat;
        slot.lx = toShortAxis(lx);
        slot.ly = toShortAxis(ly);
        slot.rx = toShortAxis(rx);
        slot.ry = toShortAxis(ry);
        slot.analogLt = toByteTrigger(lt);
        slot.analogRt = toByteTrigger(rt);

        boolean buttonsChanged = (oldButtons != (slot.keyButtons | slot.hatButtons));
        emitState(idx, slot, !buttonsChanged);
        return true;
    }

    private void emitState(int index, Slot slot, boolean allowCoalesce) {
        int buttons = (slot.keyButtons | slot.hatButtons) & 0xFFFF;
        int lt = Math.max(slot.analogLt, slot.digitalL2 ? 255 : 0);
        int rt = Math.max(slot.analogRt, slot.digitalR2 ? 255 : 0);
        if (slot.sentConnected
                && buttons == slot.lastButtons
                && lt == slot.lastLt
                && rt == slot.lastRt
                && slot.lx == slot.lastLx
                && slot.ly == slot.lastLy
                && slot.rx == slot.lastRx
                && slot.ry == slot.lastRy) {
            return;
        }
        boolean coalesce = allowCoalesce && slot.sentConnected && buttons == slot.lastButtons;
        slot.sentConnected = true;
        slot.lastButtons = buttons;
        slot.lastLt = lt;
        slot.lastRt = rt;
        slot.lastLx = slot.lx;
        slot.lastLy = slot.ly;
        slot.lastRx = slot.rx;
        slot.lastRy = slot.ry;
        sender.send(index, true, buttons, lt, rt, slot.lx, slot.ly, slot.rx, slot.ry, coalesce);
    }

    void applyRumble(int slotIndex, int largeMotor, int smallMotor) {
        if (!active || slotIndex < 0 || slotIndex >= MAX_SLOTS) return;
        int deviceId = slots[slotIndex].deviceId;
        if (deviceId == -1) return;
        InputDevice device = InputDevice.getDevice(deviceId);
        if (device == null) return;

        int large = Math.max(0, Math.min(255, largeMotor));
        int small = Math.max(0, Math.min(255, smallMotor));
        try {
            if (Build.VERSION.SDK_INT >= 31) {
                VibratorManager vm = device.getVibratorManager();
                int[] ids = vm.getVibratorIds();
                if (ids != null && ids.length > 0) {
                    if (large == 0 && small == 0) {
                        vm.cancel();
                        return;
                    }
                    CombinedVibration.ParallelCombination combo = CombinedVibration.startParallel();
                    boolean any = false;
                    if (ids.length >= 2) {
                        if (large > 0) {
                            combo.addVibrator(ids[0], VibrationEffect.createOneShot(RUMBLE_DURATION_MS, large));
                            any = true;
                        }
                        if (small > 0) {
                            combo.addVibrator(ids[1], VibrationEffect.createOneShot(RUMBLE_DURATION_MS, small));
                            any = true;
                        }
                    } else {
                        int amp = Math.max(large, small);
                        if (amp > 0) {
                            combo.addVibrator(ids[0], VibrationEffect.createOneShot(RUMBLE_DURATION_MS, amp));
                            any = true;
                        }
                    }
                    if (any) vm.vibrate(combo.combine());
                    else vm.cancel();
                    return;
                }
            }
            @SuppressWarnings("deprecation")
            Vibrator vibrator = device.getVibrator();
            if (vibrator != null && vibrator.hasVibrator()) {
                int amp = Math.max(large, small);
                if (amp == 0) vibrator.cancel();
                else if (Build.VERSION.SDK_INT >= 26)
                    vibrator.vibrate(VibrationEffect.createOneShot(RUMBLE_DURATION_MS, amp));
            }
        } catch (Exception ignored) {
        }
    }

    private void cancelAllRumble() {
        for (Slot slot : slots) {
            if (slot.deviceId != -1) cancelDeviceRumble(slot.deviceId);
        }
    }

    private void cancelDeviceRumble(int deviceId) {
        try {
            InputDevice device = InputDevice.getDevice(deviceId);
            if (device == null) return;
            if (Build.VERSION.SDK_INT >= 31) {
                device.getVibratorManager().cancel();
            } else {
                @SuppressWarnings("deprecation")
                Vibrator vibrator = device.getVibrator();
                if (vibrator != null) vibrator.cancel();
            }
        } catch (Exception ignored) {
        }
    }

    private static int mapKeyCodeToButton(int keyCode, boolean fromGamepadSource) {
        return switch (keyCode) {
            case KeyEvent.KEYCODE_BUTTON_A -> BTN_A;
            case KeyEvent.KEYCODE_BUTTON_B -> BTN_B;
            case KeyEvent.KEYCODE_BUTTON_X -> BTN_X;
            case KeyEvent.KEYCODE_BUTTON_Y -> BTN_Y;
            case KeyEvent.KEYCODE_BUTTON_L1 -> BTN_LEFT_SHOULDER;
            case KeyEvent.KEYCODE_BUTTON_R1 -> BTN_RIGHT_SHOULDER;
            case KeyEvent.KEYCODE_BUTTON_THUMBL -> BTN_LEFT_THUMB;
            case KeyEvent.KEYCODE_BUTTON_THUMBR -> BTN_RIGHT_THUMB;
            case KeyEvent.KEYCODE_BUTTON_START -> BTN_START;
            case KeyEvent.KEYCODE_BUTTON_SELECT -> BTN_BACK;
            case KeyEvent.KEYCODE_BUTTON_MODE -> BTN_GUIDE;
            case KeyEvent.KEYCODE_DPAD_UP -> BTN_DPAD_UP;
            case KeyEvent.KEYCODE_DPAD_DOWN -> BTN_DPAD_DOWN;
            case KeyEvent.KEYCODE_DPAD_LEFT -> BTN_DPAD_LEFT;
            case KeyEvent.KEYCODE_DPAD_RIGHT -> BTN_DPAD_RIGHT;
            case KeyEvent.KEYCODE_BACK -> fromGamepadSource ? BTN_BACK : 0;
            default -> 0;
        };
    }

    private static boolean hasAxis(InputDevice device, int axis, int source) {
        return device != null && device.getMotionRange(axis, source) != null;
    }

    private static float centeredAxis(MotionEvent event, InputDevice device, int axis, int source) {
        InputDevice.MotionRange range = device.getMotionRange(axis, source);
        if (range == null) return 0f;
        float val = event.getAxisValue(axis);
        float flat = Math.max(0.05f, range.getFlat());
        float abs = Math.abs(val);
        if (abs <= flat) return 0f;
        float scaled = (abs - flat) / Math.max(0.001f, 1.0f - flat);
        return Math.copySign(Math.min(1.0f, scaled), val);
    }

    private static float triggerAxis(MotionEvent event, InputDevice device, int primary, int fallback, int source) {
        InputDevice.MotionRange range = device.getMotionRange(primary, source);
        int axis = primary;
        if (range == null) {
            range = device.getMotionRange(fallback, source);
            axis = fallback;
        }
        if (range == null) return 0f;
        float val = event.getAxisValue(axis);
        float min = range.getMin();
        float max = range.getMax();
        if (max <= min) return 0f;
        float norm = (min < -0.5f) ? ((val - min) / (max - min)) : val;
        if (norm < 0.02f) return 0f;
        return Math.max(0f, Math.min(1f, norm));
    }

    private static int toShortAxis(float v) {
        int scaled = Math.round(v * 32767f);
        return Math.max(-32768, Math.min(32767, scaled));
    }

    private static int toByteTrigger(float v) {
        int scaled = Math.round(v * 255f);
        return Math.max(0, Math.min(255, scaled));
    }
}

