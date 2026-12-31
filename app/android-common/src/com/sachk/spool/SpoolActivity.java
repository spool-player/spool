package com.sachk.spool;

import android.app.UiModeManager;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ProviderInfo;
import android.content.res.Configuration;
import android.database.Cursor;
import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.os.Bundle;
import android.os.CancellationSignal;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.provider.DocumentsContract;
import android.provider.OpenableColumns;
import android.provider.Settings;
import android.view.HapticFeedbackConstants;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.VelocityTracker;
import android.view.WindowManager;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;
import java.io.File;
import java.io.IOException;
import java.util.HashMap;
import java.util.TreeMap;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import org.qtproject.qt.android.bindings.QtActivity;

/**
 * The activity takes the launch screen's exit into our own hands, takes what
 * other apps ask this one to open, and does the few things only an activity can
 * ask of a handset.
 *
 * From Android 12 the platform animates its launch frame away while the
 * activity's window comes up behind it. Both frames here are the same picture,
 * so that animation cross-fades an image with itself: two half-transparent
 * copies never add back to one, and the mark visibly dims and returns. There is
 * nothing to reveal, so there is nothing to animate -- removing the platform's
 * frame the moment it offers hands over on a single frame instead.
 */
public class SpoolActivity extends QtActivity {
    private static VelocityTracker touchTracker;
    private static volatile float[] liftedTouch = { 0, 0 };

    /** Pixels per second, across and down, at which the last finger lifted. */
    public static float[] liftedTouchVelocity()
    {
        return liftedTouch;
    }

    /** Qt is told of one move a frame; here is where the finger really went. */
    @Override public boolean dispatchTouchEvent(MotionEvent event)
    {
        if (touchTracker == null)
            touchTracker = VelocityTracker.obtain();
        if (event.getActionMasked() == MotionEvent.ACTION_DOWN)
            touchTracker.clear();
        touchTracker.addMovement(event);
        if (event.getActionMasked() == MotionEvent.ACTION_UP) {
            touchTracker.computeCurrentVelocity(1000);
            liftedTouch = new float[] { touchTracker.getXVelocity(), touchTracker.getYVelocity() };
        }
        return super.dispatchTouchEvent(event);
    }

