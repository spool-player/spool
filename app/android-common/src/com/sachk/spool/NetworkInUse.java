package com.sachk.spool;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.util.Log;

public final class NetworkInUse extends ConnectivityManager.NetworkCallback {
    private static NetworkInUse watcher;
    private final ConnectivityManager manager;
    private int last = -1;

    private NetworkInUse(ConnectivityManager manager)
    {
        this.manager = manager;
    }

    // Cost follows the default route. A second callback sees local Wi-Fi
    // even if Android prefers mobile data or a VPN for internet traffic.
    public static void watch(Context context)
    {
        try {
            if (watcher == null) {
                ConnectivityManager manager = context.getSystemService(ConnectivityManager.class);
                NetworkInUse next = new NetworkInUse(manager);
                manager.registerNetworkCallback(new NetworkRequest.Builder().clearCapabilities()
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN).build(), next);
                try {
                    manager.registerDefaultNetworkCallback(new ConnectivityManager.NetworkCallback() {
                        @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
                            next.update();
                        }
                        @Override public void onLost(Network network) { next.update(); }
                    });
                } catch (RuntimeException problem) {
                    manager.unregisterNetworkCallback(next);
                    throw problem;
                }
                watcher = next;
            }
            watcher.update();
        } catch (RuntimeException problem) {
            Log.w("Spool", "cannot follow the network", problem);
            nativeChanged(true, true);
        }
    }

    // A synchronous snapshot also covers startup with no networks, when
    // Android sends no initial callback. Callbacks keep it current.
    @SuppressWarnings("deprecation")
    private synchronized void update()
    {
        boolean connected = false;
        boolean metered = true;
        try {
            for (Network network : manager.getAllNetworks()) {
                NetworkCapabilities caps = manager.getNetworkCapabilities(network);
                if (caps == null || caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)) {
                    connected = true;
                    break;
                }
            }
            metered = manager.isActiveNetworkMetered();
        } catch (RuntimeException problem) {
            connected = true;
        }
        int state = (connected ? 2 : 0) | (metered ? 1 : 0);
        if (last != state) {
            last = state;
            nativeChanged(metered, connected);
        }
    }

    @Override public void onAvailable(Network network) { update(); }
    @Override public void onLost(Network network) { update(); }

    private static native void nativeChanged(boolean metered, boolean connected);
}
