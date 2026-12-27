package com.sachk.spool;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;

/** Route external opens to the device's one Qt activity, even on a cold start. */
public final class OpenActivity extends Activity {
    @Override protected void onCreate(Bundle state)
    {
        super.onCreate(state);
        final Intent source = getIntent();
        final String action = source.getAction();
        if (Intent.ACTION_VIEW.equals(action) || Intent.ACTION_SEND.equals(action)) {
            final Intent launch = SpoolActivity.launchIntent(this);
            if (launch != null) {
                // The read grant must belong to the receiving activity after
                // this one finishes. No other task or grant flags travel on.
                startActivity(new Intent(action).setComponent(launch.getComponent())
                                  .setDataAndType(source.getData(), source.getType())
                                  .replaceExtras(source)
                                  .setFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                                      | (source.getFlags() & Intent.FLAG_GRANT_READ_URI_PERMISSION)));
            }
        }
        finish();
    }
}
