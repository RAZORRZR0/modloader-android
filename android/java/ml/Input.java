package ml;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.text.InputType;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.widget.EditText;
import java.lang.reflect.Field;
import java.util.Map;

// Java side of the Mod Loader menu (android/menu.cpp), loaded from libmodloader.so with InMemoryDexClassLoader.
public final class Input {
    // Called on the UI thread with the text the user entered; menu.cpp applies it on the game thread
    static native void onResult(int id, String text);

    // The resumed activity of this process, from ActivityThread (the game keeps no reference we can reach)
    public static Activity activity() throws Exception {
        Class<?> at = Class.forName("android.app.ActivityThread");
        Object thread = at.getMethod("currentActivityThread").invoke(null);
        Field f = at.getDeclaredField("mActivities");
        f.setAccessible(true);
        for (Object record : ((Map<?, ?>) f.get(thread)).values()) {
            Class<?> rc = record.getClass();
            Field paused = rc.getDeclaredField("paused");
            paused.setAccessible(true);
            if (paused.getBoolean(record)) continue;
            Field a = rc.getDeclaredField("activity");
            a.setAccessible(true);
            return (Activity) a.get(record);
        }
        return null;
    }

    // kind: 0 text, 1 integer, 2 decimal
    public static void show(final String title, final String value, final int id, final int kind) throws Exception {
        final Activity a = activity();
        if (a == null) return;
        a.runOnUiThread(() -> {
            final EditText e = new EditText(a);
            int type = InputType.TYPE_CLASS_TEXT;
            if (kind > 0) type = InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_FLAG_SIGNED
                    | (kind == 2 ? InputType.TYPE_NUMBER_FLAG_DECIMAL : 0);
            e.setInputType(type);
            e.setSingleLine(true);
            e.setText(value);
            e.setSelectAllOnFocus(true);
            e.setImeOptions(EditorInfo.IME_ACTION_DONE);
            final AlertDialog d = new AlertDialog.Builder(a)
                    .setTitle(title)
                    .setView(e)
                    .setPositiveButton(android.R.string.ok, (x, y) -> onResult(id, e.getText().toString()))
                    .setNegativeButton(android.R.string.cancel, null)
                    .create();
            // the keyboard's Done saves too (in landscape the full-screen keyboard hides the OK button)
            e.setOnEditorActionListener((v, action, event) -> {
                if (action != EditorInfo.IME_ACTION_DONE) return false;
                onResult(id, e.getText().toString());
                d.dismiss();
                return true;
            });
            d.getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_VISIBLE);
            d.show();
            e.requestFocus();
        });
    }

    // Starts the game again: a new task for the launcher activity, then this process goes
    public static void restart() throws Exception {
        final Activity a = activity();
        if (a == null) return;
        a.runOnUiThread(() -> {
            Intent i = a.getPackageManager().getLaunchIntentForPackage(a.getPackageName());
            i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
            a.startActivity(i);
            android.os.Process.killProcess(android.os.Process.myPid());
        });
    }
}
