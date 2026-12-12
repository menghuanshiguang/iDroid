// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;

/**
 * What the home screen starts. It starts {@link MainActivity} itself, which a launcher's tap
 * does not always do: when the process is gone but its task is kept (a manager that stops the
 * app on the task's removal does that), the tap brings that task to the front without
 * creating the activity again, and the screen stays black. A start of this activity is a real
 * start: with no process, this is a new one, and MainActivity follows; with the process
 * alive, MainActivity (singleTask) is brought to the front as it is.
 */
public final class LauncherActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        startActivity(new Intent(this, MainActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        finish();
    }
}
