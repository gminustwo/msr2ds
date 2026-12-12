package io.github.gminustwo.msrnative;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;

/**
 * The app's Play shortcut (res/xml/shortcuts.xml, #100): the game at once, without the launcher. Long-pressing the app's
 * icon shows it, it can be put on the home screen, and front ends that take apps' shortcuts list it as a game.
 * A shortcut's own activity is started with its task cleared, which would end a game being played: this one, with nothing
 * to show and a task of its own, passes the wish on to {@link MsrActivity}, which starts the game, or comes back with the
 * one that runs.
 */
public class PlayActivity extends Activity {
    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        final Intent play = new Intent(this, MsrActivity.class);
        play.setAction(MsrActivity.ACTION_PLAY);
        play.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        startActivity(play);
        finish();
    }
}
