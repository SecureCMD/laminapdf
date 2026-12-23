// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package io.github.securecmd.leyendapdf.viewer;

import android.content.Intent;
import android.net.Uri;
import java.util.ArrayList;
import java.util.Arrays;
import org.libsdl.app.SDLActivity;

/** Runs leyenda-viewer. Arguments: the "args" string-array extra, then the document the intent opens. */
public class ViewerActivity extends SDLActivity {
    @Override
    protected String[] getLibraries() {
        return new String[] {"SDL3", "main"};
    }

    @Override
    protected String[] getArguments() {
        Intent intent = getIntent();
        ArrayList<String> args = new ArrayList<>();
        String[] extra = intent.getStringArrayExtra("args");
        if (extra != null) args.addAll(Arrays.asList(extra));
        Uri uri = intent.getData();
        if (uri != null) args.add("file".equals(uri.getScheme()) ? uri.getPath() : uri.toString());
        return args.toArray(new String[0]);
    }
}
