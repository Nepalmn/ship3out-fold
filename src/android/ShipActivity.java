package org.ship3out.game;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Color;
import android.util.Log;
import android.view.MotionEvent;
import android.view.View;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Build;
import android.provider.DocumentsContract;
import android.provider.OpenableColumns;
import android.view.Choreographer;
import android.view.Display;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.Surface;
import java.nio.charset.StandardCharsets;
import java.io.BufferedInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayDeque;
import java.util.Locale;
import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

public class ShipActivity extends SDLActivity {
    private static final int PICK_IMAGE = 31001, PICK_FOLDER = 31002, PICK_MUSIC = 31003, PICK_MUSIC_ZIP = 31004;
    private static final int READ = Intent.FLAG_GRANT_READ_URI_PERMISSION;
    private int pickerEvent;
    private Uri cue;
    private String cueName;
    private GameSurface gameSurface;

    private static native void imagePicked(int event, String path, String error, boolean zip);
    private static native void systemBack();
    private static native void displayFrame(long ageNs);
    private static native void rearButtons(int buttons);
    private static native void flexFold(int top, int bottom);
    private boolean flexListening;

    /* Flex mode: listen to the fold posture; half-opened with a horizontal hinge
     * puts the game above the hinge and the touch controls below it. */
    private void startFlex() {
        if (flexListening) return;
        try {
            Class<?> provider = Class.forName("androidx.window.extensions.WindowExtensionsProvider");
            Object ext = provider.getMethod("getWindowExtensions").invoke(null);
            Class<?> extClass = Class.forName("androidx.window.extensions.WindowExtensions");
            Object layout = extClass.getMethod("getWindowLayoutComponent").invoke(ext);
            if (layout == null) return;
            Class<?> layoutClass = Class.forName("androidx.window.extensions.layout.WindowLayoutComponent");
            Class<?> consumerClass = Class.forName("androidx.window.extensions.core.util.function.Consumer");
            Object consumer = Proxy.newProxyInstance(consumerClass.getClassLoader(), new Class<?>[]{consumerClass},
                (proxy, method, args) -> {
                    switch (method.getName()) {
                        case "accept": flexLayout(args[0]); return null;
                        case "hashCode": return System.identityHashCode(proxy);
                        case "equals": return proxy == args[0];
                        case "toString": return "ship3out flex";
                    }
                    return null;
                });
            layoutClass.getMethod("addWindowLayoutInfoListener", Context.class, consumerClass).invoke(layout, this, consumer);
            flexListening = true;
        } catch (Throwable e) {
            Log.i("ship3out", "flex: unavailable " + e);
        }
    }

    private void flexLayout(Object info) {
        int top = 0, bottom = 0;
        try {
            java.util.List<?> features = (java.util.List<?>)info.getClass().getMethod("getDisplayFeatures").invoke(info);
            Class<?> folding = Class.forName("androidx.window.extensions.layout.FoldingFeature");
            for (Object f : features) {
                if (!folding.isInstance(f)) continue;
                int state = (Integer)folding.getMethod("getState").invoke(f);
                android.graphics.Rect b = (android.graphics.Rect)folding.getMethod("getBounds").invoke(f);
                Log.i("ship3out", "flex: fold state " + state + " bounds " + b);
                if (state == 2 && b.width() > b.height()) {
                    top = b.top;
                    bottom = b.bottom;
                }
            }
        } catch (Throwable e) {
            Log.i("ship3out", "flex: layout failed " + e);
        }
        flexFold(top, bottom);
    }

    /* Fold: dual-screen session (as the camera's dual preview) so the cover screen's
     * touch panel stays live while the game runs on the inner screen. The cover screen
     * shows black; touching either half of it holds L2 or R2. */
    private static final int REAR_L2 = 1, REAR_R2 = 2, REAR_ON = 4; /* REAR_ON: cover screen live, inner brake zones off. */
    private Object rearArea;
    private Class<?> rearAreaClass;
    private boolean rearActive, rearStarting;
    private int rearHeld;
    private static final float REAR_MARGIN = 0.12f; /* Touches this close to an edge are ignored (grip). */

