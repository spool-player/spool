package com.sachk.spool;

/**
 * The television's way in: the same activity without the predictive Back flag,
 * which is read from the manifest and so cannot be decided at runtime. With it,
 * the system holds a remote's Back until the button comes up again; a
 * television has no gesture to preview and wants the press.
 */
public class SpoolTvActivity extends SpoolActivity {
    @Override protected boolean backMayBeAnswered()
    {
        return false;
    }
}