    public static String[] mediaAudioRoute(Context context)
    {
        AudioManager manager = context.getSystemService(AudioManager.class);
        if (manager == null || Build.VERSION.SDK_INT < 33)
            return new String[0];
        AudioAttributes media = new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA).build();
        List<AudioDeviceInfo> devices = manager.getAudioDevicesForAttributes(media);
        if (devices.size() != 1)
            return new String[0];
        AudioDeviceInfo device = devices.get(0);
        return new String[] { Integer.toString(device.getType()), device.getProductName().toString(),
            mediaAudioLayout(device) };
    }

    private static String mediaAudioLayout(AudioDeviceInfo device)
    {
        int channels = 0;
        for (int count : device.getChannelCounts())
            channels = Math.max(channels, count);
        if (channels == 1)
            return "mono";
        if (channels == 2)
            return "stereo";

        // A count alone cannot distinguish multichannel speaker positions.
        final int surroundSide = AudioFormat.CHANNEL_OUT_5POINT1
            ^ (AudioFormat.CHANNEL_OUT_BACK_LEFT | AudioFormat.CHANNEL_OUT_BACK_RIGHT
                | AudioFormat.CHANNEL_OUT_SIDE_LEFT | AudioFormat.CHANNEL_OUT_SIDE_RIGHT);
        for (int mask : device.getChannelMasks()) {
            if (channels == 6 && mask == AudioFormat.CHANNEL_OUT_5POINT1)
                return "5.1";
            if (channels == 6 && mask == surroundSide)
                return "5.1(side)";
            if (channels == 8 && mask == AudioFormat.CHANNEL_OUT_7POINT1_SURROUND)
                return "7.1";
        }
        return "";
    }

    private static volatile boolean broughtBack;

    // Android ended the app in the background, and the viewer comes back to
    // it. One that was swiped away or that failed starts anew instead.
    public static boolean broughtBack()
    {
        return broughtBack;
    }

    @Override public void onCreate(Bundle savedInstanceState)
    {
        broughtBack = savedInstanceState != null;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            // Registered before the base class starts anything, so the platform
            // never gets as far as playing its own exit.
            getSplashScreen().setOnExitAnimationListener(view -> view.remove());
        }
        super.onCreate(savedInstanceState);
        // A restored activity, or one reopened from the recents list, still
        // carries the intent it was first started with.
        if (savedInstanceState == null && (getIntent().getFlags() & Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY) == 0)
            requestOpen(getIntent());
    }

    static Runnable downloadsInterrupted;

    @Override protected void onDestroy()
    {
        // QtActivityBase exits the process on ordinary destruction.
        if (!isChangingConfigurations() && downloadsInterrupted != null)
            downloadsInterrupted.run();
        super.onDestroy();
    }

    @Override public void onNewIntent(Intent intent)
    {
        super.onNewIntent(intent);
        requestOpen(intent);
    }

    // What other apps asked for, waiting for the app, which may still be
    // loading. Four strings each: action, address or text, type, "lent" or
    // empty. The app decides which of them it opens.
    private static final List<String> openRequests = new ArrayList<>();

    private static native void nativeOpenRequested();

    public static synchronized String[] takeOpenRequests()
    {
        String[] requests = openRequests.toArray(new String[0]);
        openRequests.clear();
        return requests;
    }

    private void requestOpen(Intent intent)
    {
        final String action = intent.getAction();
        if ("com.sachk.spool.DOWNLOADS".equals(action)) {
            queueOpenRequest(action, "", "", false);
            return;
        }
        if (Intent.ACTION_SEND.equals(action)) {
            // Text beside a shared file is about that file. The file is what
            // was shared, and Spool offers to take links only.
            final CharSequence text
                = intent.hasExtra(Intent.EXTRA_STREAM) ? "" : intent.getCharSequenceExtra(Intent.EXTRA_TEXT);
            if (text != null)
                queueOpenRequest(action, text.toString(), "", false);
            return;
        }
        if (!Intent.ACTION_VIEW.equals(action) || intent.getData() == null)
            return;
        // What an address is made of can read differently once it is written
        // out, and written out is how it is opened.
        final Uri address = Uri.parse(intent.getData().toString());
        final String type = intent.getType();
        final boolean lent = isLent(intent, address);
        if (type != null || !lent) {
            queueOpenRequest(action, address.toString(), type == null ? "" : type, lent);
            return;
        }
        // Only the app that lends the file knows its type, and may take its time.
        final Context context = getApplicationContext();
        new Thread(() -> {
            String known = null;
            try {
                known = context.getContentResolver().getType(address);
            } catch (RuntimeException refused) {
                // Without a type it is not opened.
            }
            queueOpenRequest(action, address.toString(), known == null ? "" : known, true);
        }).start();
    }

    // Whether the sender lends the file at this address. The flag alone says
    // little: Android holds the sender to it only for the scheme as written
    // here, and what Spool may read already came from somebody else.
    private boolean isLent(Intent intent, Uri address)
    {
        final int read = Intent.FLAG_GRANT_READ_URI_PERMISSION;
        final String owner = address.getAuthority();
        if ((intent.getFlags() & read) == 0 || owner == null || !owner.equals(intent.getData().getAuthority())
            || !ContentResolver.SCHEME_CONTENT.equals(address.getScheme()))
            return false;
        if (checkUriPermission(address, Process.myPid(), Process.myUid(), read) == PackageManager.PERMISSION_GRANTED)
            return true;
        // Android notes no loan of what every app may read anyway.
        final ProviderInfo provider = getPackageManager().resolveContentProvider(owner, 0);
        return provider != null && provider.exported && provider.readPermission == null
            && (provider.pathPermissions == null || provider.pathPermissions.length == 0);
    }

    public static String removableDownloads(Context context)
    {
        ArrayList<String> paths = new ArrayList<>();
        for (File folder : context.getExternalFilesDirs(null)) {
            try {
                if (folder != null && Environment.isExternalStorageRemovable(folder)
                        && Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState(folder))
                        && folder.canWrite())
                    paths.add(new File(folder, "downloads").getAbsolutePath());
            } catch (IllegalArgumentException | SecurityException unavailable) {
                // The volume disappeared between enumeration and inspection.
            }
        }
        return android.text.TextUtils.join("\n", paths);
    }

    private static String downloadParent(Uri tree)
    {
        return tree.getPathSegments().size() == 2 ? DocumentsContract.getTreeDocumentId(tree)
                                                   : DocumentsContract.getDocumentId(tree);
    }

    public static void removeEmptyDownloadFolder(ContentResolver resolver, Uri folder)
    {
        try {
            if (!"com.android.externalstorage.documents".equals(folder.getAuthority())
                    || !DocumentsContract.getDocumentId(folder).startsWith("primary:"))
                return;
            final Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(folder, DocumentsContract.getDocumentId(folder));
            try (Cursor files = resolver.query(children, new String[] { DocumentsContract.Document.COLUMN_DOCUMENT_ID }, null, null, null)) {
                if (files == null || files.moveToFirst() || files.getExtras().getBoolean(DocumentsContract.EXTRA_LOADING)
                        || files.getExtras().containsKey(DocumentsContract.EXTRA_ERROR))
                    return;
            }
            DocumentsContract.deleteDocument(resolver, folder);
        } catch (IOException | RuntimeException unavailable) {
            // Folder cleanup is best effort.
        }
    }

    // A storage provider can throw even for an advertised operation. Return
    // failure to the download manager without leaving an exception in JNI.
    public static Uri createDownload(ContentResolver resolver, Uri tree, String mime, String name)
    {
        try {
            final Uri parent = DocumentsContract.buildDocumentUriUsingTree(tree, downloadParent(tree));
            if (name.endsWith("/"))
                return DocumentsContract.createDocument(resolver, parent, DocumentsContract.Document.MIME_TYPE_DIR,
                    name.substring(0, name.length() - 1));
            return DocumentsContract.createDocument(resolver, parent, mime, name);
        } catch (IOException | RuntimeException refused) {
            return null;
        }
    }

    public static int openDownload(ContentResolver resolver, Uri document, boolean readOnly)
    {
        // Opening with "w" can truncate a part before its length is checked.
        try (ParcelFileDescriptor file = resolver.openFileDescriptor(document, readOnly ? "r" : "rw")) {
            return file == null ? -1 : file.detachFd();
        } catch (IOException | RuntimeException refused) {
            return -1;
        }
    }

    public static Uri renameDownload(ContentResolver resolver, Uri document, String name)
    {
        try {
            return DocumentsContract.renameDocument(resolver, document, name);
        } catch (IOException | RuntimeException refused) {
            return null;
        }
    }

    public static boolean deleteDownload(ContentResolver resolver, Uri document)
    {
        try {
            return DocumentsContract.deleteDocument(resolver, document);
        } catch (IOException | RuntimeException refused) {
            return false;
        }
    }

    public static boolean canRenameDownload(ContentResolver resolver, Uri document)
    {
        final String[] columns = { DocumentsContract.Document.COLUMN_FLAGS };
        try (Cursor file = resolver.query(document, columns, null, null, null)) {
            return file != null && file.moveToFirst()
                && (file.getInt(file.getColumnIndexOrThrow(columns[0])) & DocumentsContract.Document.FLAG_SUPPORTS_RENAME) != 0;
        } catch (RuntimeException unavailable) {
            return false;
        }
    }

    // Document IDs are opaque. A rename can preserve the old ID or issue another.
    // One listing answers for every requested URI and display name. Null
    // means the lookup was inconclusive, an empty string means no match.
    public static String[] findDownloads(ContentResolver resolver, Uri tree, String[] names, CancellationSignal cancel)
    {
        final String[] found = listDownloads(resolver, tree, names, cancel);
        // Only the system storage provider uses volume:path IDs. A missing
        // movie directory is conclusive if its parent still lists successfully.
        if (found.length == 0 || found[0] != null || !names[0].startsWith("content://")
                || !"com.android.externalstorage.documents".equals(tree.getAuthority()))
            return found;
        try {
            final String folder = downloadParent(tree);
            final String root = DocumentsContract.getTreeDocumentId(tree);
            final int slash = folder.lastIndexOf('/');
            if (slash >= root.length() && folder.startsWith(root + "/")) {
                final Uri parent = DocumentsContract.buildDocumentUriUsingTree(tree, folder.substring(0, slash));
                final String[] entry = listDownloads(resolver, parent, new String[] { tree.toString() }, cancel);
                if ("".equals(entry[0]))
                    Arrays.fill(found, "");
            }
        } catch (RuntimeException unavailable) {
            // The grant or the drive may be gone.
        }
        return found;
    }

    private static String[] listDownloads(ContentResolver resolver, Uri tree, String[] names, CancellationSignal cancel)
    {
        final String[] found = new String[names.length];
        try {
            final String parent = downloadParent(tree);
            final HashMap<String, Integer> byId = new HashMap<>();
            final TreeMap<String, Integer> byName = new TreeMap<>(String.CASE_INSENSITIVE_ORDER);
            for (int i = 0; i < names.length; ++i) {
                if (names[i].startsWith("content://")) {
                    final Uri uri = Uri.parse(names[i]);
                    if (!tree.getAuthority().equals(uri.getAuthority())
                            || !DocumentsContract.getTreeDocumentId(tree).equals(DocumentsContract.getTreeDocumentId(uri)))
                        return found;
                    byId.put(DocumentsContract.getDocumentId(uri), i);
                } else {
                    byName.put(names[i], i);
                }
            }
            final Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, parent);
            final String[] columns = { DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE };
            try (Cursor files = resolver.query(children, columns, null, null, null, cancel)) {
                if (files == null)
                    return found;
                final int id = files.getColumnIndexOrThrow(columns[0]);
                final int display = files.getColumnIndexOrThrow(columns[1]);
                final int mime = files.getColumnIndexOrThrow(columns[2]);
                while (files.moveToNext()) {
                    if (files.isNull(id))
                        return found;
                    final String key = files.getString(id);
                    final Integer document = byId.get(key);
                    if (document != null)
                        found[document] = names[document];
                    final boolean directory = DocumentsContract.Document.MIME_TYPE_DIR.equals(files.getString(mime));
                    final Integer name = byName.get(files.getString(display) + (directory ? "/" : ""));
                    if (name != null)
                        found[name] = DocumentsContract.buildDocumentUriUsingTree(tree, key).toString();
                }
                final Bundle extras = files.getExtras();
                if (extras.getBoolean(DocumentsContract.EXTRA_LOADING)
                    || extras.containsKey(DocumentsContract.EXTRA_ERROR))
                    return found;
                for (int i = 0; i < found.length; ++i) {
                    if (found[i] == null)
                        found[i] = "";
                }
            }
        } catch (RuntimeException unavailable) {
            // What was found so far is there.
        }
        return found;
    }

    // Opens the very address that was lent. Android knows it by its spelling,
    // and Qt spells a document's address its own way before opening it. Answers
    // with the descriptor and the owner's name for the file, or with nothing.
    public static String[] openLent(Context context, String address)
    {
        final ContentResolver resolver = context.getContentResolver();
        final Uri uri = Uri.parse(address);
        String name = "";
        try (Cursor file = resolver.query(uri, new String[] { OpenableColumns.DISPLAY_NAME }, null, null, null)) {
            final int column = file == null ? -1 : file.getColumnIndex(OpenableColumns.DISPLAY_NAME);
            if (column >= 0 && file.moveToFirst() && file.getString(column) != null)
                name = file.getString(column);
        } catch (RuntimeException unnamed) {
            // It may still open.
        }
        try (ParcelFileDescriptor file = resolver.openFileDescriptor(uri, "r")) {
            return file == null ? new String[0] : new String[] { Integer.toString(file.detachFd()), name };
        } catch (IOException | RuntimeException refused) {
            return new String[0];
        }
    }

    private static void queueOpenRequest(String action, String data, String type, boolean lent)
    {
        synchronized (SpoolActivity.class) {
            openRequests.addAll(Arrays.asList(action, data, type, lent ? "lent" : ""));
        }
        try {
            nativeOpenRequested();
        } catch (UnsatisfiedLinkError notLoaded) {
            // The app takes what is waiting when it starts.
        }
    }

    /** The way back into the app that belongs to this kind of device. */
    static Intent launchIntent(Context context)
    {
        PackageManager packages = context.getPackageManager();
        UiModeManager modes = context.getSystemService(UiModeManager.class);
        boolean television = packages.hasSystemFeature(PackageManager.FEATURE_LEANBACK)
            || (modes != null && modes.getCurrentModeType() == Configuration.UI_MODE_TYPE_TELEVISION);
        Intent launch = television ? packages.getLeanbackLaunchIntentForPackage(context.getPackageName()) : null;
        return launch != null ? launch : packages.getLaunchIntentForPackage(context.getPackageName());
    }

    // Qt keeps a Back callback registered for as long as the activity is up,
    // and while there is one the system cannot show where Back leads. Where it
    // leads out of the app, Qt's is taken away and the system does it all: the
    // preview of the home screen under the finger, and the leaving.
    private OnBackInvokedCallback qtBack;
    private boolean takingQtBack;
    private boolean backLeavesApp;

    @Override public OnBackInvokedDispatcher getOnBackInvokedDispatcher()
    {
        OnBackInvokedDispatcher system = super.getOnBackInvokedDispatcher();
        if (!takingQtBack)
            return system;
        return new OnBackInvokedDispatcher() {
            @Override public void registerOnBackInvokedCallback(int priority, OnBackInvokedCallback callback)
            {
                qtBack = callback;
            }

            @Override public void unregisterOnBackInvokedCallback(OnBackInvokedCallback callback)
            {
                system.unregisterOnBackInvokedCallback(callback);
            }
        };
    }

    @Override protected void onResume()
    {
        takingQtBack = Build.VERSION.SDK_INT >= 33;
        super.onResume();
        takingQtBack = false;
        applyBack();
    }

    private void applyBack()
    {
        if (Build.VERSION.SDK_INT < 33 || qtBack == null)
            return;
        OnBackInvokedDispatcher system = super.getOnBackInvokedDispatcher();
        system.unregisterOnBackInvokedCallback(qtBack);
        if (!backLeavesApp)
            system.registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_DEFAULT, qtBack);
    }

    public void setBackLeavesApp(boolean leaves)
    {
        runOnUiThread(() -> {
            backLeavesApp = leaves;
            applyBack();
        });
    }

    // Back from a navigation button or a keyboard is a key as well. Once the
    // system has answered it through the callback it passes the key on anyway,
    // marked as cancelled, which Qt does not read: one Back would close two
    // things. So the press waits for its release to say which it was. Before
    // Android 13 there is no callback, and the press goes straight through.
    private KeyEvent heldBack;

    protected boolean backMayBeAnswered()
    {
        return Build.VERSION.SDK_INT >= 33;
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event)
    {
        if (event.getKeyCode() != KeyEvent.KEYCODE_BACK || !backMayBeAnswered())
            return super.dispatchKeyEvent(event);
        if (event.getAction() == KeyEvent.ACTION_DOWN) {
            if (event.getRepeatCount() == 0)
                heldBack = new KeyEvent(event);
            return true;
        }
        KeyEvent press = heldBack;
        heldBack = null;
        if (!event.isCanceled() && press != null) {
            super.dispatchKeyEvent(press);
            super.dispatchKeyEvent(event);
        }
        return true;
    }

    // The system keeps an app that was opened from the home screen and finishes
    // one that was not, such as from the installer. Music and the viewer's
    // place should outlast Back either way.
    @Override public void finishAfterTransition()
    {
        if (!backLeavesApp || !moveTaskToBack(true))
            super.finishAfterTransition();
    }

    public void hapticLongPress()
    {
        runOnUiThread(() -> getWindow().getDecorView().performHapticFeedback(HapticFeedbackConstants.LONG_PRESS));
    }

    /** What the slider in the shade says, close enough to start a drag from. */
    public float systemBrightness()
    {
        return Settings.System.getInt(getContentResolver(), Settings.System.SCREEN_BRIGHTNESS, 128) / 255f;
    }

    public void setScreenBrightness(float level)
    {
        runOnUiThread(() -> {
            WindowManager.LayoutParams attributes = getWindow().getAttributes();
            // Zero is a black panel on some handsets.
            attributes.screenBrightness = level < 0 ? WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE
                                                    : Math.max(0.01f, Math.min(1f, level));
            getWindow().setAttributes(attributes);
        });
    }
}
