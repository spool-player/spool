package com.sachk.spool;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;

/**
 * Follows the one network this phone uses, which is the one a download takes.
 *
 * QNetworkInformation follows every network and keeps the last one it heard of:
 * while Android still holds mobile data open beside Wi-Fi, losing Wi-Fi leaves
 * it saying Wi-Fi.
 */
public final class NetworkInUse extends ConnectivityManager.NetworkCallback {
    private Network network;
    private boolean mobileData;

    /** Reports every change from here on, and answers for the network in use now. */
    public static boolean watch(Context context)
    {
        final ConnectivityManager manager = context.getSystemService(ConnectivityManager.class);
        manager.registerDefaultNetworkCallback(new NetworkInUse());
        return isMobileData(manager.getNetworkCapabilities(manager.getActiveNetwork()));
    }

    @Override
    public void onCapabilitiesChanged(Network current, NetworkCapabilities capabilities)
    {
        // Signal strength arrives here too.
        final boolean mobile = isMobileData(capabilities);
        if (current.equals(network) && mobile == mobileData)
            return;
        network = current;
        mobileData = mobile;
        nativeChanged(mobile);
    }

    // A VPN carries the transport underneath it as well as its own.
    private static boolean isMobileData(NetworkCapabilities capabilities)
    {
        return capabilities != null && capabilities.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)
            && !capabilities.hasTransport(NetworkCapabilities.TRANSPORT_WIFI);
    }

    private static native void nativeChanged(boolean mobileData);
}
