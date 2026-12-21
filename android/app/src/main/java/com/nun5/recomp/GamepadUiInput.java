package com.nun5.recomp;

import android.os.Handler;
import android.os.Looper;
import android.view.KeyEvent;
import android.view.MotionEvent;

/**
 * Translates raw USB/Bluetooth controller input into UI navigation actions
 * (launcher, Recomp Settings and dialogs). The game input path uses
 * GamepadManager/remapping separately.
 */
final class GamepadUiInput {
    static final int ACTION_UP = 1;
    static final int ACTION_DOWN = 2;
    static final int ACTION_LEFT = 3;
    static final int ACTION_RIGHT = 4;
    static final int ACTION_CONFIRM = 5;
    static final int ACTION_BACK = 6;
    static final int ACTION_PREV_TAB = 7;
    static final int ACTION_NEXT_TAB = 8;
    static final int ACTION_MENU = 9;

    interface Listener {
        boolean onGamepadUiAction(int action);
    }

    private final Listener listener;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private boolean keyUp, keyDown, keyLeft, keyRight;
    private float hatX, hatY, stickX, stickY;
    private boolean selectDown, startDown, comboFired;
    private int currentDir = 0;

    private final Runnable repeatRunnable = new Runnable() {
        @Override public void run() {
            if (currentDir == 0) return;
            boolean handled = listener.onGamepadUiAction(currentDir);
            if (handled) handler.postDelayed(this, 110L);
            else currentDir = 0;
        }
    };

    GamepadUiInput(Listener listener) {
        this.listener = listener;
    }

    private void emitDirection(int dir) {
        if (dir == currentDir) return;
        currentDir = dir;
        handler.removeCallbacks(repeatRunnable);
        if (dir != 0) {
            listener.onGamepadUiAction(dir);
            handler.postDelayed(repeatRunnable, 340L);
        }
    }

    private void refreshDirection() {
        float ax = 0f, ay = 0f;
        if (Math.abs(hatX) > 0.6f) ax = hatX;
        else if (Math.abs(stickX) > 0.65f) ax = stickX;
        if (Math.abs(hatY) > 0.6f) ay = hatY;
        else if (Math.abs(stickY) > 0.65f) ay = stickY;
        int dir = 0;
        if (Math.abs(ax) >= Math.abs(ay)) {
            if (ax <= -0.6f) dir = ACTION_LEFT;
            else if (ax >= 0.6f) dir = ACTION_RIGHT;
        } else {
            if (ay <= -0.6f) dir = ACTION_UP;
            else if (ay >= 0.6f) dir = ACTION_DOWN;
        }
        if (keyLeft) dir = ACTION_LEFT;
        else if (keyRight) dir = ACTION_RIGHT;
        else if (keyUp) dir = ACTION_UP;
        else if (keyDown) dir = ACTION_DOWN;
        emitDirection(dir);
    }

    /**
     * @param uiActive true while a launcher/settings/dialog owns the input;
     *                 false during gameplay where only Select+Start is watched.
     * @return true if the event was consumed by the UI layer / combo.
     */
    boolean handleKeyEvent(KeyEvent event, boolean uiActive) {
        if (event == null) return false;
        final int code = event.getKeyCode();
        final int action = event.getAction();
        final boolean down = action == KeyEvent.ACTION_DOWN;
        final boolean up = action == KeyEvent.ACTION_UP;
        final int repeat = event.getRepeatCount();

        if (code == KeyEvent.KEYCODE_BUTTON_SELECT) {
            if (down) selectDown = true;
            else if (up) selectDown = false;
        }
        if (code == KeyEvent.KEYCODE_BUTTON_START) {
            if (down) startDown = true;
            else if (up) startDown = false;
        }
        boolean combo = false;
        if (selectDown && startDown) {
            if (!comboFired) {
                comboFired = true;
                combo = true;
            }
        } else if (!selectDown && !startDown) {
            comboFired = false;
        }
        if (combo) {
            listener.onGamepadUiAction(ACTION_MENU);
            return true;
        }
        if (!uiActive) return false;

        if (code == KeyEvent.KEYCODE_BUTTON_SELECT || code == KeyEvent.KEYCODE_BUTTON_START) {
            return true;
        }
        if (code == KeyEvent.KEYCODE_DPAD_UP || code == KeyEvent.KEYCODE_DPAD_DOWN
                || code == KeyEvent.KEYCODE_DPAD_LEFT || code == KeyEvent.KEYCODE_DPAD_RIGHT) {
            if (!down && !up) return true;
            boolean v = down;
            if (code == KeyEvent.KEYCODE_DPAD_UP) keyUp = v;
            else if (code == KeyEvent.KEYCODE_DPAD_DOWN) keyDown = v;
            else if (code == KeyEvent.KEYCODE_DPAD_LEFT) keyLeft = v;
            else keyRight = v;
            refreshDirection();
            return true;
        }
        if (code == KeyEvent.KEYCODE_BACK || code == KeyEvent.KEYCODE_ESCAPE) {
            boolean handled = false;
            if (down && repeat == 0) handled = listener.onGamepadUiAction(ACTION_BACK);
            return handled || GamepadManager.isGamepadEvent(event) || !up;
        }
        if (code == KeyEvent.KEYCODE_BUTTON_A || code == KeyEvent.KEYCODE_BUTTON_1
                || code == KeyEvent.KEYCODE_DPAD_CENTER || code == KeyEvent.KEYCODE_ENTER
                || code == KeyEvent.KEYCODE_SPACE) {
            boolean handled = false;
            if (down && repeat == 0) handled = listener.onGamepadUiAction(ACTION_CONFIRM);
            return handled || GamepadManager.isGamepadEvent(event) || !up;
        }
        if (code == KeyEvent.KEYCODE_BUTTON_B) {
            if (down && repeat == 0) listener.onGamepadUiAction(ACTION_BACK);
            return true;
        }
        if (code == KeyEvent.KEYCODE_BUTTON_L1 || code == KeyEvent.KEYCODE_BUTTON_L2) {
            if (down && repeat == 0) listener.onGamepadUiAction(ACTION_PREV_TAB);
            return true;
        }
        if (code == KeyEvent.KEYCODE_BUTTON_R1 || code == KeyEvent.KEYCODE_BUTTON_R2) {
            if (down && repeat == 0) listener.onGamepadUiAction(ACTION_NEXT_TAB);
            return true;
        }
        if (down || up) {
            // Calls ignore other keys but consume them in UI mode.
            return GamepadManager.isGamepadEvent(event);
        }
        return false;
    }

    boolean handleGenericMotion(MotionEvent event, boolean uiActive) {
        if (!uiActive || event == null) return false;
        try {
            float hx = event.getAxisValue(MotionEvent.AXIS_HAT_X);
            float hy = event.getAxisValue(MotionEvent.AXIS_HAT_Y);
            float sx = event.getAxisValue(MotionEvent.AXIS_X);
            float sy = event.getAxisValue(MotionEvent.AXIS_Y);
            if (hx != hatX || hy != hatY || sx != stickX || sy != stickY) {
                hatX = hx;
                hatY = hy;
                stickX = sx;
                stickY = sy;
                refreshDirection();
            }
        } catch (Throwable ignored) {}
        return true;
    }

    void reset() {
        handler.removeCallbacks(repeatRunnable);
        keyUp = keyDown = keyLeft = keyRight = false;
        hatX = hatY = stickX = stickY = 0f;
        selectDown = startDown = comboFired = false;
        currentDir = 0;
    }
}
