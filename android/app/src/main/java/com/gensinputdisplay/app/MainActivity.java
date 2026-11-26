package com.gensinputdisplay.app;

import org.libsdl.app.SDLActivity;

// Everything happens in native code (libmain.so, built from the repo's
// CMakeLists.txt); SDL's activity hosts it.
public class MainActivity extends SDLActivity {
    @Override
    protected String[] getLibraries() {
        return new String[] { "SDL3", "main" };
    }
}