    private boolean innerScreen() {
        android.graphics.Rect b = getWindowManager().getCurrentWindowMetrics().getBounds();
        float ratio = (float)b.width() / Math.max(1, b.height());
        return ratio > 0.67f && ratio < 1.5f;
    }

    private void startRear() {
        if (rearActive || rearStarting || Build.VERSION.SDK_INT < 31 || !innerScreen()) return;
        try {
            if (rearArea == null) {
                Class<?> provider = Class.forName("androidx.window.extensions.WindowExtensionsProvider");
                Object ext = provider.getMethod("getWindowExtensions").invoke(null);
                Class<?> extClass = Class.forName("androidx.window.extensions.WindowExtensions");
                int level = (Integer)extClass.getMethod("getVendorApiLevel").invoke(ext);
                if (level < 3) { Log.i("ship3out", "rear: extensions level " + level); return; }
                rearAreaClass = Class.forName("androidx.window.extensions.area.WindowAreaComponent");
                rearArea = extClass.getMethod("getWindowAreaComponent").invoke(ext);
                if (rearArea == null) return;
            }
            Class<?> consumerClass = Class.forName("androidx.window.extensions.core.util.function.Consumer");
            Object consumer = Proxy.newProxyInstance(consumerClass.getClassLoader(), new Class<?>[]{consumerClass},
                (proxy, method, args) -> {
                    switch (method.getName()) {
                        case "accept": runOnUiThread(() -> rearState((Integer)args[0])); return null;
                        case "hashCode": return System.identityHashCode(proxy);
                        case "equals": return proxy == args[0];
                        case "toString": return "ship3out rear";
                    }
                    return null;
                });
            rearStarting = true;
            rearAreaClass.getMethod("startRearDisplayPresentationSession", Activity.class, consumerClass)
                .invoke(rearArea, this, consumer);
        } catch (Throwable e) {
            rearStarting = false;
            Log.i("ship3out", "rear: unavailable " + e);
        }
    }

    private void rearState(int state) {
        Log.i("ship3out", "rear: session state " + state);
        if (state == 0) {
            rearActive = rearStarting = false;
            rearHeld = 0;
            rearButtons(0);
            return;
        }
        if (rearActive) return;
        rearActive = true;
        rearStarting = false;
        rearButtons(REAR_ON);
        try {
            Object presentation = rearAreaClass.getMethod("getRearDisplayPresentation").invoke(rearArea);
            Class<?> pc = Class.forName("androidx.window.extensions.area.ExtensionWindowAreaPresentation");
            Context ctx = (Context)pc.getMethod("getPresentationContext").invoke(presentation);
            View pad = new View(ctx);
            pad.setBackgroundColor(Color.BLACK);
            pad.setKeepScreenOn(true);
            pad.setOnTouchListener((v, e) -> { rearTouch(v, e); return true; });
            pc.getMethod("setPresentationView", View.class).invoke(presentation, pad);
        } catch (Throwable e) {
            Log.i("ship3out", "rear: presentation failed " + e);
        }
    }

