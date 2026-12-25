package com.mp6.game;

import org.libsdl.app.SDLActivity;

/** Player launches always enter the normal game and content selection flow. */
public abstract class Mp6BuildActivity extends SDLActivity {
    @Override
    protected final String[] getArguments() {
        return new String[0];
    }
}
