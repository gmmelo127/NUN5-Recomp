package com.nun5.recomp;

import android.Manifest;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothClass;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothManager;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.os.Build;

import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * Short Bluetooth discovery used by the "Controle do Jogador" dialog. Lists
 * bonded and newly discovered controller-like devices (including unpaired
 * ones), so the player can pick the controller before Android finishes pairing
 * or connecting it.
 */
final class BluetoothGamepadScanner {
    static final class FoundDevice {
        String address;
        String name;
        boolean bonded;
        int rssi;
        BluetoothDevice device;
    }

    interface Listener {
        void onBluetoothUpdate(List<FoundDevice> devices, boolean scanning,
                               boolean enabled, boolean permissionDenied);
    }

    private final Context app;
    private final Listener listener;
    private final Map<String, FoundDevice> found = new LinkedHashMap<>();
    private BluetoothAdapter adapter;
    private BroadcastReceiver receiver;
    private boolean scanning = false;
    private boolean started = false;

    BluetoothGamepadScanner(Context ctx, Listener listener) {
        this.app = ctx.getApplicationContext();
        this.listener = listener;
    }

    static boolean hasBluetoothPermissions(Context ctx) {
        if (ctx == null) return false;
        try {
            if (Build.VERSION.SDK_INT >= 31) {
                return ctx.checkSelfPermission(Manifest.permission.BLUETOOTH_SCAN)
                        == PackageManager.PERMISSION_GRANTED
                        && ctx.checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT)
                        == PackageManager.PERMISSION_GRANTED;
            }
            return ctx.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
                    == PackageManager.PERMISSION_GRANTED;
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static boolean looksLikeController(BluetoothDevice d, String name) {
        if (name != null) {
            String n = name.toLowerCase(Locale.ROOT);
            String[] keys = {"gamepad", "game pad", "controle", "controller", "joystick",
                    "xbox", "dualshock", "dualsense", "playstation", "ps4", "ps5",
                    "8bitdo", "gamesir", "game sir", "moga", "ipega", "flydigi",
                    "easysmx", "betop", "terios", "vr-park", "vr park", "pro controller",
                    "wireless controller", "joy-con", "joycon", "switch", "hid"};
            for (String k : keys) if (n.contains(k)) return true;
        }
        try {
            BluetoothClass c = d.getBluetoothClass();
            if (c != null) {
                int major = c.getMajorDeviceClass();
                if (major == BluetoothClass.Device.Major.PERIPHERAL) {
                    int devClass = c.getDeviceClass();
                    // Keyboards/mice are peripherals too; keep the list focused
                    // on game controllers unless the name matched above.
                    if (devClass != 0x0540 && devClass != 0x0580 && devClass != 0x05C0)
                        return true;
                }
            }
        } catch (Throwable ignored) {}
        return false;
    }

    private static String safeName(BluetoothDevice d) {
        try {
            String n = d.getName();
            return n == null ? "" : n.trim();
        } catch (Throwable ignored) {
            return "";
        }
    }

    private void putDevice(BluetoothDevice d, boolean fromDiscovery, int rssi) {
        if (d == null) return;
        String addr;
        try { addr = d.getAddress(); } catch (Throwable t) { return; }
        if (addr == null || addr.isEmpty()) return;
        String name = safeName(d);
        if (!looksLikeController(d, name)) {
            // Unknown names still count when the class is a generic HID peripheral.
            if (name.isEmpty()) return;
            return;
        }
        FoundDevice f = found.get(addr);
        if (f == null) {
            f = new FoundDevice();
            f.address = addr;
            f.device = d;
            found.put(addr, f);
        }
        if (!name.isEmpty()) f.name = name;
        if (f.name == null || f.name.isEmpty()) {
            String tail = addr.length() >= 5 ? addr.substring(addr.length() - 5).replace(":", "") : addr;
            f.name = "Controle Bluetooth " + tail;
        }
        try {
            f.bonded = d.getBondState() == BluetoothDevice.BOND_BONDED;
        } catch (Throwable ignored) {}
        if (fromDiscovery && rssi != 0) f.rssi = rssi;
        f.device = d;
    }

    private void notifyState(boolean enabled, boolean permissionDenied) {
        List<FoundDevice> out = new ArrayList<>(found.values());
        Collections.sort(out, (a, b) -> {
            if (a.bonded != b.bonded) return a.bonded ? -1 : 1;
            int c = a.name.compareToIgnoreCase(b.name);
            if (c != 0) return c;
            return a.address.compareTo(b.address);
        });
        try { listener.onBluetoothUpdate(out, scanning, enabled, permissionDenied); }
        catch (Throwable ignored) {}
    }

    void start() {
        if (started) return;
        started = true;
        found.clear();
        if (!hasBluetoothPermissions(app)) {
            notifyState(false, true);
            return;
        }
        try {
            BluetoothManager bm = (BluetoothManager) app.getSystemService(Context.BLUETOOTH_SERVICE);
            adapter = bm != null ? bm.getAdapter() : null;
        } catch (Throwable ignored) {
            adapter = null;
        }
        if (adapter == null) {
            notifyState(false, false);
            return;
        }
        boolean enabled = false;
        try { enabled = adapter.isEnabled(); } catch (Throwable ignored) {}
        if (!enabled) {
            notifyState(false, false);
            return;
        }
        try {
            for (BluetoothDevice d : adapter.getBondedDevices()) putDevice(d, false, 0);
        } catch (Throwable ignored) {}
        receiver = new BroadcastReceiver() {
            @Override public void onReceive(Context context, Intent intent) {
                if (intent == null) return;
                String action = intent.getAction();
                if (BluetoothDevice.ACTION_FOUND.equals(action)) {
                    BluetoothDevice d = null;
                    try {
                        d = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE);
                    } catch (Throwable ignored) {}
                    int rssi = 0;
                    try { rssi = intent.getShortExtra(BluetoothDevice.EXTRA_RSSI, (short) 0); }
                    catch (Throwable ignored) {}
                    if (d != null) putDevice(d, true, rssi);
                    notifyState(true, false);
                } else if (BluetoothAdapter.ACTION_DISCOVERY_STARTED.equals(action)) {
                    scanning = true;
                    notifyState(true, false);
                } else if (BluetoothAdapter.ACTION_DISCOVERY_FINISHED.equals(action)) {
                    scanning = false;
                    notifyState(true, false);
                } else if (BluetoothDevice.ACTION_BOND_STATE_CHANGED.equals(action)) {
                    BluetoothDevice d = null;
                    try { d = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE); }
                    catch (Throwable ignored) {}
                    if (d != null) putDevice(d, false, 0);
                    notifyState(true, false);
                }
            }
        };
        IntentFilter filter = new IntentFilter();
        filter.addAction(BluetoothDevice.ACTION_FOUND);
        filter.addAction(BluetoothAdapter.ACTION_DISCOVERY_STARTED);
        filter.addAction(BluetoothAdapter.ACTION_DISCOVERY_FINISHED);
        filter.addAction(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
        try {
            if (Build.VERSION.SDK_INT >= 33)
                app.registerReceiver(receiver, filter, Context.RECEIVER_EXPORTED);
            else
                app.registerReceiver(receiver, filter);
        } catch (Throwable ignored) {
            receiver = null;
        }
        try {
            scanning = adapter.startDiscovery();
        } catch (Throwable ignored) {
            scanning = false;
        }
        notifyState(true, false);
    }

    void stop() {
        started = false;
        scanning = false;
        try {
            if (adapter != null && adapter.isDiscovering()) adapter.cancelDiscovery();
        } catch (Throwable ignored) {}
        if (receiver != null) {
            try { app.unregisterReceiver(receiver); } catch (Throwable ignored) {}
            receiver = null;
        }
    }

    FoundDevice findByAddress(String address) {
        if (address == null) return null;
        return found.get(address);
    }
}