    private void rearTouch(View v, MotionEvent e) {
        int action = e.getActionMasked(), bits = 0;
        if (action != MotionEvent.ACTION_UP && action != MotionEvent.ACTION_CANCEL) {
            boolean wide = v.getWidth() >= v.getHeight();
            float size = Math.max(1, wide ? v.getWidth() : v.getHeight());
            boolean swap = new java.io.File(getFilesDir(), "rear_swap.txt").exists();
            for (int i = 0; i < e.getPointerCount(); ++i) {
                if (action == MotionEvent.ACTION_POINTER_UP && i == e.getActionIndex()) continue;
                float nx = e.getX(i) / Math.max(1, v.getWidth()), ny = e.getY(i) / Math.max(1, v.getHeight());
                if (nx < REAR_MARGIN || nx > 1 - REAR_MARGIN || ny < REAR_MARGIN || ny > 1 - REAR_MARGIN) continue;
                boolean first = (wide ? e.getX(i) : e.getY(i)) / size < 0.5f;
                /* The cover screen faces away: its first half is under the player's right fingers. */
                bits |= first != swap ? REAR_R2 : REAR_L2;
            }
        }
        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN)
            Log.i("ship3out", "rear: touch " + (int)e.getX(e.getActionIndex()) + "," + (int)e.getY(e.getActionIndex())
                  + " of " + v.getWidth() + "x" + v.getHeight() + " -> " + bits);
        if ((bits & ~rearHeld) != 0) rearBuzz();
        rearHeld = bits;
        rearButtons(bits | (rearActive ? REAR_ON : 0));
    }

    private void rearBuzz() {
        try {
            android.os.Vibrator vib = getSystemService(android.os.VibratorManager.class).getDefaultVibrator();
            vib.vibrate(vib.hasAmplitudeControl() ? android.os.VibrationEffect.createOneShot(14, 60)
                : android.os.VibrationEffect.createPredefined(android.os.VibrationEffect.EFFECT_TICK));
        } catch (Throwable e) {
            Log.i("ship3out", "rear: vibrate failed " + e);
        }
    }

    private void stopRear() {
        rearButtons(0);
        rearHeld = 0;
        if (!rearActive && !rearStarting) return;
        rearActive = rearStarting = false;
        try {
            rearAreaClass.getMethod("endRearDisplayPresentationSession").invoke(rearArea);
        } catch (Throwable e) {
            Log.i("ship3out", "rear: end failed " + e);
        }
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        startFlex();
        if (hasFocus) startRear();
    }

    @Override
    public void onConfigurationChanged(android.content.res.Configuration config) {
        super.onConfigurationChanged(config);
        if (innerScreen()) startRear();
        else if (rearActive) stopRear();
    }

    @Override
    protected void onPause() {
        stopRear();
        super.onPause();
    }

    @Override
    protected SDLSurface createSDLSurface(Context context) {
        gameSurface = new GameSurface(context);
        return gameSurface;
    }

    public void setGameFrameRate(float rate) {
        runOnUiThread(() -> {
            gameSurface.targetRate = rate;
            if (gameSurface.active) gameSurface.applyFrameRate();
        });
    }

    private static final class GameSurface extends SDLSurface implements Choreographer.FrameCallback {
        private final Choreographer choreographer = Choreographer.getInstance();
        private float targetRate; // Negative: follow the display. Zero: no vote.
        private boolean active;

        GameSurface(Context context) {
            super(context);
        }

        private void applyFrameRate() {
            Surface surface = getHolder().getSurface();
            Display display = getDisplay();
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && surface.isValid() && display != null) {
                Display.Mode current = display.getMode();
                float maxRate = current.getRefreshRate();
                for (Display.Mode mode : display.getSupportedModes()) {
                    if (mode.getPhysicalWidth() == current.getPhysicalWidth() &&
                        mode.getPhysicalHeight() == current.getPhysicalHeight()) {
                        maxRate = Math.max(maxRate, mode.getRefreshRate());
                    }
                }
                // Keep the current resolution; let Android decide when it can switch rates.
                surface.setFrameRate(targetRate < 0 ? maxRate : Math.min(targetRate, maxRate),
                                     Surface.FRAME_RATE_COMPATIBILITY_DEFAULT);
            }
            choreographer.removeFrameCallback(this);
            if (targetRate < 0) choreographer.postFrameCallback(this);
        }

        @Override
        protected void handleResume() {
            super.handleResume();
            active = true;
            applyFrameRate();
        }

        @Override
        protected void handlePause() {
            active = false;
            choreographer.removeFrameCallback(this);
            super.handlePause();
        }

        @Override
        public void doFrame(long frameTimeNanos) {
            displayFrame(System.nanoTime() - frameTimeNanos);
            choreographer.postFrameCallback(this);
        }
    }

    public float horizontalPixelsPerInch() {
        return getResources().getDisplayMetrics().xdpi;
    }

    public void pickDiscImage(int event) {
        runOnUiThread(() -> {
            pickerEvent = event;
            Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT)
                .addCategory(Intent.CATEGORY_OPENABLE).setType("*/*");
            launchPicker(intent, PICK_IMAGE);
        });
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (!mBrokenLibraries && event.getKeyCode() == KeyEvent.KEYCODE_BACK &&
                !event.isFromSource(InputDevice.SOURCE_MOUSE)) {
            if (event.getAction() == KeyEvent.ACTION_DOWN) {
                if (event.getRepeatCount() == 0) systemBack();
                return true;
            }
            if (event.getAction() == KeyEvent.ACTION_UP) return true;
        }
        return super.dispatchKeyEvent(event);
    }

    @Override
    public void onBackPressed() {
        if (mBrokenLibraries || isFinishing()) {
            super.onBackPressed();
            return;
        }
        systemBack();
    }

    public void pickMusicFolder(int event) {
        runOnUiThread(() -> {
            pickerEvent = event;
            new AlertDialog.Builder(this).setTitle("Add music")
                .setItems(new String[]{"Music ZIP (copy)", "Music folder"}, (dialog, choice) -> {
                    if (choice == 0) launchPicker(new Intent(Intent.ACTION_OPEN_DOCUMENT)
                        .addCategory(Intent.CATEGORY_OPENABLE).setType("*/*"), PICK_MUSIC_ZIP);
                    else launchPicker(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), PICK_MUSIC);
                }).setOnCancelListener(dialog -> finishPicker(null, null)).show();
        });
    }

    private void launchPicker(Intent intent, int request) {
        try {
            startActivityForResult(intent.addFlags(READ | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION), request);
        } catch (RuntimeException ex) {
            finishPicker(null, "Android could not open the document picker.");
        }
    }

    private void finishPicker(Uri path, String error) {
        cue = null;
        cueName = null;
        imagePicked(pickerEvent, path == null ? null : path.toString(), error, false);
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        if (request != PICK_IMAGE && request != PICK_FOLDER && request != PICK_MUSIC && request != PICK_MUSIC_ZIP) {
            super.onActivityResult(request, result, data);
            return;
        }
        Uri uri = result == RESULT_OK && data != null ? data.getData() : null;
        if (uri == null) {
            finishPicker(null, null);
            return;
        }
        try {
            if (request == PICK_MUSIC) {
                getContentResolver().takePersistableUriPermission(uri, READ);
                finishPicker(uri, null);
                return;
            }
            if (request == PICK_FOLDER) {
                Uri document = cueInFolder(uri);
                if (document == null) {
                    finishPicker(null, "Choose the folder that contains the selected CUE and its BIN files.");
                    return;
                }
                getContentResolver().takePersistableUriPermission(uri, READ);
                finishPicker(document, null);
                return;
            }
            String name = "";
            try (Cursor rows = getContentResolver().query(uri, new String[]{OpenableColumns.DISPLAY_NAME},
                                                          null, null, null)) {
                if (rows != null && rows.moveToFirst() && !rows.isNull(0))
                    name = rows.getString(0);
            }
            String extension = name.toLowerCase(Locale.ROOT);
            if (extension.endsWith(".zip")) {
                // Import finishes on this grant; never retain access to an archive.
                imagePicked(pickerEvent, uri.toString(), null, true);
            } else if (request == PICK_MUSIC_ZIP) {
                finishPicker(null, "Choose a ZIP archive containing music files.");
            } else if (extension.endsWith(".chd")) {
                getContentResolver().takePersistableUriPermission(uri, READ);
                finishPicker(uri, null);
            } else if (extension.endsWith(".cue")) {
                cue = uri;
                cueName = name;
                new AlertDialog.Builder(this)
                    .setMessage("Allow access to the folder containing this CUE and its BIN files.")
                    .setPositiveButton("Choose folder", (dialog, which) -> launchPicker(
                        new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE)
                            .putExtra(DocumentsContract.EXTRA_INITIAL_URI, uri), PICK_FOLDER))
                    .setNegativeButton("Cancel", (dialog, which) -> finishPicker(null, null))
                    .setOnCancelListener(dialog -> finishPicker(null, null))
                    .show();
            } else {
                finishPicker(null, "Choose a CUE, CHD, or ZIP containing a disc image.");
            }
        } catch (IOException | RuntimeException ex) {
            finishPicker(null, "Android could not access the selected disc or folder.");
        }
    }

    // Pairs of UTF-8 logical filenames and content URIs; document IDs are not filenames.
    public byte[] musicDocuments(String folder) {
        Uri tree = Uri.parse(folder);
        String root = DocumentsContract.getTreeDocumentId(tree);
        Uri document = DocumentsContract.buildDocumentUriUsingTree(tree, root);
        final String id = DocumentsContract.Document.COLUMN_DOCUMENT_ID;
        final String name = DocumentsContract.Document.COLUMN_DISPLAY_NAME;
        final String mime = DocumentsContract.Document.COLUMN_MIME_TYPE;
        try {
            String base;
            try (Cursor row = getContentResolver().query(document, new String[]{name}, null, null, null)) {
                if (row == null || !row.moveToFirst()) return null;
                base = row.getString(0);
            }
            if (!musicName(base)) return null;
            ArrayDeque<String[]> pending = new ArrayDeque<>();
            pending.push(new String[]{root, base});
            StringBuilder files = new StringBuilder();
            while (!pending.isEmpty()) {
                String[] parent = pending.pop();
                Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, parent[0]);
                try (Cursor rows = getContentResolver().query(children, new String[]{id, name, mime}, null, null, null)) {
                    if (rows == null) return null;
                    while (rows.moveToNext()) {
                        String child = rows.getString(0), display = rows.getString(1);
                        if (!musicName(display)) continue;
                        String path = parent[1] + "/" + display;
                        if (DocumentsContract.Document.MIME_TYPE_DIR.equals(rows.getString(2)))
                            pending.push(new String[]{child, path});
                        else files.append(path).append('\0')
                                  .append(DocumentsContract.buildDocumentUriUsingTree(tree, child)).append('\0');
                    }
                }
            }
            return files.toString().getBytes(StandardCharsets.UTF_8);
        } catch (RuntimeException ex) {
            return null;
        }
    }

    private static boolean musicName(String name) {
        return name != null && !name.isEmpty() && !name.equals(".") && !name.equals("..")
            && name.indexOf('/') < 0 && name.indexOf('\\') < 0 && name.indexOf('\0') < 0;
    }

    private Cursor folderChildren(Uri tree, String... columns) {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree));
        return getContentResolver().query(children, columns, null, null, null);
    }

    private Uri cueInFolder(Uri tree) throws IOException {
        if (cue == null) return null;
        String id = tree.getAuthority().equals(cue.getAuthority()) ? DocumentsContract.getDocumentId(cue) : null;
        Uri sameName = null;
        try (Cursor rows = folderChildren(tree, DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                                              DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                                              DocumentsContract.Document.COLUMN_MIME_TYPE)) {
            while (rows != null && rows.moveToNext()) {
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(rows.getString(2))) continue;
                String child = rows.getString(0);
                if (child.equals(id)) return DocumentsContract.buildDocumentUriUsingTree(tree, child);
                if (cueName.equals(rows.getString(1)))
                    sameName = DocumentsContract.buildDocumentUriUsingTree(tree, child);
            }
        }
        // Downloads (msf:...) and the storage provider can expose the same file with different IDs.
        if (sameName == null) return null;
        try (InputStream original = getContentResolver().openInputStream(cue);
             InputStream candidate = getContentResolver().openInputStream(sameName)) {
            if (original == null || candidate == null) return null;
            BufferedInputStream a = new BufferedInputStream(original);
            BufferedInputStream b = new BufferedInputStream(candidate);
            int value;
            do {
                value = a.read();
                if (value != b.read()) return null;
            } while (value != -1);
        }
        return sameName;
    }

    public String discSibling(String cueUri, byte[] filename) {
        Uri tree = Uri.parse(cueUri);
        String name = new String(filename, StandardCharsets.UTF_8);
        String match = null;
        try (Cursor rows = folderChildren(tree, DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                                              DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                                              DocumentsContract.Document.COLUMN_MIME_TYPE)) {
            while (rows != null && rows.moveToNext()) {
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(rows.getString(2))) continue;
                String display = rows.getString(1);
                if (name.equals(display)) {
                    match = rows.getString(0);
                    break;
                }
                if (match == null && name.equalsIgnoreCase(display)) match = rows.getString(0);
            }
            return match == null ? null : DocumentsContract.buildDocumentUriUsingTree(tree, match).toString();
        } catch (RuntimeException ex) {
            return null;
        }
    }
}
