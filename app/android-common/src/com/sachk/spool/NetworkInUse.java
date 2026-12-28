package com.sachk.spool;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.util.Log;

/**
 * Follows the one network this phone uses, which is the one a download takes.
 *
 * QNetworkInformation follows every network and keeps the last one it heard of:
 * while Android still holds mobile data open beside Wi-Fi, losing Wi-Fi leaves
 * it saying Wi-Fi.
 */
public final class NetworkInUse extends ConnectivityManager.NetworkCallback {
    private static boolean watching;
    private Network network;
    private boolean metered;

    /** Reports every change from here on, and answers for the network in use now. */
    public static boolean watch(Context context)
    {
        try {
            final ConnectivityManager manager = context.getSystemService(ConnectivityManager.class);
            if (!watching) {
                manager.registerDefaultNetworkCallback(new NetworkInUse());
                watching = true;
            }
            return manager.isActiveNetworkMetered();
        } catch (RuntimeException problem) {
            // Without updates a free connection may become metered unnoticed.
            // Foregrounding the app tries again.
            Log.w("Spool", "downloads: cannot follow the network", problem);
            return true;
        }
    }

    @Override
    public void onCapabilitiesChanged(Network current, NetworkCapabilities capabilities)
    {
        // Signal strength arrives here too.
        final boolean costs = !capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED);
        if (current.equals(network) && costs == metered)
            return;
        network = current;
        metered = costs;
        nativeChanged(costs);
    }

    private static native void nativeChanged(boolean metered);
}
